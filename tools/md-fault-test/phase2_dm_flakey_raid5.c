// Copyright 2026 syzkaller project authors. All rights reserved.
// Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.
//
// Main plan (dm-flakey + cross-stripe ext4 on RAID5) 4-group comparison experiment
// implementing docs/MD阵列成员盘故障方案.md:
//   Group 1: raw_baseline      (3 raw RAM disks: ram0, ram1, ram2)
//   Group 2: dm_baseline       (1 dm-flakey healthy mapping on ram0 + ram1 + ram2)
//   Group 3a: single_read      (1 dm-flakey switched to error_reads -> RAID5 absorbs & recovers)
//   Group 3b: single_write     (1 dm-flakey switched to error_writes -> RAID5 kicks disk0 & completes)
//   Group 4a: double_read      (2 dm-flakey switched to error_reads -> error propagates to upper layer)
//   Group 4b: double_write     (2 dm-flakey switched to error_writes -> error propagates to upper layer)
//
// Array configuration (fixed across all groups):
//   - 3-disk RAID5, 64 KiB chunk (full data stripe = 128 KiB), left-symmetric (layout=2)
//   - Metadata v0.90 (no badblocks), component_size = 30 MiB (30720 KiB), usable = 60 MiB
//   - Pre-built 60 MiB ext4 filesystem image copied cleanly to /dev/md0 before each case
//   - 1 MiB test file (8 full 128 KiB data stripes), verified via FS_IOC_FIEMAP

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <linux/raid/md_p.h>
#include <linux/raid/md_u.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define RAMDISK_SIZE_KIB    32768ULL
#define RAMDISK_SECTORS     (RAMDISK_SIZE_KIB * 2ULL)  // 65536 sectors = 32 MiB
#define COMPONENT_SIZE_KIB  30720U                     // 30 MiB per member
#define ARRAY_SIZE_BYTES    (2ULL * COMPONENT_SIZE_KIB * 1024ULL)  // 60 MiB usable
#define CHUNK_SIZE          65536U                     // 64 KiB
#define FULL_STRIPE_BYTES   (2ULL * CHUNK_SIZE)        // 128 KiB (2 data chunks)
#define TEST_FILE_BYTES     (1024U * 1024U)            // 1 MiB = 8 full stripes
#define IO_BLOCK            4096U
#define EVICT_OFFSET_BYTES  (40ULL * 1024ULL * 1024ULL) // 40 MiB (separate from file data)
#define EVICT_STRIPES       320                        // > default 256 RAID5 stripe_cache_size

#define MOUNT_DIR           "/mnt/raid5-test"
#define TEST_FILE_PATH      "/mnt/raid5-test/cross_stripe.bin"
#define EVICT_FILE_PATH     "/mnt/raid5-test/evict_scratch.bin"
#define DM_DISK0_NAME       "test-disk0"
#define DM_DISK1_NAME       "test-disk1"

static int trace_marker_fd = -1;
static int dm_ctl_fd = -1;
static const char* ext4_img_path = NULL;

static void trace_mark(const char* fmt, ...)
{
	if (trace_marker_fd < 0)
		return;
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		ssize_t r = write(trace_marker_fd, buf, (size_t)n);
		(void)r;
	}
}

static void die(const char* step)
{
	fprintf(stderr, "[FATAL] %s: errno=%d (%s)\n", step, errno, strerror(errno));
	exit(1);
}

static void fail_msg(const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[FAIL] ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static void init_dm_ioctl(struct dm_ioctl* dm, size_t buf_size, const char* name)
{
	memset(dm, 0, buf_size);
	dm->version[0] = DM_VERSION_MAJOR;
	dm->version[1] = 0;
	dm->version[2] = 0;
	dm->data_size = (uint32_t)buf_size;
	dm->data_start = sizeof(struct dm_ioctl);
	if (name)
		strncpy(dm->name, name, sizeof(dm->name) - 1);
}

static dev_t dm_create_flakey(const char* name, const char* params)
{
	size_t buf_size = 4096;
	struct dm_ioctl* dm = (struct dm_ioctl*)malloc(buf_size);

    if(!dm)
        fail("malloc buffer");

	// 创建 DM 设备
	init_dm_ioctl(dm, buf_size, name);
	if (ioctl(dm_ctl_fd, DM_DEV_CREATE, dm)) // 0 正常, -1 失败
		die("ioctl DM_DEV_CREATE");
	dev_t dev = (dev_t)dm->dev;

	// 创建 DM 表
    // 首先进行清理，创建设备时带入了大量 dm 配置
	init_dm_ioctl(dm, buf_size, name); 
	dm->target_count = 1; // 一个映射规则: dm_flakey
    // dm 首地址向后偏移 312 字节
    // |  dm_ioctl 312  | dm_target_spec 40  | params + \0  |
    //  ———————————————— ———————————————————— ——————————————
	struct dm_target_spec* spec = (struct dm_target_spec*)(dm + 1); 
	spec->sector_start = 0;
	spec->length = RAMDISK_SECTORS;
	spec->status = 0;
	spec->next = 0;
	strncpy(spec->target_type, "flakey", sizeof(spec->target_type) - 1);
    // 跳过 target_spec
	char* p = (char*)(spec + 1);
    // -1 为保证 最后留一个 \0
	strncpy(p, params, buf_size - dm->data_start - sizeof(*spec) - 1);
	if (ioctl(dm_ctl_fd, DM_TABLE_LOAD, dm))
		die("ioctl DM_TABLE_LOAD (create)");

	// DM_DEV_SUSPEND ioctl 中，如果 flags 为 0 表示激活
	init_dm_ioctl(dm, buf_size, name);
	dm->flags = 0;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm))
		die("ioctl DM_DEV_SUSPEND (activate)");

    // 释放 dm 数组
	free(dm); 
	return dev;
}

static void dm_reload_flakey(const char* name, const char* params)
{
	uint8_t buf[4096];
	struct dm_ioctl* dm = (struct dm_ioctl*)buf;

	// 1. Load new inactive table
	init_dm_ioctl(dm, sizeof(buf), name);
	dm->target_count = 1;
	struct dm_target_spec* spec = (struct dm_target_spec*)(buf + dm->data_start);
	spec->sector_start = 0;
	spec->length = RAMDISK_SECTORS;
	spec->status = 0;
	spec->next = 0;
	strncpy(spec->target_type, "flakey", sizeof(spec->target_type) - 1);
	char* p = (char*)(spec + 1);
	strncpy(p, params, sizeof(buf) - dm->data_start - sizeof(*spec) - 1);
	if (ioctl(dm_ctl_fd, DM_TABLE_LOAD, dm) != 0)
		die("ioctl DM_TABLE_LOAD (reload)");

	// 2. Suspend to drain in-flight BIOs
	init_dm_ioctl(dm, sizeof(buf), name);
	dm->flags = DM_SUSPEND_FLAG;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm) != 0)
		die("ioctl DM_DEV_SUSPEND (suspend)");

	// 3. Resume to atomically swap in new table
	init_dm_ioctl(dm, sizeof(buf), name);
	dm->flags = 0;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm) != 0)
		die("ioctl DM_DEV_SUSPEND (resume)");
}

static void dm_remove_best_effort(const char* name)
{
	uint8_t buf[4096];
	struct dm_ioctl* dm = (struct dm_ioctl*)buf;
	for (int attempt = 0; attempt < 5; attempt++) {
		init_dm_ioctl(dm, sizeof(buf), name);
		if (ioctl(dm_ctl_fd, DM_DEV_REMOVE, dm) == 0)
			return;
		if (errno == ENXIO)
			return;
		usleep(50000);
	}
	fprintf(stderr, "  [WARN] DM_DEV_REMOVE(%s) failed: %s\n", name, strerror(errno));
}

static void wipe_ramdisk_ends(const char* path)
{
	int fd = open(path, O_RDWR);
	if (fd < 0)
		die(path);
	uint8_t zeros[256 * 1024];
	memset(zeros, 0, sizeof(zeros));
	// Wipe first 256 KiB and last 256 KiB (where v0.90 superblock sits).
	if (pwrite(fd, zeros, sizeof(zeros), 0) != (ssize_t)sizeof(zeros))
		die("wipe ramdisk head");
	off_t end_off = (off_t)(RAMDISK_SIZE_KIB * 1024ULL - sizeof(zeros));
	if (pwrite(fd, zeros, sizeof(zeros), end_off) != (ssize_t)sizeof(zeros))
		die("wipe ramdisk tail");
	fsync(fd);
	close(fd);
}

static void drop_page_caches(void)
{
	sync();
	int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (fd < 0)
		die("open drop_caches");
	if (write(fd, "3\n", 2) != 2)
		die("write drop_caches");
	close(fd);
}

static void write_sysfs_str(const char* path, const char* val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		die(path);
	ssize_t n = write(fd, val, strlen(val));
	if (n != (ssize_t)strlen(val))
		die(path);
	close(fd);
}

static void evict_raid5_stripe_cache(void)
{
	// On a healthy RAID5 array, raid5_read_one_chunk() bypasses stripe_cache, so reads
	// alone will NOT evict cached stripe_heads from a prior write.
	// Instead, shrink stripe_cache_size to minimum (17), do O_DIRECT writes to a separate
	// 512 KiB scratch file (64 distinct stripe_heads > 17, writes ALWAYS allocate stripe_heads),
	// then restore stripe_cache_size to default 256 and drop page caches.
	write_sysfs_str("/sys/block/md0/md/stripe_cache_size", "17\n");

	const size_t evict_bytes = 512U * 1024U;
	uint8_t* scratch = NULL;
	if (posix_memalign((void**)&scratch, 4096, evict_bytes) != 0)
		die("posix_memalign evict scratch");
	memset(scratch, 0xCC, evict_bytes);

	int fd = open(EVICT_FILE_PATH, O_CREAT | O_TRUNC | O_RDWR | O_DIRECT, 0644);
	if (fd < 0)
		die("open EVICT_FILE_PATH");
	if (pwrite(fd, scratch, evict_bytes, 0) != (ssize_t)evict_bytes)
		die("pwrite EVICT_FILE_PATH");
	if (fsync(fd) != 0)
		die("fsync EVICT_FILE_PATH");
	close(fd);
	free(scratch);

	write_sysfs_str("/sys/block/md0/md/stripe_cache_size", "256\n");
	drop_page_caches();
}

static void write_ext4_image_to_md0(void)
{
	int src = open(ext4_img_path, O_RDONLY);
	if (src < 0)
		die("open ext4 template image");
	int dst = open("/dev/md0", O_WRONLY | O_DIRECT);
	if (dst < 0)
		die("open /dev/md0 for ext4 image write");

	const size_t chunk = 1024 * 1024;
	uint8_t* buf = NULL;
	if (posix_memalign((void**)&buf, 4096, chunk) != 0)
		die("posix_memalign ext4 copy");

	off_t off = 0;
	while ((uint64_t)off < ARRAY_SIZE_BYTES) {
		ssize_t r = pread(src, buf, chunk, off);
		if (r <= 0)
			die("read ext4 template image");
		ssize_t w = pwrite(dst, buf, (size_t)r, off);
		if (w != r)
			die("write ext4 image to /dev/md0");
		off += w;
	}
	free(buf);
	close(dst);
	close(src);
}

static int start_raid5(dev_t members[3])
{
	int new_fd = open("/sys/module/md_mod/parameters/new_array", O_WRONLY);
	if (new_fd < 0)
		die("open new_array");
	if (write(new_fd, "md0", 3) != 3)
		die("write md0");
	close(new_fd);

	int fd = open("/dev/md0", O_RDWR);
	if (fd < 0)
		die("open /dev/md0");

	mdu_array_info_t arr = {0};
	arr.major_version = 0;
	arr.minor_version = 90;  // Fixed v0.90 metadata (no badblocks)
	arr.level = 5;
	arr.size = COMPONENT_SIZE_KIB;
	arr.raid_disks = 3;
	arr.not_persistent = 0;
	arr.state = (1 << MD_SB_CLEAN);
	arr.layout = 2;  // ALGORITHM_LEFT_SYMMETRIC
	arr.chunk_size = CHUNK_SIZE;
	if (ioctl(fd, SET_ARRAY_INFO, &arr) != 0)
		die("ioctl SET_ARRAY_INFO");

	for (int i = 0; i < 3; i++) {
		mdu_disk_info_t d = {0};
		d.number = i;
		d.major = (int)major(members[i]);
		d.minor = (int)minor(members[i]);
		d.raid_disk = i;
		d.state = (1 << MD_DISK_ACTIVE) | (1 << MD_DISK_SYNC);
		if (ioctl(fd, ADD_NEW_DISK, &d) != 0)
			die("ioctl ADD_NEW_DISK");
	}

	mdu_param_t param = {0};
	if (ioctl(fd, RUN_ARRAY, &param) != 0)
		die("ioctl RUN_ARRAY");

	mdu_array_info_t info = {0};
	if (ioctl(fd, GET_ARRAY_INFO, &info) != 0)
		die("ioctl GET_ARRAY_INFO (initial)");
	printf("  Array started: RAID%d v%d.%d disks=%d active=%d working=%d failed=%d chunk=%d size=%uKiB/disk\n",
	       info.level, info.major_version, info.minor_version,
	       info.raid_disks, info.active_disks, info.working_disks, info.failed_disks,
	       info.chunk_size, (unsigned)info.size);
	if (info.active_disks != 3 || info.failed_disks != 0)
		fail_msg("initial array not healthy: active=%d failed=%d",
			 info.active_disks, info.failed_disks);
	return fd;
}

static void read_sysfs_str(const char* path, char* out, size_t out_sz)
{
	snprintf(out, out_sz, "<n/a>");
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	ssize_t n = read(fd, out, out_sz - 1);
	close(fd);
	if (n < 0) {
		snprintf(out, out_sz, "<err>");
		return;
	}
	out[n] = '\0';
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	if (out[0] == '\0')
		snprintf(out, out_sz, "<empty>");
}

static void print_array_and_sysfs_status(const char* label, int md_fd, const char* dev_names[3],
					 mdu_array_info_t* out_info)
{
	mdu_array_info_t info = {0};
	if (ioctl(md_fd, GET_ARRAY_INFO, &info) != 0)
		die("ioctl GET_ARRAY_INFO");
	if (out_info)
		*out_info = info;
	printf("  [%s] GET_ARRAY_INFO: active=%d working=%d failed=%d raid_disks=%d\n",
	       label, info.active_disks, info.working_disks, info.failed_disks, info.raid_disks);
	for (int i = 0; i < 3; i++) {
		char p_state[128], p_err[128], p_bb[128];
		char v_state[64], v_err[64], v_bb[64];
		snprintf(p_state, sizeof(p_state), "/sys/block/md0/md/dev-%s/state", dev_names[i]);
		snprintf(p_err, sizeof(p_err), "/sys/block/md0/md/dev-%s/errors", dev_names[i]);
		snprintf(p_bb, sizeof(p_bb), "/sys/block/md0/md/dev-%s/bad_blocks", dev_names[i]);
		read_sysfs_str(p_state, v_state, sizeof(v_state));
		read_sysfs_str(p_err, v_err, sizeof(v_err));
		read_sysfs_str(p_bb, v_bb, sizeof(v_bb));
		printf("    dev-%s: state=\"%s\" errors=%s bad_blocks=%s\n",
		       dev_names[i], v_state, v_err, v_bb);
	}
}

static void verify_fiemap_cross_stripe(int fd)
{
	size_t sz = sizeof(struct fiemap) + 64 * sizeof(struct fiemap_extent);
	struct fiemap* fm = calloc(1, sz);
	if (!fm)
		die("calloc fiemap");
	fm->fm_start = 0;
	fm->fm_length = FIEMAP_MAX_OFFSET;
	fm->fm_flags = FIEMAP_FLAG_SYNC;
	fm->fm_extent_count = 64;
	if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0)
		die("ioctl FS_IOC_FIEMAP");

	uint64_t total_stripes = 0;
	printf("  FIEMAP (%u extent(s)):\n", fm->fm_mapped_extents);
	for (uint32_t i = 0; i < fm->fm_mapped_extents; i++) {
		struct fiemap_extent* e = &fm->fm_extents[i];
		uint64_t s_start = e->fe_physical / FULL_STRIPE_BYTES;
		uint64_t s_end = (e->fe_physical + e->fe_length - 1) / FULL_STRIPE_BYTES;
		uint64_t n_stripes = s_end - s_start + 1;
		total_stripes += n_stripes;
		printf("    ext[%u]: logical=0x%llx phys=0x%llx (sec %llu+%llu) len=%llu KiB -> 128KiB stripes [%llu..%llu] (%llu stripes)\n",
		       i,
		       (unsigned long long)e->fe_logical,
		       (unsigned long long)e->fe_physical,
		       (unsigned long long)(e->fe_physical / 512ULL),
		       (unsigned long long)(e->fe_length / 512ULL),
		       (unsigned long long)(e->fe_length / 1024ULL),
		       (unsigned long long)s_start,
		       (unsigned long long)s_end,
		       (unsigned long long)n_stripes);
	}
	if (fm->fm_mapped_extents == 0 || total_stripes < 8)
		fail_msg("file does not span expected >=8 128KiB stripes (got %llu)",
			 (unsigned long long)total_stripes);
	free(fm);
}

static void fill_pattern(uint8_t* buf, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; i++) {
		uint32_t stripe = (uint32_t)(i / FULL_STRIPE_BYTES);
		buf[i] = (uint8_t)(seed ^ (stripe * 29U) ^ (uint8_t)(i & 0xffU));
	}
}

static int compare_buf(const uint8_t* got, const uint8_t* want, size_t len, size_t* first_diff)
{
	for (size_t i = 0; i < len; i++) {
		if (got[i] != want[i]) {
			if (first_diff)
				*first_diff = i;
			return -1;
		}
	}
	return 0;
}

static ssize_t full_pwrite(int fd, const uint8_t* buf, size_t len, off_t off)
{
	size_t done = 0;
	while (done < len) {
		ssize_t n = pwrite(fd, buf + done, len - done, off + (off_t)done);
		if (n < 0)
			return -1;
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		done += (size_t)n;
	}
	return (ssize_t)done;
}

static ssize_t full_pread(int fd, uint8_t* buf, size_t len, off_t off)
{
	size_t done = 0;
	while (done < len) {
		ssize_t n = pread(fd, buf + done, len - done, off + (off_t)done);
		if (n < 0)
			return -1;
		if (n == 0)
			break;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

enum test_mode {
	MODE_RAW_BASELINE,
	MODE_DM_BASELINE,
	MODE_SINGLE_READ_FAULT,
	MODE_SINGLE_WRITE_FAULT,
	MODE_DOUBLE_READ_FAULT,
	MODE_DOUBLE_WRITE_FAULT,
};

static const char* mode_name(enum test_mode m)
{
	switch (m) {
	case MODE_RAW_BASELINE:       return "G1_RAW_BASELINE";
	case MODE_DM_BASELINE:        return "G2_DM_BASELINE";
	case MODE_SINGLE_READ_FAULT:  return "G3A_SINGLE_ERROR_READS";
	case MODE_SINGLE_WRITE_FAULT: return "G3B_SINGLE_ERROR_WRITES";
	case MODE_DOUBLE_READ_FAULT:  return "G4A_DOUBLE_ERROR_READS";
	case MODE_DOUBLE_WRITE_FAULT: return "G4B_DOUBLE_ERROR_WRITES";
	}
	return "UNKNOWN";
}

static void run_case(enum test_mode mode, uint8_t* pat_a, uint8_t* pat_b, uint8_t* rd_buf)
{
	const char* name = mode_name(mode);
	printf("\n============================================================\n");
	printf("CASE %s\n", name);
	printf("============================================================\n");
	trace_mark("CASE_%s_BEGIN\n", name);

	// 0. Clean slate on ram0..2
	wipe_ramdisk_ends("/dev/ram0");
	wipe_ramdisk_ends("/dev/ram1");
	wipe_ramdisk_ends("/dev/ram2");

	dev_t members[3];
	const char* dev_names[3];
	char dm0_sysname[32] = {0}, dm1_sysname[32] = {0};
	bool use_dm0 = (mode != MODE_RAW_BASELINE);
	bool use_dm1 = (mode == MODE_DOUBLE_READ_FAULT || mode == MODE_DOUBLE_WRITE_FAULT);

	if (use_dm0) {
		members[0] = dm_create_flakey(DM_DISK0_NAME, "/dev/ram0 0 600 0");
		snprintf(dm0_sysname, sizeof(dm0_sysname), "dm-%u", minor(members[0]));
		dev_names[0] = dm0_sysname;
		printf("  Created %s -> /dev/%s (%u:%u) backed by /dev/ram0 (healthy 600 0)\n",
		       DM_DISK0_NAME, dm0_sysname, major(members[0]), minor(members[0]));
	} else {
		members[0] = makedev(RAMDISK_MAJOR, 0);
		dev_names[0] = "ram0";
	}

	if (use_dm1) {
		members[1] = dm_create_flakey(DM_DISK1_NAME, "/dev/ram1 0 600 0");
		snprintf(dm1_sysname, sizeof(dm1_sysname), "dm-%u", minor(members[1]));
		dev_names[1] = dm1_sysname;
		printf("  Created %s -> /dev/%s (%u:%u) backed by /dev/ram1 (healthy 600 0)\n",
		       DM_DISK1_NAME, dm1_sysname, major(members[1]), minor(members[1]));
	} else {
		members[1] = makedev(RAMDISK_MAJOR, 1);
		dev_names[1] = "ram1";
	}

	members[2] = makedev(RAMDISK_MAJOR, 2);
	dev_names[2] = "ram2";

	// 1. Assemble RAID5 and write clean ext4 template
	int md_fd = start_raid5(members);
	write_ext4_image_to_md0();

	if (mkdir(MOUNT_DIR, 0755) != 0 && errno != EEXIST)
		die("mkdir MOUNT_DIR");
	if (mount("/dev/md0", MOUNT_DIR, "ext4", 0, NULL) != 0)
		die("mount ext4 on /dev/md0");

	// 2. Healthy preparation: create 1 MiB file (pattern A), fsync, verify FIEMAP
	int ffd = open(TEST_FILE_PATH, O_CREAT | O_TRUNC | O_RDWR | O_DIRECT, 0644);
	if (ffd < 0)
		die("open testfile for prep");
	if (full_pwrite(ffd, pat_a, TEST_FILE_BYTES, 0) != (ssize_t)TEST_FILE_BYTES)
		die("prep pwrite(pattern A)");
	if (fsync(ffd) != 0)
		die("prep fsync");
	verify_fiemap_cross_stripe(ffd);
	close(ffd);

	// Evict page cache + RAID5 stripe_cache while still in healthy window
	drop_page_caches();
	evict_raid5_stripe_cache();

	// 3. Switch dm-flakey to fault table (if fault group) BEFORE target workload
	if (mode == MODE_SINGLE_READ_FAULT) {
		dm_reload_flakey(DM_DISK0_NAME, "/dev/ram0 0 0 600 1 error_reads");
		printf("  Switched %s to FAULT table: \"/dev/ram0 0 0 600 1 error_reads\"\n", DM_DISK0_NAME);
	} else if (mode == MODE_SINGLE_WRITE_FAULT) {
		dm_reload_flakey(DM_DISK0_NAME, "/dev/ram0 0 0 600 1 error_writes");
		printf("  Switched %s to FAULT table: \"/dev/ram0 0 0 600 1 error_writes\"\n", DM_DISK0_NAME);
	} else if (mode == MODE_DOUBLE_READ_FAULT) {
		dm_reload_flakey(DM_DISK0_NAME, "/dev/ram0 0 0 600 1 error_reads");
		dm_reload_flakey(DM_DISK1_NAME, "/dev/ram1 0 0 600 1 error_reads");
		printf("  Switched %s and %s to FAULT table: error_reads\n", DM_DISK0_NAME, DM_DISK1_NAME);
	} else if (mode == MODE_DOUBLE_WRITE_FAULT) {
		dm_reload_flakey(DM_DISK0_NAME, "/dev/ram0 0 0 600 1 error_writes");
		dm_reload_flakey(DM_DISK1_NAME, "/dev/ram1 0 0 600 1 error_writes");
		printf("  Switched %s and %s to FAULT table: error_writes\n", DM_DISK0_NAME, DM_DISK1_NAME);
	}

	// 4. Execute target workload & verify outcome
	mdu_array_info_t post_info = {0};

	if (mode == MODE_RAW_BASELINE || mode == MODE_DM_BASELINE) {
		// Baseline: verify both O_DIRECT read (pattern A) and O_DIRECT overwrite (pattern B)
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		trace_mark("CASE_%s_TARGET_READ_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("baseline open for read");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		int rerr = errno;
		close(ffd);
		trace_mark("CASE_%s_TARGET_READ_END\n", name);
		if (rn != (ssize_t)TEST_FILE_BYTES)
			fail_msg("%s read failed: rn=%zd errno=%d", name, rn, rerr);
		size_t diff = 0;
		if (compare_buf(rd_buf, pat_a, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("%s read data mismatch at byte %zu", name, diff);
		printf("  [OK] Target O_DIRECT read (pattern A): %zd/%u bytes matched\n",
		       rn, TEST_FILE_BYTES);

		trace_mark("CASE_%s_TARGET_WRITE_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDWR | O_DIRECT);
		if (ffd < 0)
			die("baseline open for write");
		ssize_t wn = full_pwrite(ffd, pat_b, TEST_FILE_BYTES, 0);
		int fs = fsync(ffd);
		close(ffd);
		trace_mark("CASE_%s_TARGET_WRITE_END\n", name);
		if (wn != (ssize_t)TEST_FILE_BYTES || fs != 0)
			fail_msg("%s write/fsync failed: wn=%zd fs=%d", name, wn, fs);

		drop_page_caches();
		evict_raid5_stripe_cache();
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("baseline open for verify write");
		rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		close(ffd);
		if (rn != (ssize_t)TEST_FILE_BYTES ||
		    compare_buf(rd_buf, pat_b, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("%s post-write verify failed at %zu", name, diff);
		printf("  [OK] Target O_DIRECT write + fsync + readback (pattern B): %u/%u bytes matched\n",
		       TEST_FILE_BYTES, TEST_FILE_BYTES);
		print_array_and_sysfs_status("POST", md_fd, dev_names, &post_info);
		if (post_info.active_disks != 3 || post_info.failed_disks != 0)
			fail_msg("%s expected healthy 3/0, got %d/%d",
				 name, post_info.active_disks, post_info.failed_disks);
	} else if (mode == MODE_SINGLE_READ_FAULT) {
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		trace_mark("CASE_%s_TARGET_READ_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("single_read open");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		int rerr = errno;
		close(ffd);
		trace_mark("CASE_%s_TARGET_READ_END\n", name);
		if (rn != (ssize_t)TEST_FILE_BYTES)
			fail_msg("single_read expected RAID5 recovery, got rn=%zd errno=%d (%s)",
				 rn, rerr, strerror(rerr));
		size_t diff = 0;
		if (compare_buf(rd_buf, pat_a, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("single_read data corruption at byte %zu", diff);
		printf("  [OK] Single-disk error_reads absorbed by RAID5: %zd/%u bytes matched pattern A!\n",
		       rn, TEST_FILE_BYTES);
		print_array_and_sysfs_status("POST", md_fd, dev_names, &post_info);
	} else if (mode == MODE_SINGLE_WRITE_FAULT) {
		trace_mark("CASE_%s_TARGET_WRITE_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDWR | O_DIRECT);
		if (ffd < 0)
			die("single_write open");
		ssize_t wn = full_pwrite(ffd, pat_b, TEST_FILE_BYTES, 0);
		int werr = errno;
		int fs = (wn == (ssize_t)TEST_FILE_BYTES) ? fsync(ffd) : -1;
		int ferr = errno;
		close(ffd);
		trace_mark("CASE_%s_TARGET_WRITE_END\n", name);
		if (wn != (ssize_t)TEST_FILE_BYTES || fs != 0)
			fail_msg("single_write expected RAID5 degradation + success, got wn=%zd(err=%d) fs=%d(err=%d)",
				 wn, werr, fs, ferr);
		printf("  [OK] Single-disk error_writes absorbed by RAID5: pwrite=%zd fsync=%d\n", wn, fs);
		print_array_and_sysfs_status("POST_WRITE", md_fd, dev_names, &post_info);
		if (post_info.active_disks != 2 || post_info.failed_disks != 1)
			fail_msg("single_write (v0.90) expected active=2 failed=1, got active=%d failed=%d",
				 post_info.active_disks, post_info.failed_disks);

		// Evict caches & verify degraded readback of pattern B
		drop_page_caches();
		evict_raid5_stripe_cache();
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("single_write open for readback");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		close(ffd);
		size_t diff = 0;
		if (rn != (ssize_t)TEST_FILE_BYTES ||
		    compare_buf(rd_buf, pat_b, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("single_write degraded readback mismatch at byte %zu (rn=%zd)", diff, rn);
		printf("  [OK] Post-fault degraded readback of pattern B: %zd/%u bytes matched!\n",
		       rn, TEST_FILE_BYTES);
	} else if (mode == MODE_DOUBLE_READ_FAULT) {
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		trace_mark("CASE_%s_TARGET_READ_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("double_read open");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		int rerr = errno;
		close(ffd);
		trace_mark("CASE_%s_TARGET_READ_END\n", name);
		printf("  Double-disk error_reads result: pread=%zd errno=%d (%s)\n",
		       rn, rerr, strerror(rerr));
		if (rn >= 0) {
			size_t diff = 0;
			int cmp = compare_buf(rd_buf, pat_a, (size_t)rn, &diff);
			fail_msg("double_read unexpectedly SUCCEEDED (rn=%zd, cmp=%d diff=%zu)! Error did NOT propagate!",
				 rn, cmp, diff);
		}
		if (rerr != EIO)
			fail_msg("double_read expected EIO (%d), got %d (%s)", EIO, rerr, strerror(rerr));
		printf("  [OK] Negative control passed: error propagated to app (EIO), no silent corruption!\n");
		print_array_and_sysfs_status("POST", md_fd, dev_names, &post_info);
	} else if (mode == MODE_DOUBLE_WRITE_FAULT) {
		trace_mark("CASE_%s_TARGET_WRITE_START\n", name);
		ffd = open(TEST_FILE_PATH, O_RDWR | O_DIRECT);
		if (ffd < 0)
			die("double_write open");
		ssize_t wn = full_pwrite(ffd, pat_b, TEST_FILE_BYTES, 0);
		int werr = errno;
		int fs = 0, ferr = 0;
		if (wn == (ssize_t)TEST_FILE_BYTES) {
			fs = fsync(ffd);
			ferr = errno;
		}
		close(ffd);
		trace_mark("CASE_%s_TARGET_WRITE_END\n", name);
		printf("  Double-disk error_writes result: pwrite=%zd (errno=%d:%s), fsync=%d (errno=%d:%s)\n",
		       wn, werr, strerror(werr), fs, ferr, strerror(ferr));
		if (wn == (ssize_t)TEST_FILE_BYTES && fs == 0)
			fail_msg("double_write unexpectedly SUCCEEDED! Error did NOT propagate!");
		printf("  [OK] Negative control passed: double-disk write failure propagated to upper layer!\n");
		print_array_and_sysfs_status("POST", md_fd, dev_names, &post_info);
	}

	// 5. Teardown cleanly
	trace_mark("CASE_%s_TEARDOWN\n", name);
	// Restore dm-flakey to healthy before unmount/STOP_ARRAY so teardown doesn't hang on metadata flush.
	if (use_dm0)
		dm_reload_flakey(DM_DISK0_NAME, "/dev/ram0 0 600 0");
	if (use_dm1)
		dm_reload_flakey(DM_DISK1_NAME, "/dev/ram1 0 600 0");

	if (umount(MOUNT_DIR) != 0) {
		fprintf(stderr, "  [INFO] umount returned %s, using MNT_DETACH\n", strerror(errno));
		if (umount2(MOUNT_DIR, MNT_DETACH) != 0)
			die("umount2 MNT_DETACH");
	}
	if (ioctl(md_fd, STOP_ARRAY, 0) != 0)
		die("ioctl STOP_ARRAY");
	close(md_fd);

	if (use_dm0)
		dm_remove_best_effort(DM_DISK0_NAME);
	if (use_dm1)
		dm_remove_best_effort(DM_DISK1_NAME);
	trace_mark("CASE_%s_END\n", name);
}

int main(int argc, char** argv)
{
	// if (argc < 2) {
	// 	fprintf(stderr, "Usage: %s <ext4_60m_template.img>\n", argv[0]);
	// 	return 2;
	// }
	ext4_img_path = argv[1];

	trace_marker_fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY);
	if (trace_marker_fd < 0)
		trace_marker_fd = open("/sys/kernel/debug/tracing/trace_marker", O_WRONLY);

	dm_ctl_fd = open("/dev/mapper/control", O_RDWR);
	if (dm_ctl_fd < 0)
		die("open /dev/mapper/control");

	uint8_t *pat_a = NULL, *pat_b = NULL, *rd_buf = NULL;
	if (posix_memalign((void**)&pat_a, 4096, TEST_FILE_BYTES) != 0 ||
	    posix_memalign((void**)&pat_b, 4096, TEST_FILE_BYTES) != 0 ||
	    posix_memalign((void**)&rd_buf, 4096, TEST_FILE_BYTES) != 0) {
		die("posix_memalign");
	}
	fill_pattern(pat_a, TEST_FILE_BYTES, 0xA5);
	fill_pattern(pat_b, TEST_FILE_BYTES, 0x5A);

	enum test_mode modes[] = {
		MODE_RAW_BASELINE,
		MODE_DM_BASELINE,
		MODE_SINGLE_READ_FAULT,
		MODE_SINGLE_WRITE_FAULT,
		MODE_DOUBLE_READ_FAULT,
		MODE_DOUBLE_WRITE_FAULT,
	};
	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
		run_case(modes[i], pat_a, pat_b, rd_buf);

	printf("\n============================================================\n");
	printf("[ALL PASS] All 4 comparison groups (6 scenarios) succeeded!\n");
	printf("============================================================\n");

	free(pat_a);
	free(pat_b);
	free(rd_buf);
	close(dm_ctl_fd);
	if (trace_marker_fd >= 0)
		close(trace_marker_fd);
	return 0;
}
