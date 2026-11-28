// SPDX-License-Identifier: GPL-2.0-only
/*
 * ntb_seg: an NTB client that gives user space a segment of shared memory,
 * doorbells and DMA (see include/uapi/linux/ntb_seg.h).
 *
 * Per NTB device:
 *   - local segment: DMA-coherent memory behind inbound window 0, so the
 *     peer writes it through its outbound window 0;
 *   - remote segment: our outbound window 0, i.e. the peer's local segment;
 *   - the highest doorbell bit is ours (handshake), the others belong to the
 *     application.
 *
 * Handshake (four scratchpads, written by the peer into ours):
 *   MAGIC = SEG_MAGIC | gen, SIZE_LO/HI = the peer's segment size,
 *   ACK = the last of our gens the peer has seen.
 * While the link is up, each side publishes its size (MAGIC last) and rings
 * the control bit until the peer's ACK carries its current gen; a delayed
 * retry covers lost or merged events. gen changes on every link-up, so
 * stale scratchpads from an earlier session are never acknowledged.
 *
 * Events: every open file has its own pending doorbells and link change,
 * so several processes can share the device and each sees every event.
 * Events that arrive while no file is open, and those the last file to
 * close left unread, wait for the next one.
 *
 * shared_local=1: one local segment for all devices. It is allocated at
 * the first device's first link up and mapped for each device's DMA; every
 * peer then writes into the same memory, whichever link it uses. The size
 * is fixed by the first device (at most 4 MiB: one page allocation).
 *
 * Lifetime: memory and the DMA staging buffer stay until the last file is
 * closed (a mapping holds its file). remove() makes the device dead under
 * rm_sem, after which no ioctl or fault touches the hardware, and zaps the
 * mappings of the memory window, which is mapped on fault.
 */
#include <linux/compat.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/ntb.h>
#include <linux/pci.h>
#include <linux/poll.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "../include/uapi/linux/ntb_seg.h"

static unsigned long seg_size = SZ_1M;
module_param(seg_size, ulong, 0444);
MODULE_PARM_DESC(seg_size, "local segment size (bytes, at most the window size)");

static bool shared_local;
module_param(shared_local, bool, 0444);
MODULE_PARM_DESC(shared_local, "one local segment behind the inbound window of every NTB device (a node with several links)");

static unsigned long staging_size = SZ_1M;
module_param(staging_size, ulong, 0444);
MODULE_PARM_DESC(staging_size, "DMA staging buffer size (bytes, 0: no DMA)");

#define SEG_MAGIC	0x53454700	/* "SEG" and an 8-bit gen */
#define SEG_MAGIC_MASK	0xffffff00
#define SPAD_MAGIC	0
#define SPAD_SIZE_LO	1
#define SPAD_SIZE_HI	2
#define SPAD_ACK	3
#define SEG_SPADS	4
#define SEG_WIDX	0
#define SEG_PIDX	0
#define SEG_RETRY_MS	100

struct seg_dev {
	struct ntb_dev *ntb;
	struct device *dev;		/* for DMA allocations (ntb_get_dma_dev) */
	struct miscdevice misc;
	char name[24];
	struct kref ref;
	struct rw_semaphore rm_sem;	/* write: remove(); read: hw access */
	bool dead;			/* under rm_sem */
	struct mutex lock;		/* local segment setup */
	struct list_head files;		/* under lock and evlock */

	void *local;
	dma_addr_t local_dma;		/* this device's address of it */
	struct seg_shared *shared;	/* shared_local: the memory's owner */
	size_t local_size;
	phys_addr_t out_phys;
	resource_size_t out_size;

	u64 db_user;			/* doorbell bits for the application */
	u64 db_ctl;			/* our control bit */

	/* handshake, link work only */
	u32 my_gen;

	/* link state, under evlock */
	spinlock_t evlock;
	bool link_up, peer_ready;
	u64 remote_size;
	u32 link_gen;
	u64 pend_db;			/* while no file is open */
	bool pend_link;
	wait_queue_head_t wq;
	struct delayed_work link_work;

	struct dma_chan *chan;
	void *staging;
	dma_addr_t staging_dma;
	size_t staging_size;
	dma_addr_t out_dma;
};

struct seg_file {
	struct seg_dev *sd;
	struct file *filp;
	struct list_head node;
	u64 pend_db;			/* under sd->evlock */
	bool pend_link;
	atomic_t dma_inflight;
	int dma_err;
	wait_queue_head_t dma_wq;
};

static atomic_t seg_index = ATOMIC_INIT(0);

/* shared_local: one segment, referenced by every device that maps it */
struct seg_shared {
	struct kref ref;
	struct page *pages;
	unsigned int order;
	size_t size;
};
static DEFINE_MUTEX(seg_shared_lock);
static struct seg_shared *seg_shared;	/* under seg_shared_lock */

static void seg_shared_free(struct kref *ref)
{
	struct seg_shared *sh = container_of(ref, struct seg_shared, ref);

	mutex_lock(&seg_shared_lock);
	if (seg_shared == sh)
		seg_shared = NULL;
	mutex_unlock(&seg_shared_lock);
	__free_pages(sh->pages, sh->order);
	kfree(sh);
}

/* The shared segment of @size bytes, allocated by the first caller. */
static struct seg_shared *seg_shared_get(size_t size)
{
	struct seg_shared *sh;

	mutex_lock(&seg_shared_lock);
	sh = seg_shared;
	if (sh && kref_get_unless_zero(&sh->ref)) {
		mutex_unlock(&seg_shared_lock);
		return sh;
	}
	sh = kzalloc(sizeof(*sh), GFP_KERNEL);
	if (sh) {
		sh->order = get_order(size);
		sh->size = size;
		sh->pages = sh->order <= MAX_PAGE_ORDER ?
			alloc_pages(GFP_KERNEL | __GFP_ZERO, sh->order) : NULL;
		if (!sh->pages) {
			kfree(sh);
			sh = NULL;
		} else {
			kref_init(&sh->ref);
			seg_shared = sh;
		}
	}
	mutex_unlock(&seg_shared_lock);
	return sh;
}

/* Last reference: no file, no mapping is left. */
static void seg_free(struct kref *ref)
{
	struct seg_dev *sd = container_of(ref, struct seg_dev, ref);

	if (sd->shared) {
		dma_unmap_page(sd->dev, sd->local_dma, sd->local_size,
			       DMA_BIDIRECTIONAL);
		kref_put(&sd->shared->ref, seg_shared_free);
	} else if (sd->local) {
		dma_free_coherent(sd->dev, sd->local_size, sd->local,
				  sd->local_dma);
	}
	if (sd->staging)
		dma_free_coherent(sd->dev, sd->staging_size, sd->staging,
				  sd->staging_dma);
	put_device(sd->dev);
	kfree(sd);
}

static u32 seg_flags_locked(struct seg_dev *sd)
{
	return (sd->link_up ? NTB_SEG_LINK_UP : 0) |
	       (sd->peer_ready ? NTB_SEG_PEER_READY : 0) |
	       (sd->chan ? NTB_SEG_HAS_DMA : 0) | NTB_SEG_SHARED_EVENTS |
	       (shared_local ? NTB_SEG_SHARED_LOCAL : 0);
}

/* Under evlock: events for every open file, or for the next one. */
static void seg_post_locked(struct seg_dev *sd, u64 db, bool link)
{
	struct seg_file *f;

	if (list_empty(&sd->files)) {
		sd->pend_db |= db;
		sd->pend_link |= link;
		return;
	}
	list_for_each_entry(f, &sd->files, node) {
		f->pend_db |= db;
		f->pend_link |= link;
	}
}

/* Under evlock: a change user space should hear about. */
static void seg_link_changed(struct seg_dev *sd)
{
	sd->link_gen++;
	seg_post_locked(sd, 0, true);
	wake_up_interruptible(&sd->wq);
}

/*
 * shared_local: map the one segment for this device. Its size is set by the
 * first device; a device whose window cannot take all of it is refused.
 */
static int seg_setup_shared(struct seg_dev *sd, size_t size,
			    resource_size_t addr_align)
{
	struct seg_shared *sh;
	dma_addr_t dma;

	sh = seg_shared_get(size);
	if (!sh) {
		dev_warn(&sd->ntb->dev, "%s: no %zu byte shared segment (at most %lu bytes)\n",
			 sd->name, size, PAGE_SIZE << MAX_PAGE_ORDER);
		return -ENOMEM;
	}
	if (sh->size > size) {
		dev_warn(&sd->ntb->dev, "%s: window too small for the %zu byte shared segment\n",
			 sd->name, sh->size);
		goto err_put;
	}
	dma = dma_map_page(sd->dev, sh->pages, 0, sh->size, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(sd->dev, dma))
		goto err_put;
	if ((addr_align > 1 && (dma & (addr_align - 1))) ||
	    ntb_mw_set_trans(sd->ntb, SEG_PIDX, SEG_WIDX, dma, sh->size)) {
		dma_unmap_page(sd->dev, dma, sh->size, DMA_BIDIRECTIONAL);
		goto err_put;
	}
	mutex_lock(&sd->lock);
	sd->shared = sh;
	sd->local = page_address(sh->pages);
	sd->local_dma = dma;
	sd->local_size = sh->size;
	mutex_unlock(&sd->lock);
	dev_info(&sd->ntb->dev, "%s: %zu byte shared segment\n", sd->name, sh->size);
	return 0;

err_put:
	kref_put(&sh->ref, seg_shared_free);
	return -EINVAL;
}

/*
 * The local segment and the inbound translation, set up at the first link
 * up: ntb_mw_get_align() is only valid then. Kept until the device goes.
 */
static int seg_setup_local(struct seg_dev *sd)
{
	resource_size_t addr_align, size_align, size_max;
	struct ntb_dev *ntb = sd->ntb;
	size_t size;
	dma_addr_t dma;
	void *p;
	int ret;

	ret = ntb_mw_get_align(ntb, SEG_PIDX, SEG_WIDX, &addr_align, &size_align,
			       &size_max);
	if (ret)
		return ret;
	size = min_t(u64, min_t(u64, seg_size, size_max), NTB_SEG_MAX_LOCAL);
	if (size_align > 1)
		size = rounddown(size, size_align);
	size = rounddown(size, PAGE_SIZE);
	if (!size)
		return -EINVAL;
	if (shared_local)
		return seg_setup_shared(sd, size, addr_align);
	p = dma_alloc_coherent(sd->dev, size, &dma, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	/* a power-of-two allocation is aligned to its size; more is not asked */
	if ((addr_align > 1 && (dma & (addr_align - 1))) ||
	    ntb_mw_set_trans(ntb, SEG_PIDX, SEG_WIDX, dma, size)) {
		dma_free_coherent(sd->dev, size, p, dma);
		return -EINVAL;
	}
	mutex_lock(&sd->lock);
	sd->local = p;
	sd->local_dma = dma;
	sd->local_size = size;
	mutex_unlock(&sd->lock);
	dev_info(&ntb->dev, "%s: %zu byte segment\n", sd->name, size);
	return 0;
}

static void seg_publish(struct seg_dev *sd)
{
	struct ntb_dev *ntb = sd->ntb;

	/* MAGIC off first, so the peer never pairs an old MAGIC with new sizes */
	ntb_peer_spad_write(ntb, SEG_PIDX, SPAD_MAGIC, 0);
	ntb_peer_spad_write(ntb, SEG_PIDX, SPAD_SIZE_LO,
			    lower_32_bits(sd->local_size));
	ntb_peer_spad_write(ntb, SEG_PIDX, SPAD_SIZE_HI,
			    upper_32_bits(sd->local_size));
	ntb_peer_spad_write(ntb, SEG_PIDX, SPAD_MAGIC, SEG_MAGIC | sd->my_gen);
	ntb_peer_db_set(ntb, sd->db_ctl);
}

/* Link events, control doorbells and retries all end up here. */
static void seg_link_work(struct work_struct *work)
{
	struct seg_dev *sd = container_of(to_delayed_work(work), struct seg_dev,
					  link_work);
	struct ntb_dev *ntb = sd->ntb;
	bool up, ready = false, retry = false;
	u64 size = 0;
	u32 magic;

	down_read(&sd->rm_sem);
	if (sd->dead)
		goto out;
	up = ntb_link_is_up(ntb, NULL, NULL) == 1;
	if (up && !sd->local && seg_setup_local(sd)) {
		dev_warn(&ntb->dev, "%s: cannot set up the segment\n", sd->name);
		goto out;
	}

	if (up) {
		bool new_session;

		spin_lock_irq(&sd->evlock);
		new_session = !sd->link_up;
		spin_unlock_irq(&sd->evlock);
		if (new_session)
			sd->my_gen = (sd->my_gen + 1) & 0xff;

		/* what the peer told us; acknowledge it */
		magic = ntb_spad_read(ntb, SPAD_MAGIC);
		if ((magic & SEG_MAGIC_MASK) == SEG_MAGIC) {
			size = ntb_spad_read(ntb, SPAD_SIZE_LO) |
			       (u64)ntb_spad_read(ntb, SPAD_SIZE_HI) << 32;
			size = min_t(u64, min_t(u64, size, sd->out_size),
				     NTB_SEG_MAX_REMOTE);
			ready = size != 0;
			ntb_peer_spad_write(ntb, SEG_PIDX, SPAD_ACK,
					    magic & ~SEG_MAGIC_MASK);
		}
		/* what we told the peer, until it acknowledges */
		if (ntb_spad_read(ntb, SPAD_ACK) != sd->my_gen) {
			seg_publish(sd);
			retry = true;
		}
	} else {
		/* forget the old session's scratchpads, unless it came back */
		ntb_spad_write(ntb, SPAD_MAGIC, 0);
		ntb_spad_write(ntb, SPAD_ACK, ~0U);
		if (ntb_link_is_up(ntb, NULL, NULL) == 1)
			retry = true;
	}

	spin_lock_irq(&sd->evlock);
	if (up != sd->link_up || ready != sd->peer_ready ||
	    (ready && size != sd->remote_size)) {
		sd->link_up = up;
		sd->peer_ready = ready;
		sd->remote_size = ready ? size : 0;
		seg_link_changed(sd);
	}
	spin_unlock_irq(&sd->evlock);
	if (retry)
		mod_delayed_work(system_wq, &sd->link_work,
				 msecs_to_jiffies(SEG_RETRY_MS));
out:
	up_read(&sd->rm_sem);
}

static void seg_ctx_link_event(void *ctx)
{
	struct seg_dev *sd = ctx;

	mod_delayed_work(system_wq, &sd->link_work, 0);
}

/* May run in interrupt context. */
static void seg_ctx_db_event(void *ctx, int vec)
{
	struct seg_dev *sd = ctx;
	struct ntb_dev *ntb = sd->ntb;
	u64 bits = ntb_db_read(ntb) & ntb_db_vector_mask(ntb, vec);
	unsigned long flags;

	if (!bits)
		return;
	ntb_db_clear(ntb, bits);
	if (bits & sd->db_ctl)
		mod_delayed_work(system_wq, &sd->link_work, 0);
	bits &= sd->db_user;
	if (bits) {
		spin_lock_irqsave(&sd->evlock, flags);
		seg_post_locked(sd, bits, false);
		spin_unlock_irqrestore(&sd->evlock, flags);
		wake_up_interruptible(&sd->wq);
	}
}

static const struct ntb_ctx_ops seg_ctx_ops = {
	.link_event = seg_ctx_link_event,
	.db_event = seg_ctx_db_event,
};

/* ---- file operations ---------------------------------------------------- */

static int seg_open(struct inode *inode, struct file *filp)
{
	struct seg_dev *sd = container_of(filp->private_data, struct seg_dev, misc);
	struct seg_file *f;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	down_read(&sd->rm_sem);
	if (sd->dead) {
		up_read(&sd->rm_sem);
		kfree(f);
		return -ENODEV;
	}
	kref_get(&sd->ref);
	f->sd = sd;
	f->filp = filp;
	atomic_set(&f->dma_inflight, 0);
	init_waitqueue_head(&f->dma_wq);
	mutex_lock(&sd->lock);
	spin_lock_irq(&sd->evlock);
	if (list_empty(&sd->files)) {	/* what came while nobody listened */
		f->pend_db = sd->pend_db;
		f->pend_link = sd->pend_link;
		sd->pend_db = 0;
		sd->pend_link = false;
	}
	list_add(&f->node, &sd->files);
	spin_unlock_irq(&sd->evlock);
	mutex_unlock(&sd->lock);
	up_read(&sd->rm_sem);
	filp->private_data = f;
	return 0;
}

static int seg_release(struct inode *inode, struct file *filp)
{
	struct seg_file *f = filp->private_data;
	struct seg_dev *sd = f->sd;

	/* DMA callbacks point at f */
	wait_event(f->dma_wq, !atomic_read(&f->dma_inflight));
	mutex_lock(&sd->lock);
	spin_lock_irq(&sd->evlock);
	list_del(&f->node);
	if (list_empty(&sd->files)) {	/* unread: keep for the next opener */
		sd->pend_db |= f->pend_db;
		sd->pend_link |= f->pend_link;
	}
	spin_unlock_irq(&sd->evlock);
	mutex_unlock(&sd->lock);
	kfree(f);
	kref_put(&sd->ref, seg_free);
	return 0;
}

static ssize_t seg_read(struct file *filp, char __user *buf, size_t len,
			loff_t *ppos)
{
	struct seg_file *f = filp->private_data;
	struct seg_dev *sd = f->sd;
	struct ntb_seg_event ev = {};
	int ret;

	if (len < sizeof(ev))
		return -EINVAL;
	for (;;) {
		spin_lock_irq(&sd->evlock);
		if (f->pend_link) {
			f->pend_link = false;
			ev.type = NTB_SEG_EV_LINK;
			ev.value = seg_flags_locked(sd);
		} else if (f->pend_db) {
			ev.type = NTB_SEG_EV_DOORBELL;
			ev.value = f->pend_db;
			f->pend_db = 0;
		}
		ev.link_gen = sd->link_gen;
		spin_unlock_irq(&sd->evlock);
		if (ev.type)
			break;
		if (READ_ONCE(sd->dead))
			return 0;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(sd->wq, READ_ONCE(f->pend_link) ||
					       READ_ONCE(f->pend_db) ||
					       READ_ONCE(sd->dead));
		if (ret)
			return ret;
	}
	if (copy_to_user(buf, &ev, sizeof(ev)))
		return -EFAULT;
	return sizeof(ev);
}

static __poll_t seg_poll(struct file *filp, poll_table *wait)
{
	struct seg_file *f = filp->private_data;
	struct seg_dev *sd = f->sd;

	poll_wait(filp, &sd->wq, wait);
	if (READ_ONCE(f->pend_link) || READ_ONCE(f->pend_db))
		return EPOLLIN | EPOLLRDNORM;
	return READ_ONCE(sd->dead) ? EPOLLHUP : 0;
}

static void seg_dma_done(void *arg, const struct dmaengine_result *res)
{
	struct seg_file *f = arg;

	if (res && res->result != DMA_TRANS_NOERROR)
		WRITE_ONCE(f->dma_err, -EIO);
	/* remove() may have released the waiters already: never below 0 */
	if (atomic_dec_if_positive(&f->dma_inflight) <= 0)
		wake_up(&f->dma_wq);
}

/* Under rm_sem (read), device alive. @d is already copied in. */
static long seg_dma_write(struct seg_file *f, const struct ntb_seg_dma *dp)
{
	struct seg_dev *sd = f->sd;
	struct dma_async_tx_descriptor *tx;
	struct ntb_seg_dma d = *dp;
	u64 remote;

	if (!sd->chan)
		return -EOPNOTSUPP;
	spin_lock_irq(&sd->evlock);
	remote = sd->peer_ready ? sd->remote_size : 0;
	spin_unlock_irq(&sd->evlock);
	if (!remote)
		return -ENOTCONN;
	if (!d.len || d.len > sd->staging_size ||
	    d.src_off > sd->staging_size - d.len ||
	    d.len > remote || d.dst_off > remote - d.len ||
	    !is_dma_copy_aligned(sd->chan->device, d.src_off, d.dst_off, d.len))
		return -EINVAL;
	tx = dmaengine_prep_dma_memcpy(sd->chan, sd->out_dma + d.dst_off,
				       sd->staging_dma + d.src_off, d.len,
				       DMA_PREP_INTERRUPT);
	if (!tx)
		return -ENOMEM;
	tx->callback_result = seg_dma_done;
	tx->callback_param = f;
	atomic_inc(&f->dma_inflight);
	if (dma_submit_error(dmaengine_submit(tx))) {
		atomic_dec(&f->dma_inflight);
		return -EIO;
	}
	dma_async_issue_pending(sd->chan);
	return 0;
}

/*
 * Under rm_sem (read). Arguments are copied in before: a fault in user
 * memory takes mmap_lock, and mmap() takes rm_sem under mmap_lock.
 */
static long seg_ioctl_hw(struct seg_file *f, unsigned int cmd, u64 bits,
			 const struct ntb_seg_dma *d)
{
	struct seg_dev *sd = f->sd;

	switch (cmd) {
	case NTB_SEG_IOC_RING:
		if (bits & ~sd->db_user)
			return -EINVAL;
		wmb();		/* write-combined stores before the doorbell */
		return ntb_peer_db_set(sd->ntb, bits);
	case NTB_SEG_IOC_FLUSH:
		wmb();		/* write-combined stores leave the CPU first */
		/* a non-posted read over the link: earlier writes go first */
		ntb_peer_spad_read(sd->ntb, SEG_PIDX, SPAD_MAGIC);
		return 0;
	case NTB_SEG_IOC_DMA_WRITE:
		return seg_dma_write(f, d);
	default:
		return -ENOTTY;
	}
}

static long seg_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct seg_file *f = filp->private_data;
	struct seg_dev *sd = f->sd;
	struct ntb_seg_info info = {};
	struct ntb_seg_dma d = {};
	u64 bits = 0;
	long ret;

	switch (cmd) {
	case NTB_SEG_IOC_INFO:
		mutex_lock(&sd->lock);
		info.local_size = sd->local ? sd->local_size : 0;
		mutex_unlock(&sd->lock);
		info.abi_version = NTB_SEG_ABI_VERSION;
		info.staging_size = sd->chan ? sd->staging_size : 0;
		info.db_count = hweight64(sd->db_user);
		spin_lock_irq(&sd->evlock);
		info.flags = seg_flags_locked(sd);
		info.remote_size = sd->peer_ready ? sd->remote_size : 0;
		info.link_gen = sd->link_gen;
		spin_unlock_irq(&sd->evlock);
		if (READ_ONCE(sd->dead))
			return -ENODEV;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ?
		       -EFAULT : 0;
	case NTB_SEG_IOC_DMA_WAIT:
		ret = wait_event_interruptible(f->dma_wq,
					       !atomic_read(&f->dma_inflight));
		if (ret)
			return ret;
		ret = READ_ONCE(f->dma_err);
		WRITE_ONCE(f->dma_err, 0);
		return ret;
	default:
		if (cmd == NTB_SEG_IOC_RING &&
		    get_user(bits, (u64 __user *)arg))
			return -EFAULT;
		if (cmd == NTB_SEG_IOC_DMA_WRITE &&
		    copy_from_user(&d, (void __user *)arg, sizeof(d)))
			return -EFAULT;
		/* touches the hardware: remove() must wait for it */
		down_read(&sd->rm_sem);
		ret = sd->dead ? -ENODEV : seg_ioctl_hw(f, cmd, bits, &d);
		up_read(&sd->rm_sem);
		return ret;
	}
}

/* The memory window is mapped page by page, so remove() can zap it. */
static vm_fault_t seg_window_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct seg_dev *sd = vma->vm_private_data;
	unsigned long pg = vmf->pgoff - (NTB_SEG_MMAP_REMOTE >> PAGE_SHIFT);
	vm_fault_t ret = VM_FAULT_SIGBUS;

	down_read(&sd->rm_sem);
	if (!sd->dead && pg < (sd->out_size >> PAGE_SHIFT))
		ret = vmf_insert_pfn_prot(vma, vmf->address,
					  (sd->out_phys >> PAGE_SHIFT) + pg,
					  vma->vm_page_prot);
	up_read(&sd->rm_sem);
	return ret;
}

static const struct vm_operations_struct seg_window_vm_ops = {
	.fault = seg_window_fault,
};

static int seg_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct seg_file *f = filp->private_data;
	struct seg_dev *sd = f->sd;
	u64 off = (u64)vma->vm_pgoff << PAGE_SHIFT;
	u64 len = vma->vm_end - vma->vm_start;
	int ret = -EINVAL;

	/* private copies of shared memory make no sense here */
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	down_read(&sd->rm_sem);
	if (sd->dead) {
		ret = -ENODEV;
		goto out;
	}
	mutex_lock(&sd->lock);
	if (off == NTB_SEG_MMAP_LOCAL && sd->local && len <= sd->local_size) {
		/* the memory stays until the last file (and so mapping) is gone */
		vma->vm_pgoff = 0;
		if (sd->shared)	/* ordinary pages, cached like the others */
			ret = remap_pfn_range(vma, vma->vm_start,
					      page_to_pfn(sd->shared->pages),
					      len, vma->vm_page_prot);
		else
			ret = dma_mmap_coherent(sd->dev, vma, sd->local,
						sd->local_dma, sd->local_size);
	} else if (off == NTB_SEG_MMAP_REMOTE &&
		   len <= min_t(u64, sd->out_size, NTB_SEG_MAX_REMOTE)) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
		vma->vm_ops = &seg_window_vm_ops;
		vma->vm_private_data = sd;
		ret = 0;
	} else if (off == NTB_SEG_MMAP_STAGING && sd->staging &&
		   len <= sd->staging_size) {
		vma->vm_pgoff = 0;
		ret = dma_mmap_coherent(sd->dev, vma, sd->staging,
					sd->staging_dma, sd->staging_size);
	}
	mutex_unlock(&sd->lock);
out:
	up_read(&sd->rm_sem);
	return ret;
}

static const struct file_operations seg_fops = {
	.owner = THIS_MODULE,
	.open = seg_open,
	.release = seg_release,
	.read = seg_read,
	.poll = seg_poll,
	.unlocked_ioctl = seg_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = seg_mmap,
};

/* ---- NTB client --------------------------------------------------------- */

static bool seg_dma_filter(struct dma_chan *chan, void *dev)
{
	return chan->device->dev == dev;
}

/* Staging memory is allocated on sd->dev, which must be the engine's device. */
static void seg_setup_dma(struct seg_dev *sd)
{
	dma_cap_mask_t mask;

	if (!staging_size)
		return;
	dma_cap_zero(mask);
	dma_cap_set(DMA_MEMCPY, mask);
	/* only the NTB's own engine can write its memory window */
	sd->chan = dma_request_channel(mask, seg_dma_filter, sd->dev);
	if (!sd->chan)
		return;
	sd->out_dma = dma_map_resource(sd->dev, sd->out_phys, sd->out_size,
				       DMA_FROM_DEVICE, 0);
	if (dma_mapping_error(sd->dev, sd->out_dma))
		goto err_chan;
	sd->staging_size = PAGE_ALIGN(min_t(u64, staging_size, NTB_SEG_MAX_STAGING));
	sd->staging = dma_alloc_coherent(sd->dev, sd->staging_size,
					 &sd->staging_dma, GFP_KERNEL);
	if (!sd->staging)
		goto err_map;
	return;

err_map:
	dma_unmap_resource(sd->dev, sd->out_dma, sd->out_size, DMA_FROM_DEVICE, 0);
err_chan:
	dma_release_channel(sd->chan);
	sd->chan = NULL;
}

/* The staging buffer itself stays until seg_free(). */
static void seg_teardown_dma(struct seg_dev *sd)
{
	if (!sd->chan)
		return;
	dmaengine_terminate_sync(sd->chan);
	dma_unmap_resource(sd->dev, sd->out_dma, sd->out_size, DMA_FROM_DEVICE, 0);
	dma_release_channel(sd->chan);
}

static int seg_probe(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct seg_dev *sd;
	u64 db_valid;
	int ret;

	db_valid = ntb_db_valid_mask(ntb);
	/* doorbells must be bits 0..n-1, as the API promises */
	if (ntb_mw_count(ntb, SEG_PIDX) < 1 || ntb_spad_count(ntb) < SEG_SPADS ||
	    hweight64(db_valid) < 2 || (db_valid & (db_valid + 1)) ||
	    ntb_peer_port_count(ntb) != 1) {
		dev_info(&ntb->dev, "ntb_seg: needs 1 peer, 1 window, %d spads, 2 doorbells from bit 0\n",
			 SEG_SPADS);
		return -ENODEV;
	}

	sd = kzalloc(sizeof(*sd), GFP_KERNEL);
	if (!sd)
		return -ENOMEM;
	sd->ntb = ntb;
	sd->dev = get_device(ntb_get_dma_dev(ntb));
	kref_init(&sd->ref);
	init_rwsem(&sd->rm_sem);
	mutex_init(&sd->lock);
	INIT_LIST_HEAD(&sd->files);
	spin_lock_init(&sd->evlock);
	init_waitqueue_head(&sd->wq);
	INIT_DELAYED_WORK(&sd->link_work, seg_link_work);
	sd->db_ctl = BIT_ULL(__fls(db_valid));
	sd->db_user = db_valid & ~sd->db_ctl;

	ret = ntb_peer_mw_get_addr(ntb, SEG_WIDX, &sd->out_phys, &sd->out_size);
	if (ret)
		goto err_free;
	seg_setup_dma(sd);

	/* a fresh start: nothing left from an earlier load is acknowledged */
	ntb_spad_write(ntb, SPAD_MAGIC, 0);
	ntb_spad_write(ntb, SPAD_ACK, ~0U);
	ret = ntb_set_ctx(ntb, sd, &seg_ctx_ops);
	if (ret)
		goto err_dma;
	snprintf(sd->name, sizeof(sd->name), "ntb_seg%d",
		 atomic_inc_return(&seg_index) - 1);
	sd->misc.minor = MISC_DYNAMIC_MINOR;
	sd->misc.name = sd->name;
	sd->misc.fops = &seg_fops;
	sd->misc.parent = &ntb->dev;
	ret = misc_register(&sd->misc);
	if (ret)
		goto err_ctx;

	ntb_db_clear(ntb, db_valid);
	ntb_db_clear_mask(ntb, db_valid);
	ntb_link_enable(ntb, NTB_SPEED_AUTO, NTB_WIDTH_AUTO);
	ntb_link_event(ntb);
	dev_info(&ntb->dev, "%s: %llu byte window, %u doorbells%s\n",
		 sd->name, (u64)sd->out_size,
		 (unsigned int)hweight64(sd->db_user), sd->chan ? ", DMA" : "");
	return 0;

err_ctx:
	ntb_clear_ctx(ntb);
	cancel_delayed_work_sync(&sd->link_work);
err_dma:
	seg_teardown_dma(sd);
	sd->chan = NULL;
err_free:
	kref_put(&sd->ref, seg_free);
	return ret;
}

static void seg_remove(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct seg_dev *sd = ntb->ctx;
	struct seg_file *f;

	misc_deregister(&sd->misc);
	/* after this, no ioctl, fault or work item touches the hardware */
	down_write(&sd->rm_sem);
	sd->dead = true;
	up_write(&sd->rm_sem);
	wake_up_interruptible(&sd->wq);

	ntb_link_disable(ntb);
	ntb_db_set_mask(ntb, ntb_db_valid_mask(ntb));
	ntb_clear_ctx(ntb);
	cancel_delayed_work_sync(&sd->link_work);
	seg_teardown_dma(sd);

	mutex_lock(&sd->lock);
	list_for_each_entry(f, &sd->files, node) {
		/* the window goes away; faults now see dead and fail */
		unmap_mapping_range(f->filp->f_mapping,
				    NTB_SEG_MMAP_REMOTE, sd->out_size, 1);
		/* terminated copies may never call back: release their waiters */
		if (atomic_xchg(&f->dma_inflight, 0)) {
			WRITE_ONCE(f->dma_err, -ENODEV);
			wake_up(&f->dma_wq);
		}
	}
	mutex_unlock(&sd->lock);
	if (sd->local)
		ntb_mw_clear_trans(ntb, SEG_PIDX, SEG_WIDX);
	kref_put(&sd->ref, seg_free);
}

static struct ntb_client seg_client = {
	.ops = {
		.probe = seg_probe,
		.remove = seg_remove,
	},
};
module_ntb_client(seg_client);

MODULE_DESCRIPTION("NTB segments, doorbells and DMA for user space");
MODULE_LICENSE("GPL");
