// SPDX-License-Identifier: GPL-2.0-only
/*
 * Annapurna Labs Alpine integrated Ethernet driver.
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/pci.h>
#include <linux/rtnetlink.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/netdev_queues.h>
#include <net/page_pool/helpers.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define DRV_NAME		"al_eth"
#define AL_ETH_RING_MASK	(AL_ETH_RING_SIZE - 1)
#define AL_ETH_TX_WAKE_THRESH	(AL_ETH_MAX_TX_DESCS * 2)
#define AL_ETH_RESET_INTERVAL	(10 * HZ)
#define AL_ETH_SERVICE_INTERVAL	HZ
#define AL_ETH_TX_TIMER_NS	NSEC_PER_MSEC
#define AL_ETH_UC_FIRST		1
#define AL_ETH_UC_LAST		28
#define AL_ETH_MC_IDX		29
#define AL_ETH_BC_IDX		30
#define AL_ETH_CATCHALL_IDX	31

static const u8 al_eth_mask_all[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const u8 al_eth_mc_bit[ETH_ALEN] = { 0x01 };
static const u8 al_eth_zero[ETH_ALEN];

struct al_eth_ring_totals {
	u64 packets;
	u64 bytes;
	u64 errors;
	u64 alloc_fail;
};

static void al_eth_ring_stat_add(struct al_eth_ring *ring, u64 pkts, u64 bytes)
{
	u64_stats_update_begin(&ring->stats.syncp);
	u64_stats_add(&ring->stats.packets, pkts);
	u64_stats_add(&ring->stats.bytes, bytes);
	u64_stats_update_end(&ring->stats.syncp);
}

static void al_eth_ring_stat_inc(struct al_eth_ring *ring, u64_stats_t *stat)
{
	u64_stats_update_begin(&ring->stats.syncp);
	u64_stats_inc(stat);
	u64_stats_update_end(&ring->stats.syncp);
}

static void al_eth_ring_totals(struct al_eth_ring *ring,
			       struct al_eth_ring_totals *t)
{
	struct al_eth_ring_stats *s = &ring->stats;
	unsigned int start;

	do {
		start = u64_stats_fetch_begin(&s->syncp);
		t->packets = u64_stats_read(&s->packets);
		t->bytes = u64_stats_read(&s->bytes);
		t->errors = u64_stats_read(&s->errors);
		t->alloc_fail = u64_stats_read(&s->alloc_fail);
	} while (u64_stats_fetch_retry(&s->syncp, start));
}

/* Write a 0 bit to the group's mask-clear register to re-arm the vector. */
static void al_eth_unmask(struct al_eth_ring *ring, int grp)
{
	writel(~BIT(ring->qid), ring->adapter->udma + IOFIC_MAIN +
	       IOFIC_GRP(grp) + IOFIC_MASK_CLEAR);
}

static u32 al_eth_ring_advance(struct al_eth_ring *ring)
{
	u32 idx = ring->next_to_use;

	WRITE_ONCE(ring->next_to_use, (idx + 1) & AL_ETH_RING_MASK);
	if (!ring->next_to_use)
		ring->ring_id = (ring->ring_id + 1) & 3;
	return idx;
}

static u32 al_eth_tx_free(struct al_eth_ring *ring)
{
	return (READ_ONCE(ring->next_to_clean) - READ_ONCE(ring->next_to_use) - 1) &
	       AL_ETH_RING_MASK;
}

static void al_eth_tx_unmap(struct device *dev, struct al_eth_tx_buf *buf)
{
	if (!buf->len)
		return;
	if (buf->is_head)
		dma_unmap_single(dev, buf->dma, buf->len, DMA_TO_DEVICE);
	else
		dma_unmap_page(dev, buf->dma, buf->len, DMA_TO_DEVICE);
	buf->len = 0;
}

/* Inside the rate limit, the service task issues the reset later. */
static void al_eth_schedule_reset(struct al_eth_adapter *adapter)
{
	if (jiffies - READ_ONCE(adapter->last_reset) >= AL_ETH_RESET_INTERVAL)
		schedule_work(&adapter->reset_task);
	else
		WRITE_ONCE(adapter->reset_pending, true);
}

/* The L4 protocol index to offload for, or 0 to checksum in software. */
static u32 al_eth_tx_l4_proto(const struct sk_buff *skb)
{
	u8 proto;

	if (skb->encapsulation ||
	    skb_network_offset(skb) > FIELD_MAX(TXMETA_L3_OFF) ||
	    skb_checksum_start_offset(skb) != skb_transport_offset(skb))
		return 0;

	switch (skb->protocol) {
	case htons(ETH_P_IP):
		proto = ip_hdr(skb)->protocol;
		break;
	case htons(ETH_P_IPV6):
		proto = ipv6_hdr(skb)->nexthdr;
		break;
	default:
		return 0;
	}

	if (proto == IPPROTO_TCP &&
	    skb->csum_offset == offsetof(struct tcphdr, check))
		return PROTO_TCP;
	if (proto == IPPROTO_UDP &&
	    skb->csum_offset == offsetof(struct udphdr, check))
		return PROTO_UDP;
	return 0;
}

/* The engine does not pad: the last segment must reach the minimum frame. */
static bool al_eth_tso_ok(const struct sk_buff *skb)
{
	u32 mss = skb_shinfo(skb)->gso_size;
	u32 hdr = skb_tcp_all_headers(skb);
	u32 rem = (skb->len - hdr) % mss;

	return mss <= AL_ETH_TSO_MSS_MAX && (!rem || hdr + rem >= ETH_ZLEN);
}

static netdev_features_t al_eth_features_check(struct sk_buff *skb,
					       struct net_device *dev,
					       netdev_features_t features)
{
	if (skb->ip_summed != CHECKSUM_PARTIAL)
		return features;
	if (!al_eth_tx_l4_proto(skb))
		return features & ~(NETIF_F_CSUM_MASK | NETIF_F_GSO_MASK);
	if (skb_is_gso(skb) && !al_eth_tso_ok(skb))
		return features & ~NETIF_F_GSO_MASK;
	return features;
}

/* Write the packet's meta descriptor; returns its first buffer's word 1. */
static u32 al_eth_tx_meta(struct al_eth_ring *ring, struct sk_buff *skb, u32 l4)
{
	u32 ctrl = FIELD_PREP(TX_L4_PROTO, l4) | TX_L4_CSUM;
	u32 w0 = DESC_FIRST | DESC_INT_EN | DESC_META |
		 FIELD_PREP(DESC_RING_ID, ring->ring_id) |
		 FIELD_PREP(TXMETA_WORDS_VALID, TXMETA_WORD2);
	u32 w2 = FIELD_PREP(TXMETA_L3_LEN, skb_network_header_len(skb)) |
		 FIELD_PREP(TXMETA_L3_OFF, skb_network_offset(skb));
	u32 idx = ring->next_to_use;

	if (skb->protocol == htons(ETH_P_IP))
		ctrl |= FIELD_PREP(TX_L3_PROTO, PROTO_IPV4);
	else
		ctrl |= FIELD_PREP(TX_L3_PROTO, PROTO_IPV6);
	if (l4 == PROTO_TCP)
		w2 |= FIELD_PREP(TXMETA_L4_LEN, tcp_hdr(skb)->doff);

	if (skb_is_gso(skb)) {
		u32 mss = skb_shinfo(skb)->gso_size;

		ctrl |= TX_TSO;
		if (skb->protocol == htons(ETH_P_IP))
			ctrl |= TX_IPV4_CSUM;
		/* The field is split: MSS bits 13:10 in word 0, 9:0 in word 2. */
		w0 |= FIELD_PREP(TXMETA_MSS_HI, mss >> 10);
		w2 |= FIELD_PREP(TXMETA_MSS_LO, mss & 0x3ff);
	} else {
		ctrl |= TX_L4_PARTIAL;
	}

	ring->tx_buf[idx].len = 0;
	ring->tx_buf[idx].skb = NULL;
	ring->desc[idx].len_ctrl = cpu_to_le32(w0);
	ring->desc[idx].meta_ctrl = 0;
	ring->desc[idx].buf_ptr = cpu_to_le64(w2);
	al_eth_ring_advance(ring);
	return ctrl;
}

static void al_eth_tx_timer_arm(struct al_eth_ring *ring)
{
	if (!hrtimer_is_queued(&ring->tx_timer))
		hrtimer_start(&ring->tx_timer, ns_to_ktime(AL_ETH_TX_TIMER_NS),
			      HRTIMER_MODE_REL);
}

static enum hrtimer_restart al_eth_tx_timer(struct hrtimer *t)
{
	struct al_eth_ring *ring = container_of(t, struct al_eth_ring, tx_timer);

	napi_schedule(&ring->napi);
	return HRTIMER_NORESTART;
}

static netdev_tx_t al_eth_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_ring *ring = &adapter->tx_ring[skb_get_queue_mapping(skb)];
	struct netdev_queue *txq = netdev_get_tx_queue(dev, ring->qid);
	struct device *ddev = &adapter->pdev->dev;
	u32 first = ring->next_to_use, idx, flags, len;
	u32 ctrl = 0, l4 = 0;
	int nfrags = skb_shinfo(skb)->nr_frags, ndescs, i;
	struct al_eth_tx_buf *buf;
	dma_addr_t dma;

	if (skb_put_padto(skb, ETH_ZLEN)) {
		dev_core_stats_tx_dropped_inc(dev);
		return NETDEV_TX_OK;
	}
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		l4 = al_eth_tx_l4_proto(skb);
		if (!l4 && skb_checksum_help(skb))
			goto drop;
	}
	if (nfrags + 1 + !!l4 > AL_ETH_MAX_TX_DESCS && skb_linearize(skb))
		goto drop;
	nfrags = skb_shinfo(skb)->nr_frags;
	ndescs = nfrags + 1 + !!l4;
	if (unlikely(al_eth_tx_free(ring) < ndescs)) {
		netif_tx_stop_queue(txq);
		return NETDEV_TX_BUSY;
	}

	flags = DESC_FIRST | DESC_INT_EN;
	if (l4) {
		ctrl = al_eth_tx_meta(ring, skb, l4);
		/* The M2S raises no completion interrupt for INT_EN on a meta descriptor. */
		flags = DESC_INT_EN;
	}
	for (i = -1; i < nfrags; i++) {
		if (i < 0) {
			len = skb_headlen(skb);
			dma = dma_map_single(ddev, skb->data, len, DMA_TO_DEVICE);
		} else {
			const skb_frag_t *frag = &skb_shinfo(skb)->frags[i];

			len = skb_frag_size(frag);
			dma = skb_frag_dma_map(ddev, frag, 0, len, DMA_TO_DEVICE);
		}
		if (dma_mapping_error(ddev, dma))
			goto unmap;

		idx = ring->next_to_use;
		buf = &ring->tx_buf[idx];
		buf->dma = dma;
		buf->len = len;
		buf->is_head = i < 0;
		buf->skb = NULL;
		if (i == nfrags - 1)
			flags |= DESC_LAST;
		ring->desc[idx].len_ctrl = cpu_to_le32(flags | DESC_CONCAT |
				FIELD_PREP(DESC_RING_ID, ring->ring_id) |
				FIELD_PREP(DESC_TX_LEN, len));
		ring->desc[idx].meta_ctrl = cpu_to_le32(ctrl);
		ring->desc[idx].buf_ptr = cpu_to_le64(dma);
		al_eth_ring_advance(ring);
		flags = 0;
		ctrl = 0;
	}

	buf = &ring->tx_buf[first];
	buf->skb = skb;
	buf->ndescs = ndescs;
	buf->pkts = 1;
	buf->bytes = skb->len;
	if (skb_is_gso(skb)) {
		buf->pkts = skb_shinfo(skb)->gso_segs;
		buf->bytes += (buf->pkts - 1) * skb_tcp_all_headers(skb);
	}
	netdev_tx_sent_queue(txq, buf->bytes);
	skb_tx_timestamp(skb);

	/* writel orders the descriptor writes before the doorbell. */
	writel(ndescs, ring->regs + Q_DRTP_INC);
	al_eth_tx_timer_arm(ring);

	netif_txq_maybe_stop(txq, al_eth_tx_free(ring), AL_ETH_MAX_TX_DESCS,
			     AL_ETH_TX_WAKE_THRESH);
	return NETDEV_TX_OK;

unmap:
	while (ring->next_to_use != first) {
		idx = (ring->next_to_use - 1) & AL_ETH_RING_MASK;
		WRITE_ONCE(ring->next_to_use, idx);
		if (idx == AL_ETH_RING_MASK)
			ring->ring_id = (ring->ring_id - 1) & 3;
		al_eth_tx_unmap(ddev, &ring->tx_buf[idx]);
	}
drop:
	dev_kfree_skb_any(skb);
	dev_core_stats_tx_dropped_inc(dev);
	return NETDEV_TX_OK;
}

/* Returns true when the head pointer stopped inside a packet. */
static bool al_eth_tx_clean(struct al_eth_ring *ring, int budget)
{
	struct al_eth_adapter *adapter = ring->adapter;
	struct netdev_queue *txq = netdev_get_tx_queue(adapter->netdev, ring->qid);
	u32 head = readl(ring->regs + Q_CRHP) & AL_ETH_RING_MASK;
	unsigned int pkts = 0, bytes = 0;
	u32 ntc = ring->next_to_clean;
	bool partial = false;

	if (((head - ntc) & AL_ETH_RING_MASK) >
	    ((READ_ONCE(ring->next_to_use) - ntc) & AL_ETH_RING_MASK)) {
		if (net_ratelimit())
			netdev_err(adapter->netdev, "TX queue %d: head %u past tail\n",
				   ring->qid, head);
		al_eth_schedule_reset(adapter);
		return false;
	}
	while (ntc != head) {
		struct al_eth_tx_buf *buf = &ring->tx_buf[ntc];
		struct sk_buff *skb = buf->skb;
		u32 n = buf->ndescs, i;

		if (!skb || !n) {
			if (net_ratelimit())
				netdev_err(adapter->netdev, "TX queue %d: no packet at %u\n",
					   ring->qid, ntc);
			al_eth_schedule_reset(adapter);
			break;
		}
		if (((head - ntc) & AL_ETH_RING_MASK) < n) {
			partial = true;
			break;
		}
		pkts += buf->pkts;
		bytes += buf->bytes;
		for (i = 0; i < n; i++) {
			al_eth_tx_unmap(&adapter->pdev->dev, &ring->tx_buf[ntc]);
			ntc = (ntc + 1) & AL_ETH_RING_MASK;
		}
		buf->skb = NULL;
		napi_consume_skb(skb, budget);
	}
	WRITE_ONCE(ring->next_to_clean, ntc);

	al_eth_ring_stat_add(ring, pkts, bytes);
	netif_txq_completed_wake(txq, pkts, bytes, al_eth_tx_free(ring),
				 AL_ETH_TX_WAKE_THRESH);
	return partial;
}

static int al_eth_tx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_ring *ring = container_of(napi, struct al_eth_ring, napi);

	/* The rest of a packet completes without another interrupt. */
	if (al_eth_tx_clean(ring, budget))
		return budget;
	if (budget && napi_complete_done(napi, 0)) {
		al_eth_unmask(ring, IOFIC_GRP_C);
		if (READ_ONCE(ring->next_to_use) != ring->next_to_clean)
			al_eth_tx_timer_arm(ring);
	}
	return 0;
}

static int al_eth_rx_refill(struct al_eth_ring *ring, gfp_t gfp)
{
	u32 avail = (ring->next_to_clean - ring->next_to_use - 1) &
		    AL_ETH_RING_MASK;
	u32 n;

	for (n = 0; n < avail; n++) {
		u32 idx = ring->next_to_use;
		struct page *page = page_pool_alloc_pages(ring->pool, gfp);

		if (!page) {
			al_eth_ring_stat_inc(ring, &ring->stats.alloc_fail);
			break;
		}
		ring->rx_page[idx] = page;
		ring->desc[idx].len_ctrl = cpu_to_le32(DESC_INT_EN |
				FIELD_PREP(DESC_RING_ID, ring->ring_id) |
				FIELD_PREP(DESC_RX_LEN, AL_ETH_RX_BUF_LEN));
		ring->desc[idx].meta_ctrl = 0;
		ring->desc[idx].buf_ptr = cpu_to_le64(page_pool_get_dma_addr(page) +
						      AL_ETH_RX_HEADROOM);
		al_eth_ring_advance(ring);
	}
	if (n)
		writel(n, ring->regs + Q_DRTP_INC);
	return n == avail ? 0 : -ENOMEM;
}

static void al_eth_rx_csum(struct sk_buff *skb, u32 flags)
{
	u32 l3 = FIELD_GET(CDESC_L3_PROTO, flags);
	u32 l4 = FIELD_GET(CDESC_L4_PROTO, flags);

	if (!(skb->dev->features & NETIF_F_RXCSUM))
		return;
	if (l3 == PROTO_IPV4 && (flags & CDESC_L3_CSUM_ERR))
		return;
	if ((l3 == PROTO_IPV4 || l3 == PROTO_IPV6) &&
	    (l4 == PROTO_TCP || l4 == PROTO_UDP) &&
	    !(flags & CDESC_L4_CSUM_ERR))
		skb->ip_summed = CHECKSUM_UNNECESSARY;
}

/* Only IP frames are hashed: on four tuples for TCP and UDP, else two. */
static void al_eth_rx_hash(struct sk_buff *skb, u32 flags, u32 hash)
{
	u32 l3 = FIELD_GET(CDESC_L3_PROTO, flags);
	u32 l4 = FIELD_GET(CDESC_L4_PROTO, flags);

	if (!(skb->dev->features & NETIF_F_RXHASH) ||
	    (l3 != PROTO_IPV4 && l3 != PROTO_IPV6))
		return;
	/* Spread the 16-bit hash over 32 bits, as reciprocal_scale() wants. */
	hash = FIELD_GET(CDESC_RX_HASH, hash);
	skb_set_hash(skb, hash << 16 ^ hash,
		     l4 == PROTO_TCP || l4 == PROTO_UDP ? PKT_HASH_TYPE_L4 :
		     PKT_HASH_TYPE_L3);
}

/* Returns true when the descriptor ends a frame; counts delivered ones. */
static bool al_eth_rx_one(struct al_eth_ring *ring, struct al_eth_cdesc *cd,
			  u32 *pkts, u32 *bytes)
{
	u32 flags = le32_to_cpu(cd->ctrl_meta);
	u32 len = le32_to_cpu(cd->len) & DESC_RX_LEN;
	struct page *page = ring->rx_page[ring->next_to_clean];
	struct sk_buff *skb = ring->skb;
	void *va = page_address(page);

	ring->rx_page[ring->next_to_clean] = NULL;
	ring->next_to_clean = (ring->next_to_clean + 1) & AL_ETH_RING_MASK;
	page_pool_dma_sync_for_cpu(ring->pool, page, 0, len);

	if (!skb) {
		skb = napi_build_skb(va, PAGE_SIZE);
		if (!skb) {
			page_pool_put_full_page(ring->pool, page, true);
			al_eth_ring_stat_inc(ring, &ring->stats.alloc_fail);
			goto drop_rest;
		}
		skb_mark_for_recycle(skb);
		skb_reserve(skb, AL_ETH_RX_HEADROOM);
		skb_put(skb, len);
		ring->skb = skb;
	} else if (skb_shinfo(skb)->nr_frags < MAX_SKB_FRAGS) {
		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page,
				AL_ETH_RX_HEADROOM, len, PAGE_SIZE);
	} else {
		page_pool_put_full_page(ring->pool, page, true);
		dev_kfree_skb_any(skb);
		ring->skb = NULL;
		al_eth_ring_stat_inc(ring, &ring->stats.errors);
		goto drop_rest;
	}

	if (!(flags & DESC_LAST))
		return false;
	ring->skb = NULL;
	if (flags & (CDESC_ERROR | CDESC_ETH_ERROR)) {
		dev_kfree_skb_any(skb);
		/* The MAC counts the frames it flagged. */
		if (!(flags & CDESC_ETH_ERROR))
			al_eth_ring_stat_inc(ring, &ring->stats.errors);
		return true;
	}

	*pkts += 1;
	*bytes += skb->len;
	skb->protocol = eth_type_trans(skb, ring->adapter->netdev);
	al_eth_rx_csum(skb, flags);
	al_eth_rx_hash(skb, flags, le32_to_cpu(cd->len));
	skb_record_rx_queue(skb, ring->qid);
	napi_gro_receive(&ring->napi, skb);
	return true;

drop_rest:
	if (!(flags & DESC_LAST))
		ring->skb = ERR_PTR(-ENOMEM);
	return flags & DESC_LAST;
}

/* TX completion interrupts can be lost, so RX work also reaps the TX rings. */
static void al_eth_kick_tx(struct al_eth_adapter *adapter)
{
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *tx = &adapter->tx_ring[q];

		if (READ_ONCE(tx->next_to_use) != READ_ONCE(tx->next_to_clean) &&
		    !napi_is_scheduled(&tx->napi))
			napi_schedule(&tx->napi);
	}
}

static int al_eth_rx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_ring *ring = container_of(napi, struct al_eth_ring, napi);
	u32 done = 0, pkts = 0, bytes = 0;

	if (!budget)
		return 0;
	while (done < budget) {
		struct al_eth_cdesc *cd = &ring->cdesc[ring->cdesc_next];
		u32 flags = le32_to_cpu(READ_ONCE(cd->ctrl_meta));

		if (FIELD_GET(DESC_RING_ID, flags) != ring->comp_ring_id)
			break;
		dma_rmb();

		ring->cdesc_next = (ring->cdesc_next + 1) & AL_ETH_RING_MASK;
		if (!ring->cdesc_next)
			ring->comp_ring_id = (ring->comp_ring_id + 1) & 3;

		if (IS_ERR(ring->skb)) {
			/* Discard the rest of a frame we could not build. */
			page_pool_put_full_page(ring->pool,
						ring->rx_page[ring->next_to_clean],
						true);
			ring->rx_page[ring->next_to_clean] = NULL;
			ring->next_to_clean = (ring->next_to_clean + 1) &
					      AL_ETH_RING_MASK;
			if (flags & DESC_LAST) {
				ring->skb = NULL;
				done++;
			}
			continue;
		}
		if (al_eth_rx_one(ring, cd, &pkts, &bytes))
			done++;
	}
	al_eth_ring_stat_add(ring, pkts, bytes);
	if (done)
		al_eth_kick_tx(ring->adapter);

	/* An empty ring raises no interrupt: the service task refills it. */
	if (al_eth_rx_refill(ring, GFP_ATOMIC | __GFP_NOWARN) &&
	    ring->next_to_use == ring->next_to_clean) {
		WRITE_ONCE(ring->refill_pending, true);
		if (net_ratelimit())
			netdev_warn(ring->adapter->netdev,
				    "RX queue %d out of buffers\n", ring->qid);
	}
	if (done < budget && napi_complete_done(napi, done))
		al_eth_unmask(ring, IOFIC_GRP_B);
	return done;
}

static irqreturn_t al_eth_queue_irq(int irq, void *data)
{
	struct al_eth_ring *ring = data;

	WRITE_ONCE(ring->irqs, ring->irqs + 1);
	napi_schedule_irqoff(&ring->napi);
	return IRQ_HANDLED;
}

static void al_eth_check_udma(struct al_eth_adapter *adapter)
{
	u32 m2s, s2m;

	al_eth_udma_errors(adapter, &m2s, &s2m);
	if (!m2s && !s2m)
		return;
	if (net_ratelimit())
		netdev_err(adapter->netdev, "UDMA error: TX %#x RX %#x\n",
			   m2s, s2m);
	al_eth_schedule_reset(adapter);
}

static irqreturn_t al_eth_mgmt_irq(int irq, void *data)
{
	struct al_eth_adapter *adapter = data;

	al_eth_check_udma(adapter);
	writel(~IOFIC_A_GRP_D_SUM, adapter->udma + IOFIC_MAIN +
	       IOFIC_GRP(IOFIC_GRP_A) + IOFIC_MASK_CLEAR);
	return IRQ_HANDLED;
}

static void al_eth_free_rings(struct al_eth_adapter *adapter)
{
	struct device *dev = &adapter->pdev->dev;
	size_t dsize = AL_ETH_RING_SIZE * sizeof(struct al_eth_desc);
	int q, i;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *tx = &adapter->tx_ring[q];
		struct al_eth_ring *rx = &adapter->rx_ring[q];

		if (tx->tx_buf) {
			for (i = 0; i < AL_ETH_RING_SIZE; i++) {
				al_eth_tx_unmap(dev, &tx->tx_buf[i]);
				dev_kfree_skb_any(tx->tx_buf[i].skb);
			}
			netdev_tx_reset_queue(netdev_get_tx_queue(adapter->netdev, q));
		}
		kfree(tx->tx_buf);
		tx->tx_buf = NULL;
		if (tx->desc)
			dma_free_coherent(dev, dsize, tx->desc, tx->desc_dma);
		tx->desc = NULL;

		if (rx->rx_page) {
			for (i = 0; i < AL_ETH_RING_SIZE; i++)
				if (rx->rx_page[i])
					page_pool_put_full_page(rx->pool,
								rx->rx_page[i],
								false);
		}
		if (!IS_ERR_OR_NULL(rx->skb))
			dev_kfree_skb_any(rx->skb);
		rx->skb = NULL;
		kfree(rx->rx_page);
		rx->rx_page = NULL;
		if (rx->pool)
			page_pool_destroy(rx->pool);
		rx->pool = NULL;
		if (rx->desc)
			dma_free_coherent(dev, dsize, rx->desc, rx->desc_dma);
		rx->desc = NULL;
		if (rx->cdesc)
			dma_free_coherent(dev, AL_ETH_RING_SIZE *
					  sizeof(struct al_eth_cdesc),
					  rx->cdesc, rx->cdesc_dma);
		rx->cdesc = NULL;
	}
}

static void al_eth_ring_reset(struct al_eth_ring *ring)
{
	ring->next_to_use = 0;
	ring->next_to_clean = 0;
	ring->ring_id = 1;
	ring->comp_ring_id = 1;
}

static int al_eth_alloc_rings(struct al_eth_adapter *adapter)
{
	struct device *dev = &adapter->pdev->dev;
	size_t dsize = AL_ETH_RING_SIZE * sizeof(struct al_eth_desc);
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *tx = &adapter->tx_ring[q];
		struct al_eth_ring *rx = &adapter->rx_ring[q];
		struct page_pool_params pp = {
			.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
			.pool_size = AL_ETH_RING_SIZE,
			.nid = NUMA_NO_NODE,
			.dev = dev,
			.napi = &rx->napi,
			.netdev = adapter->netdev,
			.queue_idx = q,
			.dma_dir = DMA_FROM_DEVICE,
			.offset = AL_ETH_RX_HEADROOM,
			.max_len = AL_ETH_RX_BUF_LEN,
		};

		al_eth_ring_reset(tx);
		al_eth_ring_reset(rx);
		rx->cdesc_next = 0;

		tx->tx_buf = kcalloc(AL_ETH_RING_SIZE, sizeof(*tx->tx_buf),
				     GFP_KERNEL);
		tx->desc = dma_alloc_coherent(dev, dsize, &tx->desc_dma,
					      GFP_KERNEL);
		rx->rx_page = kcalloc(AL_ETH_RING_SIZE, sizeof(*rx->rx_page),
				      GFP_KERNEL);
		rx->desc = dma_alloc_coherent(dev, dsize, &rx->desc_dma,
					      GFP_KERNEL);
		rx->cdesc = dma_alloc_coherent(dev, AL_ETH_RING_SIZE *
					       sizeof(struct al_eth_cdesc),
					       &rx->cdesc_dma, GFP_KERNEL);
		if (!tx->tx_buf || !tx->desc || !rx->rx_page || !rx->desc ||
		    !rx->cdesc)
			goto err;
		rx->pool = page_pool_create(&pp);
		if (IS_ERR(rx->pool)) {
			rx->pool = NULL;
			goto err;
		}
	}
	return 0;
err:
	al_eth_free_rings(adapter);
	return -ENOMEM;
}

static int al_eth_request_queue_irq(struct al_eth_ring *ring, int vec, bool rx)
{
	struct al_eth_adapter *adapter = ring->adapter;
	int irq = pci_irq_vector(adapter->pdev, vec);
	int ret;

	snprintf(ring->irq_name, sizeof(ring->irq_name), "%s-%s%d",
		 netdev_name(adapter->netdev), rx ? "rx" : "tx", ring->qid);
	ret = request_irq(irq, al_eth_queue_irq, 0, ring->irq_name, ring);
	if (!ret)
		netif_napi_set_irq(&ring->napi, irq);
	return ret;
}

static void al_eth_free_queue_irq(struct al_eth_ring *ring, int vec)
{
	netif_napi_set_irq(&ring->napi, -1);
	free_irq(pci_irq_vector(ring->adapter->pdev, vec), ring);
}

static void al_eth_free_irqs(struct al_eth_adapter *adapter)
{
	int q;

	free_irq(pci_irq_vector(adapter->pdev, AL_ETH_MSIX_MGMT), adapter);
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		al_eth_free_queue_irq(&adapter->rx_ring[q], AL_ETH_MSIX_RX(q));
		al_eth_free_queue_irq(&adapter->tx_ring[q], AL_ETH_MSIX_TX(q));
	}
}

static int al_eth_request_irqs(struct al_eth_adapter *adapter)
{
	int q, ret;

	snprintf(adapter->irq_name, sizeof(adapter->irq_name), "%s-mgmt",
		 netdev_name(adapter->netdev));
	ret = request_irq(pci_irq_vector(adapter->pdev, AL_ETH_MSIX_MGMT),
			  al_eth_mgmt_irq, 0, adapter->irq_name, adapter);
	if (ret)
		return ret;
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		ret = al_eth_request_queue_irq(&adapter->rx_ring[q],
					       AL_ETH_MSIX_RX(q), true);
		if (ret)
			goto err;
		ret = al_eth_request_queue_irq(&adapter->tx_ring[q],
					       AL_ETH_MSIX_TX(q), false);
		if (ret) {
			al_eth_free_queue_irq(&adapter->rx_ring[q],
					      AL_ETH_MSIX_RX(q));
			goto err;
		}
	}
	return 0;
err:
	while (--q >= 0) {
		al_eth_free_queue_irq(&adapter->rx_ring[q], AL_ETH_MSIX_RX(q));
		al_eth_free_queue_irq(&adapter->tx_ring[q], AL_ETH_MSIX_TX(q));
	}
	free_irq(pci_irq_vector(adapter->pdev, AL_ETH_MSIX_MGMT), adapter);
	return ret;
}

static void al_eth_napi_enable(struct al_eth_adapter *adapter, bool enable)
{
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		if (enable) {
			napi_enable(&adapter->rx_ring[q].napi);
			napi_enable(&adapter->tx_ring[q].napi);
		} else {
			napi_disable(&adapter->rx_ring[q].napi);
			napi_disable(&adapter->tx_ring[q].napi);
		}
	}
}

/* Fold the MAC counters into the totals; @s, if given, gets a copy. */
static void al_eth_mac_stats_get(struct al_eth_adapter *adapter, u64 *s)
{
	spin_lock_bh(&adapter->stats_lock);
	if (adapter->stats_live)
		al_eth_mac_stats_update(adapter, true);
	if (s)
		memcpy(s, adapter->mac_stats, sizeof(adapter->mac_stats));
	spin_unlock_bh(&adapter->stats_lock);
}

static void al_eth_stats_start(struct al_eth_adapter *adapter)
{
	spin_lock_bh(&adapter->stats_lock);
	al_eth_mac_stats_update(adapter, false);
	adapter->stats_live = true;
	spin_unlock_bh(&adapter->stats_lock);
}

/* The next reset clears the counters: take what they hold now. */
static void al_eth_stats_stop(struct al_eth_adapter *adapter)
{
	al_eth_mac_stats_get(adapter, NULL);
	spin_lock_bh(&adapter->stats_lock);
	adapter->stats_live = false;
	spin_unlock_bh(&adapter->stats_lock);
}

/* A vector masked with no poll pending, for two checks running, never fires. */
static void al_eth_check_stall(struct al_eth_ring *ring, int grp)
{
	struct al_eth_adapter *adapter = ring->adapter;
	u32 mask = readl(adapter->udma + IOFIC_MAIN + IOFIC_GRP(grp) +
			 IOFIC_MASK);
	u32 irqs = READ_ONCE(ring->irqs);
	bool stuck = (mask & BIT(ring->qid)) && irqs == ring->irqs_seen &&
		     !napi_is_scheduled(&ring->napi);

	ring->irqs_seen = irqs;
	if (!stuck || !ring->stall_seen) {
		ring->stall_seen = stuck;
		return;
	}
	ring->stall_seen = false;
	netdev_warn(adapter->netdev, "%s queue %d stalled, polling\n",
		    grp == IOFIC_GRP_B ? "RX" : "TX", ring->qid);
	napi_schedule(&ring->napi);
}

static void al_eth_service_task(struct work_struct *work)
{
	struct al_eth_adapter *adapter =
		container_of(to_delayed_work(work), struct al_eth_adapter,
			     service_task);
	unsigned long delay = AL_ETH_SERVICE_INTERVAL;
	int q;

	al_eth_check_udma(adapter);
	if (al_eth_udma_aborted(adapter)) {
		if (net_ratelimit())
			netdev_err(adapter->netdev, "UDMA aborted\n");
		al_eth_schedule_reset(adapter);
	}
	if (READ_ONCE(adapter->reset_pending) &&
	    jiffies - READ_ONCE(adapter->last_reset) >= AL_ETH_RESET_INTERVAL) {
		WRITE_ONCE(adapter->reset_pending, false);
		schedule_work(&adapter->reset_task);
	}
	if (++adapter->service_runs % 10 == 0)
		al_eth_mac_stats_get(adapter, NULL);
	local_bh_disable();
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *rx = &adapter->rx_ring[q];

		al_eth_check_stall(rx, IOFIC_GRP_B);
		al_eth_check_stall(&adapter->tx_ring[q], IOFIC_GRP_C);
		if (READ_ONCE(rx->refill_pending)) {
			WRITE_ONCE(rx->refill_pending, false);
			napi_schedule(&rx->napi);
			delay = HZ / 10;
		}
	}
	local_bh_enable();
	schedule_delayed_work(&adapter->service_task, delay);
}

static void al_eth_set_rx_mode(struct net_device *dev);

static int al_eth_up(struct al_eth_adapter *adapter)
{
	struct net_device *dev = adapter->netdev;
	int q, ret;

	ret = al_eth_alloc_rings(adapter);
	if (ret)
		return ret;
	al_eth_flr(adapter);
	ret = al_eth_hw_init(adapter);
	if (ret)
		goto err_rings;
	al_eth_stats_start(adapter);

	al_eth_mac_table_set(adapter, 0, dev->dev_addr, al_eth_mask_all, true);
	al_eth_mac_table_set(adapter, AL_ETH_BC_IDX, dev->broadcast,
			     al_eth_mask_all, true);

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *rx = &adapter->rx_ring[q];

		al_eth_tx_queue_init(&adapter->tx_ring[q]);
		al_eth_rx_queue_init(rx);
		al_eth_rx_refill(rx, GFP_KERNEL);
		rx->refill_pending = rx->next_to_use == rx->next_to_clean;
		rx->irqs_seen = rx->irqs;
		rx->stall_seen = false;
		adapter->tx_ring[q].irqs_seen = adapter->tx_ring[q].irqs;
		adapter->tx_ring[q].stall_seen = false;
	}
	adapter->reset_pending = false;

	al_eth_irq_config(adapter);
	ret = al_eth_request_irqs(adapter);
	if (ret)
		goto err_hw;
	al_eth_napi_enable(adapter, true);
	al_eth_irq_unmask_all(adapter);
	netif_addr_lock_bh(dev);
	adapter->up = true;
	al_eth_set_rx_mode(dev);
	netif_addr_unlock_bh(dev);
	al_eth_mac_start(adapter);
	phylink_start(adapter->phylink);
	netif_tx_start_all_queues(dev);
	schedule_delayed_work(&adapter->service_task, AL_ETH_SERVICE_INTERVAL);
	return 0;

err_hw:
	al_eth_stats_stop(adapter);
	al_eth_hw_stop(adapter);
err_rings:
	al_eth_free_rings(adapter);
	return ret;
}

static void al_eth_down(struct al_eth_adapter *adapter)
{
	struct pci_dev *pdev = adapter->pdev;
	int q;

	if (!adapter->up)
		return;
	netif_addr_lock_bh(adapter->netdev);
	adapter->up = false;
	netif_addr_unlock_bh(adapter->netdev);
	cancel_delayed_work_sync(&adapter->service_task);
	phylink_stop(adapter->phylink);
	netif_tx_disable(adapter->netdev);
	al_eth_napi_enable(adapter, false);
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++)
		hrtimer_cancel(&adapter->tx_ring[q].tx_timer);
	al_eth_irq_mask_all(adapter);
	synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_MGMT));
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)));
		synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_TX(q)));
	}
	al_eth_hw_stop(adapter);
	al_eth_stats_stop(adapter);
	al_eth_free_irqs(adapter);
	al_eth_free_rings(adapter);
}

static int al_eth_open(struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	int ret;

	ret = phylink_of_phy_connect(adapter->phylink,
				     adapter->pdev->dev.of_node, 0);
	if (ret) {
		netdev_err(dev, "cannot connect PHY: %d\n", ret);
		return ret;
	}
	ret = al_eth_up(adapter);
	if (ret)
		phylink_disconnect_phy(adapter->phylink);
	return ret;
}

static int al_eth_stop(struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	al_eth_down(adapter);
	phylink_disconnect_phy(adapter->phylink);
	return 0;
}

/* A failed restart leaves the port down; closing it then only drops the PHY. */
static void al_eth_reset_task(struct work_struct *work)
{
	struct al_eth_adapter *adapter =
		container_of(work, struct al_eth_adapter, reset_task);

	rtnl_lock();
	if (netif_running(adapter->netdev) && adapter->up) {
		WRITE_ONCE(adapter->last_reset, jiffies);
		netdev_warn(adapter->netdev, "resetting\n");
		al_eth_down(adapter);
		if (al_eth_up(adapter))
			dev_close(adapter->netdev);
	}
	rtnl_unlock();
}

static void al_eth_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	al_eth_schedule_reset(netdev_priv(dev));
}

static void al_eth_set_rx_mode(struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	bool promisc = dev->flags & IFF_PROMISC;
	struct netdev_hw_addr *ha;
	int idx = AL_ETH_UC_FIRST;

	/* Called under netif_addr_lock, which also covers adapter->up. */
	if (!adapter->up)
		return;
	if (netdev_uc_count(dev) > AL_ETH_UC_LAST - AL_ETH_UC_FIRST + 1)
		promisc = true;
	if (!promisc)
		netdev_for_each_uc_addr(ha, dev)
			al_eth_mac_table_set(adapter, idx++, ha->addr,
					     al_eth_mask_all, true);
	for (; idx <= AL_ETH_UC_LAST; idx++)
		al_eth_mac_table_clear(adapter, idx);

	if ((dev->flags & IFF_ALLMULTI) || !netdev_mc_empty(dev))
		al_eth_mac_table_set(adapter, AL_ETH_MC_IDX, al_eth_mc_bit,
				     al_eth_mc_bit, true);
	else
		al_eth_mac_table_clear(adapter, AL_ETH_MC_IDX);

	al_eth_mac_table_set(adapter, AL_ETH_CATCHALL_IDX, al_eth_zero, al_eth_zero,
			     promisc);
}

static int al_eth_set_mac_address(struct net_device *dev, void *p)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	int ret = eth_mac_addr(dev, p);

	if (ret)
		return ret;
	netif_addr_lock_bh(dev);
	if (adapter->up)
		al_eth_mac_table_set(adapter, 0, dev->dev_addr,
				     al_eth_mask_all, true);
	netif_addr_unlock_bh(dev);
	return 0;
}

static int al_eth_change_mtu(struct net_device *dev, int mtu)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	WRITE_ONCE(dev->mtu, mtu);
	if (netif_running(dev))
		al_eth_set_frame_len(adapter, mtu);
	return 0;
}

static void al_eth_get_stats64(struct net_device *dev,
			       struct rtnl_link_stats64 *s)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_ring_totals t;
	u64 m[AL_MS_NUM];
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		al_eth_ring_totals(&adapter->tx_ring[q], &t);
		s->tx_packets += t.packets;
		s->tx_bytes += t.bytes;

		al_eth_ring_totals(&adapter->rx_ring[q], &t);
		s->rx_packets += t.packets;
		s->rx_bytes += t.bytes;
		s->rx_errors += t.errors;
		s->rx_dropped += t.alloc_fail;
	}

	al_eth_mac_stats_get(adapter, m);
	s->multicast = m[AL_MS_RX_MCAST];
	s->rx_errors += m[AL_MS_IN_ERR];
	s->tx_errors = m[AL_MS_OUT_ERR];
	s->rx_crc_errors = m[AL_MS_FCS_ERR];
	s->rx_frame_errors = m[AL_MS_ALIGN_ERR];
	s->rx_length_errors = m[AL_MS_UNDERSIZE] + m[AL_MS_OVERSIZE] +
			      m[AL_MS_FRAGMENTS] + m[AL_MS_JABBERS];
	s->rx_missed_errors = m[AL_MS_DROP];
}

static int al_eth_ioctl(struct net_device *dev, struct ifreq *ifr, int cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	return phylink_mii_ioctl(adapter->phylink, ifr, cmd);
}

static const struct net_device_ops al_eth_netdev_ops = {
	.ndo_open		= al_eth_open,
	.ndo_stop		= al_eth_stop,
	.ndo_start_xmit		= al_eth_start_xmit,
	.ndo_features_check	= al_eth_features_check,
	.ndo_set_rx_mode	= al_eth_set_rx_mode,
	.ndo_set_mac_address	= al_eth_set_mac_address,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_change_mtu		= al_eth_change_mtu,
	.ndo_tx_timeout		= al_eth_tx_timeout,
	.ndo_get_stats64	= al_eth_get_stats64,
	.ndo_eth_ioctl		= al_eth_ioctl,
};

static void al_eth_get_queue_stats_rx(struct net_device *dev, int idx,
				      struct netdev_queue_stats_rx *rx)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_ring_totals t;

	al_eth_ring_totals(&adapter->rx_ring[idx], &t);
	rx->packets = t.packets;
	rx->bytes = t.bytes;
	rx->alloc_fail = t.alloc_fail;
}

static void al_eth_get_queue_stats_tx(struct net_device *dev, int idx,
				      struct netdev_queue_stats_tx *tx)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_ring_totals t;

	al_eth_ring_totals(&adapter->tx_ring[idx], &t);
	tx->packets = t.packets;
	tx->bytes = t.bytes;
}

/* All queues always exist, so nothing is counted outside them. */
static void al_eth_get_base_stats(struct net_device *dev,
				  struct netdev_queue_stats_rx *rx,
				  struct netdev_queue_stats_tx *tx)
{
	rx->packets = 0;
	rx->bytes = 0;
	rx->alloc_fail = 0;
	tx->packets = 0;
	tx->bytes = 0;
}

static const struct netdev_stat_ops al_eth_stat_ops = {
	.get_queue_stats_rx	= al_eth_get_queue_stats_rx,
	.get_queue_stats_tx	= al_eth_get_queue_stats_tx,
	.get_base_stats		= al_eth_get_base_stats,
};

static void al_eth_get_drvinfo(struct net_device *dev,
			       struct ethtool_drvinfo *info)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	strscpy(info->driver, DRV_NAME, sizeof(info->driver));
	strscpy(info->bus_info, pci_name(adapter->pdev), sizeof(info->bus_info));
}

static int al_eth_get_link_ksettings(struct net_device *dev,
				     struct ethtool_link_ksettings *cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	return phylink_ethtool_ksettings_get(adapter->phylink, cmd);
}

static int al_eth_set_link_ksettings(struct net_device *dev,
				     const struct ethtool_link_ksettings *cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	return phylink_ethtool_ksettings_set(adapter->phylink, cmd);
}

static int al_eth_nway_reset(struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	return phylink_ethtool_nway_reset(adapter->phylink);
}

static void al_eth_get_pauseparam(struct net_device *dev,
				  struct ethtool_pauseparam *pause)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	phylink_ethtool_get_pauseparam(adapter->phylink, pause);
}

static int al_eth_set_pauseparam(struct net_device *dev,
				 struct ethtool_pauseparam *pause)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	return phylink_ethtool_set_pauseparam(adapter->phylink, pause);
}

static void al_eth_get_ringparam(struct net_device *dev,
				 struct ethtool_ringparam *ring,
				 struct kernel_ethtool_ringparam *kring,
				 struct netlink_ext_ack *extack)
{
	ring->rx_max_pending = AL_ETH_RING_SIZE;
	ring->tx_max_pending = AL_ETH_RING_SIZE;
	ring->rx_pending = AL_ETH_RING_SIZE;
	ring->tx_pending = AL_ETH_RING_SIZE;
}

static void al_eth_get_channels(struct net_device *dev,
				struct ethtool_channels *ch)
{
	ch->max_rx = AL_ETH_NUM_QUEUES;
	ch->max_tx = AL_ETH_NUM_QUEUES;
	ch->rx_count = AL_ETH_NUM_QUEUES;
	ch->tx_count = AL_ETH_NUM_QUEUES;
}

/* 802.3 octet counts exclude addresses, type, FCS and VLAN tags. */
static u64 al_eth_octets(struct al_eth_adapter *adapter, const u64 *m,
			 int octets, int frames, int vlan)
{
	if (!adapter->advanced)
		return m[octets];
	return m[octets] - 18 * m[frames] - 4 * m[vlan];
}

static void al_eth_get_eth_mac_stats(struct net_device *dev,
				     struct ethtool_eth_mac_stats *mac)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	u64 m[AL_MS_NUM];

	al_eth_mac_stats_get(adapter, m);
	mac->FramesTransmittedOK = m[AL_MS_TX_FRAMES];
	mac->FramesReceivedOK = m[AL_MS_RX_FRAMES];
	mac->FrameCheckSequenceErrors = m[AL_MS_FCS_ERR];
	mac->AlignmentErrors = m[AL_MS_ALIGN_ERR];
	mac->OctetsTransmittedOK = al_eth_octets(adapter, m, AL_MS_TX_OCTETS,
						 AL_MS_TX_FRAMES, AL_MS_TX_VLAN);
	mac->OctetsReceivedOK = al_eth_octets(adapter, m, AL_MS_RX_OCTETS,
					      AL_MS_RX_FRAMES, AL_MS_RX_VLAN);
	mac->MulticastFramesXmittedOK = m[AL_MS_TX_MCAST];
	mac->BroadcastFramesXmittedOK = m[AL_MS_TX_BCAST];
	mac->MulticastFramesReceivedOK = m[AL_MS_RX_MCAST];
	mac->BroadcastFramesReceivedOK = m[AL_MS_RX_BCAST];
	if (adapter->advanced) {
		mac->InRangeLengthErrors = m[AL_MS_IN_RANGE];
		mac->FrameTooLongErrors = m[AL_MS_TOO_LONG];
	}
}

static void al_eth_get_pause_stats(struct net_device *dev,
				   struct ethtool_pause_stats *pause)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	u64 m[AL_MS_NUM];

	al_eth_mac_stats_get(adapter, m);
	pause->tx_pause_frames = m[AL_MS_TX_PAUSE];
	pause->rx_pause_frames = m[AL_MS_RX_PAUSE];
}

static const struct ethtool_rmon_hist_range al_eth_rmon_ranges[] = {
	{    64,    64 },
	{    65,   127 },
	{   128,   255 },
	{   256,   511 },
	{   512,  1023 },
	{  1024,  1518 },
	{  1519, AL_ETH_MAX_FRAME },
	{}
};

static void al_eth_get_rmon_stats(struct net_device *dev,
				  struct ethtool_rmon_stats *rmon,
				  const struct ethtool_rmon_hist_range **ranges)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	u64 m[AL_MS_NUM];
	int i;

	al_eth_mac_stats_get(adapter, m);
	rmon->undersize_pkts = m[AL_MS_UNDERSIZE];
	rmon->oversize_pkts = m[AL_MS_OVERSIZE];
	rmon->fragments = m[AL_MS_FRAGMENTS];
	rmon->jabbers = m[AL_MS_JABBERS];
	for (i = 0; i < ARRAY_SIZE(al_eth_rmon_ranges) - 1; i++)
		rmon->hist[i] = m[AL_MS_HIST + i];
	*ranges = al_eth_rmon_ranges;
}

static u32 al_eth_get_rx_ring_count(struct net_device *dev)
{
	return AL_ETH_NUM_QUEUES;
}

static u32 al_eth_get_rxfh_key_size(struct net_device *dev)
{
	return AL_ETH_RSS_KEY_SIZE;
}

static u32 al_eth_get_rxfh_indir_size(struct net_device *dev)
{
	return AL_ETH_RSS_INDIR_SIZE;
}

static int al_eth_get_rxfh(struct net_device *dev,
			   struct ethtool_rxfh_param *rxfh)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	int i;

	rxfh->hfunc = ETH_RSS_HASH_TOP;
	if (rxfh->key)
		memcpy(rxfh->key, adapter->rss_key, AL_ETH_RSS_KEY_SIZE);
	if (rxfh->indir)
		for (i = 0; i < AL_ETH_RSS_INDIR_SIZE; i++)
			rxfh->indir[i] = adapter->rss_indir[i];
	return 0;
}

static int al_eth_set_rxfh(struct net_device *dev,
			   struct ethtool_rxfh_param *rxfh,
			   struct netlink_ext_ack *extack)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	int i;

	if (rxfh->hfunc != ETH_RSS_HASH_NO_CHANGE &&
	    rxfh->hfunc != ETH_RSS_HASH_TOP)
		return -EOPNOTSUPP;
	if (rxfh->key)
		memcpy(adapter->rss_key, rxfh->key, AL_ETH_RSS_KEY_SIZE);
	if (rxfh->indir)
		for (i = 0; i < AL_ETH_RSS_INDIR_SIZE; i++)
			adapter->rss_indir[i] = rxfh->indir[i];
	if (netif_running(dev))
		al_eth_rss_write(adapter);
	return 0;
}

static const struct ethtool_ops al_eth_ethtool_ops = {
	.get_drvinfo		= al_eth_get_drvinfo,
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= al_eth_get_link_ksettings,
	.set_link_ksettings	= al_eth_set_link_ksettings,
	.nway_reset		= al_eth_nway_reset,
	.get_pauseparam		= al_eth_get_pauseparam,
	.set_pauseparam		= al_eth_set_pauseparam,
	.get_ringparam		= al_eth_get_ringparam,
	.get_channels		= al_eth_get_channels,
	.get_eth_mac_stats	= al_eth_get_eth_mac_stats,
	.get_pause_stats	= al_eth_get_pause_stats,
	.get_rmon_stats		= al_eth_get_rmon_stats,
	.get_rx_ring_count	= al_eth_get_rx_ring_count,
	.get_rxfh_key_size	= al_eth_get_rxfh_key_size,
	.get_rxfh_indir_size	= al_eth_get_rxfh_indir_size,
	.get_rxfh		= al_eth_get_rxfh,
	.set_rxfh		= al_eth_set_rxfh,
};

static struct al_eth_adapter *to_adapter(struct phylink_config *config)
{
	return netdev_priv(to_net_dev(config->dev));
}

static void al_eth_mac_config_phylink(struct phylink_config *config,
				      unsigned int mode,
				      const struct phylink_link_state *state)
{
}

static void al_eth_mac_link_down(struct phylink_config *config,
				 unsigned int mode, phy_interface_t interface)
{
}

static void al_eth_mac_link_up_phylink(struct phylink_config *config,
				       struct phy_device *phy,
				       unsigned int mode,
				       phy_interface_t interface, int speed,
				       int duplex, bool tx_pause, bool rx_pause)
{
	al_eth_mac_link_up(to_adapter(config), speed, duplex, tx_pause,
			   rx_pause);
}

static const struct phylink_mac_ops al_eth_phylink_ops = {
	.mac_config	= al_eth_mac_config_phylink,
	.mac_link_down	= al_eth_mac_link_down,
	.mac_link_up	= al_eth_mac_link_up_phylink,
};

static int al_eth_phylink_create(struct al_eth_adapter *adapter)
{
	struct phylink_config *config = &adapter->phylink_config;
	struct device_node *np = adapter->pdev->dev.of_node;
	struct phylink *pl;

	config->dev = &adapter->netdev->dev;
	config->type = PHYLINK_NETDEV;
	config->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE;
	if (adapter->advanced) {
		config->mac_capabilities |= MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_10GBASER,
			  config->supported_interfaces);
	} else {
		config->mac_capabilities |= MAC_10 | MAC_100 | MAC_1000FD;
		phy_interface_set_rgmii(config->supported_interfaces);
	}

	pl = phylink_create(config, of_fwnode_handle(np), adapter->phy_mode,
			    &al_eth_phylink_ops);
	if (IS_ERR(pl))
		return PTR_ERR(pl);
	adapter->phylink = pl;
	return 0;
}

/* A PHY on another port's MDIO bus must go before that port does. */
static int al_eth_link_phy_owner(struct al_eth_adapter *adapter)
{
	struct device *dev = &adapter->pdev->dev;
	struct device_node *phy_np;
	struct phy_device *phy;
	struct device *owner;
	int ret = 0;

	phy_np = of_parse_phandle(dev->of_node, "phy-handle", 0);
	if (!phy_np)
		return 0;
	phy = of_phy_find_device(phy_np);
	if (!phy)
		ret = dev_err_probe(dev, -EPROBE_DEFER, "PHY %pOF not registered\n",
				    phy_np);
	of_node_put(phy_np);
	if (!phy)
		return ret;
	owner = phy->mdio.bus->parent;
	if (owner != dev &&
	    !device_link_add(dev, owner, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -EINVAL;
	put_device(&phy->mdio.dev);
	return ret;
}

static void al_eth_rings_init(struct al_eth_adapter *adapter)
{
	struct net_device *dev = adapter->netdev;
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring *tx = &adapter->tx_ring[q];
		struct al_eth_ring *rx = &adapter->rx_ring[q];

		tx->adapter = adapter;
		tx->qid = q;
		tx->regs = adapter->udma + UDMA_M2S + UDMA_Q(q);
		u64_stats_init(&tx->stats.syncp);
		netif_napi_add_tx(dev, &tx->napi, al_eth_tx_poll);
		hrtimer_setup(&tx->tx_timer, al_eth_tx_timer, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL);
		rx->adapter = adapter;
		rx->qid = q;
		rx->regs = adapter->udma + UDMA_S2M + UDMA_Q(q);
		u64_stats_init(&rx->stats.syncp);
		netif_napi_add(dev, &rx->napi, al_eth_rx_poll);
	}
}

static int al_eth_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device_node *np = pdev->dev.of_node, *mdio_np;
	struct al_eth_adapter *adapter;
	struct net_device *dev;
	u8 hw_addr[ETH_ALEN];
	int i;
	int ret;

	if (!np)
		return dev_err_probe(&pdev->dev, -ENODEV, "no DT node\n");
	if (pdev->revision != 1)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "unsupported revision %u\n", pdev->revision);

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(40));
	if (ret)
		return ret;

	dev = devm_alloc_etherdev_mqs(&pdev->dev, sizeof(*adapter),
				      AL_ETH_NUM_QUEUES, AL_ETH_NUM_QUEUES);
	if (!dev)
		return -ENOMEM;
	SET_NETDEV_DEV(dev, &pdev->dev);
	pci_set_drvdata(pdev, dev);

	adapter = netdev_priv(dev);
	adapter->netdev = dev;
	adapter->pdev = pdev;
	adapter->advanced = id->device == 0x0002;
	adapter->udma = pcim_iomap_region(pdev, 0, DRV_NAME);
	if (IS_ERR(adapter->udma))
		return PTR_ERR(adapter->udma);
	adapter->mac = pcim_iomap_region(pdev, 2, DRV_NAME);
	if (IS_ERR(adapter->mac))
		return PTR_ERR(adapter->mac);
	adapter->ec = pcim_iomap_region(pdev, 4, DRV_NAME);
	if (IS_ERR(adapter->ec))
		return PTR_ERR(adapter->ec);
	INIT_WORK(&adapter->reset_task, al_eth_reset_task);
	INIT_DELAYED_WORK(&adapter->service_task, al_eth_service_task);
	adapter->last_reset = jiffies - AL_ETH_RESET_INTERVAL;
	netdev_rss_key_fill(adapter->rss_key, sizeof(adapter->rss_key));
	for (i = 0; i < AL_ETH_RSS_INDIR_SIZE; i++)
		adapter->rss_indir[i] = ethtool_rxfh_indir_default(i, AL_ETH_NUM_QUEUES);
	spin_lock_init(&adapter->stats_lock);

	ret = of_get_phy_mode(np, &adapter->phy_mode);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "no phy-connection-type\n");

	/* The bootloader leaves the address in the MAC table; the FLR clears it. */
	al_eth_get_hw_addr(adapter, hw_addr);
	ret = of_get_ethdev_address(np, dev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret) {
		if (is_valid_ether_addr(hw_addr))
			eth_hw_addr_set(dev, hw_addr);
		else
			eth_hw_addr_random(dev);
	}

	mdio_np = of_get_available_child_by_name(np, "mdio");
	if (!mdio_np) {
		ret = al_eth_link_phy_owner(adapter);
		if (ret)
			return ret;
	}

	/* The FLR clears the MSI-X setup and bus mastering: do it first. */
	al_eth_flr(adapter);
	pci_set_master(pdev);
	ret = pci_alloc_irq_vectors(pdev, AL_ETH_MSIX_VECS, AL_ETH_MSIX_VECS,
				    PCI_IRQ_MSIX);
	if (ret < 0) {
		of_node_put(mdio_np);
		return dev_err_probe(&pdev->dev, ret, "cannot get MSI-X\n");
	}

	if (mdio_np) {
		ret = al_eth_mdio_register(adapter, mdio_np);
		of_node_put(mdio_np);
		if (ret)
			return ret;
	}

	dev->netdev_ops = &al_eth_netdev_ops;
	dev->ethtool_ops = &al_eth_ethtool_ops;
	dev->stat_ops = &al_eth_stat_ops;
	dev->watchdog_timeo = 5 * HZ;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = AL_ETH_MAX_FRAME - ETH_HLEN - ETH_FCS_LEN - VLAN_HLEN;
	dev->hw_features = NETIF_F_SG;
	dev->hw_features |= NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | NETIF_F_RXCSUM;
	dev->hw_features |= NETIF_F_TSO | NETIF_F_TSO6;
	dev->hw_features |= NETIF_F_RXHASH;
	dev->features = dev->hw_features | NETIF_F_HIGHDMA;
	/* Tagged frames get no offloads: the parser path takes untagged ones. */
	dev->vlan_features = NETIF_F_SG | NETIF_F_HIGHDMA;
	dev->priv_flags |= IFF_UNICAST_FLT | IFF_LIVE_ADDR_CHANGE;
	al_eth_rings_init(adapter);

	ret = al_eth_phylink_create(adapter);
	if (ret)
		return ret;
	ret = register_netdev(dev);
	if (ret)
		phylink_destroy(adapter->phylink);
	return ret;
}

static void al_eth_remove(struct pci_dev *pdev)
{
	struct net_device *dev = pci_get_drvdata(pdev);
	struct al_eth_adapter *adapter = netdev_priv(dev);

	unregister_netdev(dev);
	cancel_work_sync(&adapter->reset_task);
	phylink_destroy(adapter->phylink);
}

/* Stop DMA before the next kernel or firmware takes over the memory. */
static void al_eth_shutdown(struct pci_dev *pdev)
{
	struct net_device *dev = pci_get_drvdata(pdev);

	rtnl_lock();
	netif_device_detach(dev);
	if (netif_running(dev))
		dev_close(dev);
	rtnl_unlock();
}

static const struct pci_device_id al_eth_pci_tbl[] = {
	{ PCI_DEVICE(0x1c36, 0x0001) },
	{ PCI_DEVICE(0x1c36, 0x0002) },
	{ }
};
MODULE_DEVICE_TABLE(pci, al_eth_pci_tbl);

static struct pci_driver al_eth_driver = {
	.name		= DRV_NAME,
	.id_table	= al_eth_pci_tbl,
	.probe		= al_eth_probe,
	.remove		= al_eth_remove,
	.shutdown	= al_eth_shutdown,
};
module_pci_driver(al_eth_driver);

MODULE_DESCRIPTION("Annapurna Labs Alpine Ethernet driver");
MODULE_LICENSE("GPL");
