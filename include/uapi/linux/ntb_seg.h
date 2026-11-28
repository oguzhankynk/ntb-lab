/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * ntb_seg: user-space access to an NTB link.
 *
 * Each NTB device gets a character device /dev/ntb_segN. Through it a
 * process can:
 *
 *   - mmap its local segment (NTB_SEG_MMAP_LOCAL): memory the peer can write
 *     through its memory window;
 *   - mmap the peer's segment (NTB_SEG_MMAP_REMOTE): the outbound memory
 *     window, mapped write-combining;
 *   - mmap a DMA staging buffer (NTB_SEG_MMAP_STAGING) and copy from it into
 *     the peer's segment with the DMA engine (NTB_SEG_IOC_DMA_*);
 *   - ring the peer's doorbells (NTB_SEG_IOC_RING) and receive its own with
 *     read() or poll(), together with link events.
 *
 * Several processes may open the device. Each open file gets every event
 * (NTB_SEG_SHARED_EVENTS); events that arrive while no file is open, and
 * those the last file to close left unread, go to the next one. The
 * segments and the staging buffer are shared: dividing them is up to the
 * processes. DMA_WAIT waits for this file's copies only.
 *
 * A node with several NTB links (one device per peer) can load the module
 * with shared_local=1: then every device has the same local segment
 * (NTB_SEG_SHARED_LOCAL), so all peers write into one memory.
 *
 * What the segments contain is up to the application.
 */
#ifndef _UAPI_LINUX_NTB_SEG_H
#define _UAPI_LINUX_NTB_SEG_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define NTB_SEG_ABI_VERSION	1

/*
 * mmap offsets: one region each, mapped from its start. All below 2 GiB, so
 * they fit a 32-bit off_t; the limits are the largest sizes they allow.
 */
#define NTB_SEG_MMAP_LOCAL	0x00000000ULL
#define NTB_SEG_MMAP_REMOTE	0x20000000ULL
#define NTB_SEG_MMAP_STAGING	0x60000000ULL
#define NTB_SEG_MAX_LOCAL	0x20000000ULL	/* 512 MiB */
#define NTB_SEG_MAX_REMOTE	0x40000000ULL	/* 1 GiB */
#define NTB_SEG_MAX_STAGING	0x20000000ULL	/* 512 MiB */

/* ntb_seg_info.flags */
#define NTB_SEG_LINK_UP		(1U << 0)	/* the NTB link is up */
#define NTB_SEG_PEER_READY	(1U << 1)	/* the peer's segment is mapped and usable */
#define NTB_SEG_HAS_DMA		(1U << 2)	/* NTB_SEG_IOC_DMA_* work */
#define NTB_SEG_SHARED_EVENTS	(1U << 3)	/* every open file gets every event */
#define NTB_SEG_SHARED_LOCAL	(1U << 4)	/* every ntb_seg device has the same local segment */

struct ntb_seg_info {
	__u32 abi_version;	/* NTB_SEG_ABI_VERSION */
	__u32 flags;		/* NTB_SEG_* */
	__u64 local_size;	/* bytes at NTB_SEG_MMAP_LOCAL */
	__u64 remote_size;	/* usable bytes at NTB_SEG_MMAP_REMOTE, 0 if not ready */
	__u64 staging_size;	/* bytes at NTB_SEG_MMAP_STAGING, 0 without DMA */
	__u32 db_count;		/* doorbell bits for applications: 0 .. db_count-1 */
	__u32 link_gen;		/* counts link and peer-ready changes */
};

/* One DMA copy: staging buffer -> peer segment. */
struct ntb_seg_dma {
	__u64 src_off;		/* offset in the staging buffer */
	__u64 dst_off;		/* offset in the peer's segment */
	__u64 len;		/* bytes */
};

#define NTB_SEG_IOC_INFO	_IOR('N', 0x40, struct ntb_seg_info)
/* Ring the peer's doorbells (bits below db_count). */
#define NTB_SEG_IOC_RING	_IOW('N', 0x41, __u64)
/*
 * Make every earlier store to the peer's segment visible there before any
 * later one, and before a doorbell rung after it (a non-posted read).
 */
#define NTB_SEG_IOC_FLUSH	_IO('N', 0x42)
/* Queue a DMA copy; it runs in the background. */
#define NTB_SEG_IOC_DMA_WRITE	_IOW('N', 0x43, struct ntb_seg_dma)
/* Wait until every DMA copy queued through this file has landed. */
#define NTB_SEG_IOC_DMA_WAIT	_IO('N', 0x44)

/* read() returns whole events of this file; it blocks unless O_NONBLOCK. */
#define NTB_SEG_EV_DOORBELL	1	/* value: doorbell bits the peer rang */
#define NTB_SEG_EV_LINK		2	/* value: ntb_seg_info.flags now */

struct ntb_seg_event {
	__u32 type;
	__u32 link_gen;
	__u64 value;
};

#endif /* _UAPI_LINUX_NTB_SEG_H */
