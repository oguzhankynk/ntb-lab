// SPDX-License-Identifier: MIT
/*
 * segtool: command-line access to /dev/ntb_segN (kmod/ntb_seg.c).
 *
 *   segtool [-d /dev/ntb_seg0] info
 *   segtool wait-ready [timeout_s]           wait until the peer's segment is usable
 *   segtool fill <seed> <len> [off]          CPU-write a pattern into the peer's segment
 *   segtool dma-fill <seed> <len> [off]      the same with the DMA engine
 *   segtool check <seed> <len> [off]         verify the pattern in our segment
 *   segtool zero                             clear our segment
 *   segtool ring <bits>                      ring the peer's doorbells
 *   segtool wait-db <bits> [timeout_s]       wait until all these bits arrived
 *   segtool ping <iters>                     round-trip latency (peer runs pong)
 *   segtool pong <iters>
 *   segtool bw cpu|dma <MiB>                 write throughput into the peer's segment
 *                                            (stops after 2 s)
 *   segtool stream <seconds>                 keep CPU-writing nonzero words
 *   segtool watch <seconds>                  print whether our segment changes
 *   segtool events <seconds>                 print every event this file gets
 *
 * Exit status 0 on success, 1 on a failed check, 2 on usage or system errors.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../include/uapi/linux/ntb_seg.h"

static int fd = -1;
static struct ntb_seg_info info;
static volatile uint8_t *local, *remote, *staging;

static void die(const char *what)
{
	fprintf(stderr, "segtool: %s: %s\n", what, strerror(errno));
	exit(2);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void get_info(void)
{
	if (ioctl(fd, NTB_SEG_IOC_INFO, &info))
		die("NTB_SEG_IOC_INFO");
}

static volatile uint8_t *map(uint64_t off, uint64_t len)
{
	void *p;

	if (!len)
		return NULL;
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
	if (p == MAP_FAILED)
		die("mmap");
	return p;
}

static void map_all(void)
{
	get_info();
	local = map(NTB_SEG_MMAP_LOCAL, info.local_size);
	if (info.remote_size)
		remote = map(NTB_SEG_MMAP_REMOTE, info.remote_size);
	if (info.staging_size)
		staging = map(NTB_SEG_MMAP_STAGING, info.staging_size);
}

/* xorshift, so both sides generate the same bytes from a seed */
static uint64_t pattern(uint64_t seed, uint64_t i)
{
	uint64_t x = seed * 0x9e3779b97f4a7c15ULL + i + 1;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return x;
}

static void need_remote(uint64_t off, uint64_t len)
{
	if (!remote || off + len > info.remote_size || off % 8 || len % 8) {
		fprintf(stderr, "segtool: peer segment not ready or range invalid\n");
		exit(2);
	}
}

static void flush(void)
{
	if (ioctl(fd, NTB_SEG_IOC_FLUSH))
		die("NTB_SEG_IOC_FLUSH");
}

/*
 * Plain 8-byte stores. Not memcpy(): it may use vector instructions, and
 * when the window is trapped MMIO (no fast path, or ntbd) KVM cannot
 * emulate those and the process gets SIGILL.
 */
static void copy_to_remote(uint64_t off, const void *src, uint64_t len)
{
	volatile uint64_t *d = (volatile uint64_t *)(remote + off);
	const uint64_t *s = src;

	for (uint64_t i = 0; i < len / 8; i++)
		d[i] = s[i];
}

static void cpu_fill(uint64_t seed, uint64_t len, uint64_t off)
{
	volatile uint64_t *w = (volatile uint64_t *)(remote + off);

	for (uint64_t i = 0; i < len / 8; i++)
		w[i] = pattern(seed, i);
	flush();
}

static void dma_fill(uint64_t seed, uint64_t len, uint64_t off)
{
	uint64_t done = 0;

	if (!staging) {
		fprintf(stderr, "segtool: no DMA\n");
		exit(2);
	}
	while (done < len) {
		uint64_t n = len - done < info.staging_size ? len - done : info.staging_size;
		struct ntb_seg_dma d = { .src_off = 0, .dst_off = off + done, .len = n };
		uint64_t *s = (uint64_t *)staging;

		for (uint64_t i = 0; i < n / 8; i++)
			s[i] = pattern(seed, done / 8 + i);
		if (ioctl(fd, NTB_SEG_IOC_DMA_WRITE, &d))
			die("NTB_SEG_IOC_DMA_WRITE");
		if (ioctl(fd, NTB_SEG_IOC_DMA_WAIT))
			die("NTB_SEG_IOC_DMA_WAIT");
		done += n;
	}
}

/* Next event, or 0 after timeout_ms. */
static int next_event(struct ntb_seg_event *ev, int timeout_ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int r = poll(&p, 1, timeout_ms);

	if (r < 0)
		die("poll");
	if (!r)
		return 0;
	if (read(fd, ev, sizeof(*ev)) != sizeof(*ev))
		die("read");
	return 1;
}

static int wait_db(uint64_t bits, double timeout)
{
	double end = now() + timeout;
	uint64_t got = 0;
	struct ntb_seg_event ev;

	while ((got & bits) != bits) {
		int left = (end - now()) * 1000;

		if (left <= 0 || !next_event(&ev, left))
			return 0;
		if (ev.type == NTB_SEG_EV_DOORBELL)
			got |= ev.value;
	}
	return 1;
}

static void ring(uint64_t bits)
{
	if (ioctl(fd, NTB_SEG_IOC_RING, &bits))
		die("NTB_SEG_IOC_RING");
}

static int cmp_u64(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* ping/pong: the counter goes into the other side's segment, bit 0 wakes it */
static int pingpong(int is_ping, long iters)
{
	volatile uint64_t *in = (volatile uint64_t *)local;
	volatile uint64_t *out = (volatile uint64_t *)remote;
	double *rtt = calloc(iters, sizeof(double));

	need_remote(0, 8);
	for (long i = 1; i <= iters; i++) {
		double t0 = now();

		if (is_ping) {
			*out = i;
			ring(1);
		}
		if (!wait_db(1, 5) || *in != (uint64_t)i) {
			fprintf(stderr, "segtool: round %ld lost (got %llu)\n", i,
				(unsigned long long)*in);
			return 1;
		}
		if (!is_ping) {
			*out = i;
			ring(1);
		}
		rtt[i - 1] = now() - t0;
	}
	if (is_ping) {
		qsort(rtt, iters, sizeof(double), cmp_u64);
		printf("ping: %ld round trips, median %.1f us, p99 %.1f us\n", iters,
		       rtt[iters / 2] * 1e6, rtt[iters * 99 / 100] * 1e6);
	}
	free(rtt);
	return 0;
}

static void usage(void)
{
	fprintf(stderr, "usage: segtool [-d dev] info|wait-ready|fill|dma-fill|check|zero|"
			"ring|wait-db|ping|pong|bw|stream|watch ... (see the source header)\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/ntb_seg0";
	const char *cmd;
	uint64_t a1 = 0, a2 = 0, a3 = 0;

	if (argc > 2 && !strcmp(argv[1], "-d")) {
		dev = argv[2];
		argv += 2;
		argc -= 2;
	}
	if (argc < 2)
		usage();
	cmd = argv[1];
	if (argc > 2)
		a1 = strtoull(argv[2], NULL, 0);
	if (argc > 3)
		a2 = strtoull(argv[3], NULL, 0);
	if (argc > 4)
		a3 = strtoull(argv[4], NULL, 0);
	fd = open(dev, O_RDWR);
	if (fd < 0)
		die(dev);

	if (!strcmp(cmd, "info")) {
		get_info();
		printf("link %s, peer %s, local %llu, remote %llu, staging %llu, "
		       "doorbells %u, gen %u%s\n",
		       info.flags & NTB_SEG_LINK_UP ? "up" : "down",
		       info.flags & NTB_SEG_PEER_READY ? "ready" : "not ready",
		       (unsigned long long)info.local_size,
		       (unsigned long long)info.remote_size,
		       (unsigned long long)info.staging_size, info.db_count,
		       info.link_gen,
		       info.flags & NTB_SEG_SHARED_LOCAL ? ", shared local" : "");
		return 0;
	}
	if (!strcmp(cmd, "wait-ready")) {
		double end = now() + (a1 ? a1 : 30);
		struct ntb_seg_event ev;

		for (get_info(); !(info.flags & NTB_SEG_PEER_READY); get_info()) {
			int left = (end - now()) * 1000;

			if (left <= 0)
				return 1;
			next_event(&ev, left < 200 ? left : 200);
		}
		return 0;
	}
	map_all();
	if (!strcmp(cmd, "fill") || !strcmp(cmd, "dma-fill")) {
		need_remote(a3, a2);
		if (cmd[0] == 'f')
			cpu_fill(a1, a2, a3);
		else
			dma_fill(a1, a2, a3);
		return 0;
	}
	if (!strcmp(cmd, "check")) {
		volatile uint64_t *w = (volatile uint64_t *)(local + a3);

		if (a3 + a2 > info.local_size || a3 % 8 || a2 % 8)
			usage();
		for (uint64_t i = 0; i < a2 / 8; i++) {
			if (w[i] != pattern(a1, i)) {
				fprintf(stderr, "segtool: mismatch at offset %llu\n",
					(unsigned long long)(a3 + i * 8));
				return 1;
			}
		}
		return 0;
	}
	if (!strcmp(cmd, "zero")) {
		memset((void *)local, 0, info.local_size);
		return 0;
	}
	if (!strcmp(cmd, "ring")) {
		ring(a1);
		return 0;
	}
	if (!strcmp(cmd, "wait-db"))
		return wait_db(a1, a2 ? a2 : 10) ? 0 : 1;
	if (!strcmp(cmd, "ping") || !strcmp(cmd, "pong"))
		return pingpong(cmd[1] == 'i', a1 ? a1 : 1000);
	if (!strcmp(cmd, "bw") && argc > 3) {
		uint64_t total = strtoull(argv[3], NULL, 0) << 20, done = 0;
		int dma = !strcmp(argv[2], "dma");
		uint64_t chunk = dma ? info.staging_size : info.remote_size;
		double t0;

		need_remote(0, 8);
		if (chunk > info.remote_size)
			chunk = info.remote_size;
		t0 = now();
		/* at most 2 s, so that the slow message path finishes too */
		while (done < total && now() - t0 < 2) {
			if (dma) {
				struct ntb_seg_dma d = { .len = chunk };

				if (ioctl(fd, NTB_SEG_IOC_DMA_WRITE, &d))
					die("NTB_SEG_IOC_DMA_WRITE");
			} else {
				copy_to_remote(0, (const void *)local, chunk);
			}
			done += chunk;
		}
		if (dma && ioctl(fd, NTB_SEG_IOC_DMA_WAIT))
			die("NTB_SEG_IOC_DMA_WAIT");
		flush();
		printf("bw %s: %.1f MB/s\n", dma ? "dma" : "cpu",
		       done / (now() - t0) / 1e6);
		return 0;
	}
	if (!strcmp(cmd, "stream")) {
		double end = now() + (a1 ? a1 : 5);
		volatile uint64_t *w = (volatile uint64_t *)remote;
		uint64_t v = 1, n = info.remote_size / 8;

		need_remote(0, 8);
		while (now() < end)
			for (uint64_t i = 0; i < n; i += 8)
				w[i] = v++;
		return 0;
	}
	if (!strcmp(cmd, "events")) {
		double end = now() + (a1 ? a1 : 1);
		struct ntb_seg_event ev;
		int left;

		while ((left = (end - now()) * 1000) > 0) {
			if (!next_event(&ev, left))
				continue;
			printf("%s 0x%llx gen %u\n",
			       ev.type == NTB_SEG_EV_DOORBELL ? "doorbell" : "link",
			       (unsigned long long)ev.value, ev.link_gen);
			fflush(stdout);
		}
		return 0;
	}
	if (!strcmp(cmd, "watch")) {
		uint8_t *snap = malloc(info.local_size);
		double end = now() + (a1 ? a1 : 1);

		memcpy(snap, (const void *)local, info.local_size);
		while (now() < end)
			usleep(10000);
		if (memcmp(snap, (const void *)local, info.local_size)) {
			printf("changed\n");
			return 1;
		}
		printf("unchanged\n");
		return 0;
	}
	usage();
	return 2;
}
