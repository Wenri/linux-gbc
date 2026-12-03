// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multikernel shared-memory virtual Ethernet driver (mknet).
 *
 * Host (CID 0) allocates order-0 shared-memory ring and 64 KiB packet buffer
 * pages in Host System RAM, maps them contiguously via vmap(), and exports
 * their PFNs through a 2-level PFN directory. Spawned child instances
 * (CID >= 1) map the shared region contiguously as Write-Back (PAGE_KERNEL)
 * via vmap_pfn().
 *
 * Both directions use cacheline-isolated SPSC descriptor rings carrying
 * struct virtio_net_hdr offload metadata (TSO/GSO up to 64 KiB,
 * CHECKSUM_PARTIAL / CHECKSUM_UNNECESSARY, GRO via napi_gro_receive) and
 * Dekker need_kick IPI coalescing over MK_MSG_NETDEV.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/highmem.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/multikernel.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/u64_stats_sync.h>
#include <linux/virtio_net.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <net/netdev_lock.h>
#include <net/rtnetlink.h>

#define DRV_NAME		"mknet"
#define MKNET_MSG_TYPE		MK_MSG_NETDEV

#define MKNET_MAGIC		0x4d4b4e54U /* "MKNT" */
#define MKNET_VERSION		1U

#define MKNET_RING_SIZE		128U
#define MKNET_RING_MASK		(MKNET_RING_SIZE - 1U)
#define MKNET_WAKE_THRESHOLD	(MKNET_RING_SIZE / 2U)

#define MKNET_SLOT_PAGES	16U /* 64 KiB per packet slot */
#define MKNET_SLOT_BYTES	(MKNET_SLOT_PAGES * PAGE_SIZE)
#define MKNET_MAX_PKT_BYTES	MKNET_SLOT_BYTES
#define MKNET_RX_COPYBREAK	256U

#define MKNET_MAX_CHANNELS	64U
#define MKNET_MAX_CID		511U
#define MKNET_PFNS_PER_PAGE	(PAGE_SIZE / sizeof(__le64))
#define MKNET_RECONNECT_MS	500U

enum {
	IFLA_MKNET_UNSPEC,
	IFLA_MKNET_PEER_CID,
	IFLA_MKNET_CHANNEL,
	__IFLA_MKNET_MAX,
};
#define IFLA_MKNET_MAX (__IFLA_MKNET_MAX - 1)

enum mknet_msg_subtype {
	MKNET_MSG_CONNECT_REQ	= 1,
	MKNET_MSG_CONNECT_RSP	= 2,
	MKNET_MSG_DISCONNECT	= 3,
	MKNET_MSG_HOST_READY	= 4,
	MKNET_MSG_DOORBELL	= 5,
};

struct mknet_desc {
	struct virtio_net_hdr	vhdr;
	__le16			pad0;
	__le32			len;
};

struct mknet_shm_hdr {
	u32	magic;
	u32	version;
	u32	ring_size;
	u32	slot_bytes;
	u64	session_id;

	/* Host TX -> Child RX */
	u32	h2c_prod ____cacheline_aligned_in_smp;
	u32	pad_h2c_p;

	u32	h2c_cons ____cacheline_aligned_in_smp;
	u32	child_rx_need_kick;
	u32	c2h_tx_need_wake;

	/* Child TX -> Host RX */
	u32	c2h_prod ____cacheline_aligned_in_smp;
	u32	pad_c2h_p;

	u32	c2h_cons ____cacheline_aligned_in_smp;
	u32	host_rx_need_kick;
	u32	h2c_tx_need_wake;

	struct mknet_desc h2c_desc[MKNET_RING_SIZE] ____cacheline_aligned_in_smp;
	struct mknet_desc c2h_desc[MKNET_RING_SIZE] ____cacheline_aligned_in_smp;
};

#define MKNET_HDR_PAGES		PFN_UP(sizeof(struct mknet_shm_hdr))
#define MKNET_RING_BUF_PAGES	(MKNET_RING_SIZE * MKNET_SLOT_PAGES)
#define MKNET_TOTAL_PAGES	(MKNET_HDR_PAGES + 2U * MKNET_RING_BUF_PAGES)

struct mknet_connect_req {
	__le64	req_seq;
	__le32	channel;
	__le32	flags;
};

struct mknet_connect_rsp {
	__le64	req_seq;
	__le64	session_id;
	__le64	root_dir_pfn;
	__le32	status;
	__le32	channel;
	__le32	total_pages;
	__le32	hdr_pages;
};

struct mknet_ctrl_pkt {
	__le64	session_id;
	__le32	channel;
	__le32	flags;
};

struct mknet_host_shm {
	struct page		**pages;
	u32			nr_pages;
	struct page		*dir_root;
	struct page		**dir_leaves;
	u32			nr_leaves;
	void			*base;
};

struct mknet_session {
	struct mk_instance	*peer;
	void			*shm_base;
	struct mknet_shm_hdr	*hdr;
	u8			*h2c_bufs;
	u8			*c2h_bufs;
	u64			session_id;
	bool			is_host;
	bool			dead;
};

struct mknet_priv {
	struct net_device		*dev;
	struct napi_struct		napi;
	struct list_head		list;

	bool				is_host;
	bool				up;
	bool				unregistered;
	u32				peer_cid;
	u32				channel;

	struct mutex			ctrl_mutex;
	struct mknet_host_shm		host_shm;
	struct mknet_session __rcu	*sess;
	u64				last_req_seq;

	struct delayed_work		conn_work;
	struct delayed_work		kick_work;

	atomic64_t			tx_drops;
	atomic64_t			rx_drops;
};

struct mknet_ctrl_msg {
	struct list_head	node;
	struct mk_instance	*from;
	u32			subtype;
	u32			len;
	u8			data[64];
};

static LIST_HEAD(mknet_devs);
static DEFINE_SPINLOCK(mknet_devs_lock);

static struct workqueue_struct *mknet_wq;
static LIST_HEAD(mknet_ctrl_queue);
static DEFINE_SPINLOCK(mknet_ctrl_lock);
static struct work_struct mknet_ctrl_work;
static atomic64_t mknet_session_gen = ATOMIC64_INIT(0);

static struct rtnl_link_ops mknet_link_ops __read_mostly;

static inline bool mknet_on_child(void)
{
	return READ_ONCE(host_instance) != NULL;
}

static void mknet_assign_default_mac(struct net_device *dev, bool is_host,
				     u32 cid, u32 channel)
{
	u8 addr[ETH_ALEN];

	if (dev->addr_assign_type == NET_ADDR_SET)
		return;

	addr[0] = 0x02;
	addr[1] = 0x6d; /* 'm' */
	addr[2] = 0x6b; /* 'k' */
	addr[3] = is_host ? 0x00 : 0x01;
	addr[4] = (u8)(cid & 0xffU);
	addr[5] = (u8)(channel & 0xffU);
	eth_hw_addr_set(dev, addr);
}

static bool mknet_slot_conflict_locked(const struct mknet_priv *self,
				       u32 peer_cid, u32 channel)
{
	struct mknet_priv *p;

	list_for_each_entry(p, &mknet_devs, list) {
		if (p == self || p->unregistered)
			continue;
		if (p->is_host != self->is_host)
			continue;
		if (self->is_host && peer_cid == 0)
			continue;
		if (p->peer_cid == peer_cid && p->channel == channel)
			return true;
	}
	return false;
}

static void mknet_free_host_shm(struct mknet_priv *priv)
{
	struct mknet_host_shm *shm = &priv->host_shm;
	u32 i;

	if (shm->base) {
		vunmap(shm->base);
		shm->base = NULL;
	}
	if (shm->dir_leaves) {
		for (i = 0; i < shm->nr_leaves; i++) {
			if (shm->dir_leaves[i])
				__free_page(shm->dir_leaves[i]);
		}
		kfree(shm->dir_leaves);
		shm->dir_leaves = NULL;
		shm->nr_leaves = 0;
	}
	if (shm->dir_root) {
		__free_page(shm->dir_root);
		shm->dir_root = NULL;
	}
	if (shm->pages) {
		for (i = 0; i < shm->nr_pages; i++) {
			if (shm->pages[i])
				__free_page(shm->pages[i]);
		}
		kvfree(shm->pages);
		shm->pages = NULL;
		shm->nr_pages = 0;
	}
}

static int mknet_alloc_host_shm(struct mknet_priv *priv)
{
	struct mknet_host_shm *shm = &priv->host_shm;
	u32 total = MKNET_TOTAL_PAGES;
	u32 nr_leaves = DIV_ROUND_UP(total, MKNET_PFNS_PER_PAGE);
	__le64 *root_va;
	u32 i, l;

	if (shm->base)
		return 0;

	if (nr_leaves > MKNET_PFNS_PER_PAGE)
		return -EINVAL;

	shm->pages = kvcalloc(total, sizeof(struct page *), GFP_KERNEL);
	if (!shm->pages)
		return -ENOMEM;
	shm->nr_pages = total;

	for (i = 0; i < total; i++) {
		shm->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!shm->pages[i])
			goto err;
	}

	shm->dir_root = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!shm->dir_root)
		goto err;

	shm->dir_leaves = kcalloc(nr_leaves, sizeof(struct page *), GFP_KERNEL);
	if (!shm->dir_leaves)
		goto err;
	shm->nr_leaves = nr_leaves;

	root_va = page_address(shm->dir_root);
	for (l = 0; l < nr_leaves; l++) {
		__le64 *leaf_va;
		u32 base_idx = l * MKNET_PFNS_PER_PAGE;
		u32 count = min_t(u32, MKNET_PFNS_PER_PAGE, total - base_idx);
		u32 j;

		shm->dir_leaves[l] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!shm->dir_leaves[l])
			goto err;
		leaf_va = page_address(shm->dir_leaves[l]);
		for (j = 0; j < count; j++) {
			u64 pfn = page_to_pfn(shm->pages[base_idx + j]);

			leaf_va[j] = cpu_to_le64(pfn);
		}
		root_va[l] = cpu_to_le64(page_to_pfn(shm->dir_leaves[l]));
	}

	shm->base = vmap(shm->pages, total, VM_MAP, PAGE_KERNEL);
	if (!shm->base)
		goto err;

	return 0;

err:
	mknet_free_host_shm(priv);
	return -ENOMEM;
}

static void *mknet_child_map_shm(u64 root_dir_pfn, u32 total_pages)
{
	u32 nr_leaves = DIV_ROUND_UP(total_pages, MKNET_PFNS_PER_PAGE);
	unsigned long root_pfn_ul = (unsigned long)root_dir_pfn;
	unsigned long *pfns = NULL;
	__le64 *root_va;
	u64 *leaf_pfns = NULL;
	void *base = NULL;
	u32 l;

	if (total_pages != MKNET_TOTAL_PAGES ||
	    nr_leaves > MKNET_PFNS_PER_PAGE)
		return NULL;

	leaf_pfns = kcalloc(nr_leaves, sizeof(u64), GFP_KERNEL);
	if (!leaf_pfns)
		return NULL;

	pfns = kvmalloc_array(total_pages, sizeof(unsigned long), GFP_KERNEL);
	if (!pfns)
		goto out;

	root_va = vmap_pfn(&root_pfn_ul, 1, PAGE_KERNEL_RO);
	if (!root_va)
		goto out;
	for (l = 0; l < nr_leaves; l++)
		leaf_pfns[l] = le64_to_cpu(READ_ONCE(root_va[l]));
	vunmap(root_va);

	for (l = 0; l < nr_leaves; l++) {
		unsigned long lpfn = (unsigned long)leaf_pfns[l];
		u32 base_idx = l * MKNET_PFNS_PER_PAGE;
		u32 count = min_t(u32, MKNET_PFNS_PER_PAGE,
				  total_pages - base_idx);
		__le64 *leaf_va;
		u32 j;

		leaf_va = vmap_pfn(&lpfn, 1, PAGE_KERNEL_RO);
		if (!leaf_va)
			goto out;
		for (j = 0; j < count; j++)
			pfns[base_idx + j] =
				(unsigned long)le64_to_cpu(READ_ONCE(leaf_va[j]));
		vunmap(leaf_va);
	}

	base = vmap_pfn(pfns, total_pages, PAGE_KERNEL);

out:
	kvfree(pfns);
	kfree(leaf_pfns);
	return base;
}

static int mknet_send_doorbell(struct mk_instance *peer, u64 session_id,
			       u32 channel)
{
	struct mknet_ctrl_pkt pkt = {
		.session_id = cpu_to_le64(session_id),
		.channel = cpu_to_le32(channel),
	};

	if (!peer)
		return -ENODEV;

	return mk_send_message_to(peer, MKNET_MSG_TYPE, MKNET_MSG_DOORBELL,
				  &pkt, sizeof(pkt));
}

static void mknet_kick_peer_rx(struct mknet_priv *priv,
			       struct mknet_session *sess)
{
	u32 *need_kick = sess->is_host ? &sess->hdr->child_rx_need_kick :
					 &sess->hdr->host_rx_need_kick;
	int ret;

	smp_mb();
	if (!READ_ONCE(*need_kick) || xchg(need_kick, 0) != 1)
		return;

	ret = mknet_send_doorbell(sess->peer, sess->session_id, priv->channel);
	if (ret == -ENOSPC && !READ_ONCE(sess->dead)) {
		WRITE_ONCE(*need_kick, 1);
		mod_delayed_work(mknet_wq, &priv->kick_work, 1);
	}
}

static void mknet_kick_peer_tx_wake(struct mknet_priv *priv,
				    struct mknet_session *sess)
{
	u32 *need_wake = sess->is_host ? &sess->hdr->c2h_tx_need_wake :
					 &sess->hdr->h2c_tx_need_wake;
	int ret;

	smp_mb();
	if (!READ_ONCE(*need_wake) || xchg(need_wake, 0) != 1)
		return;

	ret = mknet_send_doorbell(sess->peer, sess->session_id, priv->channel);
	if (ret == -ENOSPC && !READ_ONCE(sess->dead)) {
		WRITE_ONCE(*need_wake, 1);
		mod_delayed_work(mknet_wq, &priv->kick_work, 1);
	}
}

static void mknet_kick_work_fn(struct work_struct *work)
{
	struct mknet_priv *priv = container_of(to_delayed_work(work),
					       struct mknet_priv, kick_work);
	struct mknet_session *sess;
	int ret;

	rcu_read_lock();
	sess = rcu_dereference(priv->sess);
	if (sess && !READ_ONCE(sess->dead)) {
		ret = mknet_send_doorbell(sess->peer, sess->session_id,
					  priv->channel);
		if (ret == -ENOSPC)
			mod_delayed_work(mknet_wq, &priv->kick_work, 1);
	}
	rcu_read_unlock();
}

static void mknet_check_tx_wake(struct mknet_priv *priv,
				struct mknet_session *sess)
{
	u32 *cons_ptr, *need_wake_ptr;
	u32 prod, cons;

	if (!netif_queue_stopped(priv->dev))
		return;

	if (sess->is_host) {
		prod = READ_ONCE(sess->hdr->h2c_prod);
		cons_ptr = &sess->hdr->h2c_cons;
		need_wake_ptr = &sess->hdr->h2c_tx_need_wake;
	} else {
		prod = READ_ONCE(sess->hdr->c2h_prod);
		cons_ptr = &sess->hdr->c2h_cons;
		need_wake_ptr = &sess->hdr->c2h_tx_need_wake;
	}

	cons = smp_load_acquire(cons_ptr);
	if ((u32)(prod - cons) <= MKNET_WAKE_THRESHOLD) {
		netif_wake_queue(priv->dev);
		return;
	}

	/* Still above wake threshold: re-arm need_wake with Dekker re-check */
	WRITE_ONCE(*need_wake_ptr, 1);
	smp_mb();
	cons = smp_load_acquire(cons_ptr);
	if ((u32)(prod - cons) <= MKNET_WAKE_THRESHOLD) {
		WRITE_ONCE(*need_wake_ptr, 0);
		netif_wake_queue(priv->dev);
	}
}

static struct sk_buff *mknet_build_rx_skb(struct mknet_priv *priv,
					  const u8 *slot_buf, u32 pkt_len,
					  const struct virtio_net_hdr *vhdr)
{
	u32 head_len = min_t(u32, pkt_len, MKNET_RX_COPYBREAK);
	struct sk_buff *skb;
	u32 off = head_len;
	int frag_idx = 0;

	skb = napi_alloc_skb(&priv->napi, head_len);
	if (unlikely(!skb))
		return NULL;

	skb_put_data(skb, slot_buf, head_len);

	while (off < pkt_len) {
		u32 chunk = min_t(u32, pkt_len - off, PAGE_SIZE);
		struct page *page = alloc_page(GFP_ATOMIC);

		if (unlikely(!page)) {
			dev_kfree_skb_any(skb);
			return NULL;
		}
		memcpy(page_address(page), slot_buf + off, chunk);
		skb_add_rx_frag(skb, frag_idx++, page, 0, chunk, PAGE_SIZE);
		off += chunk;
	}

	if (vhdr->flags & VIRTIO_NET_HDR_F_DATA_VALID)
		skb->ip_summed = CHECKSUM_UNNECESSARY;

	if (unlikely(virtio_net_hdr_to_skb(skb, vhdr, true))) {
		dev_kfree_skb_any(skb);
		return NULL;
	}

	skb->protocol = eth_type_trans(skb, priv->dev);
	return skb;
}

static int mknet_poll(struct napi_struct *napi, int budget)
{
	struct mknet_priv *priv = container_of(napi, struct mknet_priv, napi);
	struct mknet_session *sess;
	int work_done = 0;

	rcu_read_lock();
	sess = rcu_dereference(priv->sess);
	if (unlikely(!sess || READ_ONCE(sess->dead))) {
		napi_complete_done(napi, 0);
		rcu_read_unlock();
		return 0;
	}

	mknet_check_tx_wake(priv, sess);

	if (sess->is_host) {
		u32 cons = READ_ONCE(sess->hdr->c2h_cons);
		u32 prod = smp_load_acquire(&sess->hdr->c2h_prod);

		if (unlikely((u32)(prod - cons) > MKNET_RING_SIZE)) {
			WRITE_ONCE(sess->dead, true);
			napi_complete_done(napi, 0);
			rcu_read_unlock();
			return 0;
		}

		while (cons != prod && work_done < budget) {
			u32 idx = cons & MKNET_RING_MASK;
			struct mknet_desc *d = &sess->hdr->c2h_desc[idx];
			const u8 *buf = sess->c2h_bufs +
					(size_t)idx * MKNET_SLOT_BYTES;
			struct virtio_net_hdr vhdr;
			struct sk_buff *skb;
			u32 pkt_len;

			pkt_len = le32_to_cpu(READ_ONCE(d->len));
			memcpy(&vhdr, &d->vhdr, sizeof(vhdr));
			cons++;

			if (unlikely(pkt_len < ETH_HLEN ||
				     pkt_len > MKNET_MAX_PKT_BYTES)) {
				atomic64_inc(&priv->rx_drops);
				continue;
			}

			skb = mknet_build_rx_skb(priv, buf, pkt_len, &vhdr);
			if (unlikely(!skb)) {
				atomic64_inc(&priv->rx_drops);
				continue;
			}

			dev_sw_netstats_rx_add(priv->dev, skb->len);
			napi_gro_receive(napi, skb);
			work_done++;
		}

		if (work_done > 0 || cons != READ_ONCE(sess->hdr->c2h_cons)) {
			smp_store_release(&sess->hdr->c2h_cons, cons);
			mknet_kick_peer_tx_wake(priv, sess);
		}

		if (work_done < budget && napi_complete_done(napi, work_done)) {
			WRITE_ONCE(sess->hdr->host_rx_need_kick, 1);
			smp_mb();
			if (!READ_ONCE(sess->dead) &&
			    READ_ONCE(sess->hdr->c2h_prod) != cons &&
			    napi_schedule_prep(napi)) {
				WRITE_ONCE(sess->hdr->host_rx_need_kick, 0);
				__napi_schedule(napi);
			}
		}
	} else {
		u32 cons = READ_ONCE(sess->hdr->h2c_cons);
		u32 prod = smp_load_acquire(&sess->hdr->h2c_prod);

		if (unlikely((u32)(prod - cons) > MKNET_RING_SIZE)) {
			WRITE_ONCE(sess->dead, true);
			napi_complete_done(napi, 0);
			rcu_read_unlock();
			return 0;
		}

		while (cons != prod && work_done < budget) {
			u32 idx = cons & MKNET_RING_MASK;
			struct mknet_desc *d = &sess->hdr->h2c_desc[idx];
			const u8 *buf = sess->h2c_bufs +
					(size_t)idx * MKNET_SLOT_BYTES;
			struct virtio_net_hdr vhdr;
			struct sk_buff *skb;
			u32 pkt_len;

			pkt_len = le32_to_cpu(READ_ONCE(d->len));
			memcpy(&vhdr, &d->vhdr, sizeof(vhdr));
			cons++;

			if (unlikely(pkt_len < ETH_HLEN ||
				     pkt_len > MKNET_MAX_PKT_BYTES)) {
				atomic64_inc(&priv->rx_drops);
				continue;
			}

			skb = mknet_build_rx_skb(priv, buf, pkt_len, &vhdr);
			if (unlikely(!skb)) {
				atomic64_inc(&priv->rx_drops);
				continue;
			}

			dev_sw_netstats_rx_add(priv->dev, skb->len);
			napi_gro_receive(napi, skb);
			work_done++;
		}

		if (work_done > 0 || cons != READ_ONCE(sess->hdr->h2c_cons)) {
			smp_store_release(&sess->hdr->h2c_cons, cons);
			mknet_kick_peer_tx_wake(priv, sess);
		}

		if (work_done < budget && napi_complete_done(napi, work_done)) {
			WRITE_ONCE(sess->hdr->child_rx_need_kick, 1);
			smp_mb();
			if (!READ_ONCE(sess->dead) &&
			    READ_ONCE(sess->hdr->h2c_prod) != cons &&
			    napi_schedule_prep(napi)) {
				WRITE_ONCE(sess->hdr->child_rx_need_kick, 0);
				__napi_schedule(napi);
			}
		}
	}

	rcu_read_unlock();
	return work_done;
}

static netdev_tx_t mknet_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned int pkt_len = skb->len;
	struct mknet_session *sess;
	struct virtio_net_hdr vhdr;
	struct mknet_desc *desc;
	u8 *slot_buf;
	u32 prod, cons, used, idx;
	u32 *prod_ptr, *cons_ptr, *need_wake_ptr;
	bool ring_full;

	if (unlikely(pkt_len < ETH_HLEN || pkt_len > MKNET_MAX_PKT_BYTES))
		goto drop;

	if (unlikely(virtio_net_hdr_from_skb(skb, &vhdr, true, true, 0))) {
		if (skb_is_gso(skb))
			goto drop;
		memset(&vhdr, 0, sizeof(vhdr));
	}

	rcu_read_lock();
	sess = rcu_dereference(priv->sess);
	if (unlikely(!sess || READ_ONCE(sess->dead))) {
		rcu_read_unlock();
		goto drop;
	}

	if (sess->is_host) {
		prod_ptr = &sess->hdr->h2c_prod;
		cons_ptr = &sess->hdr->h2c_cons;
		need_wake_ptr = &sess->hdr->h2c_tx_need_wake;
	} else {
		prod_ptr = &sess->hdr->c2h_prod;
		cons_ptr = &sess->hdr->c2h_cons;
		need_wake_ptr = &sess->hdr->c2h_tx_need_wake;
	}

	prod = READ_ONCE(*prod_ptr);
	cons = smp_load_acquire(cons_ptr);
	used = prod - cons;

	if (unlikely(used >= MKNET_RING_SIZE)) {
		netif_stop_queue(dev);
		WRITE_ONCE(*need_wake_ptr, 1);
		smp_mb();
		cons = smp_load_acquire(cons_ptr);
		if ((u32)(prod - cons) < MKNET_RING_SIZE &&
		    !READ_ONCE(sess->dead)) {
			WRITE_ONCE(*need_wake_ptr, 0);
			netif_wake_queue(dev);
		}
		rcu_read_unlock();
		return NETDEV_TX_BUSY;
	}

	idx = prod & MKNET_RING_MASK;
	if (sess->is_host) {
		desc = &sess->hdr->h2c_desc[idx];
		slot_buf = sess->h2c_bufs + (size_t)idx * MKNET_SLOT_BYTES;
	} else {
		desc = &sess->hdr->c2h_desc[idx];
		slot_buf = sess->c2h_bufs + (size_t)idx * MKNET_SLOT_BYTES;
	}

	if (unlikely(skb_copy_bits(skb, 0, slot_buf, pkt_len))) {
		rcu_read_unlock();
		goto drop;
	}

	memcpy(&desc->vhdr, &vhdr, sizeof(vhdr));
	desc->pad0 = 0;
	WRITE_ONCE(desc->len, cpu_to_le32(pkt_len));

	prod++;
	smp_store_release(prod_ptr, prod);

	ring_full = ((u32)(prod - cons) >= MKNET_RING_SIZE);
	if (ring_full) {
		netif_stop_queue(dev);
		WRITE_ONCE(*need_wake_ptr, 1);
		smp_mb();
		cons = smp_load_acquire(cons_ptr);
		if ((u32)(prod - cons) < MKNET_RING_SIZE &&
		    !READ_ONCE(sess->dead)) {
			WRITE_ONCE(*need_wake_ptr, 0);
			netif_wake_queue(dev);
		}
	}

	if (!netdev_xmit_more() || ring_full)
		mknet_kick_peer_rx(priv, sess);

	rcu_read_unlock();

	skb_tx_timestamp(skb);
	dev_sw_netstats_tx_add(dev, 1, pkt_len);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;

drop:
	atomic64_inc(&priv->tx_drops);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void mknet_detach_session_locked(struct mknet_priv *priv,
					bool notify_peer)
{
	struct mknet_session *sess;

	lockdep_assert_held(&priv->ctrl_mutex);

	sess = rcu_replace_pointer(priv->sess, NULL,
				   lockdep_is_held(&priv->ctrl_mutex));
	if (!sess)
		return;

	WRITE_ONCE(sess->dead, true);
	netif_carrier_off(priv->dev);

	if (notify_peer && sess->peer) {
		struct mknet_ctrl_pkt disc = {
			.session_id = cpu_to_le64(sess->session_id),
			.channel = cpu_to_le32(priv->channel),
		};

		mk_send_message_to(sess->peer, MKNET_MSG_TYPE,
				   MKNET_MSG_DISCONNECT, &disc, sizeof(disc));
	}

	synchronize_net();
	napi_synchronize(&priv->napi);
	cancel_delayed_work_sync(&priv->kick_work);

	if (!sess->is_host && sess->shm_base)
		vunmap(sess->shm_base);

	kfree(sess);
}

static void mknet_send_connect_req(struct mknet_priv *priv)
{
	struct mk_instance *target = READ_ONCE(host_instance);
	struct mknet_connect_req req;
	u64 seq;

	lockdep_assert_held(&priv->ctrl_mutex);

	if (!target || !priv->up || rcu_access_pointer(priv->sess))
		return;

	seq = mk_request_seq();
	priv->last_req_seq = seq;

	memset(&req, 0, sizeof(req));
	req.req_seq = cpu_to_le64(seq);
	req.channel = cpu_to_le32(priv->channel);

	mk_send_message_to(target, MKNET_MSG_TYPE, MKNET_MSG_CONNECT_REQ,
			   &req, sizeof(req));
}

static void mknet_conn_work_fn(struct work_struct *work)
{
	struct mknet_priv *priv = container_of(to_delayed_work(work),
					       struct mknet_priv, conn_work);

	if (priv->is_host)
		return;

	mutex_lock(&priv->ctrl_mutex);
	if (priv->up && !rcu_access_pointer(priv->sess)) {
		mknet_send_connect_req(priv);
		mod_delayed_work(mknet_wq, &priv->conn_work,
				 msecs_to_jiffies(MKNET_RECONNECT_MS));
	}
	mutex_unlock(&priv->ctrl_mutex);
}

static struct net_device *mknet_get_dev_for_msg(bool want_host, u32 peer_cid,
						u32 channel)
{
	struct mknet_priv *p;
	struct net_device *found = NULL;
	unsigned long flags;

	spin_lock_irqsave(&mknet_devs_lock, flags);
	list_for_each_entry(p, &mknet_devs, list) {
		if (p->unregistered || p->is_host != want_host)
			continue;
		if (p->peer_cid == peer_cid && p->channel == channel) {
			dev_hold(p->dev);
			found = p->dev;
			break;
		}
	}
	spin_unlock_irqrestore(&mknet_devs_lock, flags);

	return found;
}

static void mknet_handle_connect_req(struct mk_instance *from,
				     const struct mknet_connect_req *req)
{
	u32 channel = le32_to_cpu(req->channel);
	struct mknet_connect_rsp rsp;
	struct net_device *dev;
	struct mknet_priv *priv;
	struct mknet_session *sess;
	struct mknet_shm_hdr *hdr;
	u64 sid;

	memset(&rsp, 0, sizeof(rsp));
	rsp.req_seq = req->req_seq;
	rsp.channel = req->channel;

	if (!from || from->id <= 0 || channel >= MKNET_MAX_CHANNELS) {
		rsp.status = cpu_to_le32(-EINVAL);
		if (from)
			mk_send_message_to(from, MKNET_MSG_TYPE,
					   MKNET_MSG_CONNECT_RSP,
					   &rsp, sizeof(rsp));
		return;
	}

	dev = mknet_get_dev_for_msg(true, (u32)from->id, channel);
	if (!dev) {
		rsp.status = cpu_to_le32(-ENODEV);
		mk_send_message_to(from, MKNET_MSG_TYPE, MKNET_MSG_CONNECT_RSP,
				   &rsp, sizeof(rsp));
		return;
	}

	priv = netdev_priv(dev);
	mutex_lock(&priv->ctrl_mutex);
	if (!priv->up || !priv->host_shm.base) {
		mutex_unlock(&priv->ctrl_mutex);
		dev_put(dev);
		rsp.status = cpu_to_le32(-ENETDOWN);
		mk_send_message_to(from, MKNET_MSG_TYPE, MKNET_MSG_CONNECT_RSP,
				   &rsp, sizeof(rsp));
		return;
	}

	/* Tear down any stale session before starting a fresh one */
	mknet_detach_session_locked(priv, false);

	sess = kzalloc(sizeof(*sess), GFP_KERNEL);
	if (!sess) {
		mutex_unlock(&priv->ctrl_mutex);
		dev_put(dev);
		rsp.status = cpu_to_le32(-ENOMEM);
		mk_send_message_to(from, MKNET_MSG_TYPE, MKNET_MSG_CONNECT_RSP,
				   &rsp, sizeof(rsp));
		return;
	}

	sid = (u64)atomic64_inc_return(&mknet_session_gen);
	hdr = priv->host_shm.base;
	memset(hdr, 0, MKNET_HDR_PAGES * PAGE_SIZE);
	hdr->magic = MKNET_MAGIC;
	hdr->version = MKNET_VERSION;
	hdr->ring_size = MKNET_RING_SIZE;
	hdr->slot_bytes = MKNET_SLOT_BYTES;
	hdr->session_id = sid;
	hdr->host_rx_need_kick = 1;
	hdr->child_rx_need_kick = 1;
	smp_wmb();

	sess->peer = from;
	sess->shm_base = priv->host_shm.base;
	sess->hdr = hdr;
	sess->h2c_bufs = (u8 *)priv->host_shm.base +
			 (size_t)MKNET_HDR_PAGES * PAGE_SIZE;
	sess->c2h_bufs = sess->h2c_bufs +
			 (size_t)MKNET_RING_BUF_PAGES * PAGE_SIZE;
	sess->session_id = sid;
	sess->is_host = true;

	rcu_assign_pointer(priv->sess, sess);
	netif_carrier_on(dev);
	netif_wake_queue(dev);

	rsp.status = cpu_to_le32(0);
	rsp.session_id = cpu_to_le64(sid);
	rsp.root_dir_pfn = cpu_to_le64(page_to_pfn(priv->host_shm.dir_root));
	rsp.total_pages = cpu_to_le32(priv->host_shm.nr_pages);
	rsp.hdr_pages = cpu_to_le32(MKNET_HDR_PAGES);

	mk_send_message_to(from, MKNET_MSG_TYPE, MKNET_MSG_CONNECT_RSP,
			   &rsp, sizeof(rsp));

	mutex_unlock(&priv->ctrl_mutex);
	dev_put(dev);
}

static void mknet_handle_connect_rsp(const struct mknet_connect_rsp *rsp)
{
	s32 status = (s32)le32_to_cpu(rsp->status);
	u32 channel = le32_to_cpu(rsp->channel);
	u64 root_pfn = le64_to_cpu(rsp->root_dir_pfn);
	u32 total_pages = le32_to_cpu(rsp->total_pages);
	u32 hdr_pages = le32_to_cpu(rsp->hdr_pages);
	u64 sid = le64_to_cpu(rsp->session_id);
	struct mk_instance *target = READ_ONCE(host_instance);
	struct net_device *dev;
	struct mknet_priv *priv;
	struct mknet_session *sess;
	struct mknet_shm_hdr *hdr;
	void *base;

	if (!target || status != 0 || channel >= MKNET_MAX_CHANNELS ||
	    hdr_pages != MKNET_HDR_PAGES)
		return;

	dev = mknet_get_dev_for_msg(false, 0, channel);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	mutex_lock(&priv->ctrl_mutex);
	if (!priv->up || rcu_access_pointer(priv->sess))
		goto out_unlock;

	base = mknet_child_map_shm(root_pfn, total_pages);
	if (!base)
		goto out_unlock;

	hdr = base;
	if (READ_ONCE(hdr->magic) != MKNET_MAGIC ||
	    READ_ONCE(hdr->version) != MKNET_VERSION ||
	    READ_ONCE(hdr->ring_size) != MKNET_RING_SIZE ||
	    READ_ONCE(hdr->slot_bytes) != MKNET_SLOT_BYTES ||
	    READ_ONCE(hdr->session_id) != sid) {
		vunmap(base);
		goto out_unlock;
	}

	sess = kzalloc(sizeof(*sess), GFP_KERNEL);
	if (!sess) {
		vunmap(base);
		goto out_unlock;
	}

	sess->peer = target;
	sess->shm_base = base;
	sess->hdr = hdr;
	sess->h2c_bufs = (u8 *)base + (size_t)MKNET_HDR_PAGES * PAGE_SIZE;
	sess->c2h_bufs = sess->h2c_bufs +
			 (size_t)MKNET_RING_BUF_PAGES * PAGE_SIZE;
	sess->session_id = sid;
	sess->is_host = false;

	rcu_assign_pointer(priv->sess, sess);
	cancel_delayed_work(&priv->conn_work);
	netif_carrier_on(dev);
	netif_wake_queue(dev);

	if (READ_ONCE(hdr->h2c_prod) != READ_ONCE(hdr->h2c_cons))
		napi_schedule(&priv->napi);

out_unlock:
	mutex_unlock(&priv->ctrl_mutex);
	dev_put(dev);
}

static void mknet_handle_disconnect(struct mk_instance *from,
				    const struct mknet_ctrl_pkt *pkt)
{
	u32 channel = le32_to_cpu(pkt->channel);
	u64 sid = le64_to_cpu(pkt->session_id);
	bool on_child = mknet_on_child();
	struct net_device *dev;
	struct mknet_priv *priv;
	struct mknet_session *sess;

	if (channel >= MKNET_MAX_CHANNELS)
		return;

	if (on_child) {
		if (from != READ_ONCE(host_instance))
			return;
		dev = mknet_get_dev_for_msg(false, 0, channel);
	} else {
		if (!from || from->id <= 0)
			return;
		dev = mknet_get_dev_for_msg(true, (u32)from->id, channel);
	}
	if (!dev)
		return;

	priv = netdev_priv(dev);
	mutex_lock(&priv->ctrl_mutex);
	sess = rcu_dereference_protected(priv->sess,
					 lockdep_is_held(&priv->ctrl_mutex));
	if (sess && sess->session_id == sid) {
		mknet_detach_session_locked(priv, false);
		if (on_child && priv->up)
			mod_delayed_work(mknet_wq, &priv->conn_work,
					 msecs_to_jiffies(MKNET_RECONNECT_MS));
	}
	mutex_unlock(&priv->ctrl_mutex);
	dev_put(dev);
}

static void mknet_handle_host_ready(struct mk_instance *from,
				    const struct mknet_ctrl_pkt *pkt)
{
	u32 channel = le32_to_cpu(pkt->channel);
	struct net_device *dev;
	struct mknet_priv *priv;

	if (!mknet_on_child() || from != READ_ONCE(host_instance) ||
	    channel >= MKNET_MAX_CHANNELS)
		return;

	dev = mknet_get_dev_for_msg(false, 0, channel);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	mutex_lock(&priv->ctrl_mutex);
	if (priv->up && !rcu_access_pointer(priv->sess))
		mknet_send_connect_req(priv);
	mutex_unlock(&priv->ctrl_mutex);
	dev_put(dev);
}

static void mknet_ctrl_work_fn(struct work_struct *work)
{
	for (;;) {
		struct mknet_ctrl_msg *m;
		unsigned long flags;

		spin_lock_irqsave(&mknet_ctrl_lock, flags);
		m = list_first_entry_or_null(&mknet_ctrl_queue,
					     struct mknet_ctrl_msg, node);
		if (m)
			list_del(&m->node);
		spin_unlock_irqrestore(&mknet_ctrl_lock, flags);

		if (!m)
			break;

		switch (m->subtype) {
		case MKNET_MSG_CONNECT_REQ:
			if (!mknet_on_child() &&
			    m->len >= sizeof(struct mknet_connect_req))
				mknet_handle_connect_req(
					m->from,
					(const struct mknet_connect_req *)m->data);
			break;
		case MKNET_MSG_CONNECT_RSP:
			if (mknet_on_child() &&
			    m->from == READ_ONCE(host_instance) &&
			    m->len >= sizeof(struct mknet_connect_rsp))
				mknet_handle_connect_rsp(
					(const struct mknet_connect_rsp *)m->data);
			break;
		case MKNET_MSG_DISCONNECT:
			if (m->len >= sizeof(struct mknet_ctrl_pkt))
				mknet_handle_disconnect(
					m->from,
					(const struct mknet_ctrl_pkt *)m->data);
			break;
		case MKNET_MSG_HOST_READY:
			if (m->len >= sizeof(struct mknet_ctrl_pkt))
				mknet_handle_host_ready(
					m->from,
					(const struct mknet_ctrl_pkt *)m->data);
			break;
		default:
			break;
		}
		kfree(m);
	}
}

static void mknet_msg_handler(struct mk_instance *from, u32 msg_type,
			      u32 subtype, void *payload, u32 len, void *ctx)
{
	if (unlikely(msg_type != MKNET_MSG_TYPE || !payload))
		return;

	if (subtype == MKNET_MSG_DOORBELL) {
		const struct mknet_ctrl_pkt *pkt = payload;
		bool on_child = mknet_on_child();
		struct mknet_priv *p;
		u64 sid;
		u32 ch;

		if (unlikely(len < sizeof(*pkt)))
			return;
		if (on_child && from != READ_ONCE(host_instance))
			return;
		if (!on_child && (!from || from->id <= 0))
			return;

		sid = le64_to_cpu(pkt->session_id);
		ch = le32_to_cpu(pkt->channel);

		rcu_read_lock();
		spin_lock(&mknet_devs_lock);
		list_for_each_entry(p, &mknet_devs, list) {
			struct mknet_session *sess;

			if (p->unregistered || p->is_host == on_child ||
			    p->channel != ch)
				continue;
			if (p->is_host && p->peer_cid != (u32)from->id)
				continue;

			sess = rcu_dereference(p->sess);
			if (sess && !READ_ONCE(sess->dead) &&
			    sess->session_id == sid)
				napi_schedule(&p->napi);
			break;
		}
		spin_unlock(&mknet_devs_lock);
		rcu_read_unlock();
		return;
	}

	if (len <= sizeof(((struct mknet_ctrl_msg *)0)->data)) {
		struct mknet_ctrl_msg *m;
		unsigned long flags;

		m = kzalloc(sizeof(*m), GFP_ATOMIC);
		if (!m)
			return;
		m->from = from;
		m->subtype = subtype;
		m->len = len;
		memcpy(m->data, payload, len);

		spin_lock_irqsave(&mknet_ctrl_lock, flags);
		list_add_tail(&m->node, &mknet_ctrl_queue);
		spin_unlock_irqrestore(&mknet_ctrl_lock, flags);
		queue_work(mknet_wq, &mknet_ctrl_work);
	}
}

static int mknet_stop_notifier_fn(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct mk_instance *stopped = data;
	struct mknet_ctrl_msg *m, *mtmp;
	unsigned long flags;

	if (!stopped || mknet_on_child())
		return NOTIFY_OK;

	spin_lock_irqsave(&mknet_ctrl_lock, flags);
	list_for_each_entry_safe(m, mtmp, &mknet_ctrl_queue, node) {
		if (m->from == stopped) {
			list_del(&m->node);
			kfree(m);
		}
	}
	spin_unlock_irqrestore(&mknet_ctrl_lock, flags);
	flush_work(&mknet_ctrl_work);

	for (;;) {
		struct net_device *dev = NULL;
		struct mknet_priv *p, *priv;
		struct mknet_session *sess;

		spin_lock_irqsave(&mknet_devs_lock, flags);
		list_for_each_entry(p, &mknet_devs, list) {
			if (p->unregistered || !p->is_host)
				continue;
			sess = rcu_dereference_raw(p->sess);
			if (sess && sess->peer == stopped) {
				dev_hold(p->dev);
				dev = p->dev;
				break;
			}
		}
		spin_unlock_irqrestore(&mknet_devs_lock, flags);

		if (!dev)
			break;

		priv = netdev_priv(dev);
		mutex_lock(&priv->ctrl_mutex);
		sess = rcu_dereference_protected(
			priv->sess, lockdep_is_held(&priv->ctrl_mutex));
		if (sess && sess->peer == stopped)
			mknet_detach_session_locked(priv, false);
		mutex_unlock(&priv->ctrl_mutex);
		dev_put(dev);
	}

	return NOTIFY_OK;
}

static struct notifier_block mknet_stop_nb = {
	.notifier_call = mknet_stop_notifier_fn,
};

static int mknet_open(struct net_device *dev)
{
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned long flags;
	int err = 0;

	if (priv->is_host && priv->peer_cid == 0)
		return -EDESTADDRREQ;

	spin_lock_irqsave(&mknet_devs_lock, flags);
	if (mknet_slot_conflict_locked(priv, priv->peer_cid, priv->channel))
		err = -EADDRINUSE;
	spin_unlock_irqrestore(&mknet_devs_lock, flags);
	if (err)
		return err;

	mutex_lock(&priv->ctrl_mutex);
	if (priv->is_host) {
		err = mknet_alloc_host_shm(priv);
		if (err) {
			mutex_unlock(&priv->ctrl_mutex);
			return err;
		}
	}

	netif_carrier_off(dev);
	napi_enable(&priv->napi);
	priv->up = true;
	netif_start_queue(dev);

	if (priv->is_host) {
		struct mknet_ctrl_pkt ready = {
			.channel = cpu_to_le32(priv->channel),
		};

		/* Notify peer if already running so it connects immediately */
		mk_send_message((int)priv->peer_cid, MKNET_MSG_TYPE,
				MKNET_MSG_HOST_READY, &ready, sizeof(ready));
	} else {
		mknet_send_connect_req(priv);
		mod_delayed_work(mknet_wq, &priv->conn_work,
				 msecs_to_jiffies(MKNET_RECONNECT_MS));
	}
	mutex_unlock(&priv->ctrl_mutex);

	return 0;
}

static int mknet_stop(struct net_device *dev)
{
	struct mknet_priv *priv = netdev_priv(dev);

	netif_stop_queue(dev);

	mutex_lock(&priv->ctrl_mutex);
	priv->up = false;
	mknet_detach_session_locked(priv, true);
	mutex_unlock(&priv->ctrl_mutex);

	cancel_delayed_work_sync(&priv->conn_work);
	cancel_delayed_work_sync(&priv->kick_work);
	napi_disable(&priv->napi);

	mutex_lock(&priv->ctrl_mutex);
	if (priv->is_host)
		mknet_free_host_shm(priv);
	mutex_unlock(&priv->ctrl_mutex);

	return 0;
}

static void mknet_get_stats64(struct net_device *dev,
			      struct rtnl_link_stats64 *stats)
{
	struct mknet_priv *priv = netdev_priv(dev);

	dev_get_tstats64(dev, stats);
	stats->tx_dropped += (u64)atomic64_read(&priv->tx_drops);
	stats->rx_dropped += (u64)atomic64_read(&priv->rx_drops);
}

static ssize_t mknet_peer_cid_show(struct device *d,
				   struct device_attribute *attr, char *buf)
{
	struct mknet_priv *priv = netdev_priv(to_net_dev(d));

	return sysfs_emit(buf, "%u\n", READ_ONCE(priv->peer_cid));
}

static ssize_t mknet_peer_cid_store(struct device *d,
				    struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct net_device *dev = to_net_dev(d);
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned long flags;
	u32 val;
	int err;

	if (!priv->is_host)
		return -EOPNOTSUPP;

	err = kstrtou32(buf, 0, &val);
	if (err)
		return err;
	if (val == 0 || val > MKNET_MAX_CID)
		return -EINVAL;

	if (!rtnl_trylock())
		return restart_syscall();

	if (netif_running(dev)) {
		rtnl_unlock();
		return -EBUSY;
	}

	spin_lock_irqsave(&mknet_devs_lock, flags);
	if (mknet_slot_conflict_locked(priv, val, priv->channel)) {
		spin_unlock_irqrestore(&mknet_devs_lock, flags);
		rtnl_unlock();
		return -EADDRINUSE;
	}
	WRITE_ONCE(priv->peer_cid, val);
	spin_unlock_irqrestore(&mknet_devs_lock, flags);

	mknet_assign_default_mac(dev, true, val, priv->channel);
	rtnl_unlock();
	return len;
}
static DEVICE_ATTR_RW(mknet_peer_cid);

static ssize_t mknet_channel_show(struct device *d,
				  struct device_attribute *attr, char *buf)
{
	struct mknet_priv *priv = netdev_priv(to_net_dev(d));

	return sysfs_emit(buf, "%u\n", READ_ONCE(priv->channel));
}

static ssize_t mknet_channel_store(struct device *d,
				   struct device_attribute *attr,
				   const char *buf, size_t len)
{
	struct net_device *dev = to_net_dev(d);
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned long flags;
	u32 val;
	int err;

	err = kstrtou32(buf, 0, &val);
	if (err)
		return err;
	if (val >= MKNET_MAX_CHANNELS)
		return -EINVAL;

	if (!rtnl_trylock())
		return restart_syscall();

	if (netif_running(dev)) {
		rtnl_unlock();
		return -EBUSY;
	}

	spin_lock_irqsave(&mknet_devs_lock, flags);
	if (mknet_slot_conflict_locked(priv, priv->peer_cid, val)) {
		spin_unlock_irqrestore(&mknet_devs_lock, flags);
		rtnl_unlock();
		return -EADDRINUSE;
	}
	WRITE_ONCE(priv->channel, val);
	spin_unlock_irqrestore(&mknet_devs_lock, flags);

	mknet_assign_default_mac(dev, priv->is_host,
				 priv->is_host ? priv->peer_cid :
				 (u32)(mk_self ? mk_self->id : 1),
				 val);
	rtnl_unlock();
	return len;
}
static DEVICE_ATTR_RW(mknet_channel);

static struct attribute *mknet_attrs[] = {
	&dev_attr_mknet_peer_cid.attr,
	&dev_attr_mknet_channel.attr,
	NULL,
};

static const struct attribute_group mknet_attr_group = {
	.attrs = mknet_attrs,
};

static int mknet_dev_init(struct net_device *dev)
{
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned long flags;

	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	netdev_lockdep_set_classes(dev);

	priv->dev = dev;
	priv->is_host = !mknet_on_child();
	mutex_init(&priv->ctrl_mutex);
	INIT_DELAYED_WORK(&priv->conn_work, mknet_conn_work_fn);
	INIT_DELAYED_WORK(&priv->kick_work, mknet_kick_work_fn);
	netif_napi_add(dev, &priv->napi, mknet_poll);

	/* Auto-seed peer_cid if Host interface is named mknet<N> */
	if (priv->is_host && priv->peer_cid == 0 &&
	    strncmp(dev->name, "mknet", 5) == 0 && isdigit(dev->name[5])) {
		u32 cid;

		if (kstrtou32(dev->name + 5, 10, &cid) == 0 &&
		    cid >= 1 && cid <= MKNET_MAX_CID)
			priv->peer_cid = cid;
	}

	mknet_assign_default_mac(dev, priv->is_host,
				 priv->is_host ? priv->peer_cid :
				 (u32)(mk_self ? mk_self->id : 1),
				 priv->channel);

	netif_carrier_off(dev);

	spin_lock_irqsave(&mknet_devs_lock, flags);
	list_add_tail(&priv->list, &mknet_devs);
	spin_unlock_irqrestore(&mknet_devs_lock, flags);

	return 0;
}

static void mknet_dev_uninit(struct net_device *dev)
{
	struct mknet_priv *priv = netdev_priv(dev);
	unsigned long flags;

	spin_lock_irqsave(&mknet_devs_lock, flags);
	priv->unregistered = true;
	list_del_init(&priv->list);
	spin_unlock_irqrestore(&mknet_devs_lock, flags);

	netif_napi_del(&priv->napi);
}

static const struct net_device_ops mknet_netdev_ops = {
	.ndo_init		= mknet_dev_init,
	.ndo_uninit		= mknet_dev_uninit,
	.ndo_open		= mknet_open,
	.ndo_stop		= mknet_stop,
	.ndo_start_xmit		= mknet_start_xmit,
	.ndo_get_stats64	= mknet_get_stats64,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_features_check	= passthru_features_check,
};

static void mknet_get_drvinfo(struct net_device *dev,
			      struct ethtool_drvinfo *info)
{
	strscpy(info->driver, DRV_NAME, sizeof(info->driver));
	strscpy(info->version, "1.0", sizeof(info->version));
}

static const struct ethtool_ops mknet_ethtool_ops = {
	.get_drvinfo	= mknet_get_drvinfo,
	.get_link	= ethtool_op_get_link,
	.get_ts_info	= ethtool_op_get_ts_info,
};

#define MKNET_FEATURES (NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_RXCSUM | \
			NETIF_F_HIGHDMA | NETIF_F_GSO_SOFTWARE | \
			NETIF_F_GSO_ENCAP_ALL)

static void mknet_setup(struct net_device *dev)
{
	ether_setup(dev);

	dev->netdev_ops = &mknet_netdev_ops;
	dev->ethtool_ops = &mknet_ethtool_ops;
	dev->needs_free_netdev = true;

	dev->priv_flags &= ~IFF_TX_SKB_SHARING;
	dev->priv_flags |= IFF_LIVE_ADDR_CHANGE;

	dev->features |= MKNET_FEATURES;
	dev->hw_features |= MKNET_FEATURES;
	dev->hw_enc_features |= MKNET_FEATURES;
	dev->vlan_features |= MKNET_FEATURES;

	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = MKNET_MAX_PKT_BYTES - ETH_HLEN - VLAN_HLEN;
	netif_set_tso_max_size(dev, MKNET_MAX_PKT_BYTES - ETH_HLEN - VLAN_HLEN);
	dev->sysfs_groups[0] = &mknet_attr_group;

	eth_hw_addr_random(dev);
}

static const struct nla_policy mknet_nl_policy[IFLA_MKNET_MAX + 1] = {
	[IFLA_MKNET_PEER_CID]	= { .type = NLA_U32 },
	[IFLA_MKNET_CHANNEL]	= { .type = NLA_U32 },
};

static int mknet_validate(struct nlattr *tb[], struct nlattr *data[],
			  struct netlink_ext_ack *extack)
{
	if (tb[IFLA_ADDRESS]) {
		if (nla_len(tb[IFLA_ADDRESS]) != ETH_ALEN)
			return -EINVAL;
		if (!is_valid_ether_addr(nla_data(tb[IFLA_ADDRESS])))
			return -EADDRNOTAVAIL;
	}
	if (data) {
		if (data[IFLA_MKNET_PEER_CID]) {
			u32 cid = nla_get_u32(data[IFLA_MKNET_PEER_CID]);

			if (mknet_on_child() && cid != 0)
				return -EINVAL;
			if (!mknet_on_child() &&
			    (cid == 0 || cid > MKNET_MAX_CID))
				return -EINVAL;
		}
		if (data[IFLA_MKNET_CHANNEL] &&
		    nla_get_u32(data[IFLA_MKNET_CHANNEL]) >= MKNET_MAX_CHANNELS)
			return -EINVAL;
	}
	return 0;
}

static int mknet_newlink(struct net_device *dev,
			 struct rtnl_newlink_params *params,
			 struct netlink_ext_ack *extack)
{
	struct mknet_priv *priv = netdev_priv(dev);
	struct nlattr **data = params->data;

	if (data) {
		if (data[IFLA_MKNET_PEER_CID])
			priv->peer_cid = nla_get_u32(data[IFLA_MKNET_PEER_CID]);
		if (data[IFLA_MKNET_CHANNEL])
			priv->channel = nla_get_u32(data[IFLA_MKNET_CHANNEL]);
	}

	return register_netdevice(dev);
}

static size_t mknet_get_size(const struct net_device *dev)
{
	return nla_total_size(sizeof(u32)) + /* IFLA_MKNET_PEER_CID */
	       nla_total_size(sizeof(u32));  /* IFLA_MKNET_CHANNEL */
}

static int mknet_fill_info(struct sk_buff *skb, const struct net_device *dev)
{
	const struct mknet_priv *priv = netdev_priv(dev);

	if (nla_put_u32(skb, IFLA_MKNET_PEER_CID, READ_ONCE(priv->peer_cid)) ||
	    nla_put_u32(skb, IFLA_MKNET_CHANNEL, READ_ONCE(priv->channel)))
		return -EMSGSIZE;
	return 0;
}

static struct rtnl_link_ops mknet_link_ops __read_mostly = {
	.kind		= DRV_NAME,
	.priv_size	= sizeof(struct mknet_priv),
	.setup		= mknet_setup,
	.maxtype	= IFLA_MKNET_MAX,
	.policy		= mknet_nl_policy,
	.validate	= mknet_validate,
	.newlink	= mknet_newlink,
	.get_size	= mknet_get_size,
	.fill_info	= mknet_fill_info,
};

static int __init mknet_create_child_default(void)
{
	struct net_device *dev;
	int err;

	dev = alloc_netdev(sizeof(struct mknet_priv), "mk%d", NET_NAME_ENUM,
			   mknet_setup);
	if (!dev)
		return -ENOMEM;

	dev->rtnl_link_ops = &mknet_link_ops;
	rtnl_lock();
	err = register_netdevice(dev);
	rtnl_unlock();
	if (err) {
		free_netdev(dev);
		return err;
	}
	return 0;
}

static int __init mknet_init(void)
{
	int ret;

	INIT_WORK(&mknet_ctrl_work, mknet_ctrl_work_fn);
	mknet_wq = alloc_workqueue("mknet-wq", WQ_MEM_RECLAIM | WQ_HIGHPRI, 0);
	if (!mknet_wq)
		return -ENOMEM;

	ret = mk_register_stop_notifier(&mknet_stop_nb);
	if (ret)
		goto err_wq;

	ret = mk_register_msg_handler(MKNET_MSG_TYPE, mknet_msg_handler, NULL);
	if (ret)
		goto err_stop_nb;

	ret = rtnl_link_register(&mknet_link_ops);
	if (ret)
		goto err_msg;

	if (mknet_on_child()) {
		ret = mknet_create_child_default();
		if (ret)
			goto err_rtnl;
	}

	pr_info("Multikernel shared-memory virtual Ethernet (mknet) initialized\n");
	return 0;

err_rtnl:
	rtnl_link_unregister(&mknet_link_ops);
err_msg:
	mk_unregister_msg_handler(MKNET_MSG_TYPE, mknet_msg_handler);
err_stop_nb:
	mk_unregister_stop_notifier(&mknet_stop_nb);
err_wq:
	destroy_workqueue(mknet_wq);
	return ret;
}

static void __exit mknet_exit(void)
{
	struct mknet_ctrl_msg *m, *tmp;
	unsigned long flags;

	/* Unregisters and stops all mknet net_devices cleanly */
	rtnl_link_unregister(&mknet_link_ops);

	mk_unregister_msg_handler(MKNET_MSG_TYPE, mknet_msg_handler);
	mk_unregister_stop_notifier(&mknet_stop_nb);

	cancel_work_sync(&mknet_ctrl_work);
	spin_lock_irqsave(&mknet_ctrl_lock, flags);
	list_for_each_entry_safe(m, tmp, &mknet_ctrl_queue, node) {
		list_del(&m->node);
		kfree(m);
	}
	spin_unlock_irqrestore(&mknet_ctrl_lock, flags);

	destroy_workqueue(mknet_wq);
}

module_init(mknet_init);
module_exit(mknet_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Multikernel shared-memory virtual Ethernet driver");
MODULE_ALIAS_RTNL_LINK(DRV_NAME);
