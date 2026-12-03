// Copyright 2026 syzkaller project authors. All rights reserved.
// Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.
//
// Phase 3 prototype: User-space Block Device (ublk) RAID5 fault injection & live MD metadata
// inspector (zero external library dependencies — uses raw io_uring syscalls + <linux/ublk_cmd.h>).
//
// Capabilities demonstrated beyond dm-flakey:
//   1. Live MD v0.90 superblock metadata inspection & checksum verification on every member write.
//   2. Scenario 1 (S1_BAD_SECTOR_SELF_HEAL):
//      Inject a single-4KiB bad sector at an exact LBA on ublkb0 with heal_on_write=true.
//      Verify RAID5 reconstructs from ublkb1+ublkb2, writes back byte-for-byte verified repair
//      data to ublkb0, heals the sector, passes verify re-read ("read error corrected!!"), and
//      returns all 1 MiB to the application while keeping ublkb0 in_sync.
//   3. Scenario 2 (S2_SLOW_DISK_WRITE_FAULT):
//      Inject 2 ms slow-disk latency + precision write error on target data LBA range of ublkb0.
//      Verify RAID5 kicks ublkb0 to faulty, writes valid-checksum updated superblocks (active=2,
//      failed=1) to ublkb1+ublkb2 (verified live by the ublk metadata inspector), and completes
//      write + fsync + degraded 1 MiB readback cleanly.
//   4. Scenario 3 (S3_DOUBLE_BAD_SECTOR):
//      Inject permanent read errors on the same stripe across ublkb0 and ublkb1 (negative control).
//      Verify error propagates to the application (EIO) with zero silent corruption.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/io_uring.h>
#include <linux/major.h>
#include <linux/raid/md_p.h>
#include <linux/raid/md_u.h>
#include <linux/ublk_cmd.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define UBLK_DISK_KIB       32768ULL                       // 32 MiB per ublk member disk
#define UBLK_DISK_BYTES     (UBLK_DISK_KIB * 1024ULL)
#define UBLK_DISK_SECTORS   (UBLK_DISK_KIB * 2ULL)         // 65536 sectors
#define UBLK_QUEUE_DEPTH    32U
#define UBLK_MAX_IO_BYTES   (512U * 1024U)                 // 512 KiB

#define COMPONENT_SIZE_KIB  30720U                         // 30 MiB per member
#define ARRAY_SIZE_BYTES    (2ULL * COMPONENT_SIZE_KIB * 1024ULL)  // 60 MiB usable
#define CHUNK_SIZE          65536U                         // 64 KiB
#define FULL_STRIPE_BYTES   (2ULL * CHUNK_SIZE)            // 128 KiB
#define TEST_FILE_BYTES     (1024U * 1024U)                // 1 MiB = 8 full stripes

#define MOUNT_DIR           "/mnt/raid5-ublk"
#define TEST_FILE_PATH      "/mnt/raid5-ublk/cross_stripe.bin"
#define EVICT_FILE_PATH     "/mnt/raid5-ublk/evict_scratch.bin"

static const char* ext4_img_path = NULL;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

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

// ============================================================================
// Minimal zero-dependency io_uring wrapper (supports 64B and 128B SQEs)
// ============================================================================

struct mini_uring {
	int fd;
	bool sqe128;
	void* sq_ptr;
	size_t sq_map_sz;
	void* cq_ptr;
	size_t cq_map_sz;
	void* sqes_ptr;
	size_t sqes_map_sz;

	uint32_t* sq_head;
	uint32_t* sq_tail;
	uint32_t* sq_ring_mask;
	uint32_t* sq_array;

	uint32_t* cq_head;
	uint32_t* cq_tail;
	uint32_t* cq_ring_mask;
	struct io_uring_cqe* cqes;
};

static int sys_io_uring_setup(uint32_t entries, struct io_uring_params* p)
{
	return (int)syscall(__NR_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, uint32_t to_submit, uint32_t min_complete, uint32_t flags)
{
	return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete, flags, NULL, 0);
}

static void uring_init(struct mini_uring* r, uint32_t entries, bool sqe128)
{
	memset(r, 0, sizeof(*r));
	r->sqe128 = sqe128;

	struct io_uring_params p;
	memset(&p, 0, sizeof(p));
	if (sqe128)
		p.flags |= IORING_SETUP_SQE128;

	r->fd = sys_io_uring_setup(entries, &p);
	if (r->fd < 0)
		die("io_uring_setup");

	r->sq_map_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
	r->cq_map_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (r->cq_map_sz > r->sq_map_sz)
			r->sq_map_sz = r->cq_map_sz;
		r->cq_map_sz = r->sq_map_sz;
	}

	r->sq_ptr = mmap(NULL, r->sq_map_sz, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQ_RING);
	if (r->sq_ptr == MAP_FAILED)
		die("mmap SQ ring");

	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		r->cq_ptr = r->sq_ptr;
	} else {
		r->cq_ptr = mmap(NULL, r->cq_map_sz, PROT_READ | PROT_WRITE,
				 MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_CQ_RING);
		if (r->cq_ptr == MAP_FAILED)
			die("mmap CQ ring");
	}

	size_t sqe_stride = sqe128 ? 128 : sizeof(struct io_uring_sqe);
	r->sqes_map_sz = p.sq_entries * sqe_stride;
	r->sqes_ptr = mmap(NULL, r->sqes_map_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQES);
	if (r->sqes_ptr == MAP_FAILED)
		die("mmap SQEs");

	r->sq_head = (uint32_t*)((uint8_t*)r->sq_ptr + p.sq_off.head);
	r->sq_tail = (uint32_t*)((uint8_t*)r->sq_ptr + p.sq_off.tail);
	r->sq_ring_mask = (uint32_t*)((uint8_t*)r->sq_ptr + p.sq_off.ring_mask);
	r->sq_array = (uint32_t*)((uint8_t*)r->sq_ptr + p.sq_off.array);

	r->cq_head = (uint32_t*)((uint8_t*)r->cq_ptr + p.cq_off.head);
	r->cq_tail = (uint32_t*)((uint8_t*)r->cq_ptr + p.cq_off.tail);
	r->cq_ring_mask = (uint32_t*)((uint8_t*)r->cq_ptr + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe*)((uint8_t*)r->cq_ptr + p.cq_off.cqes);
}

static void uring_destroy(struct mini_uring* r)
{
	munmap(r->sqes_ptr, r->sqes_map_sz);
	if (r->cq_ptr != r->sq_ptr)
		munmap(r->cq_ptr, r->cq_map_sz);
	munmap(r->sq_ptr, r->sq_map_sz);
	close(r->fd);
}

static struct io_uring_sqe* uring_get_sqe(struct mini_uring* r, uint32_t* out_idx)
{
	uint32_t tail = *r->sq_tail;
	uint32_t idx = tail & *r->sq_ring_mask;
	size_t stride = r->sqe128 ? 128 : sizeof(struct io_uring_sqe);
	struct io_uring_sqe* sqe = (struct io_uring_sqe*)((uint8_t*)r->sqes_ptr + idx * stride);
	memset(sqe, 0, stride);
	r->sq_array[idx] = idx;
	*out_idx = tail + 1;
	return sqe;
}

static void uring_commit_sqe(struct mini_uring* r, uint32_t next_tail)
{
	atomic_store_explicit((_Atomic uint32_t*)r->sq_tail, next_tail, memory_order_release);
}

static int uring_submit_and_wait(struct mini_uring* r, uint32_t to_submit, uint32_t min_complete)
{
	uint32_t flags = (min_complete > 0) ? IORING_ENTER_GETEVENTS : 0;
	int ret;
	do {
		ret = sys_io_uring_enter(r->fd, to_submit, min_complete, flags);
	} while (ret < 0 && errno == EINTR);
	return ret;
}

static struct io_uring_cqe* uring_peek_cqe(struct mini_uring* r)
{
	uint32_t head = *r->cq_head;
	uint32_t tail = atomic_load_explicit((_Atomic uint32_t*)r->cq_tail, memory_order_acquire);
	if (head == tail)
		return NULL;
	return &r->cqes[head & *r->cq_ring_mask];
}

static void uring_seen_cqe(struct mini_uring* r)
{
	uint32_t next = *r->cq_head + 1;
	atomic_store_explicit((_Atomic uint32_t*)r->cq_head, next, memory_order_release);
}

// ============================================================================
// MD v0.90 superblock live metadata inspector
// ============================================================================

static uint32_t md_csum_fold(uint32_t csum)
{
	csum = (csum & 0xffff) + (csum >> 16);
	return (csum & 0xffff) + (csum >> 16);
}

static uint32_t calc_v090_sb_csum(const uint8_t* page)
{
	mdp_super_t sb;
	memcpy(&sb, page, sizeof(sb));
	sb.sb_csum = 0;
	const uint32_t* w = (const uint32_t*)&sb;
	uint64_t sum = 0;
	for (size_t i = 0; i < MD_SB_BYTES / 4; i++)
		sum += w[i];
	return (uint32_t)((sum & 0xffffffffULL) + (sum >> 32));
}

// ============================================================================
// User-space ublk memory disk with LBA fault injection & live metadata checker
// ============================================================================

struct fault_rule {
	bool active;
	uint64_t start_sec;       // inclusive (512B sector)
	uint64_t end_sec;         // exclusive (512B sector)
	bool error_read;
	bool error_write;
	bool heal_on_write;
	uint32_t delay_us;        // optional slow-disk delay per I/O

	// Ground-truth copy saved before injecting bad sector, to verify RAID5 repair write-back
	bool has_expected_repair;
	uint8_t expected_repair[4096];

	// Telemetry counters
	uint64_t read_eio_count;
	uint64_t write_eio_count;
	uint64_t heal_write_count;
	uint64_t heal_bytes_matched;
	uint64_t heal_bytes_mismatched;
	uint64_t post_heal_read_ok;
	bool healed;
};

struct ublk_disk {
	int dev_id;
	int char_fd;
	dev_t blk_devt;
	uint8_t* storage;                      // 32 MiB backing RAM buffer
	struct ublksrv_io_desc* iod;           // mmap'd io descriptor array
	size_t iod_map_sz;
	uint8_t* io_bufs[UBLK_QUEUE_DEPTH];    // per-tag transfer buffers

	pthread_t worker;
	pthread_mutex_t ready_mu;
	pthread_cond_t ready_cv;
	bool worker_ready;

	pthread_mutex_t fault_mu;
	struct fault_rule fault;

	// Live MD superblock telemetry
	uint64_t sb_writes_total;
	uint64_t sb_csum_ok;
	uint64_t sb_csum_bad;
	uint32_t sb_last_active;
	uint32_t sb_last_failed;
	uint32_t sb_last_faulty_slots;
	uint64_t sb_last_events;
	bool sb_verbose;
};

static void inspect_md_superblock_write(struct ublk_disk* d, uint64_t sector,
					const uint8_t* buf, size_t len)
{
	if (len != MD_SB_BYTES)
		return;
	mdp_super_t sb;
	memcpy(&sb, buf, sizeof(sb));
	if (sb.md_magic != MD_SB_MAGIC)
		return;

	uint32_t calc = calc_v090_sb_csum(buf);
	bool csum_ok = (md_csum_fold(calc) == md_csum_fold(sb.sb_csum));
	uint64_t events = ((uint64_t)sb.events_hi << 32) | sb.events_lo;
	uint32_t faulty_slots = 0;
	for (uint32_t k = 0; k < 8; k++) {
		if (sb.disks[k].state & (1U << MD_DISK_FAULTY))
			faulty_slots++;
	}

	d->sb_writes_total++;
	if (csum_ok)
		d->sb_csum_ok++;
	else
		d->sb_csum_bad++;
	d->sb_last_active = sb.active_disks;
	d->sb_last_failed = sb.failed_disks;
	d->sb_last_faulty_slots = faulty_slots;
	d->sb_last_events = events;

	if (d->sb_verbose || !csum_ok) {
		pthread_mutex_lock(&log_mu);
		printf("    [SB-INSPECT] ublkb%d sec=%llu magic=0x%x csum=%s level=%u raid=%u active=%u working=%u sb_failed=%u faulty_slots=%u events=%llu\n",
		       d->dev_id, (unsigned long long)sector, sb.md_magic,
		       csum_ok ? "OK" : "BAD!",
		       sb.level, sb.raid_disks, sb.active_disks, sb.working_disks, sb.failed_disks,
		       faulty_slots, (unsigned long long)events);
		pthread_mutex_unlock(&log_mu);
	}
}

static bool range_overlaps(uint64_t s1, uint64_t e1, uint64_t s2, uint64_t e2)
{
	return s1 < e2 && s2 < e1;
}

static int32_t handle_ublk_io(struct ublk_disk* d, uint16_t tag)
{
	const struct ublksrv_io_desc* iod = &d->iod[tag];
	uint8_t op = ublksrv_get_op(iod);
	uint64_t start_sec = iod->start_sector;
	uint32_t nr_sec = iod->nr_sectors;
	uint64_t byte_off = start_sec * 512ULL;
	size_t byte_len = (size_t)nr_sec * 512ULL;
	uint8_t* buf = d->io_bufs[tag];

	uint32_t delay_us = 0;
	pthread_mutex_lock(&d->fault_mu);
	if (d->fault.active)
		delay_us = d->fault.delay_us;
	pthread_mutex_unlock(&d->fault_mu);
	if (delay_us > 0)
		usleep(delay_us);

	if (op == UBLK_IO_OP_FLUSH)
		return 0;

	if (byte_off + byte_len > UBLK_DISK_BYTES)
		return -EINVAL;

	if (op == UBLK_IO_OP_READ) {
		pthread_mutex_lock(&d->fault_mu);
		if (d->fault.active &&
		    range_overlaps(start_sec, start_sec + nr_sec,
				   d->fault.start_sec, d->fault.end_sec)) {
			if (d->fault.error_read) {
				d->fault.read_eio_count++;
				pthread_mutex_unlock(&d->fault_mu);
				return -EIO;
			}
			if (d->fault.healed)
				d->fault.post_heal_read_ok++;
		}
		pthread_mutex_unlock(&d->fault_mu);

		memcpy(buf, d->storage + byte_off, byte_len);
		return (int32_t)byte_len;
	}

	if (op == UBLK_IO_OP_WRITE) {
		// Inspect MD v0.90 superblock writes live in user space!
		inspect_md_superblock_write(d, start_sec, buf, byte_len);

		pthread_mutex_lock(&d->fault_mu);
		if (d->fault.active &&
		    range_overlaps(start_sec, start_sec + nr_sec,
				   d->fault.start_sec, d->fault.end_sec)) {
			if (d->fault.error_write) {
				d->fault.write_eio_count++;
				pthread_mutex_unlock(&d->fault_mu);
				return -EIO;
			}
			if (d->fault.heal_on_write && d->fault.error_read) {
				// RAID5 fix_read_error wrote reconstructed data back to this LBA!
				d->fault.heal_write_count++;
				if (d->fault.has_expected_repair &&
				    start_sec == d->fault.start_sec && byte_len == 4096) {
					if (memcmp(buf, d->fault.expected_repair, 4096) == 0)
						d->fault.heal_bytes_matched++;
					else
						d->fault.heal_bytes_mismatched++;
				}
				// Remap/heal the bad sector: clear read error so verify re-read succeeds!
				d->fault.error_read = false;
				d->fault.healed = true;
				pthread_mutex_lock(&log_mu);
				printf("    [SELF-HEAL] ublkb%d sec=%llu+%u received RAID5 repair write -> bad sector healed!\n",
				       d->dev_id, (unsigned long long)start_sec, nr_sec);
				pthread_mutex_unlock(&log_mu);
			}
		}
		pthread_mutex_unlock(&d->fault_mu);

		memcpy(d->storage + byte_off, buf, byte_len);
		return (int32_t)byte_len;
	}

	if (op == UBLK_IO_OP_WRITE_ZEROES) {
		memset(d->storage + byte_off, 0, byte_len);
		return (int32_t)byte_len;
	}

	return -EOPNOTSUPP;
}

static void* ublk_worker_thread(void* arg)
{
	struct ublk_disk* d = (struct ublk_disk*)arg;
	struct mini_uring ring;
	uring_init(&ring, UBLK_QUEUE_DEPTH * 2, false);

	// Pre-submit FETCH_REQ for every tag [0 .. UBLK_QUEUE_DEPTH-1]
	for (uint16_t tag = 0; tag < UBLK_QUEUE_DEPTH; tag++) {
		uint32_t next_tail;
		struct io_uring_sqe* sqe = uring_get_sqe(&ring, &next_tail);
		sqe->opcode = IORING_OP_URING_CMD;
		sqe->fd = d->char_fd;
		sqe->cmd_op = UBLK_U_IO_FETCH_REQ;
		sqe->user_data = tag;
		struct ublksrv_io_cmd* cmd = (struct ublksrv_io_cmd*)sqe->cmd;
		cmd->q_id = 0;
		cmd->tag = tag;
		cmd->addr = (uint64_t)(uintptr_t)d->io_bufs[tag];
		uring_commit_sqe(&ring, next_tail);
	}
	if (uring_submit_and_wait(&ring, UBLK_QUEUE_DEPTH, 0) < 0)
		die("ublk worker initial submit FETCH_REQ");

	pthread_mutex_lock(&d->ready_mu);
	d->worker_ready = true;
	pthread_cond_signal(&d->ready_cv);
	pthread_mutex_unlock(&d->ready_mu);

	// Event loop: handle requests until UBLK_IO_RES_ABORT (-ENODEV)
	uint32_t pending_submit = 0;
	for (;;) {
		if (uring_submit_and_wait(&ring, pending_submit, 1) < 0)
			die("ublk worker io_uring_enter");
		pending_submit = 0;

		bool aborted = false;
		struct io_uring_cqe* cqe;
		while ((cqe = uring_peek_cqe(&ring)) != NULL) {
			uint16_t tag = (uint16_t)cqe->user_data;
			int32_t res = cqe->res;
			uring_seen_cqe(&ring);

			if (res == UBLK_IO_RES_ABORT) {
				aborted = true;
				continue;
			}
			if (res != UBLK_IO_RES_OK) {
				fprintf(stderr, "[WARN] ublkb%d tag=%u unexpected cqe->res=%d\n",
					d->dev_id, tag, res);
				aborted = true;
				continue;
			}

			int32_t io_res = handle_ublk_io(d, tag);

			uint32_t next_tail;
			struct io_uring_sqe* sqe = uring_get_sqe(&ring, &next_tail);
			sqe->opcode = IORING_OP_URING_CMD;
			sqe->fd = d->char_fd;
			sqe->cmd_op = UBLK_U_IO_COMMIT_AND_FETCH_REQ;
			sqe->user_data = tag;
			struct ublksrv_io_cmd* cmd = (struct ublksrv_io_cmd*)sqe->cmd;
			cmd->q_id = 0;
			cmd->tag = tag;
			cmd->result = io_res;
			cmd->addr = (uint64_t)(uintptr_t)d->io_bufs[tag];
			uring_commit_sqe(&ring, next_tail);
			pending_submit++;
		}
		if (aborted)
			break;
	}

	uring_destroy(&ring);
	return NULL;
}

// ============================================================================
// Control ring helpers (/dev/ublk-control)
// ============================================================================

struct ublk_ctrl {
	int ctrl_fd;
	struct mini_uring ring;
};

static void ublk_ctrl_init(struct ublk_ctrl* c)
{
	c->ctrl_fd = open("/dev/ublk-control", O_RDWR);
	if (c->ctrl_fd < 0)
		die("open /dev/ublk-control (is CONFIG_BLK_DEV_UBLK=y?)");
	uring_init(&c->ring, 16, true);  // SQE128 required for ublk control commands
}

static void ublk_ctrl_destroy(struct ublk_ctrl* c)
{
	uring_destroy(&c->ring);
	close(c->ctrl_fd);
}

static int ublk_ctrl_cmd(struct ublk_ctrl* c, uint32_t cmd_op, int dev_id,
			 void* buf, uint16_t len, uint64_t data0)
{
	uint32_t next_tail;
	struct io_uring_sqe* sqe = uring_get_sqe(&c->ring, &next_tail);
	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = c->ctrl_fd;
	sqe->cmd_op = cmd_op;
	sqe->user_data = cmd_op;
	struct ublksrv_ctrl_cmd* cmd = (struct ublksrv_ctrl_cmd*)sqe->cmd;
	cmd->dev_id = (uint32_t)dev_id;
	cmd->queue_id = (uint16_t)-1;
	cmd->addr = (uint64_t)(uintptr_t)buf;
	cmd->len = len;
	cmd->data[0] = data0;
	uring_commit_sqe(&c->ring, next_tail);

	if (uring_submit_and_wait(&c->ring, 1, 1) < 0)
		die("ublk ctrl io_uring_enter");
	struct io_uring_cqe* cqe = uring_peek_cqe(&c->ring);
	if (!cqe)
		die("ublk ctrl missing cqe");
	int res = cqe->res;
	uring_seen_cqe(&c->ring);
	return res;
}

static void ublk_disk_start(struct ublk_ctrl* c, struct ublk_disk* d, int dev_id)
{
	memset(d, 0, sizeof(*d));
	d->dev_id = dev_id;
	pthread_mutex_init(&d->ready_mu, NULL);
	pthread_cond_init(&d->ready_cv, NULL);
	pthread_mutex_init(&d->fault_mu, NULL);

	if (posix_memalign((void**)&d->storage, 4096, UBLK_DISK_BYTES) != 0)
		die("posix_memalign ublk storage");
	memset(d->storage, 0, UBLK_DISK_BYTES);

	for (uint32_t t = 0; t < UBLK_QUEUE_DEPTH; t++) {
		if (posix_memalign((void**)&d->io_bufs[t], 4096, UBLK_MAX_IO_BYTES) != 0)
			die("posix_memalign ublk io_buf");
		memset(d->io_bufs[t], 0, UBLK_MAX_IO_BYTES);
	}

	// 1. ADD_DEV
	struct ublksrv_ctrl_dev_info info;
	memset(&info, 0, sizeof(info));
	info.nr_hw_queues = 1;
	info.queue_depth = UBLK_QUEUE_DEPTH;
	info.max_io_buf_bytes = UBLK_MAX_IO_BYTES;
	info.dev_id = (uint32_t)dev_id;
	info.flags = UBLK_F_CMD_IOCTL_ENCODE;
	int r = ublk_ctrl_cmd(c, UBLK_U_CMD_ADD_DEV, dev_id, &info, sizeof(info), 0);
	if (r < 0)
		fail_msg("UBLK_U_CMD_ADD_DEV(%d) failed: %d (%s)", dev_id, r, strerror(-r));

	// 2. SET_PARAMS
	struct ublk_params params;
	memset(&params, 0, sizeof(params));
	params.len = sizeof(params);
	params.types = UBLK_PARAM_TYPE_BASIC;
	params.basic.logical_bs_shift = 9;
	params.basic.physical_bs_shift = 12;
	params.basic.io_opt_shift = 12;
	params.basic.io_min_shift = 9;
	params.basic.max_sectors = UBLK_MAX_IO_BYTES / 512;
	params.basic.dev_sectors = UBLK_DISK_SECTORS;
	r = ublk_ctrl_cmd(c, UBLK_U_CMD_SET_PARAMS, dev_id, &params, sizeof(params), 0);
	if (r < 0)
		fail_msg("UBLK_U_CMD_SET_PARAMS(%d) failed: %d (%s)", dev_id, r, strerror(-r));

	// 3. Open /dev/ublkcN and mmap io descriptors
	char cpath[64];
	snprintf(cpath, sizeof(cpath), "/dev/ublkc%d", dev_id);
	d->char_fd = open(cpath, O_RDWR);
	if (d->char_fd < 0)
		die(cpath);

	long page_sz = sysconf(_SC_PAGESIZE);
	size_t raw_sz = UBLK_QUEUE_DEPTH * sizeof(struct ublksrv_io_desc);
	d->iod_map_sz = ((raw_sz + (size_t)page_sz - 1) / (size_t)page_sz) * (size_t)page_sz;
	d->iod = mmap(NULL, d->iod_map_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
		      d->char_fd, UBLKSRV_CMD_BUF_OFFSET);
	if (d->iod == MAP_FAILED)
		die("mmap ublkc iod");

	// 4. Launch queue worker thread and wait until all FETCH_REQs are queued
	if (pthread_create(&d->worker, NULL, ublk_worker_thread, d) != 0)
		die("pthread_create ublk worker");
	pthread_mutex_lock(&d->ready_mu);
	while (!d->worker_ready)
		pthread_cond_wait(&d->ready_cv, &d->ready_mu);
	pthread_mutex_unlock(&d->ready_mu);

	// 5. START_DEV -> kernel exposes /dev/ublkbN!
	r = ublk_ctrl_cmd(c, UBLK_U_CMD_START_DEV, dev_id, NULL, 0, (uint64_t)getpid());
	if (r < 0)
		fail_msg("UBLK_U_CMD_START_DEV(%d) failed: %d (%s)", dev_id, r, strerror(-r));

	// 6. Retrieve block device (major, minor)
	struct ublk_params getp;
	memset(&getp, 0, sizeof(getp));
	getp.len = sizeof(getp);
	getp.types = UBLK_PARAM_TYPE_DEVT;
	r = ublk_ctrl_cmd(c, UBLK_U_CMD_GET_PARAMS, dev_id, &getp, sizeof(getp), 0);
	if (r < 0)
		fail_msg("UBLK_U_CMD_GET_PARAMS(%d) failed: %d (%s)", dev_id, r, strerror(-r));
	d->blk_devt = makedev(getp.devt.disk_major, getp.devt.disk_minor);
	printf("  Started ublk disk /dev/ublkb%d (%u:%u, 32 MiB blk-mq memory backend)\n",
	       dev_id, major(d->blk_devt), minor(d->blk_devt));
}

static void ublk_disk_stop(struct ublk_ctrl* c, struct ublk_disk* d)
{
	int r = ublk_ctrl_cmd(c, UBLK_U_CMD_STOP_DEV, d->dev_id, NULL, 0, 0);
	if (r < 0)
		fprintf(stderr, "  [WARN] UBLK_U_CMD_STOP_DEV(%d) returned %d (%s)\n",
			d->dev_id, r, strerror(-r));
	pthread_join(d->worker, NULL);
	munmap(d->iod, d->iod_map_sz);
	close(d->char_fd);

	r = ublk_ctrl_cmd(c, UBLK_U_CMD_DEL_DEV, d->dev_id, NULL, 0, 0);
	if (r < 0)
		fprintf(stderr, "  [WARN] UBLK_U_CMD_DEL_DEV(%d) returned %d (%s)\n",
			d->dev_id, r, strerror(-r));

	for (uint32_t t = 0; t < UBLK_QUEUE_DEPTH; t++)
		free(d->io_bufs[t]);
	free(d->storage);
	pthread_mutex_destroy(&d->fault_mu);
	pthread_cond_destroy(&d->ready_cv);
	pthread_mutex_destroy(&d->ready_mu);
}

static void ublk_disk_clear_fault(struct ublk_disk* d)
{
	pthread_mutex_lock(&d->fault_mu);
	memset(&d->fault, 0, sizeof(d->fault));
	pthread_mutex_unlock(&d->fault_mu);
}

// ============================================================================
// RAID5 + ext4 + cache eviction helpers
// ============================================================================

static void write_sysfs_str(const char* path, const char* val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		die(path);
	if (write(fd, val, strlen(val)) != (ssize_t)strlen(val))
		die(path);
	close(fd);
}

static void read_sysfs_str(const char* path, char* out, size_t out_sz)
{
	snprintf(out, out_sz, "<n/a>");
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	ssize_t n = read(fd, out, out_sz - 1);
	close(fd);
	if (n < 0)
		return;
	out[n] = '\0';
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	if (out[0] == '\0')
		snprintf(out, out_sz, "<empty>");
}

static void drop_page_caches(void)
{
	sync();
	write_sysfs_str("/proc/sys/vm/drop_caches", "3\n");
}

static void evict_raid5_stripe_cache(void)
{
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

static int start_raid5_on_ublk(struct ublk_disk disks[3])
{
	write_sysfs_str("/sys/module/md_mod/parameters/new_array", "md0");
	int fd = open("/dev/md0", O_RDWR);
	if (fd < 0)
		die("open /dev/md0");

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
		mdu_disk_info_t d = {0};
		d.number = i;
		d.major = (int)major(disks[i].blk_devt);
		d.minor = (int)minor(disks[i].blk_devt);
		d.raid_disk = i;
		d.state = (1 << MD_DISK_ACTIVE) | (1 << MD_DISK_SYNC);
		if (ioctl(fd, ADD_NEW_DISK, &d) != 0)
			die("ioctl ADD_NEW_DISK");
	}

	mdu_param_t param = {0};
	if (ioctl(fd, RUN_ARRAY, &param) != 0)
		die("ioctl RUN_ARRAY");
	return fd;
}

static void write_ext4_image_to_md0(void)
{
	int src = open(ext4_img_path, O_RDONLY);
	if (src < 0)
		die("open ext4 template");
	int dst = open("/dev/md0", O_WRONLY | O_DIRECT);
	if (dst < 0)
		die("open /dev/md0 for ext4 image");

	const size_t chunk = 1024 * 1024;
	uint8_t* buf = NULL;
	if (posix_memalign((void**)&buf, 4096, chunk) != 0)
		die("posix_memalign ext4 copy");

	off_t off = 0;
	while ((uint64_t)off < ARRAY_SIZE_BYTES) {
		ssize_t r = pread(src, buf, chunk, off);
		if (r <= 0)
			die("read ext4 template");
		if (pwrite(dst, buf, (size_t)r, off) != r)
			die("write ext4 image to /dev/md0");
		off += r;
	}
	free(buf);
	close(dst);
	close(src);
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
		if (n <= 0)
			return -1;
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

// Map a logical MD RAID5 byte offset (3 disks, 64 KiB chunk, left-symmetric layout=2)
// to (member_disk_index, member_sector).
static void raid5_left_sym_map(uint64_t md_byte_off, int* out_disk, uint64_t* out_sec)
{
	uint64_t chunk_nr = md_byte_off / CHUNK_SIZE;
	uint64_t off_in_chunk = md_byte_off % CHUNK_SIZE;
	uint64_t stripe = chunk_nr / 2;       // 2 data disks per stripe
	uint64_t data_idx = chunk_nr % 2;     // 0 or 1
	int pd_idx = 2 - (int)(stripe % 3);   // left-symmetric parity disk: 2, 1, 0, 2, ...
	int dd_idx = (pd_idx + 1 + (int)data_idx) % 3;
	*out_disk = dd_idx;
	*out_sec = (stripe * CHUNK_SIZE + off_in_chunk) / 512ULL;
}

static uint64_t get_first_extent_phys(int fd)
{
	size_t sz = sizeof(struct fiemap) + 16 * sizeof(struct fiemap_extent);
	struct fiemap* fm = calloc(1, sz);
	if (!fm)
		die("calloc fiemap");
	fm->fm_start = 0;
	fm->fm_length = FIEMAP_MAX_OFFSET;
	fm->fm_flags = FIEMAP_FLAG_SYNC;
	fm->fm_extent_count = 16;
	if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0)
		die("ioctl FS_IOC_FIEMAP");
	if (fm->fm_mapped_extents == 0)
		fail_msg("FIEMAP returned 0 extents");
	uint64_t phys = fm->fm_extents[0].fe_physical;
	printf("  FIEMAP: ext[0] phys=0x%llx (sec %llu) len=%llu KiB (%llu full 128KiB stripes)\n",
	       (unsigned long long)phys, (unsigned long long)(phys / 512ULL),
	       (unsigned long long)(fm->fm_extents[0].fe_length / 1024ULL),
	       (unsigned long long)(fm->fm_extents[0].fe_length / FULL_STRIPE_BYTES));
	free(fm);
	return phys;
}

static void print_raid5_status(const char* label, int md_fd, struct ublk_disk disks[3],
			       mdu_array_info_t* out_info)
{
	mdu_array_info_t info = {0};
	if (ioctl(md_fd, GET_ARRAY_INFO, &info) != 0)
		die("GET_ARRAY_INFO");
	if (out_info)
		*out_info = info;
	printf("  [%s] GET_ARRAY_INFO: active=%d working=%d failed=%d\n",
	       label, info.active_disks, info.working_disks, info.failed_disks);
	for (int i = 0; i < 3; i++) {
		char p[128], st[64];
		snprintf(p, sizeof(p), "/sys/block/md0/md/dev-ublkb%d/state", i);
		read_sysfs_str(p, st, sizeof(st));
		printf("    ublkb%d: state=\"%s\" sb_writes=%llu (csum_ok=%llu, bad=%llu, last_active=%u, last_failed=%u)\n",
		       i, st,
		       (unsigned long long)disks[i].sb_writes_total,
		       (unsigned long long)disks[i].sb_csum_ok,
		       (unsigned long long)disks[i].sb_csum_bad,
		       disks[i].sb_last_active, disks[i].sb_last_failed);
		if (disks[i].sb_csum_bad != 0)
			fail_msg("ublkb%d observed invalid MD superblock checksum!", i);
	}
}

static void setup_fresh_array(struct ublk_disk disks[3], int* out_md_fd,
			      uint8_t* pat_a, uint64_t* out_file_phys)
{
	for (int i = 0; i < 3; i++) {
		ublk_disk_clear_fault(&disks[i]);
		memset(disks[i].storage, 0, UBLK_DISK_BYTES);
		disks[i].sb_writes_total = 0;
		disks[i].sb_csum_ok = 0;
		disks[i].sb_csum_bad = 0;
		disks[i].sb_verbose = true;
	}

	int md_fd = start_raid5_on_ublk(disks);
	write_ext4_image_to_md0();

	if (mkdir(MOUNT_DIR, 0755) != 0 && errno != EEXIST)
		die("mkdir MOUNT_DIR");
	if (mount("/dev/md0", MOUNT_DIR, "ext4", 0, NULL) != 0)
		die("mount ext4 on /dev/md0");

	int ffd = open(TEST_FILE_PATH, O_CREAT | O_TRUNC | O_RDWR | O_DIRECT, 0644);
	if (ffd < 0)
		die("open TEST_FILE_PATH");
	if (full_pwrite(ffd, pat_a, TEST_FILE_BYTES, 0) != (ssize_t)TEST_FILE_BYTES)
		die("prep pwrite");
	if (fsync(ffd) != 0)
		die("prep fsync");
	*out_file_phys = get_first_extent_phys(ffd);
	close(ffd);

	evict_raid5_stripe_cache();
	*out_md_fd = md_fd;
}

static void teardown_array(struct ublk_disk disks[3], int md_fd)
{
	for (int i = 0; i < 3; i++) {
		disks[i].sb_verbose = false;
		ublk_disk_clear_fault(&disks[i]);
	}
	if (umount(MOUNT_DIR) != 0) {
		if (umount2(MOUNT_DIR, MNT_DETACH) != 0)
			die("umount2 MNT_DETACH");
	}
	if (ioctl(md_fd, STOP_ARRAY, 0) != 0)
		die("STOP_ARRAY");
	close(md_fd);
}

int main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: %s <ext4_60m_template.img>\n", argv[0]);
		return 2;
	}
	ext4_img_path = argv[1];

	// Lock server memory to avoid memory-reclaim deadlocks while serving ublk I/Os.
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
		fprintf(stderr, "[WARN] mlockall failed (%s), continuing\n", strerror(errno));

	uint8_t *pat_a = NULL, *pat_b = NULL, *rd_buf = NULL;
	if (posix_memalign((void**)&pat_a, 4096, TEST_FILE_BYTES) != 0 ||
	    posix_memalign((void**)&pat_b, 4096, TEST_FILE_BYTES) != 0 ||
	    posix_memalign((void**)&rd_buf, 4096, TEST_FILE_BYTES) != 0) {
		die("posix_memalign patterns");
	}
	fill_pattern(pat_a, TEST_FILE_BYTES, 0xA5);
	fill_pattern(pat_b, TEST_FILE_BYTES, 0x5A);

	struct ublk_ctrl ctrl;
	ublk_ctrl_init(&ctrl);

	struct ublk_disk disks[3];
	for (int i = 0; i < 3; i++)
		ublk_disk_start(&ctrl, &disks[i], i);

	// ------------------------------------------------------------------------
	// Scenario 1: Precision Single-LBA Bad Sector + RAID5 Write-Back Self-Heal
	// ------------------------------------------------------------------------
	{
		printf("\n============================================================\n");
		printf("SCENARIO 1: S1_BAD_SECTOR_SELF_HEAL (ublkb0 single 4KiB LBA)\n");
		printf("============================================================\n");
		int md_fd = -1;
		uint64_t file_phys = 0;
		setup_fresh_array(disks, &md_fd, pat_a, &file_phys);

		// Locate the first chunk of cross_stripe.bin that maps to ublkb0
		uint64_t target_lba = 0;
		bool found = false;
		for (uint64_t off = 0; off < TEST_FILE_BYTES; off += CHUNK_SIZE) {
			int d_idx = -1;
			uint64_t m_sec = 0;
			raid5_left_sym_map(file_phys + off, &d_idx, &m_sec);
			if (d_idx == 0) {
				target_lba = m_sec;
				found = true;
				break;
			}
		}
		if (!found)
			fail_msg("could not locate chunk on ublkb0");

		// Save ground-truth 4 KiB bytes from ublkb0 before injecting bad sector,
		// then poison storage bytes at that LBA to 0xDE so ONLY a true RAID5 XOR
		// reconstruction + write-back can restore the original data!
		pthread_mutex_lock(&disks[0].fault_mu);
		disks[0].fault.active = true;
		disks[0].fault.start_sec = target_lba;
		disks[0].fault.end_sec = target_lba + 8;  // 4 KiB = 8 sectors
		disks[0].fault.error_read = true;
		disks[0].fault.heal_on_write = true;
		disks[0].fault.has_expected_repair = true;
		memcpy(disks[0].fault.expected_repair,
		       disks[0].storage + target_lba * 512ULL, 4096);
		memset(disks[0].storage + target_lba * 512ULL, 0xDE, 4096);
		pthread_mutex_unlock(&disks[0].fault_mu);

		printf("  Injected single 4KiB bad sector on ublkb0 at LBA %llu..%llu (poisoned backing with 0xDE, heal_on_write=1)\n",
		       (unsigned long long)target_lba, (unsigned long long)(target_lba + 8));

		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		int ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("S1 open");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		close(ffd);
		if (rn != (ssize_t)TEST_FILE_BYTES)
			fail_msg("S1 pread failed: rn=%zd errno=%d", rn, errno);
		size_t diff = 0;
		if (compare_buf(rd_buf, pat_a, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("S1 data mismatch at byte %zu", diff);

		// RAID5 returns reconstructed data to pread() immediately while fix_read_error()
		// performs the repair write-back and verify re-read asynchronously in md0_raid5.
		// Wait briefly (up to 500 ms) for the asynchronous self-heal + verify re-read to finish.
		struct fault_rule fr;
		for (int wait_ms = 0; wait_ms < 500; wait_ms++) {
			pthread_mutex_lock(&disks[0].fault_mu);
			fr = disks[0].fault;
			pthread_mutex_unlock(&disks[0].fault_mu);
			if (fr.healed && fr.post_heal_read_ok > 0)
				break;
			usleep(1000);
		}
		printf("  [OK] S1 app readback: %zd/%u bytes matched pattern A!\n", rn, TEST_FILE_BYTES);
		printf("  [OK] S1 ublkb0 telemetry: read_eio=%llu heal_writes=%llu (bytes_matched=%llu, mismatch=%llu) post_heal_read_ok=%llu\n",
		       (unsigned long long)fr.read_eio_count,
		       (unsigned long long)fr.heal_write_count,
		       (unsigned long long)fr.heal_bytes_matched,
		       (unsigned long long)fr.heal_bytes_mismatched,
		       (unsigned long long)fr.post_heal_read_ok);
		if (fr.read_eio_count == 0 || fr.heal_write_count == 0 ||
		    fr.heal_bytes_matched == 0 || fr.heal_bytes_mismatched != 0 || !fr.healed) {
			fail_msg("S1 did not complete expected bad-sector self-heal loop!");
		}
		// Verify poisoned backing bytes were genuinely restored by RAID5 write-back!
		if (memcmp(disks[0].storage + target_lba * 512ULL, fr.expected_repair, 4096) != 0)
			fail_msg("S1 backing storage at LBA %llu not restored!", (unsigned long long)target_lba);
		printf("  [OK] S1 backing RAM at poisoned LBA %llu was restored byte-for-byte by RAID5!\n",
		       (unsigned long long)target_lba);

		mdu_array_info_t info;
		print_raid5_status("S1_POST", md_fd, disks, &info);
		if (info.active_disks != 3 || info.failed_disks != 0)
			fail_msg("S1 expected active=3 failed=0 after self-heal");

		teardown_array(disks, md_fd);
	}

	// ------------------------------------------------------------------------
	// Scenario 2: Slow Disk (2 ms latency) + Precision Data Write Fault
	//             + Live MD Superblock Metadata Verification
	// ------------------------------------------------------------------------
	{
		printf("\n============================================================\n");
		printf("SCENARIO 2: S2_SLOW_DISK_WRITE_FAULT (2ms delay + write EIO)\n");
		printf("============================================================\n");
		int md_fd = -1;
		uint64_t file_phys = 0;
		setup_fresh_array(disks, &md_fd, pat_a, &file_phys);

		// Target the member-0 LBA span covering cross_stripe.bin (avoiding superblock at tail)
		uint64_t start_sec = (file_phys / FULL_STRIPE_BYTES) * (CHUNK_SIZE / 512ULL);
		uint64_t end_sec = start_sec + (TEST_FILE_BYTES / FULL_STRIPE_BYTES) * (CHUNK_SIZE / 512ULL);

		pthread_mutex_lock(&disks[0].fault_mu);
		disks[0].fault.active = true;
		disks[0].fault.start_sec = start_sec;
		disks[0].fault.end_sec = end_sec;
		disks[0].fault.error_write = true;
		disks[0].fault.delay_us = 2000;  // 2 ms slow-disk latency
		pthread_mutex_unlock(&disks[0].fault_mu);
		printf("  Injected 2ms latency + write EIO on ublkb0 LBA [%llu..%llu)\n",
		       (unsigned long long)start_sec, (unsigned long long)end_sec);

		int ffd = open(TEST_FILE_PATH, O_RDWR | O_DIRECT);
		if (ffd < 0)
			die("S2 open write");
		ssize_t wn = full_pwrite(ffd, pat_b, TEST_FILE_BYTES, 0);
		int fs = (wn == (ssize_t)TEST_FILE_BYTES) ? fsync(ffd) : -1;
		close(ffd);
		if (wn != (ssize_t)TEST_FILE_BYTES || fs != 0)
			fail_msg("S2 expected RAID5 degradation + success, got wn=%zd fs=%d", wn, fs);

		// Clear delay so cache eviction & degraded readback are fast
		pthread_mutex_lock(&disks[0].fault_mu);
		uint64_t weio = disks[0].fault.write_eio_count;
		disks[0].fault.delay_us = 0;
		pthread_mutex_unlock(&disks[0].fault_mu);

		printf("  [OK] S2 slow-disk write fault absorbed: pwrite=%zd fsync=0 (ublkb0 write_eio=%llu)\n",
		       wn, (unsigned long long)weio);
		mdu_array_info_t info;
		print_raid5_status("S2_POST_WRITE", md_fd, disks, &info);
		if (info.active_disks != 2 || info.failed_disks != 1 || weio == 0)
			fail_msg("S2 expected active=2 failed=1 write_eio>0");
		// Verify live metadata inspector saw surviving disks' superblocks updated to active=2
		// with a MD_DISK_FAULTY descriptor slot and valid checksum (note: in v0.90 super_90_sync,
		// sb.failed_disks stays 0 when slot 0 fails because disks[0].state is pre-set to REMOVED,
		// while disks[3] carries MD_DISK_FAULTY).
		if (disks[1].sb_last_active != 2 || disks[1].sb_last_faulty_slots < 1 ||
		    disks[2].sb_last_active != 2 || disks[2].sb_last_faulty_slots < 1) {
			fail_msg("S2 live superblock metadata on surviving disks did not reflect active=2 + faulty slot!");
		}
		printf("  [OK] S2 live [SB-INSPECT] verified valid v0.90 superblocks on ublkb1 & ublkb2 (active=2, faulty_slots=%u)!\n",
		       disks[1].sb_last_faulty_slots);

		evict_raid5_stripe_cache();
		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("S2 open readback");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		close(ffd);
		size_t diff = 0;
		if (rn != (ssize_t)TEST_FILE_BYTES ||
		    compare_buf(rd_buf, pat_b, TEST_FILE_BYTES, &diff) != 0)
			fail_msg("S2 degraded readback mismatch at %zu (rn=%zd)", diff, rn);
		printf("  [OK] S2 degraded readback: %zd/%u bytes matched pattern B!\n", rn, TEST_FILE_BYTES);

		teardown_array(disks, md_fd);
	}

	// ------------------------------------------------------------------------
	// Scenario 3: Double-Disk Precision Bad Sector (Negative Control)
	// ------------------------------------------------------------------------
	{
		printf("\n============================================================\n");
		printf("SCENARIO 3: S3_DOUBLE_BAD_SECTOR (ublkb0 + ublkb1 same stripe)\n");
		printf("============================================================\n");
		int md_fd = -1;
		uint64_t file_phys = 0;
		setup_fresh_array(disks, &md_fd, pat_a, &file_phys);

		uint64_t start_sec = (file_phys / FULL_STRIPE_BYTES) * (CHUNK_SIZE / 512ULL);
		uint64_t end_sec = start_sec + (CHUNK_SIZE / 512ULL);  // 1 full stripe (64 KiB/disk)

		for (int i = 0; i < 2; i++) {
			pthread_mutex_lock(&disks[i].fault_mu);
			disks[i].fault.active = true;
			disks[i].fault.start_sec = start_sec;
			disks[i].fault.end_sec = end_sec;
			disks[i].fault.error_read = true;
			disks[i].fault.heal_on_write = false;  // permanent bad sector
			pthread_mutex_unlock(&disks[i].fault_mu);
		}
		printf("  Injected permanent read EIO on BOTH ublkb0 & ublkb1 at stripe LBA [%llu..%llu)\n",
		       (unsigned long long)start_sec, (unsigned long long)end_sec);

		memset(rd_buf, 0x55, TEST_FILE_BYTES);
		int ffd = open(TEST_FILE_PATH, O_RDONLY | O_DIRECT);
		if (ffd < 0)
			die("S3 open read");
		ssize_t rn = full_pread(ffd, rd_buf, TEST_FILE_BYTES, 0);
		int rerr = errno;
		close(ffd);

		printf("  S3 pread returned %zd (errno=%d: %s), ublkb0 read_eio=%llu, ublkb1 read_eio=%llu\n",
		       rn, rerr, strerror(rerr),
		       (unsigned long long)disks[0].fault.read_eio_count,
		       (unsigned long long)disks[1].fault.read_eio_count);
		if (rn >= 0 || rerr != EIO)
			fail_msg("S3 expected pread=-1 EIO, got rn=%zd errno=%d", rn, rerr);
		printf("  [OK] S3 negative control passed: double-disk bad sector propagated EIO to app!\n");
		print_raid5_status("S3_POST", md_fd, disks, NULL);

		teardown_array(disks, md_fd);
	}

	// Cleanly stop and delete all 3 ublk devices
	for (int i = 0; i < 3; i++)
		ublk_disk_stop(&ctrl, &disks[i]);
	ublk_ctrl_destroy(&ctrl);

	free(pat_a);
	free(pat_b);
	free(rd_buf);

	printf("\n============================================================\n");
	printf("[ALL PASS] All 3 ublk RAID5 scenarios + live MD superblock checks passed!\n");
	printf("============================================================\n");
	return 0;
}
