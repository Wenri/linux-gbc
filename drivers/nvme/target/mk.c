// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multikernel shared-memory NVMe over Fabrics transport (host + target).
 *
 * Host (CID 0) allocates order-0 ring and per-tag data slot pages in its own
 * System RAM (retaining valid struct page pointers so nvmet submits zero-copy
 * struct bio scatterlists directly to backing block devices / ZFS zvols) and
 * exports their PFNs via a 2-level PFN directory. Spawned child kernels map
 * the queue ring and data slots contiguously as Write-Back (PAGE_KERNEL) via
 * vmap_pfn(), transferring payloads with a single cache-coherent memcpy on
 * child CPUs and coalesced Multikernel IPI doorbells (Dekker need_kick).
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/bio.h>
#include <linux/blk-mq.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/multikernel.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/nvme.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "nvmet.h"
#include "../host/nvme.h"
#include "../host/fabrics.h"

#define NVME_MK_TRTYPE		NVMF_TRTYPE_MK
#define NVME_MK_TRNAME		"mk"
#define NVME_MK_MSG_TYPE	MK_MSG_STORAGE

#define NVME_MK_MAGIC		0x4e564d4bU /* "NVMK" */
#define NVME_MK_VERSION		1U

#define NVME_MK_MAX_IO_QDEPTH	128U
#define NVME_MK_ADMIN_SLOTS	(NVME_AQ_DEPTH + 1U) /* 0..30 + AEN 31 */
#define NVME_MK_ADMIN_RING_SZ	64U
#define NVME_MK_IO_RING_SZ	256U

#define NVME_MK_ADMIN_SLOT_PAGES 8U   /* 32 KiB max admin payload */
#define NVME_MK_IO_SLOT_PAGES	 32U  /* 128 KiB max I/O payload (MDTS=5) */
#define NVME_MK_MDTS		 5U   /* 2^5 * 4 KiB = 128 KiB */

#define NVME_MK_PFNS_PER_PAGE	(PAGE_SIZE / sizeof(u64))
#define NVME_MK_RPC_TIMEOUT_MS	10000U

enum nvme_mk_msg_subtype {
	MK_NVME_Q_CREATE_REQ	= 1,
	MK_NVME_Q_CREATE_RSP	= 2,
	MK_NVME_CTRL_FREE_REQ	= 3,
	MK_NVME_CTRL_FREE_RSP	= 4,
	MK_NVME_DB_SQ		= 5,
	MK_NVME_DB_CQ		= 6,
	MK_NVME_TARGET_DISC	= 7,
};

struct nvme_mk_sqe {
	struct nvme_command	cmd;
	__le32			data_len;
	__le16			slot;
	__le16			flags;
	u8			pad[8];
};

struct nvme_mk_cqe {
	struct nvme_completion	cqe;
};

struct nvme_mk_ring_hdr {
	u32	magic;
	u32	version;
	u32	ring_size;
	u32	nr_slots;
	u32	pages_per_slot;
	u32	ring_pages;

	u32	sq_tail ____cacheline_aligned_in_smp;
	u32	host_need_kick;

	u32	sq_head ____cacheline_aligned_in_smp;
	u32	cq_tail;

	u32	cq_head ____cacheline_aligned_in_smp;
	u32	child_need_kick;
};

struct nvme_mk_q_create_req {
	__le64	req_seq;
	__le64	ctrl_token;
	__le64	host_ctrl_id;
	__le16	qid;
	__le16	qdepth;
	char	traddr[64];
	char	trsvcid[NVMF_TRSVCID_SIZE];
};

struct nvme_mk_q_create_rsp {
	__le64	req_seq;
	__le64	ctrl_token;
	__le64	root_dir_pfn;
	__le32	status;
	__le32	total_pages;
	__le32	ring_pages;
	__le16	ring_size;
	__le16	nr_slots;
	__le16	pages_per_slot;
	__le16	pad;
};

struct nvme_mk_ctrl_free_req {
	__le64	req_seq;
	__le64	ctrl_token;
};

struct nvme_mk_ctrl_free_rsp {
	__le64	req_seq;
	__le32	status;
	__le32	pad;
};

struct nvme_mk_doorbell {
	__le64	token;
	__le16	qid;
	__le16	pad[3];
};

/* =========================================================================
 * Shared globals & RPC waiter infrastructure
 * ========================================================================= */

static struct workqueue_struct *nvme_mk_wq;
static atomic64_t nvme_mk_seq_gen = ATOMIC64_INIT(0);

struct nvme_mk_rpc_waiter {
	struct list_head	list;
	u64			seq;
	void			*rsp;
	size_t			rsp_len;
	bool			done;
	struct completion	comp;
};

static LIST_HEAD(nvme_mk_rpc_waiters);
static DEFINE_SPINLOCK(nvme_mk_rpc_lock);

static void nvme_mk_complete_rpc(u64 seq, const void *payload, u32 len)
{
	struct nvme_mk_rpc_waiter *w;
	unsigned long flags;

	spin_lock_irqsave(&nvme_mk_rpc_lock, flags);
	list_for_each_entry(w, &nvme_mk_rpc_waiters, list) {
		if (w->seq != seq)
			continue;
		if (w->rsp && len >= w->rsp_len)
			memcpy(w->rsp, payload, w->rsp_len);
		w->done = true;
		complete(&w->comp);
		break;
	}
	spin_unlock_irqrestore(&nvme_mk_rpc_lock, flags);
}

static int nvme_mk_call_host(u32 subtype, void *req, u32 req_len,
			     u64 seq, void *rsp, size_t rsp_len)
{
	struct nvme_mk_rpc_waiter w = {
		.seq = seq,
		.rsp = rsp,
		.rsp_len = rsp_len,
	};
	struct mk_instance *target = READ_ONCE(host_instance);
	unsigned long flags;
	long left;
	int ret;

	if (!target)
		return -ENODEV;

	init_completion(&w.comp);
	spin_lock_irqsave(&nvme_mk_rpc_lock, flags);
	list_add_tail(&w.list, &nvme_mk_rpc_waiters);
	spin_unlock_irqrestore(&nvme_mk_rpc_lock, flags);

	ret = mk_send_message_to(target, NVME_MK_MSG_TYPE, subtype,
				 req, req_len);
	if (ret) {
		spin_lock_irqsave(&nvme_mk_rpc_lock, flags);
		list_del(&w.list);
		spin_unlock_irqrestore(&nvme_mk_rpc_lock, flags);
		return ret;
	}

	left = wait_for_completion_timeout(&w.comp,
					   msecs_to_jiffies(NVME_MK_RPC_TIMEOUT_MS));
	spin_lock_irqsave(&nvme_mk_rpc_lock, flags);
	list_del(&w.list);
	ret = w.done ? 0 : (left == 0 ? -ETIMEDOUT : -EINTR);
	spin_unlock_irqrestore(&nvme_mk_rpc_lock, flags);
	return ret;
}

static inline struct nvme_mk_sqe *nvme_mk_sq_array(void *shm_base)
{
	return (struct nvme_mk_sqe *)((u8 *)shm_base +
				      ALIGN(sizeof(struct nvme_mk_ring_hdr), 64));
}

static inline struct nvme_mk_cqe *nvme_mk_cq_array(void *shm_base, u32 ring_size)
{
	size_t off = ALIGN(sizeof(struct nvme_mk_ring_hdr), 64) +
		     (size_t)ring_size * sizeof(struct nvme_mk_sqe);

	return (struct nvme_mk_cqe *)((u8 *)shm_base + ALIGN(off, 64));
}

static inline size_t nvme_mk_ring_bytes(u32 ring_size)
{
	size_t off = ALIGN(sizeof(struct nvme_mk_ring_hdr), 64) +
		     (size_t)ring_size * sizeof(struct nvme_mk_sqe);

	return ALIGN(off, 64) + (size_t)ring_size * sizeof(struct nvme_mk_cqe);
}

/* =========================================================================
 * Target side (Host CID 0)
 * ========================================================================= */

struct nvme_mk_tqueue;
struct nvme_mk_tctrl;

struct nvme_mk_tiod {
	struct nvme_mk_tqueue	*tq;
	struct nvmet_req	req;
	struct nvme_command	cmd;
	struct nvme_completion	cqe;
	u16			slot;
	struct scatterlist	*sgl;
};

struct nvme_mk_tqueue {
	struct nvmet_cq		nvme_cq;
	struct nvmet_sq		nvme_sq;
	struct nvme_mk_tctrl	*tctrl;
	u16			qid;
	u16			ring_size;
	u16			nr_slots;
	u16			pages_per_slot;
	u32			ring_pages;
	u32			total_pages;
	u32			sq_head;
	u32			cq_tail;

	struct page		**pages;
	struct page		*root_dir_page;
	struct page		**leaf_dir_pages;
	u32			nr_leaf_pages;
	void			*shm_base;
	struct nvme_mk_ring_hdr	*hdr;
	struct nvme_mk_sqe	*sqes;
	struct nvme_mk_cqe	*cqes;

	struct nvme_mk_tiod	*iods;
	unsigned long		*slot_in_use;

	spinlock_t		cq_lock;
	bool			dead;
	struct work_struct	sq_work;
	struct delayed_work	cq_kick_retry;
};

struct nvme_mk_tctrl {
	struct list_head	list;
	u64			token;
	u64			host_ctrl_id;
	struct mk_instance	*peer;
	int			peer_id;
	struct nvmet_port	*port;
	struct nvmet_ctrl	*nvmet_ctrl;
	struct mutex		lock;
	bool			tearing_down;
	struct nvme_mk_tqueue	*queues[NVMET_NR_QUEUES];
};

struct nvme_mk_ctrl_msg_work {
	struct list_head	node;
	struct mk_instance	*from;
	int			from_id;
	u32			subtype;
	u32			len;
	u8			data[256];
};

static LIST_HEAD(nvme_mk_ports);
static DEFINE_MUTEX(nvme_mk_ports_mutex);

static LIST_HEAD(nvme_mk_tctrls);
static DEFINE_MUTEX(nvme_mk_tctrls_mutex);
static DEFINE_SPINLOCK(nvme_mk_fast_lock);
static atomic64_t nvme_mk_token_gen = ATOMIC64_INIT(1);

static LIST_HEAD(nvme_mk_ctrl_msg_queue);
static DEFINE_SPINLOCK(nvme_mk_ctrl_msg_lock);
static struct work_struct nvme_mk_ctrl_work;

static const struct nvmet_fabrics_ops nvme_mk_target_ops;

static void nvme_mk_send_cq_db(struct nvme_mk_tqueue *tq)
{
	struct nvme_mk_tctrl *tctrl = tq->tctrl;
	struct nvme_mk_doorbell db = {
		.token = cpu_to_le64(tctrl->host_ctrl_id),
		.qid = cpu_to_le16(tq->qid),
	};
	struct mk_instance *peer;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&tq->cq_lock, flags);
	peer = tq->dead ? NULL : tctrl->peer;
	if (!peer) {
		spin_unlock_irqrestore(&tq->cq_lock, flags);
		return;
	}
	ret = mk_send_message_to(peer, NVME_MK_MSG_TYPE, MK_NVME_DB_CQ,
				 &db, sizeof(db));
	spin_unlock_irqrestore(&tq->cq_lock, flags);

	if (ret == -ENOSPC && !READ_ONCE(tq->dead)) {
		WRITE_ONCE(tq->hdr->child_need_kick, 1);
		mod_delayed_work(nvme_mk_wq, &tq->cq_kick_retry, 1);
	}
}

static void nvme_mk_cq_kick_retry_fn(struct work_struct *work)
{
	struct nvme_mk_tqueue *tq =
		container_of(to_delayed_work(work), struct nvme_mk_tqueue,
			     cq_kick_retry);

	if (READ_ONCE(tq->dead))
		return;
	if (xchg(&tq->hdr->child_need_kick, 0) == 1)
		nvme_mk_send_cq_db(tq);
}

static void nvme_mk_target_queue_response(struct nvmet_req *req)
{
	struct nvme_mk_tiod *iod = container_of(req, struct nvme_mk_tiod, req);
	struct nvme_mk_tqueue *tq = iod->tq;
	unsigned long flags;
	bool kick = false;
	u32 mask = tq->ring_size - 1;

	spin_lock_irqsave(&tq->cq_lock, flags);
	clear_bit(iod->slot, tq->slot_in_use);
	if (!tq->dead) {
		u32 tail = tq->cq_tail;

		tq->cqes[tail & mask].cqe = *req->cqe;
		smp_store_release(&tq->hdr->cq_tail, tail + 1);
		tq->cq_tail = tail + 1;
		smp_mb();
		if (READ_ONCE(tq->hdr->child_need_kick) &&
		    xchg(&tq->hdr->child_need_kick, 0) == 1)
			kick = true;
	}
	spin_unlock_irqrestore(&tq->cq_lock, flags);

	if (kick)
		nvme_mk_send_cq_db(tq);
}

static void nvme_mk_target_sq_work(struct work_struct *work)
{
	struct nvme_mk_tqueue *tq =
		container_of(work, struct nvme_mk_tqueue, sq_work);
	struct nvme_mk_ring_hdr *hdr = tq->hdr;
	u32 mask = tq->ring_size - 1;
	struct blk_plug plug;

	if (READ_ONCE(tq->dead))
		return;

	for (;;) {
		u32 tail;

		WRITE_ONCE(hdr->host_need_kick, 0);
		tail = smp_load_acquire(&hdr->sq_tail);
		if (tq->sq_head == tail) {
			WRITE_ONCE(hdr->host_need_kick, 1);
			smp_mb();
			if (tq->sq_head == smp_load_acquire(&hdr->sq_tail) ||
			    READ_ONCE(tq->dead))
				break;
			WRITE_ONCE(hdr->host_need_kick, 0);
			continue;
		}

		blk_start_plug(&plug);
		while (tq->sq_head != tail && !READ_ONCE(tq->dead)) {
			struct nvme_mk_sqe sqe;
			struct nvme_mk_tiod *iod;
			u16 slot;
			u32 data_len;

			if ((u32)(tail - tq->sq_head) > tq->ring_size) {
				pr_err_ratelimited("corrupt sq_tail on qid %u\n",
						   tq->qid);
				WRITE_ONCE(tq->dead, true);
				break;
			}

			memcpy(&sqe, &tq->sqes[tq->sq_head & mask], sizeof(sqe));
			tq->sq_head++;
			WRITE_ONCE(hdr->sq_head, tq->sq_head);

			slot = le16_to_cpu(sqe.slot);
			data_len = le32_to_cpu(sqe.data_len);
			if (unlikely(slot >= tq->nr_slots ||
				     data_len > (u32)tq->pages_per_slot * PAGE_SIZE ||
				     test_and_set_bit(slot, tq->slot_in_use))) {
				pr_err_ratelimited("bad sqe slot=%u len=%u qid=%u\n",
						   slot, data_len, tq->qid);
				continue;
			}

			iod = &tq->iods[slot];
			iod->cmd = sqe.cmd;
			iod->cmd.common.flags |= NVME_CMD_SGL_METABUF;
			memset(&iod->cqe, 0, sizeof(iod->cqe));
			iod->req.cmd = &iod->cmd;
			iod->req.cqe = &iod->cqe;
			iod->req.port = tq->tctrl->port;

			if (!nvmet_req_init(&iod->req, &tq->nvme_sq,
					    &nvme_mk_target_ops))
				continue;

			if (data_len) {
				u32 npages = DIV_ROUND_UP(data_len, PAGE_SIZE);
				u32 base_pg = tq->ring_pages +
					      (u32)slot * tq->pages_per_slot;
				u32 rem = data_len;
				u32 p;

				sg_init_table(iod->sgl, npages);
				for (p = 0; p < npages; p++) {
					u32 seg = min_t(u32, rem, PAGE_SIZE);

					sg_set_page(&iod->sgl[p],
						    tq->pages[base_pg + p],
						    seg, 0);
					rem -= seg;
				}
				iod->req.sg = iod->sgl;
				iod->req.sg_cnt = npages;
				iod->req.transfer_len = data_len;
			} else {
				iod->req.sg = NULL;
				iod->req.sg_cnt = 0;
				iod->req.transfer_len = 0;
			}

			iod->req.execute(&iod->req);
			if (tq->qid == 0 && !tq->tctrl->nvmet_ctrl &&
			    tq->nvme_sq.ctrl)
				tq->tctrl->nvmet_ctrl = tq->nvme_sq.ctrl;
		}
		blk_finish_plug(&plug);

		if (READ_ONCE(tq->dead))
			break;
	}
}

static void nvme_mk_free_tqueue_mem(struct nvme_mk_tqueue *tq)
{
	u32 i;

	if (tq->shm_base) {
		vunmap(tq->shm_base);
		tq->shm_base = NULL;
	}
	if (tq->iods) {
		for (i = 0; i < tq->nr_slots; i++)
			kfree(tq->iods[i].sgl);
		kvfree(tq->iods);
		tq->iods = NULL;
	}
	bitmap_free(tq->slot_in_use);
	tq->slot_in_use = NULL;

	if (tq->leaf_dir_pages) {
		for (i = 0; i < tq->nr_leaf_pages; i++)
			if (tq->leaf_dir_pages[i])
				__free_page(tq->leaf_dir_pages[i]);
		kfree(tq->leaf_dir_pages);
		tq->leaf_dir_pages = NULL;
	}
	if (tq->root_dir_page) {
		__free_page(tq->root_dir_page);
		tq->root_dir_page = NULL;
	}
	if (tq->pages) {
		for (i = 0; i < tq->total_pages; i++)
			if (tq->pages[i])
				__free_page(tq->pages[i]);
		kvfree(tq->pages);
		tq->pages = NULL;
	}
	kfree(tq);
}

static void nvme_mk_destroy_tqueue(struct nvme_mk_tqueue *tq)
{
	unsigned long flags;

	spin_lock_irqsave(&tq->cq_lock, flags);
	tq->dead = true;
	spin_unlock_irqrestore(&tq->cq_lock, flags);

	cancel_delayed_work_sync(&tq->cq_kick_retry);
	cancel_work_sync(&tq->sq_work);

	nvmet_sq_destroy(&tq->nvme_sq);
	nvmet_cq_put(&tq->nvme_cq);

	nvme_mk_free_tqueue_mem(tq);
}

static void nvme_mk_destroy_tctrl(struct nvme_mk_tctrl *tctrl)
{
	unsigned long flags;
	int i;

	mutex_lock(&tctrl->lock);
	tctrl->tearing_down = true;
	for (i = NVMET_NR_QUEUES - 1; i >= 0; i--) {
		struct nvme_mk_tqueue *tq = tctrl->queues[i];

		if (!tq)
			continue;
		spin_lock_irqsave(&nvme_mk_fast_lock, flags);
		tctrl->queues[i] = NULL;
		spin_unlock_irqrestore(&nvme_mk_fast_lock, flags);

		nvme_mk_destroy_tqueue(tq);
	}
	mutex_unlock(&tctrl->lock);
	kfree(tctrl);
}

static struct nvmet_port *nvme_mk_match_port(int from_id, const char *traddr,
					     const char *trsvcid)
{
	struct nvmet_port *p, *found = NULL;

	mutex_lock(&nvme_mk_ports_mutex);
	list_for_each_entry(p, &nvme_mk_ports, entry) {
		const char *pa = p->disc_addr.traddr;
		const char *ps = p->disc_addr.trsvcid;

		if (pa[0] && strcmp(pa, "*") != 0 && strcmp(pa, "any") != 0 &&
		    strcmp(pa, "0") != 0) {
			unsigned int allowed_cid;

			if (kstrtouint(pa, 10, &allowed_cid) == 0) {
				if ((int)allowed_cid != from_id)
					continue;
			} else if (traddr[0] && strcmp(pa, traddr) != 0) {
				continue;
			}
		}
		if (ps[0] && trsvcid[0] && strcmp(ps, trsvcid) != 0)
			continue;
		found = p;
		break;
	}
	mutex_unlock(&nvme_mk_ports_mutex);
	return found;
}

static int nvme_mk_alloc_tqueue(struct nvme_mk_tctrl *tctrl, u16 qid,
				u16 qdepth, struct nvme_mk_tqueue **out_tq)
{
	struct nvme_mk_tqueue *tq;
	u16 ring_size, nr_slots, pages_per_slot;
	u32 ring_pages, data_pages, total_pages, nr_leaf_pages;
	u64 *root_pfns;
	u32 i;
	int ret;

	if (qid == 0) {
		ring_size = NVME_MK_ADMIN_RING_SZ;
		nr_slots = NVME_MK_ADMIN_SLOTS;
		pages_per_slot = NVME_MK_ADMIN_SLOT_PAGES;
	} else {
		qdepth = clamp_t(u16, qdepth, NVMF_MIN_QUEUE_SIZE,
				 NVME_MK_MAX_IO_QDEPTH);
		ring_size = NVME_MK_IO_RING_SZ;
		nr_slots = qdepth;
		pages_per_slot = NVME_MK_IO_SLOT_PAGES;
	}

	ring_pages = DIV_ROUND_UP(nvme_mk_ring_bytes(ring_size), PAGE_SIZE);
	data_pages = (u32)nr_slots * pages_per_slot;
	total_pages = ring_pages + data_pages;
	nr_leaf_pages = DIV_ROUND_UP(total_pages, NVME_MK_PFNS_PER_PAGE);
	if (nr_leaf_pages > NVME_MK_PFNS_PER_PAGE)
		return -E2BIG;

	tq = kzalloc(sizeof(*tq), GFP_KERNEL);
	if (!tq)
		return -ENOMEM;

	tq->tctrl = tctrl;
	tq->qid = qid;
	tq->ring_size = ring_size;
	tq->nr_slots = nr_slots;
	tq->pages_per_slot = pages_per_slot;
	tq->ring_pages = ring_pages;
	tq->total_pages = total_pages;
	tq->nr_leaf_pages = nr_leaf_pages;
	spin_lock_init(&tq->cq_lock);
	INIT_WORK(&tq->sq_work, nvme_mk_target_sq_work);
	INIT_DELAYED_WORK(&tq->cq_kick_retry, nvme_mk_cq_kick_retry_fn);

	tq->pages = kvcalloc(total_pages, sizeof(struct page *), GFP_KERNEL);
	tq->leaf_dir_pages = kcalloc(nr_leaf_pages, sizeof(struct page *),
				     GFP_KERNEL);
	tq->slot_in_use = bitmap_zalloc(nr_slots, GFP_KERNEL);
	tq->iods = kvcalloc(nr_slots, sizeof(*tq->iods), GFP_KERNEL);
	tq->root_dir_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!tq->pages || !tq->leaf_dir_pages || !tq->slot_in_use ||
	    !tq->iods || !tq->root_dir_page) {
		ret = -ENOMEM;
		goto err_free;
	}

	for (i = 0; i < total_pages; i++) {
		tq->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!tq->pages[i]) {
			ret = -ENOMEM;
			goto err_free;
		}
	}

	root_pfns = page_address(tq->root_dir_page);
	for (i = 0; i < nr_leaf_pages; i++) {
		u64 *leaf_pfns;
		u32 j, base = i * NVME_MK_PFNS_PER_PAGE;
		u32 cnt = min_t(u32, NVME_MK_PFNS_PER_PAGE, total_pages - base);

		tq->leaf_dir_pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!tq->leaf_dir_pages[i]) {
			ret = -ENOMEM;
			goto err_free;
		}
		root_pfns[i] = page_to_pfn(tq->leaf_dir_pages[i]);
		leaf_pfns = page_address(tq->leaf_dir_pages[i]);
		for (j = 0; j < cnt; j++)
			leaf_pfns[j] = page_to_pfn(tq->pages[base + j]);
	}

	for (i = 0; i < nr_slots; i++) {
		tq->iods[i].tq = tq;
		tq->iods[i].slot = i;
		tq->iods[i].sgl = kcalloc(pages_per_slot,
					  sizeof(struct scatterlist),
					  GFP_KERNEL);
		if (!tq->iods[i].sgl) {
			ret = -ENOMEM;
			goto err_free;
		}
	}

	tq->shm_base = vmap(tq->pages, total_pages, VM_MAP, PAGE_KERNEL);
	if (!tq->shm_base) {
		ret = -ENOMEM;
		goto err_free;
	}

	tq->hdr = tq->shm_base;
	tq->sqes = nvme_mk_sq_array(tq->shm_base);
	tq->cqes = nvme_mk_cq_array(tq->shm_base, ring_size);

	tq->hdr->magic = NVME_MK_MAGIC;
	tq->hdr->version = NVME_MK_VERSION;
	tq->hdr->ring_size = ring_size;
	tq->hdr->nr_slots = nr_slots;
	tq->hdr->pages_per_slot = pages_per_slot;
	tq->hdr->ring_pages = ring_pages;
	tq->hdr->host_need_kick = 1;
	tq->hdr->child_need_kick = 1;
	smp_wmb();

	nvmet_cq_init(&tq->nvme_cq);
	ret = nvmet_sq_init(&tq->nvme_sq, &tq->nvme_cq);
	if (ret) {
		nvmet_cq_put(&tq->nvme_cq);
		goto err_free;
	}

	*out_tq = tq;
	return 0;

err_free:
	nvme_mk_free_tqueue_mem(tq);
	return ret;
}

static void nvme_mk_handle_q_create(struct nvme_mk_ctrl_msg_work *msg)
{
	struct nvme_mk_q_create_req req;
	struct nvme_mk_q_create_rsp rsp = { 0 };
	struct nvme_mk_tctrl *tctrl = NULL, *iter;
	struct nvme_mk_tqueue *tq = NULL;
	unsigned long flags;
	u16 qid, qdepth;
	u64 ctrl_token;
	int ret = 0;

	if (msg->len < sizeof(req))
		return;
	memcpy(&req, msg->data, sizeof(req));
	req.traddr[sizeof(req.traddr) - 1] = '\0';
	req.trsvcid[sizeof(req.trsvcid) - 1] = '\0';

	rsp.req_seq = req.req_seq;
	qid = le16_to_cpu(req.qid);
	qdepth = le16_to_cpu(req.qdepth);
	ctrl_token = le64_to_cpu(req.ctrl_token);

	if (qid >= NVMET_NR_QUEUES) {
		ret = -EINVAL;
		goto send_rsp;
	}

	mutex_lock(&nvme_mk_tctrls_mutex);
	if (qid == 0) {
		struct nvmet_port *port;

		port = nvme_mk_match_port(msg->from_id, req.traddr,
					  req.trsvcid);
		if (!port) {
			mutex_unlock(&nvme_mk_tctrls_mutex);
			ret = -ENODEV;
			goto send_rsp;
		}
		tctrl = kzalloc(sizeof(*tctrl), GFP_KERNEL);
		if (!tctrl) {
			mutex_unlock(&nvme_mk_tctrls_mutex);
			ret = -ENOMEM;
			goto send_rsp;
		}
		mutex_init(&tctrl->lock);
		tctrl->token = atomic64_inc_return(&nvme_mk_token_gen);
		tctrl->host_ctrl_id = le64_to_cpu(req.host_ctrl_id);
		tctrl->peer = msg->from;
		tctrl->peer_id = msg->from_id;
		tctrl->port = port;
		list_add_tail(&tctrl->list, &nvme_mk_tctrls);
	} else {
		list_for_each_entry(iter, &nvme_mk_tctrls, list) {
			if (iter->token == ctrl_token &&
			    iter->peer == msg->from &&
			    !iter->tearing_down) {
				tctrl = iter;
				break;
			}
		}
		if (!tctrl) {
			mutex_unlock(&nvme_mk_tctrls_mutex);
			ret = -ENOENT;
			goto send_rsp;
		}
	}

	mutex_lock(&tctrl->lock);
	if (tctrl->tearing_down || tctrl->queues[qid]) {
		mutex_unlock(&tctrl->lock);
		if (qid == 0) {
			list_del(&tctrl->list);
			mutex_unlock(&nvme_mk_tctrls_mutex);
			kfree(tctrl);
		} else {
			mutex_unlock(&nvme_mk_tctrls_mutex);
		}
		ret = -EBUSY;
		goto send_rsp;
	}

	ret = nvme_mk_alloc_tqueue(tctrl, qid, qdepth, &tq);
	if (!ret) {
		spin_lock_irqsave(&nvme_mk_fast_lock, flags);
		tctrl->queues[qid] = tq;
		spin_unlock_irqrestore(&nvme_mk_fast_lock, flags);
	}
	mutex_unlock(&tctrl->lock);

	if (ret && qid == 0) {
		list_del(&tctrl->list);
		mutex_unlock(&nvme_mk_tctrls_mutex);
		kfree(tctrl);
		goto send_rsp;
	}
	mutex_unlock(&nvme_mk_tctrls_mutex);

	if (!ret) {
		rsp.ctrl_token = cpu_to_le64(tctrl->token);
		rsp.root_dir_pfn = cpu_to_le64(page_to_pfn(tq->root_dir_page));
		rsp.total_pages = cpu_to_le32(tq->total_pages);
		rsp.ring_pages = cpu_to_le32(tq->ring_pages);
		rsp.ring_size = cpu_to_le16(tq->ring_size);
		rsp.nr_slots = cpu_to_le16(tq->nr_slots);
		rsp.pages_per_slot = cpu_to_le16(tq->pages_per_slot);
	}

send_rsp:
	rsp.status = cpu_to_le32(ret);
	mk_send_message_to(msg->from, NVME_MK_MSG_TYPE, MK_NVME_Q_CREATE_RSP,
			   &rsp, sizeof(rsp));
}

static void nvme_mk_handle_ctrl_free(struct nvme_mk_ctrl_msg_work *msg)
{
	struct nvme_mk_ctrl_free_req req;
	struct nvme_mk_ctrl_free_rsp rsp = { 0 };
	struct nvme_mk_tctrl *tctrl = NULL, *iter;
	u64 token;

	if (msg->len < sizeof(req))
		return;
	memcpy(&req, msg->data, sizeof(req));
	rsp.req_seq = req.req_seq;
	token = le64_to_cpu(req.ctrl_token);

	mutex_lock(&nvme_mk_tctrls_mutex);
	list_for_each_entry(iter, &nvme_mk_tctrls, list) {
		if (iter->token == token && iter->peer == msg->from) {
			tctrl = iter;
			list_del_init(&tctrl->list);
			break;
		}
	}
	mutex_unlock(&nvme_mk_tctrls_mutex);

	if (tctrl)
		nvme_mk_destroy_tctrl(tctrl);

	rsp.status = cpu_to_le32(0);
	mk_send_message_to(msg->from, NVME_MK_MSG_TYPE, MK_NVME_CTRL_FREE_RSP,
			   &rsp, sizeof(rsp));
}

static void nvme_mk_ctrl_work_fn(struct work_struct *work)
{
	for (;;) {
		struct nvme_mk_ctrl_msg_work *msg;
		unsigned long flags;

		spin_lock_irqsave(&nvme_mk_ctrl_msg_lock, flags);
		msg = list_first_entry_or_null(&nvme_mk_ctrl_msg_queue,
					       struct nvme_mk_ctrl_msg_work,
					       node);
		if (msg)
			list_del(&msg->node);
		spin_unlock_irqrestore(&nvme_mk_ctrl_msg_lock, flags);

		if (!msg)
			break;

		switch (msg->subtype) {
		case MK_NVME_Q_CREATE_REQ:
			nvme_mk_handle_q_create(msg);
			break;
		case MK_NVME_CTRL_FREE_REQ:
			nvme_mk_handle_ctrl_free(msg);
			break;
		}
		kfree(msg);
	}
}

static int nvme_mk_stop_notifier_fn(struct notifier_block *nb,
				    unsigned long action, void *data)
{
	struct mk_instance *stopped = data;
	struct nvme_mk_ctrl_msg_work *m, *mtmp;
	struct nvme_mk_tctrl *tctrl, *tmp;
	LIST_HEAD(reap);
	unsigned long flags;

	spin_lock_irqsave(&nvme_mk_ctrl_msg_lock, flags);
	list_for_each_entry_safe(m, mtmp, &nvme_mk_ctrl_msg_queue, node) {
		if (m->from == stopped) {
			list_del(&m->node);
			kfree(m);
		}
	}
	spin_unlock_irqrestore(&nvme_mk_ctrl_msg_lock, flags);
	flush_work(&nvme_mk_ctrl_work);

	mutex_lock(&nvme_mk_tctrls_mutex);
	list_for_each_entry_safe(tctrl, tmp, &nvme_mk_tctrls, list) {
		if (tctrl->peer == stopped)
			list_move_tail(&tctrl->list, &reap);
	}
	mutex_unlock(&nvme_mk_tctrls_mutex);

	list_for_each_entry_safe(tctrl, tmp, &reap, list) {
		list_del_init(&tctrl->list);
		nvme_mk_destroy_tctrl(tctrl);
	}
	return NOTIFY_OK;
}

static struct notifier_block nvme_mk_stop_nb = {
	.notifier_call = nvme_mk_stop_notifier_fn,
};

static int nvme_mk_add_port(struct nvmet_port *port)
{
	mutex_lock(&nvme_mk_ports_mutex);
	list_add_tail(&port->entry, &nvme_mk_ports);
	mutex_unlock(&nvme_mk_ports_mutex);
	return 0;
}

static void nvme_mk_remove_port(struct nvmet_port *port)
{
	struct nvme_mk_tctrl *tctrl, *tmp;
	LIST_HEAD(reap);

	mutex_lock(&nvme_mk_ports_mutex);
	list_del_init(&port->entry);
	mutex_unlock(&nvme_mk_ports_mutex);

	mutex_lock(&nvme_mk_tctrls_mutex);
	list_for_each_entry_safe(tctrl, tmp, &nvme_mk_tctrls, list) {
		if (tctrl->port == port)
			list_move_tail(&tctrl->list, &reap);
	}
	mutex_unlock(&nvme_mk_tctrls_mutex);

	list_for_each_entry_safe(tctrl, tmp, &reap, list) {
		struct nvme_mk_doorbell disc = {
			.token = cpu_to_le64(tctrl->host_ctrl_id),
		};

		if (tctrl->peer)
			mk_send_message_to(tctrl->peer, NVME_MK_MSG_TYPE,
					   MK_NVME_TARGET_DISC,
					   &disc, sizeof(disc));
		list_del_init(&tctrl->list);
		nvme_mk_destroy_tctrl(tctrl);
	}
}

static void nvme_mk_target_delete_ctrl(struct nvmet_ctrl *nctrl)
{
	struct nvme_mk_tctrl *tctrl;

	mutex_lock(&nvme_mk_tctrls_mutex);
	list_for_each_entry(tctrl, &nvme_mk_tctrls, list) {
		if (tctrl->nvmet_ctrl == nctrl && tctrl->peer) {
			struct nvme_mk_doorbell disc = {
				.token = cpu_to_le64(tctrl->host_ctrl_id),
			};

			mk_send_message_to(tctrl->peer, NVME_MK_MSG_TYPE,
					   MK_NVME_TARGET_DISC,
					   &disc, sizeof(disc));
		}
	}
	mutex_unlock(&nvme_mk_tctrls_mutex);
}

static u8 nvme_mk_get_mdts(const struct nvmet_ctrl *ctrl)
{
	return NVME_MK_MDTS;
}

static u16 nvme_mk_get_max_queue_size(const struct nvmet_ctrl *ctrl)
{
	return NVME_MK_MAX_IO_QDEPTH;
}

static void nvme_mk_disc_traddr(struct nvmet_req *req,
				struct nvmet_port *port, char *traddr)
{
	if (port->disc_addr.traddr[0])
		memcpy(traddr, port->disc_addr.traddr, NVMF_TRADDR_SIZE);
	else
		snprintf(traddr, NVMF_TRADDR_SIZE, "0");
}

static const struct nvmet_fabrics_ops nvme_mk_target_ops = {
	.owner			= THIS_MODULE,
	.type			= NVME_MK_TRTYPE,
	.msdbd			= 1,
	.add_port		= nvme_mk_add_port,
	.remove_port		= nvme_mk_remove_port,
	.queue_response		= nvme_mk_target_queue_response,
	.delete_ctrl		= nvme_mk_target_delete_ctrl,
	.disc_traddr		= nvme_mk_disc_traddr,
	.get_mdts		= nvme_mk_get_mdts,
	.get_max_queue_size	= nvme_mk_get_max_queue_size,
};

/* =========================================================================
 * Host/Initiator side (Child CID >= 1)
 * ========================================================================= */

struct nvme_mk_hctrl;
struct nvme_mk_hqueue;

struct nvme_mk_hiod {
	struct nvme_request	nvme_req;
	struct nvme_command	cmd;
	struct nvme_mk_hqueue	*hq;
	u32			data_len;
	u16			slot;
};

enum nvme_mk_hq_flags {
	NVME_MK_HQ_LIVE = 0,
};

struct nvme_mk_hqueue {
	struct nvme_mk_hctrl	*ctrl;
	u16			qid;
	u16			ring_size;
	u16			nr_slots;
	u16			pages_per_slot;
	u32			ring_pages;
	u32			total_pages;
	unsigned long		flags;

	void			*shm_base;
	struct nvme_mk_ring_hdr	*hdr;
	struct nvme_mk_sqe	*sqes;
	struct nvme_mk_cqe	*cqes;

	spinlock_t		sq_lock;
	u32			sq_tail;
	bool			uncommitted;

	spinlock_t		cq_lock;
	u32			cq_head;
	struct work_struct	cq_work;
	struct delayed_work	sq_kick_retry;
};

struct nvme_mk_hctrl {
	struct nvme_ctrl	ctrl;
	struct blk_mq_tag_set	admin_tag_set;
	struct blk_mq_tag_set	tag_set;
	struct list_head	list;

	u64			host_ctrl_id;
	u64			ctrl_token;
	u32			io_queues[HCTX_MAX_TYPES];
	struct nvme_mk_hqueue	*queues;
	u32			allocated_queues;

	struct delayed_work	reconnect_work;
	struct work_struct	err_work;
};

static LIST_HEAD(nvme_mk_hctrls);
static DEFINE_MUTEX(nvme_mk_hctrls_mutex);
static DEFINE_SPINLOCK(nvme_mk_hfast_lock);
static atomic64_t nvme_mk_hctrl_id_gen = ATOMIC64_INIT(1);

static inline struct nvme_mk_hctrl *to_mk_hctrl(struct nvme_ctrl *nctrl)
{
	return container_of(nctrl, struct nvme_mk_hctrl, ctrl);
}

static inline void *nvme_mk_slot_buf(struct nvme_mk_hqueue *hq, u16 slot)
{
	size_t off = ((size_t)hq->ring_pages +
		      (size_t)slot * hq->pages_per_slot) * PAGE_SIZE;

	return (u8 *)hq->shm_base + off;
}

static inline struct blk_mq_tags *nvme_mk_tagset(struct nvme_mk_hqueue *hq)
{
	if (hq->qid == 0)
		return hq->ctrl->admin_tag_set.tags[0];
	return hq->ctrl->tag_set.tags[hq->qid - 1];
}

static void nvme_mk_copy_to_slot(struct request *rq, void *dst, size_t len)
{
	struct req_iterator iter;
	struct bio_vec bvec;
	size_t rem = len;

	if (unlikely(rq->rq_flags & RQF_SPECIAL_PAYLOAD)) {
		size_t n = min_t(size_t, rq->special_vec.bv_len, len);

		memcpy(dst, bvec_virt(&rq->special_vec), n);
		return;
	}

	rq_for_each_segment(bvec, rq, iter) {
		size_t n = min_t(size_t, bvec.bv_len, rem);

		memcpy(dst, bvec_virt(&bvec), n);
		dst += n;
		rem -= n;
		if (!rem)
			break;
	}
}

static void nvme_mk_copy_from_slot(struct request *rq, const void *src, size_t len)
{
	struct req_iterator iter;
	struct bio_vec bvec;
	size_t rem = len;

	if (unlikely(rq->rq_flags & RQF_SPECIAL_PAYLOAD)) {
		size_t n = min_t(size_t, rq->special_vec.bv_len, len);

		memcpy(bvec_virt(&rq->special_vec), src, n);
		return;
	}

	rq_for_each_segment(bvec, rq, iter) {
		size_t n = min_t(size_t, bvec.bv_len, rem);

		memcpy(bvec_virt(&bvec), src, n);
		flush_dcache_page(bvec.bv_page);
		src += n;
		rem -= n;
		if (!rem)
			break;
	}
}

static void nvme_mk_ring_host_sq(struct nvme_mk_hqueue *hq)
{
	struct mk_instance *target = READ_ONCE(host_instance);
	struct nvme_mk_doorbell db = {
		.token = cpu_to_le64(hq->ctrl->ctrl_token),
		.qid = cpu_to_le16(hq->qid),
	};
	int ret;

	if (!target || !test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return;

	smp_mb();
	if (!READ_ONCE(hq->hdr->host_need_kick) ||
	    xchg(&hq->hdr->host_need_kick, 0) != 1)
		return;

	ret = mk_send_message_to(target, NVME_MK_MSG_TYPE, MK_NVME_DB_SQ,
				 &db, sizeof(db));
	if (ret == -ENOSPC && test_bit(NVME_MK_HQ_LIVE, &hq->flags)) {
		WRITE_ONCE(hq->hdr->host_need_kick, 1);
		mod_delayed_work(nvme_mk_wq, &hq->sq_kick_retry, 1);
	}
}

static void nvme_mk_sq_kick_retry_fn(struct work_struct *work)
{
	struct nvme_mk_hqueue *hq =
		container_of(to_delayed_work(work), struct nvme_mk_hqueue,
			     sq_kick_retry);

	nvme_mk_ring_host_sq(hq);
}

static int nvme_mk_process_cq(struct nvme_mk_hqueue *hq)
{
	struct nvme_mk_ring_hdr *hdr = hq->hdr;
	u32 mask = hq->ring_size - 1;
	unsigned long flags;
	int completed = 0;

	if (!hdr)
		return 0;

	spin_lock_irqsave(&hq->cq_lock, flags);
	while (test_bit(NVME_MK_HQ_LIVE, &hq->flags)) {
		u32 tail = smp_load_acquire(&hdr->cq_tail);
		struct nvme_completion cqe;
		struct request *rq;
		struct nvme_mk_hiod *iod;

		if (hq->cq_head == tail)
			break;

		memcpy(&cqe, &hq->cqes[hq->cq_head & mask].cqe, sizeof(cqe));
		hq->cq_head++;
		WRITE_ONCE(hdr->cq_head, hq->cq_head);

		if (unlikely(nvme_is_aen_req(hq->qid, cqe.command_id))) {
			nvme_complete_async_event(&hq->ctrl->ctrl, cqe.status,
						  &cqe.result);
			completed++;
			continue;
		}

		rq = nvme_find_rq(nvme_mk_tagset(hq), cqe.command_id);
		if (unlikely(!rq || !blk_mq_request_started(rq))) {
			dev_err_ratelimited(hq->ctrl->ctrl.device,
					    "invalid cqe cid %#x on qid %u\n",
					    cqe.command_id, hq->qid);
			continue;
		}

		iod = blk_mq_rq_to_pdu(rq);
		if (iod->data_len && !nvme_is_write(&iod->cmd) &&
		    likely((le16_to_cpu(cqe.status) >> 1) == NVME_SC_SUCCESS))
			nvme_mk_copy_from_slot(rq,
					       nvme_mk_slot_buf(hq, iod->slot),
					       iod->data_len);

		if (!nvme_try_complete_req(rq, cqe.status, cqe.result))
			nvme_complete_rq(rq);
		completed++;
	}
	spin_unlock_irqrestore(&hq->cq_lock, flags);
	return completed;
}

static void nvme_mk_host_cq_work(struct work_struct *work)
{
	struct nvme_mk_hqueue *hq =
		container_of(work, struct nvme_mk_hqueue, cq_work);
	struct nvme_mk_ring_hdr *hdr = hq->hdr;

	if (!hdr || !test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return;

	for (;;) {
		WRITE_ONCE(hdr->child_need_kick, 0);
		nvme_mk_process_cq(hq);
		if (!test_bit(NVME_MK_HQ_LIVE, &hq->flags))
			break;
		WRITE_ONCE(hdr->child_need_kick, 1);
		smp_mb();
		if (READ_ONCE(hq->cq_head) == smp_load_acquire(&hdr->cq_tail))
			break;
	}
}

static void nvme_mk_complete_rq(struct request *rq)
{
	nvme_complete_rq(rq);
}

static void nvme_mk_commit_rqs(struct blk_mq_hw_ctx *hctx)
{
	struct nvme_mk_hqueue *hq = hctx->driver_data;
	unsigned long flags;
	bool kick = false;

	if (!hq || !test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return;

	spin_lock_irqsave(&hq->sq_lock, flags);
	if (hq->uncommitted) {
		hq->uncommitted = false;
		kick = true;
	}
	spin_unlock_irqrestore(&hq->sq_lock, flags);

	if (kick)
		nvme_mk_ring_host_sq(hq);
}

static blk_status_t nvme_mk_queue_rq(struct blk_mq_hw_ctx *hctx,
				     const struct blk_mq_queue_data *bd)
{
	struct nvme_ns *ns = hctx->queue->queuedata;
	struct nvme_mk_hqueue *hq = hctx->driver_data;
	struct request *rq = bd->rq;
	struct nvme_mk_hiod *iod = blk_mq_rq_to_pdu(rq);
	bool queue_ready = test_bit(NVME_MK_HQ_LIVE, &hq->flags);
	unsigned long flags;
	u32 data_len, tail, mask;
	blk_status_t ret;

	if (!nvme_check_ready(&hq->ctrl->ctrl, rq, queue_ready))
		return nvme_fail_nonready_command(&hq->ctrl->ctrl, rq);

	ret = nvme_setup_cmd(ns, rq);
	if (ret)
		return ret;

	data_len = blk_rq_nr_phys_segments(rq) ? blk_rq_payload_bytes(rq) : 0;
	if (unlikely((u16)rq->tag >= hq->nr_slots ||
		     data_len > (u32)hq->pages_per_slot * PAGE_SIZE)) {
		nvme_cleanup_cmd(rq);
		return BLK_STS_IOERR;
	}

	iod->slot = (u16)rq->tag;
	iod->data_len = data_len;

	if (data_len && nvme_is_write(&iod->cmd))
		nvme_mk_copy_to_slot(rq, nvme_mk_slot_buf(hq, iod->slot),
				     data_len);

	nvme_start_request(rq);

	mask = hq->ring_size - 1;
	spin_lock_irqsave(&hq->sq_lock, flags);
	tail = hq->sq_tail;
	if (unlikely((u32)(tail - READ_ONCE(hq->hdr->sq_head)) >= hq->ring_size - 1)) {
		spin_unlock_irqrestore(&hq->sq_lock, flags);
		nvme_cleanup_cmd(rq);
		return BLK_STS_RESOURCE;
	}
	hq->sqes[tail & mask].cmd = iod->cmd;
	hq->sqes[tail & mask].data_len = cpu_to_le32(data_len);
	hq->sqes[tail & mask].slot = cpu_to_le16(iod->slot);
	hq->sqes[tail & mask].flags = 0;
	smp_store_release(&hq->hdr->sq_tail, tail + 1);
	hq->sq_tail = tail + 1;
	hq->uncommitted = !bd->last;
	spin_unlock_irqrestore(&hq->sq_lock, flags);

	if (bd->last)
		nvme_mk_ring_host_sq(hq);

	return BLK_STS_OK;
}

static int nvme_mk_poll(struct blk_mq_hw_ctx *hctx, struct io_comp_batch *iob)
{
	struct nvme_mk_hqueue *hq = hctx->driver_data;

	if (!hq || !test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return 0;
	return nvme_mk_process_cq(hq);
}

static void nvme_mk_submit_async_event(struct nvme_ctrl *arg)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(arg);
	struct nvme_mk_hqueue *hq = &ctrl->queues[0];
	struct nvme_command cmd = { 0 };
	unsigned long flags;
	u32 tail, mask;

	if (!test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return;

	cmd.common.opcode = nvme_admin_async_event;
	cmd.common.command_id = NVME_AQ_BLK_MQ_DEPTH;
	cmd.common.flags |= NVME_CMD_SGL_METABUF;

	mask = hq->ring_size - 1;
	spin_lock_irqsave(&hq->sq_lock, flags);
	tail = hq->sq_tail;
	if ((u32)(tail - READ_ONCE(hq->hdr->sq_head)) < hq->ring_size - 1) {
		hq->sqes[tail & mask].cmd = cmd;
		hq->sqes[tail & mask].data_len = 0;
		hq->sqes[tail & mask].slot = cpu_to_le16(NVME_AQ_BLK_MQ_DEPTH);
		hq->sqes[tail & mask].flags = 0;
		smp_store_release(&hq->hdr->sq_tail, tail + 1);
		hq->sq_tail = tail + 1;
		hq->uncommitted = false;
	}
	spin_unlock_irqrestore(&hq->sq_lock, flags);

	nvme_mk_ring_host_sq(hq);
}

static enum blk_eh_timer_return nvme_mk_timeout(struct request *rq)
{
	struct nvme_mk_hiod *iod = blk_mq_rq_to_pdu(rq);
	struct nvme_mk_hqueue *hq = iod->hq;
	struct nvme_ctrl *nctrl = &hq->ctrl->ctrl;

	/* Drain any pending completions before declaring timeout */
	nvme_mk_process_cq(hq);
	if (blk_mq_request_completed(rq))
		return BLK_EH_DONE;

	dev_warn(nctrl->device,
		 "I/O tag %d (%04x) qid %u timeout, scheduling controller recovery\n",
		 rq->tag, nvme_cid(rq), hq->qid);

	if (nvme_ctrl_state(nctrl) != NVME_CTRL_LIVE) {
		nvmf_complete_timed_out_request(rq);
		return BLK_EH_DONE;
	}

	nvme_change_ctrl_state(nctrl, NVME_CTRL_RESETTING);
	queue_work(nvme_reset_wq, &hq->ctrl->err_work);
	return BLK_EH_RESET_TIMER;
}

static int nvme_mk_init_request(struct blk_mq_tag_set *set,
				struct request *rq, unsigned int hctx_idx,
				unsigned int numa_node)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(set->driver_data);
	struct nvme_mk_hiod *iod = blk_mq_rq_to_pdu(rq);
	unsigned int qid = (set == &ctrl->tag_set) ? hctx_idx + 1 : 0;

	nvme_req(rq)->ctrl = &ctrl->ctrl;
	nvme_req(rq)->cmd = &iod->cmd;
	iod->hq = &ctrl->queues[qid];
	return 0;
}

static struct lock_class_key nvme_mk_hctx_fq_lock_key;

static int nvme_mk_init_hctx(struct blk_mq_hw_ctx *hctx, void *data,
			     unsigned int hctx_idx)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(data);

	blk_mq_hctx_set_fq_lock_class(hctx, &nvme_mk_hctx_fq_lock_key);
	hctx->driver_data = &ctrl->queues[hctx_idx + 1];
	return 0;
}

static int nvme_mk_init_admin_hctx(struct blk_mq_hw_ctx *hctx, void *data,
				   unsigned int hctx_idx)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(data);

	hctx->driver_data = &ctrl->queues[0];
	return 0;
}

static void nvme_mk_map_queues(struct blk_mq_tag_set *set)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(set->driver_data);

	nvmf_map_queues(set, &ctrl->ctrl, ctrl->io_queues);
}

static const struct blk_mq_ops nvme_mk_mq_ops = {
	.queue_rq	= nvme_mk_queue_rq,
	.commit_rqs	= nvme_mk_commit_rqs,
	.complete	= nvme_mk_complete_rq,
	.init_request	= nvme_mk_init_request,
	.init_hctx	= nvme_mk_init_hctx,
	.timeout	= nvme_mk_timeout,
	.map_queues	= nvme_mk_map_queues,
	.poll		= nvme_mk_poll,
};

static const struct blk_mq_ops nvme_mk_admin_mq_ops = {
	.queue_rq	= nvme_mk_queue_rq,
	.commit_rqs	= nvme_mk_commit_rqs,
	.complete	= nvme_mk_complete_rq,
	.init_request	= nvme_mk_init_request,
	.init_hctx	= nvme_mk_init_admin_hctx,
	.timeout	= nvme_mk_timeout,
};

static int nvme_mk_map_shared_queue(struct nvme_mk_hqueue *hq, u64 root_dir_pfn,
				    u32 total_pages)
{
	unsigned long *pfns;
	u64 *root_va;
	u32 nr_leaf = DIV_ROUND_UP(total_pages, NVME_MK_PFNS_PER_PAGE);
	u32 i;
	int ret = 0;

	if (!total_pages || nr_leaf > NVME_MK_PFNS_PER_PAGE)
		return -EINVAL;

	pfns = kvcalloc(total_pages, sizeof(*pfns), GFP_KERNEL);
	if (!pfns)
		return -ENOMEM;

	root_va = memremap(PFN_PHYS(root_dir_pfn), PAGE_SIZE, MEMREMAP_WB);
	if (!root_va) {
		kvfree(pfns);
		return -ENOMEM;
	}

	for (i = 0; i < nr_leaf; i++) {
		u64 leaf_pfn = READ_ONCE(root_va[i]);
		u64 *leaf_va;
		u32 j, base = i * NVME_MK_PFNS_PER_PAGE;
		u32 cnt = min_t(u32, NVME_MK_PFNS_PER_PAGE, total_pages - base);

		leaf_va = memremap(PFN_PHYS(leaf_pfn), PAGE_SIZE, MEMREMAP_WB);
		if (!leaf_va) {
			ret = -ENOMEM;
			goto out_unmap_root;
		}
		for (j = 0; j < cnt; j++)
			pfns[base + j] = (unsigned long)READ_ONCE(leaf_va[j]);
		memunmap(leaf_va);
	}

	hq->shm_base = vmap_pfn(pfns, total_pages, PAGE_KERNEL);
	if (!hq->shm_base)
		ret = -ENOMEM;

out_unmap_root:
	memunmap(root_va);
	kvfree(pfns);
	return ret;
}

static int nvme_mk_alloc_hqueue(struct nvme_mk_hctrl *ctrl, u16 qid, u16 qdepth)
{
	struct nvme_mk_hqueue *hq = &ctrl->queues[qid];
	struct nvme_mk_q_create_req req = { 0 };
	struct nvme_mk_q_create_rsp rsp = { 0 };
	u64 seq = atomic64_inc_return(&nvme_mk_seq_gen);
	int ret;

	hq->ctrl = ctrl;
	hq->qid = qid;
	hq->sq_tail = 0;
	hq->cq_head = 0;
	hq->uncommitted = false;

	req.req_seq = cpu_to_le64(seq);
	req.ctrl_token = cpu_to_le64(qid == 0 ? 0 : ctrl->ctrl_token);
	req.host_ctrl_id = cpu_to_le64(ctrl->host_ctrl_id);
	req.qid = cpu_to_le16(qid);
	req.qdepth = cpu_to_le16(qdepth);
	if (ctrl->ctrl.opts->traddr)
		strscpy(req.traddr, ctrl->ctrl.opts->traddr, sizeof(req.traddr));
	if (ctrl->ctrl.opts->trsvcid)
		strscpy(req.trsvcid, ctrl->ctrl.opts->trsvcid,
			sizeof(req.trsvcid));

	ret = nvme_mk_call_host(MK_NVME_Q_CREATE_REQ, &req, sizeof(req),
				seq, &rsp, sizeof(rsp));
	if (ret)
		return ret;

	ret = (s32)le32_to_cpu(rsp.status);
	if (ret)
		return ret;

	hq->ring_size = le16_to_cpu(rsp.ring_size);
	hq->nr_slots = le16_to_cpu(rsp.nr_slots);
	hq->pages_per_slot = le16_to_cpu(rsp.pages_per_slot);
	hq->ring_pages = le32_to_cpu(rsp.ring_pages);
	hq->total_pages = le32_to_cpu(rsp.total_pages);

	if (!is_power_of_2(hq->ring_size) || !hq->nr_slots || !hq->pages_per_slot)
		return -EINVAL;

	ret = nvme_mk_map_shared_queue(hq, le64_to_cpu(rsp.root_dir_pfn),
				       hq->total_pages);
	if (ret) {
		if (qid == 0) {
			struct nvme_mk_ctrl_free_req freq = {
				.req_seq = cpu_to_le64(atomic64_inc_return(&nvme_mk_seq_gen)),
				.ctrl_token = rsp.ctrl_token,
			};
			struct nvme_mk_ctrl_free_rsp frsp;

			nvme_mk_call_host(MK_NVME_CTRL_FREE_REQ, &freq,
					  sizeof(freq),
					  le64_to_cpu(freq.req_seq),
					  &frsp, sizeof(frsp));
		}
		return ret;
	}

	hq->hdr = hq->shm_base;
	if (READ_ONCE(hq->hdr->magic) != NVME_MK_MAGIC ||
	    READ_ONCE(hq->hdr->version) != NVME_MK_VERSION) {
		vunmap(hq->shm_base);
		hq->shm_base = NULL;
		hq->hdr = NULL;
		return -EPROTO;
	}

	hq->sqes = nvme_mk_sq_array(hq->shm_base);
	hq->cqes = nvme_mk_cq_array(hq->shm_base, hq->ring_size);
	if (qid == 0)
		ctrl->ctrl_token = le64_to_cpu(rsp.ctrl_token);

	set_bit(NVME_MK_HQ_LIVE, &hq->flags);
	return 0;
}

static void nvme_mk_stop_hqueue(struct nvme_mk_hqueue *hq)
{
	if (!hq->shm_base && !test_bit(NVME_MK_HQ_LIVE, &hq->flags))
		return;
	clear_bit(NVME_MK_HQ_LIVE, &hq->flags);
	cancel_delayed_work_sync(&hq->sq_kick_retry);
	cancel_work_sync(&hq->cq_work);
	if (hq->shm_base) {
		vunmap(hq->shm_base);
		hq->shm_base = NULL;
		hq->hdr = NULL;
		hq->sqes = NULL;
		hq->cqes = NULL;
	}
}

static void nvme_mk_release_remote_ctrl(struct nvme_mk_hctrl *ctrl)
{
	struct nvme_mk_ctrl_free_req req;
	struct nvme_mk_ctrl_free_rsp rsp;
	u64 seq;

	if (!ctrl->ctrl_token)
		return;
	seq = atomic64_inc_return(&nvme_mk_seq_gen);
	req.req_seq = cpu_to_le64(seq);
	req.ctrl_token = cpu_to_le64(ctrl->ctrl_token);
	nvme_mk_call_host(MK_NVME_CTRL_FREE_REQ, &req, sizeof(req),
			  seq, &rsp, sizeof(rsp));
	ctrl->ctrl_token = 0;
}

static void nvme_mk_destroy_admin_queue(struct nvme_mk_hctrl *ctrl, bool remove)
{
	nvme_mk_stop_hqueue(&ctrl->queues[0]);
	if (remove) {
		nvme_unquiesce_admin_queue(&ctrl->ctrl);
		nvme_remove_admin_tag_set(&ctrl->ctrl);
	}
}

static void nvme_mk_destroy_io_queues(struct nvme_mk_hctrl *ctrl, bool remove)
{
	int i;

	for (i = 1; i < ctrl->ctrl.queue_count; i++)
		nvme_mk_stop_hqueue(&ctrl->queues[i]);
	ctrl->ctrl.queue_count = 1;
	if (remove) {
		nvme_unquiesce_io_queues(&ctrl->ctrl);
		nvme_remove_io_tag_set(&ctrl->ctrl);
	}
}

static int nvme_mk_configure_admin_queue(struct nvme_mk_hctrl *ctrl, bool new)
{
	int error;

	error = nvme_mk_alloc_hqueue(ctrl, 0, NVME_AQ_DEPTH);
	if (error)
		return error;
	ctrl->ctrl.queue_count = 1;

	if (new) {
		error = nvme_alloc_admin_tag_set(&ctrl->ctrl,
						 &ctrl->admin_tag_set,
						 &nvme_mk_admin_mq_ops,
						 sizeof(struct nvme_mk_hiod));
		if (error)
			goto out_free_hq;
	}

	clear_bit(NVME_CTRL_ADMIN_Q_STOPPED, &ctrl->ctrl.flags);

	error = nvmf_connect_admin_queue(&ctrl->ctrl);
	if (error)
		goto out_cleanup_tagset;

	error = nvme_enable_ctrl(&ctrl->ctrl);
	if (error)
		goto out_cleanup_tagset;

	nvme_unquiesce_admin_queue(&ctrl->ctrl);

	error = nvme_init_ctrl_finish(&ctrl->ctrl, false);
	if (error)
		goto out_quiesce;

	return 0;

out_quiesce:
	nvme_quiesce_admin_queue(&ctrl->ctrl);
	blk_sync_queue(ctrl->ctrl.admin_q);
out_cleanup_tagset:
	if (new)
		nvme_remove_admin_tag_set(&ctrl->ctrl);
out_free_hq:
	nvme_mk_stop_hqueue(&ctrl->queues[0]);
	nvme_mk_release_remote_ctrl(ctrl);
	return error;
}

static int nvme_mk_alloc_io_queues(struct nvme_mk_hctrl *ctrl)
{
	struct nvmf_ctrl_options *opts = ctrl->ctrl.opts;
	unsigned int nr_io_queues;
	int i, ret;

	nr_io_queues = nvmf_nr_io_queues(opts);
	ret = nvme_set_queue_count(&ctrl->ctrl, &nr_io_queues);
	if (ret)
		return ret;
	if (!nr_io_queues)
		return 0;

	ctrl->ctrl.queue_count = nr_io_queues + 1;
	nvmf_set_io_queues(opts, nr_io_queues, ctrl->io_queues);

	for (i = 1; i <= nr_io_queues; i++) {
		ret = nvme_mk_alloc_hqueue(ctrl, i, ctrl->ctrl.sqsize + 1);
		if (ret) {
			while (--i >= 1)
				nvme_mk_stop_hqueue(&ctrl->queues[i]);
			ctrl->ctrl.queue_count = 1;
			return ret;
		}
	}
	return 0;
}

static int nvme_mk_connect_io_queues(struct nvme_mk_hctrl *ctrl, bool new)
{
	int i, ret;

	if (ctrl->ctrl.queue_count <= 1)
		return 0;

	if (new) {
		ret = nvme_alloc_io_tag_set(&ctrl->ctrl, &ctrl->tag_set,
					    &nvme_mk_mq_ops,
					    ctrl->ctrl.opts->nr_poll_queues ?
					    HCTX_MAX_TYPES : 2,
					    sizeof(struct nvme_mk_hiod));
		if (ret)
			return ret;
	}

	for (i = 1; i < ctrl->ctrl.queue_count; i++) {
		ret = nvmf_connect_io_queue(&ctrl->ctrl, i);
		if (ret) {
			if (new)
				nvme_remove_io_tag_set(&ctrl->ctrl);
			return ret;
		}
	}
	if (!new) {
		blk_mq_update_nr_hw_queues(&ctrl->tag_set,
					   ctrl->ctrl.queue_count - 1);
		nvme_unquiesce_io_queues(&ctrl->ctrl);
	}
	return 0;
}

static int nvme_mk_setup_ctrl(struct nvme_mk_hctrl *ctrl, bool new)
{
	struct nvmf_ctrl_options *opts = ctrl->ctrl.opts;
	int ret;

	ret = nvme_mk_configure_admin_queue(ctrl, new);
	if (ret)
		return ret;

	if (ctrl->ctrl.icdoff) {
		ret = -EOPNOTSUPP;
		goto destroy_admin;
	}

	if (opts->queue_size > ctrl->ctrl.maxcmd)
		opts->queue_size = ctrl->ctrl.maxcmd;
	ctrl->ctrl.sqsize = opts->queue_size - 1;

	if (nvmf_nr_io_queues(opts)) {
		ret = nvme_mk_alloc_io_queues(ctrl);
		if (ret)
			goto destroy_admin;
		ret = nvme_mk_connect_io_queues(ctrl, new);
		if (ret)
			goto destroy_io;
	}

	if (!nvme_change_ctrl_state(&ctrl->ctrl, NVME_CTRL_LIVE)) {
		WARN_ON_ONCE(1);
		ret = -EINVAL;
		goto destroy_io;
	}

	nvme_start_ctrl(&ctrl->ctrl);
	return 0;

destroy_io:
	if (ctrl->ctrl.queue_count > 1) {
		nvme_quiesce_io_queues(&ctrl->ctrl);
		nvme_sync_io_queues(&ctrl->ctrl);
		nvme_cancel_tagset(&ctrl->ctrl);
		nvme_mk_destroy_io_queues(ctrl, new);
	}
destroy_admin:
	nvme_stop_keep_alive(&ctrl->ctrl);
	nvme_quiesce_admin_queue(&ctrl->ctrl);
	blk_sync_queue(ctrl->ctrl.admin_q);
	nvme_cancel_admin_tagset(&ctrl->ctrl);
	nvme_mk_destroy_admin_queue(ctrl, new);
	nvme_mk_release_remote_ctrl(ctrl);
	return ret;
}

static void nvme_mk_teardown_ctrl(struct nvme_mk_hctrl *ctrl, bool remove)
{
	if (ctrl->ctrl.queue_count > 1) {
		nvme_quiesce_io_queues(&ctrl->ctrl);
		nvme_sync_io_queues(&ctrl->ctrl);
		nvme_cancel_tagset(&ctrl->ctrl);
		nvme_mk_destroy_io_queues(ctrl, remove);
	}

	nvme_quiesce_admin_queue(&ctrl->ctrl);
	blk_sync_queue(ctrl->ctrl.admin_q);
	nvme_cancel_admin_tagset(&ctrl->ctrl);
	nvme_mk_destroy_admin_queue(ctrl, remove);
	nvme_mk_release_remote_ctrl(ctrl);
}

static void nvme_mk_reconnect_or_remove(struct nvme_mk_hctrl *ctrl, int status)
{
	enum nvme_ctrl_state state = nvme_ctrl_state(&ctrl->ctrl);

	if (state != NVME_CTRL_CONNECTING) {
		WARN_ON_ONCE(state != NVME_CTRL_DELETING &&
			     state != NVME_CTRL_DELETING_NOIO);
		return;
	}

	if (nvmf_should_reconnect(&ctrl->ctrl, status)) {
		dev_info(ctrl->ctrl.device,
			 "Reconnecting in %d sec...\n",
			 ctrl->ctrl.opts->reconnect_delay);
		queue_delayed_work(nvme_wq, &ctrl->reconnect_work,
				   ctrl->ctrl.opts->reconnect_delay * HZ);
	} else {
		dev_info(ctrl->ctrl.device, "Removing controller...\n");
		nvme_delete_ctrl(&ctrl->ctrl);
	}
}

static void nvme_mk_reconnect_work_fn(struct work_struct *work)
{
	struct nvme_mk_hctrl *ctrl =
		container_of(to_delayed_work(work), struct nvme_mk_hctrl,
			     reconnect_work);
	int ret;

	++ctrl->ctrl.nr_reconnects;
	ret = nvme_mk_setup_ctrl(ctrl, false);
	if (ret) {
		dev_info(ctrl->ctrl.device,
			 "Failed reconnect attempt %d/%d (%d)\n",
			 ctrl->ctrl.nr_reconnects,
			 ctrl->ctrl.opts->max_reconnects, ret);
		nvme_mk_reconnect_or_remove(ctrl, ret);
	}
}

static void nvme_mk_error_recovery_work(struct work_struct *work)
{
	struct nvme_mk_hctrl *ctrl =
		container_of(work, struct nvme_mk_hctrl, err_work);

	nvme_stop_keep_alive(&ctrl->ctrl);
	flush_work(&ctrl->ctrl.async_event_work);
	nvme_mk_teardown_ctrl(ctrl, false);
	nvme_unquiesce_admin_queue(&ctrl->ctrl);

	if (!nvme_change_ctrl_state(&ctrl->ctrl, NVME_CTRL_CONNECTING)) {
		enum nvme_ctrl_state state = nvme_ctrl_state(&ctrl->ctrl);

		WARN_ON_ONCE(state != NVME_CTRL_DELETING &&
			     state != NVME_CTRL_DELETING_NOIO);
		return;
	}

	nvme_mk_reconnect_or_remove(ctrl, 0);
}

static void nvme_mk_reset_ctrl_work(struct work_struct *work)
{
	struct nvme_mk_hctrl *ctrl =
		container_of(work, struct nvme_mk_hctrl, ctrl.reset_work);
	int ret;

	nvme_stop_ctrl(&ctrl->ctrl);
	nvme_mk_teardown_ctrl(ctrl, false);

	if (!nvme_change_ctrl_state(&ctrl->ctrl, NVME_CTRL_CONNECTING)) {
		enum nvme_ctrl_state state = nvme_ctrl_state(&ctrl->ctrl);

		WARN_ON_ONCE(state != NVME_CTRL_DELETING &&
			     state != NVME_CTRL_DELETING_NOIO);
		return;
	}

	ret = nvme_mk_setup_ctrl(ctrl, false);
	if (ret)
		nvme_mk_reconnect_or_remove(ctrl, ret);
}

static void nvme_mk_stop_ctrl(struct nvme_ctrl *nctrl)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(nctrl);

	flush_work(&ctrl->err_work);
	cancel_delayed_work_sync(&ctrl->reconnect_work);
}

static void nvme_mk_delete_ctrl_host(struct nvme_ctrl *nctrl)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(nctrl);

	nvme_mk_teardown_ctrl(ctrl, true);
}

static void nvme_mk_free_ctrl(struct nvme_ctrl *nctrl)
{
	struct nvme_mk_hctrl *ctrl = to_mk_hctrl(nctrl);
	unsigned long flags;

	if (!list_empty(&ctrl->list)) {
		mutex_lock(&nvme_mk_hctrls_mutex);
		spin_lock_irqsave(&nvme_mk_hfast_lock, flags);
		list_del_init(&ctrl->list);
		spin_unlock_irqrestore(&nvme_mk_hfast_lock, flags);
		mutex_unlock(&nvme_mk_hctrls_mutex);
	}

	kfree(ctrl->queues);
	nvmf_free_options(nctrl->opts);
	kfree(ctrl);
}

static const struct nvme_ctrl_ops nvme_mk_ctrl_ops = {
	.name			= NVME_MK_TRNAME,
	.module			= THIS_MODULE,
	.flags			= NVME_F_FABRICS,
	.reg_read32		= nvmf_reg_read32,
	.reg_read64		= nvmf_reg_read64,
	.reg_write32		= nvmf_reg_write32,
	.free_ctrl		= nvme_mk_free_ctrl,
	.submit_async_event	= nvme_mk_submit_async_event,
	.delete_ctrl		= nvme_mk_delete_ctrl_host,
	.stop_ctrl		= nvme_mk_stop_ctrl,
	.get_address		= nvmf_get_address,
	.get_virt_boundary	= nvmf_get_virt_boundary,
};

static struct nvme_ctrl *nvme_mk_create_ctrl(struct device *dev,
					     struct nvmf_ctrl_options *opts)
{
	struct nvme_mk_hctrl *ctrl;
	unsigned long flags;
	u32 max_queues;
	int ret;

	if (!READ_ONCE(host_instance)) {
		pr_err("initiator requires a spawned multikernel instance\n");
		return ERR_PTR(-ENODEV);
	}

	if (opts->queue_size > NVME_MK_MAX_IO_QDEPTH)
		opts->queue_size = NVME_MK_MAX_IO_QDEPTH;

	ctrl = kzalloc(sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&ctrl->list);
	ctrl->ctrl.opts = opts;
	ctrl->ctrl.queue_count = 1;
	ctrl->ctrl.sqsize = opts->queue_size - 1;
	ctrl->ctrl.kato = opts->kato;
	ctrl->host_ctrl_id = atomic64_inc_return(&nvme_mk_hctrl_id_gen);

	INIT_DELAYED_WORK(&ctrl->reconnect_work, nvme_mk_reconnect_work_fn);
	INIT_WORK(&ctrl->err_work, nvme_mk_error_recovery_work);
	INIT_WORK(&ctrl->ctrl.reset_work, nvme_mk_reset_ctrl_work);

	if (!(opts->mask & NVMF_OPT_TRSVCID)) {
		opts->trsvcid = kstrdup("0", GFP_KERNEL);
		if (!opts->trsvcid) {
			kfree(ctrl);
			return ERR_PTR(-ENOMEM);
		}
		opts->mask |= NVMF_OPT_TRSVCID;
	}

	max_queues = nvmf_nr_io_queues(opts) + 1;
	ctrl->queues = kcalloc(max_queues, sizeof(*ctrl->queues), GFP_KERNEL);
	if (!ctrl->queues) {
		kfree(ctrl);
		return ERR_PTR(-ENOMEM);
	}
	ctrl->allocated_queues = max_queues;
	for (u32 q = 0; q < max_queues; q++) {
		ctrl->queues[q].ctrl = ctrl;
		ctrl->queues[q].qid = q;
		spin_lock_init(&ctrl->queues[q].sq_lock);
		spin_lock_init(&ctrl->queues[q].cq_lock);
		INIT_WORK(&ctrl->queues[q].cq_work, nvme_mk_host_cq_work);
		INIT_DELAYED_WORK(&ctrl->queues[q].sq_kick_retry,
				  nvme_mk_sq_kick_retry_fn);
	}

	ret = nvme_init_ctrl(&ctrl->ctrl, dev, &nvme_mk_ctrl_ops, 0);
	if (ret) {
		kfree(ctrl->queues);
		kfree(ctrl);
		return ERR_PTR(ret);
	}

	if (!nvme_change_ctrl_state(&ctrl->ctrl, NVME_CTRL_CONNECTING)) {
		WARN_ON_ONCE(1);
		ret = -EINTR;
		goto out_uninit;
	}

	mutex_lock(&nvme_mk_hctrls_mutex);
	spin_lock_irqsave(&nvme_mk_hfast_lock, flags);
	list_add_tail(&ctrl->list, &nvme_mk_hctrls);
	spin_unlock_irqrestore(&nvme_mk_hfast_lock, flags);
	mutex_unlock(&nvme_mk_hctrls_mutex);

	ret = nvme_add_ctrl(&ctrl->ctrl);
	if (ret)
		goto out_unlist;

	ret = nvme_mk_setup_ctrl(ctrl, true);
	if (ret)
		goto out_uninit_added;

	dev_info(ctrl->ctrl.device, "new multikernel shared-mem ctrl \"%s\"\n",
		 nvmf_ctrl_subsysnqn(&ctrl->ctrl));
	return &ctrl->ctrl;

out_uninit_added:
	nvme_uninit_ctrl(&ctrl->ctrl);
	nvme_put_ctrl(&ctrl->ctrl);
	if (ret > 0)
		ret = -EIO;
	return ERR_PTR(ret);

out_unlist:
	mutex_lock(&nvme_mk_hctrls_mutex);
	spin_lock_irqsave(&nvme_mk_hfast_lock, flags);
	list_del_init(&ctrl->list);
	spin_unlock_irqrestore(&nvme_mk_hfast_lock, flags);
	mutex_unlock(&nvme_mk_hctrls_mutex);
out_uninit:
	nvme_uninit_ctrl(&ctrl->ctrl);
	nvme_put_ctrl(&ctrl->ctrl);
	return ERR_PTR(ret);
}

static struct nvmf_transport_ops nvme_mk_host_transport = {
	.name		= NVME_MK_TRNAME,
	.module		= THIS_MODULE,
	.required_opts	= 0,
	.allowed_opts	= NVMF_OPT_TRADDR | NVMF_OPT_TRSVCID |
			  NVMF_OPT_RECONNECT_DELAY | NVMF_OPT_CTRL_LOSS_TMO |
			  NVMF_OPT_QUEUE_SIZE | NVMF_OPT_NR_IO_QUEUES |
			  NVMF_OPT_NR_WRITE_QUEUES | NVMF_OPT_NR_POLL_QUEUES |
			  NVMF_OPT_DUP_CONNECT | NVMF_OPT_KATO |
			  NVMF_OPT_HOST_TRADDR | NVMF_OPT_FAIL_FAST_TMO,
	.create_ctrl	= nvme_mk_create_ctrl,
};

/* =========================================================================
 * Hardirq Multikernel IPI message dispatcher (both Host and Child)
 * ========================================================================= */

static void nvme_mk_msg_handler(struct mk_instance *from, u32 msg_type,
				u32 subtype, void *payload, u32 len, void *ctx)
{
	if (msg_type != NVME_MK_MSG_TYPE || !payload)
		return;

	switch (subtype) {
	case MK_NVME_DB_SQ: {
		const struct nvme_mk_doorbell *db = payload;
		struct nvme_mk_tctrl *tctrl;
		u64 token;
		u16 qid;

		if (len < sizeof(*db))
			return;
		token = le64_to_cpu(db->token);
		qid = le16_to_cpu(db->qid);
		if (qid >= NVMET_NR_QUEUES)
			return;

		spin_lock(&nvme_mk_fast_lock);
		list_for_each_entry(tctrl, &nvme_mk_tctrls, list) {
			struct nvme_mk_tqueue *tq;

			if (tctrl->token != token || tctrl->peer != from)
				continue;
			tq = tctrl->queues[qid];
			if (tq && !READ_ONCE(tq->dead))
				queue_work(nvme_mk_wq, &tq->sq_work);
			break;
		}
		spin_unlock(&nvme_mk_fast_lock);
		return;
	}

	case MK_NVME_DB_CQ: {
		const struct nvme_mk_doorbell *db = payload;
		struct nvme_mk_hctrl *hctrl;
		u64 hcid;
		u16 qid;

		if (len < sizeof(*db) || from != READ_ONCE(host_instance))
			return;
		hcid = le64_to_cpu(db->token);
		qid = le16_to_cpu(db->qid);

		spin_lock(&nvme_mk_hfast_lock);
		list_for_each_entry(hctrl, &nvme_mk_hctrls, list) {
			if (hctrl->host_ctrl_id != hcid)
				continue;
			if (qid < hctrl->allocated_queues &&
			    test_bit(NVME_MK_HQ_LIVE,
				     &hctrl->queues[qid].flags))
				queue_work_on(raw_smp_processor_id(),
					      nvme_mk_wq,
					      &hctrl->queues[qid].cq_work);
			break;
		}
		spin_unlock(&nvme_mk_hfast_lock);
		return;
	}

	case MK_NVME_TARGET_DISC: {
		const struct nvme_mk_doorbell *db = payload;
		struct nvme_mk_hctrl *hctrl;
		u64 hcid;

		if (len < sizeof(*db) || from != READ_ONCE(host_instance))
			return;
		hcid = le64_to_cpu(db->token);

		spin_lock(&nvme_mk_hfast_lock);
		list_for_each_entry(hctrl, &nvme_mk_hctrls, list) {
			if (hctrl->host_ctrl_id != hcid)
				continue;
			if (nvme_change_ctrl_state(&hctrl->ctrl,
						   NVME_CTRL_RESETTING))
				queue_work(nvme_reset_wq, &hctrl->err_work);
			break;
		}
		spin_unlock(&nvme_mk_hfast_lock);
		return;
	}

	case MK_NVME_Q_CREATE_RSP:
	case MK_NVME_CTRL_FREE_RSP: {
		__le64 raw_seq;

		if (len < sizeof(raw_seq) || from != READ_ONCE(host_instance))
			return;
		memcpy(&raw_seq, payload, sizeof(raw_seq));
		nvme_mk_complete_rpc(le64_to_cpu(raw_seq), payload, len);
		return;
	}

	case MK_NVME_Q_CREATE_REQ:
	case MK_NVME_CTRL_FREE_REQ: {
		struct nvme_mk_ctrl_msg_work *m;

		if (!from || from == READ_ONCE(host_instance) ||
		    len > sizeof(m->data))
			return;
		m = kzalloc(sizeof(*m), GFP_ATOMIC);
		if (!m)
			return;
		m->from = from;
		m->from_id = from->id;
		m->subtype = subtype;
		m->len = len;
		memcpy(m->data, payload, len);
		spin_lock(&nvme_mk_ctrl_msg_lock);
		list_add_tail(&m->node, &nvme_mk_ctrl_msg_queue);
		spin_unlock(&nvme_mk_ctrl_msg_lock);
		queue_work(nvme_mk_wq, &nvme_mk_ctrl_work);
		return;
	}
	}
}

static int __init nvme_mk_init(void)
{
	int ret;

	INIT_WORK(&nvme_mk_ctrl_work, nvme_mk_ctrl_work_fn);
	nvme_mk_wq = alloc_workqueue("nvme-mk-wq",
				     WQ_MEM_RECLAIM | WQ_HIGHPRI, 0);
	if (!nvme_mk_wq)
		return -ENOMEM;

	ret = mk_register_stop_notifier(&nvme_mk_stop_nb);
	if (ret)
		goto err_wq;

	ret = mk_register_msg_handler(NVME_MK_MSG_TYPE, nvme_mk_msg_handler,
				      NULL);
	if (ret)
		goto err_stop_nb;

	ret = nvmet_register_transport(&nvme_mk_target_ops);
	if (ret)
		goto err_msg;

	ret = nvmf_register_transport(&nvme_mk_host_transport);
	if (ret)
		goto err_nvmet;

	return 0;

err_nvmet:
	nvmet_unregister_transport(&nvme_mk_target_ops);
err_msg:
	mk_unregister_msg_handler(NVME_MK_MSG_TYPE, nvme_mk_msg_handler);
err_stop_nb:
	mk_unregister_stop_notifier(&nvme_mk_stop_nb);
err_wq:
	destroy_workqueue(nvme_mk_wq);
	return ret;
}

static void __exit nvme_mk_exit(void)
{
	struct nvme_mk_hctrl *hctrl, *hnext;
	struct nvme_mk_tctrl *tctrl, *tnext;
	struct nvme_mk_ctrl_msg_work *m, *mtmp;
	LIST_HEAD(treap);
	unsigned long flags;

	nvmf_unregister_transport(&nvme_mk_host_transport);
	nvmet_unregister_transport(&nvme_mk_target_ops);

	mutex_lock(&nvme_mk_hctrls_mutex);
	list_for_each_entry_safe(hctrl, hnext, &nvme_mk_hctrls, list)
		nvme_delete_ctrl(&hctrl->ctrl);
	mutex_unlock(&nvme_mk_hctrls_mutex);
	flush_workqueue(nvme_delete_wq);

	mk_unregister_msg_handler(NVME_MK_MSG_TYPE, nvme_mk_msg_handler);
	mk_unregister_stop_notifier(&nvme_mk_stop_nb);

	cancel_work_sync(&nvme_mk_ctrl_work);
	spin_lock_irqsave(&nvme_mk_ctrl_msg_lock, flags);
	list_for_each_entry_safe(m, mtmp, &nvme_mk_ctrl_msg_queue, node) {
		list_del(&m->node);
		kfree(m);
	}
	spin_unlock_irqrestore(&nvme_mk_ctrl_msg_lock, flags);

	mutex_lock(&nvme_mk_tctrls_mutex);
	list_splice_init(&nvme_mk_tctrls, &treap);
	mutex_unlock(&nvme_mk_tctrls_mutex);

	list_for_each_entry_safe(tctrl, tnext, &treap, list) {
		list_del_init(&tctrl->list);
		nvme_mk_destroy_tctrl(tctrl);
	}

	destroy_workqueue(nvme_mk_wq);
}

module_init(nvme_mk_init);
module_exit(nvme_mk_exit);

MODULE_DESCRIPTION("Multikernel shared-memory NVMe over Fabrics transport");
MODULE_LICENSE("GPL");
MODULE_ALIAS("nvmet-transport-253");
MODULE_ALIAS("nvme-mk");
