// Copyright 2026 syzkaller project authors. All rights reserved.
// Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.
//
// Phase 1 standalone verification program for docs/MD阵列成员盘故障方案.md:
// - Starts a healthy 3-disk RAID5 array on /dev/ram0..2 (64 KiB chunk, left-symmetric, v0.90).
// - Verifies GET_ARRAY_INFO reports 3 active / 0 failed disks.
// - Writes 4 KiB of known data at offset 0x10000 (chunk 1 -> ram1) using O_DIRECT.
// - Calls SET_DISK_FAULTY for ram1 and verifies return value, GET_ARRAY_INFO (2 active / 1 failed),
//   and GET_DISK_INFO for all three members.
// - Reads back pre-fault data via O_DIRECT and compares every byte.
// - Writes 4 KiB of new distinguishable data via O_DIRECT, reads it back, and compares every byte.
// - Stops the array with STOP_ARRAY and repeats for multiple rounds to verify repeatability.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/major.h>
#include <linux/raid/md_p.h>
#include <linux/raid/md_u.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define IO_OFFSET 0x10000ULL  // 64 KiB: chunk 1 of stripe 0 -> disk 1 (ram1) under left-symmetric
#define IO_LEN 4096U
#define CHUNK_SIZE 65536
#define COMPONENT_SIZE_KIB 2048  // 2 MiB per ramdisk, matching md_raid5_normal / md_raid5_faulty_member
#define FAULTY_SLOT 1

static int trace_marker_fd = -1;

static void trace_mark(const char* msg)
{
	if (trace_marker_fd >= 0) {
		ssize_t n = write(trace_marker_fd, msg, strlen(msg));
		(void)n;
	}
}

static void die(const char* step)
{
	fprintf(stderr, "[FAIL] %s: errno=%d (%s)\n", step, errno, strerror(errno));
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

static void fill_pattern(uint8_t* buf, size_t len, uint8_t tag, int round)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)(tag ^ ((uint8_t)round * 17U) ^ (uint8_t)(i & 0xffU));
}

static void verify_buf(const char* label, const uint8_t* got, const uint8_t* want, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (got[i] != want[i]) {
			fail_msg("%s mismatch at byte %zu: got=0x%02x want=0x%02x",
				 label, i, got[i], want[i]);
		}
	}
	printf("  [OK] %s: %zu/%zu bytes matched (first 8B: %02x %02x %02x %02x %02x %02x %02x %02x)\n",
	       label, len, len,
	       got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7]);
}

static void print_disk_state(char* out, size_t out_sz, int state)
{
	snprintf(out, out_sz, "0x%x [%s%s%s%s]", state,
		 (state & (1 << MD_DISK_FAULTY)) ? "FAULTY " : "",
		 (state & (1 << MD_DISK_ACTIVE)) ? "ACTIVE " : "",
		 (state & (1 << MD_DISK_SYNC)) ? "SYNC " : "",
		 (state & (1 << MD_DISK_REMOVED)) ? "REMOVED " : "");
}

static void flush_raid5_stripe_cache(int fd, uint8_t* scratch)
{
	// Default RAID5 stripe_cache_size is 256 stripes (each stripe_head covers 4 KiB per disk).
	// Read 288 distinct stripes in full-stripe groups >= 1 (logical offset >= 0x20000, well within
	// the 4 MiB array) so stripe_head for sector 0 (offset 0x10000) is evicted from stripe_cache.
	int count = 0;
	for (uint64_t group = 1; group < 20 && count < 288; group++) {
		uint64_t group_base = group * (2ULL * CHUNK_SIZE);  // 128 KiB per full stripe
		for (uint64_t off = 0; off < CHUNK_SIZE && count < 288; off += IO_LEN) {
			ssize_t n = pread(fd, scratch, IO_LEN, (off_t)(group_base + off));
			if (n != (ssize_t)IO_LEN)
				die("flush_raid5_stripe_cache pread");
			count++;
		}
	}
}

static void run_round(int round, uint8_t* buf_a, uint8_t* buf_b, uint8_t* buf_read)
{
	printf("\n=== Round %d ===\n", round);
	char mark[128];
	snprintf(mark, sizeof(mark), "ROUND_%d_START\n", round);
	trace_mark(mark);

	// 1. Allocate /dev/md0.
	int new_fd = open("/sys/module/md_mod/parameters/new_array", O_WRONLY);
	if (new_fd < 0)
		die("open new_array");
	if (write(new_fd, "md0", 3) != 3)
		die("write md0 to new_array");
	close(new_fd);

	// 2. Open /dev/md0 with O_DIRECT so all reads/writes bypass block page cache.
	int fd = open("/dev/md0", O_RDWR | O_DIRECT);
	if (fd < 0)
		die("open /dev/md0 (O_RDWR|O_DIRECT)");

	// 3. Configure 3-disk RAID5 (same geometry as md_raid5_normal / md_raid5_faulty_member).
	mdu_array_info_t arr = {0};
	arr.major_version = 0;
	arr.minor_version = 90;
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
		mdu_disk_info_t disk = {0};
		disk.number = i;
		disk.major = RAMDISK_MAJOR;
		disk.minor = i;
		disk.raid_disk = i;
		disk.state = (1 << MD_DISK_ACTIVE) | (1 << MD_DISK_SYNC);
		if (ioctl(fd, ADD_NEW_DISK, &disk) != 0)
			die("ioctl ADD_NEW_DISK");
	}

	mdu_param_t param = {0};
	if (ioctl(fd, RUN_ARRAY, &param) != 0)
		die("ioctl RUN_ARRAY");

	// 4. Verify healthy array state.
	mdu_array_info_t info_healthy = {0};
	if (ioctl(fd, GET_ARRAY_INFO, &info_healthy) != 0)
		die("ioctl GET_ARRAY_INFO (healthy)");
	printf("  Healthy GET_ARRAY_INFO: level=%d raid_disks=%d nr=%d active=%d working=%d failed=%d chunk=%d layout=%d\n",
	       info_healthy.level, info_healthy.raid_disks, info_healthy.nr_disks,
	       info_healthy.active_disks, info_healthy.working_disks, info_healthy.failed_disks,
	       info_healthy.chunk_size, info_healthy.layout);
	if (info_healthy.level != 5 || info_healthy.raid_disks != 3 ||
	    info_healthy.active_disks != 3 || info_healthy.working_disks != 3 ||
	    info_healthy.failed_disks != 0 || info_healthy.chunk_size != CHUNK_SIZE) {
		fail_msg("unexpected healthy GET_ARRAY_INFO");
	}

	// 5. Write known pre-fault data (pattern A) at offset 0x10000 (chunk 1 -> ram1).
	fill_pattern(buf_a, IO_LEN, 0xAA, round);
	fill_pattern(buf_b, IO_LEN, 0xBB, round);

	snprintf(mark, sizeof(mark), "ROUND_%d_PRE_FAULT_WRITE\n", round);
	trace_mark(mark);
	ssize_t wr1 = pwrite(fd, buf_a, IO_LEN, IO_OFFSET);
	if (wr1 != (ssize_t)IO_LEN)
		die("pre-fault pwrite(pattern A)");
	printf("  [OK] pre-fault O_DIRECT pwrite(pattern A): %zd bytes at 0x%llx\n",
	       wr1, (unsigned long long)IO_OFFSET);

	// 6. Mark ram1 (major=1, minor=1) faulty via SET_DISK_FAULTY.
	unsigned long faulty_devt = ((unsigned long)RAMDISK_MAJOR << 8) | FAULTY_SLOT;
	snprintf(mark, sizeof(mark), "ROUND_%d_SET_DISK_FAULTY\n", round);
	trace_mark(mark);
	int rc = ioctl(fd, SET_DISK_FAULTY, faulty_devt);
	printf("  SET_DISK_FAULTY(devt=0x%lx, ram%d) returned %d\n", faulty_devt, FAULTY_SLOT, rc);
	if (rc != 0)
		die("ioctl SET_DISK_FAULTY");

	// 7. Verify degraded array state and per-disk state.
	mdu_array_info_t info_deg = {0};
	if (ioctl(fd, GET_ARRAY_INFO, &info_deg) != 0)
		die("ioctl GET_ARRAY_INFO (degraded)");
	printf("  Degraded GET_ARRAY_INFO: raid_disks=%d nr=%d active=%d working=%d failed=%d\n",
	       info_deg.raid_disks, info_deg.nr_disks,
	       info_deg.active_disks, info_deg.working_disks, info_deg.failed_disks);
	if (info_deg.raid_disks != 3 || info_deg.active_disks != 2 ||
	    info_deg.working_disks != 2 || info_deg.failed_disks != 1) {
		fail_msg("unexpected degraded GET_ARRAY_INFO: active=%d working=%d failed=%d",
			 info_deg.active_disks, info_deg.working_disks, info_deg.failed_disks);
	}

	int found_ram0_active = 0, found_ram2_active = 0, found_ram1_faulty = 0;
	int scan_slots = info_deg.raid_disks + info_deg.failed_disks + 1;
	for (int i = 0; i < scan_slots; i++) {
		mdu_disk_info_t d = {0};
		d.number = i;
		if (ioctl(fd, GET_DISK_INFO, &d) != 0)
			die("ioctl GET_DISK_INFO");
		char st[64];
		print_disk_state(st, sizeof(st), d.state);
		printf("  GET_DISK_INFO[%d]: major=%d minor=%d raid_disk=%d state=%s\n",
		       i, d.major, d.minor, d.raid_disk, st);
		if (d.major == RAMDISK_MAJOR && d.minor == 0) {
			if ((d.state & (1 << MD_DISK_FAULTY)) != 0 ||
			    (d.state & (1 << MD_DISK_ACTIVE)) == 0 ||
			    (d.state & (1 << MD_DISK_SYNC)) == 0)
				fail_msg("ram0 unexpected state=0x%x", d.state);
			found_ram0_active = 1;
		} else if (d.major == RAMDISK_MAJOR && d.minor == 2) {
			if ((d.state & (1 << MD_DISK_FAULTY)) != 0 ||
			    (d.state & (1 << MD_DISK_ACTIVE)) == 0 ||
			    (d.state & (1 << MD_DISK_SYNC)) == 0)
				fail_msg("ram2 unexpected state=0x%x", d.state);
			found_ram2_active = 1;
		} else if (d.major == RAMDISK_MAJOR && d.minor == FAULTY_SLOT) {
			if ((d.state & (1 << MD_DISK_FAULTY)) == 0)
				fail_msg("ram%d expected FAULTY, state=0x%x", FAULTY_SLOT, d.state);
			found_ram1_faulty = 1;
		}
	}
	if (!found_ram0_active || !found_ram2_active || !found_ram1_faulty) {
		fail_msg("disk state check failed: ram0_active=%d ram2_active=%d ram1_faulty=%d",
			 found_ram0_active, found_ram2_active, found_ram1_faulty);
	}

	// Cross-check sysfs state of ram1.
	{
		char sbuf[64] = {0};
		int sfd = open("/sys/block/md0/md/dev-ram1/state", O_RDONLY);
		if (sfd >= 0) {
			ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
			close(sfd);
			if (sn > 0) {
				while (sn > 0 && (sbuf[sn - 1] == '\n' || sbuf[sn - 1] == '\r'))
					sbuf[--sn] = '\0';
				printf("  sysfs /sys/block/md0/md/dev-ram1/state = \"%s\"\n", sbuf);
				if (strstr(sbuf, "faulty") == NULL)
					fail_msg("sysfs dev-ram1/state missing faulty: %s", sbuf);
			}
		}
	}

	// 8. Evict RAID5 stripe_cache, then degraded O_DIRECT read of pre-fault data
	// (must submit member BIOs to ram0 + ram2 and XOR-reconstruct ram1's chunk).
	snprintf(mark, sizeof(mark), "ROUND_%d_EVICT_STRIPE_CACHE_1\n", round);
	trace_mark(mark);
	flush_raid5_stripe_cache(fd, buf_read);

	memset(buf_read, 0x55, IO_LEN);
	snprintf(mark, sizeof(mark), "ROUND_%d_DEGRADED_READ_A\n", round);
	trace_mark(mark);
	ssize_t rd1 = pread(fd, buf_read, IO_LEN, IO_OFFSET);
	if (rd1 != (ssize_t)IO_LEN)
		die("degraded pread(pattern A)");
	verify_buf("degraded O_DIRECT read of pre-fault pattern A", buf_read, buf_a, IO_LEN);

	// 9. Degraded O_DIRECT write of distinguishable new data (pattern B).
	snprintf(mark, sizeof(mark), "ROUND_%d_DEGRADED_WRITE_B\n", round);
	trace_mark(mark);
	ssize_t wr2 = pwrite(fd, buf_b, IO_LEN, IO_OFFSET);
	if (wr2 != (ssize_t)IO_LEN)
		die("degraded pwrite(pattern B)");
	printf("  [OK] degraded O_DIRECT pwrite(pattern B): %zd bytes at 0x%llx\n",
	       wr2, (unsigned long long)IO_OFFSET);

	// 10. Evict RAID5 stripe_cache again, then degraded O_DIRECT read back of new data (pattern B).
	snprintf(mark, sizeof(mark), "ROUND_%d_EVICT_STRIPE_CACHE_2\n", round);
	trace_mark(mark);
	flush_raid5_stripe_cache(fd, buf_read);

	memset(buf_read, 0x55, IO_LEN);
	snprintf(mark, sizeof(mark), "ROUND_%d_DEGRADED_READ_B\n", round);
	trace_mark(mark);
	ssize_t rd2 = pread(fd, buf_read, IO_LEN, IO_OFFSET);
	if (rd2 != (ssize_t)IO_LEN)
		die("degraded pread(pattern B)");
	verify_buf("degraded O_DIRECT read of post-fault pattern B", buf_read, buf_b, IO_LEN);

	// 11. Stop the array cleanly.
	snprintf(mark, sizeof(mark), "ROUND_%d_STOP_ARRAY\n", round);
	trace_mark(mark);
	if (ioctl(fd, STOP_ARRAY, 0) != 0)
		die("ioctl STOP_ARRAY");
	if (close(fd) != 0)
		die("close /dev/md0");
	printf("  [OK] STOP_ARRAY succeeded\n");
}

int main(int argc, char** argv)
{
	int rounds = 3;
	if (argc > 1) {
		rounds = atoi(argv[1]);
		if (rounds < 1)
			fail_msg("invalid rounds: %s", argv[1]);
	}

	trace_marker_fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY);
	if (trace_marker_fd < 0)
		trace_marker_fd = open("/sys/kernel/debug/tracing/trace_marker", O_WRONLY);

	uint8_t *buf_a = NULL, *buf_b = NULL, *buf_read = NULL;
	if (posix_memalign((void**)&buf_a, 4096, IO_LEN) != 0 ||
	    posix_memalign((void**)&buf_b, 4096, IO_LEN) != 0 ||
	    posix_memalign((void**)&buf_read, 4096, IO_LEN) != 0) {
		die("posix_memalign");
	}

	for (int r = 1; r <= rounds; r++)
		run_round(r, buf_a, buf_b, buf_read);

	printf("\n[PASS] All %d round(s) passed!\n", rounds);
	if (trace_marker_fd >= 0)
		close(trace_marker_fd);
	free(buf_a);
	free(buf_b);
	free(buf_read);
	return 0;
}
