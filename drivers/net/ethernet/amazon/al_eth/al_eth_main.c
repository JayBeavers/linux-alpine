// SPDX-License-Identifier: GPL-2.0-only
/*
 * Annapurna Labs Alpine integrated Ethernet driver.
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/pci.h>
#include <linux/rtnetlink.h>
#include <net/netdev_queues.h>
#include <net/page_pool/helpers.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define DRV_NAME		"al_eth"
#define AL_ETH_RING_MASK	(AL_ETH_RING_SIZE - 1)
#define AL_ETH_TX_WAKE_THRESH	(AL_ETH_MAX_TX_DESCS * 2)
#define AL_ETH_RESET_INTERVAL	(10 * HZ)
#define AL_ETH_UC_FIRST		1
#define AL_ETH_UC_LAST		28
#define AL_ETH_MC_IDX		29
#define AL_ETH_BC_IDX		30
#define AL_ETH_CATCHALL_IDX	31

static const u8 al_eth_mask_all[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const u8 al_eth_mc_bit[ETH_ALEN] = { 0x01 };
static const u8 al_eth_zero[ETH_ALEN];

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

/* Write a 0 bit to the group's mask-clear register to re-arm the vector. */
static void al_eth_unmask(struct al_eth_ring *ring, int grp)
{
	writel(~BIT(ring->qid), ring->adapter->udma + IOFIC_MAIN +
	       IOFIC_GRP(grp) + IOFIC_MASK_CLEAR);
}

static u32 al_eth_ring_advance(struct al_eth_ring *ring)
{
	u32 idx = ring->next_to_use;

	ring->next_to_use = (idx + 1) & AL_ETH_RING_MASK;
	if (!ring->next_to_use)
		ring->ring_id = (ring->ring_id + 1) & 3;
	return idx;
}

static u32 al_eth_tx_free(struct al_eth_ring *ring)
{
	return (ring->next_to_clean - ring->next_to_use - 1) & AL_ETH_RING_MASK;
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

static netdev_tx_t al_eth_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_ring *ring = &adapter->tx_ring[skb_get_queue_mapping(skb)];
	struct netdev_queue *txq = netdev_get_tx_queue(dev, ring->qid);
	struct device *ddev = &adapter->pdev->dev;
	u32 first = ring->next_to_use, idx, flags, len;
	int nfrags = skb_shinfo(skb)->nr_frags, i;
	struct al_eth_tx_buf *buf;
	dma_addr_t dma;

	if (skb_put_padto(skb, ETH_ZLEN))
		return NETDEV_TX_OK;
	if (nfrags + 1 > AL_ETH_MAX_TX_DESCS && skb_linearize(skb))
		goto drop;
	nfrags = skb_shinfo(skb)->nr_frags;
	if (unlikely(al_eth_tx_free(ring) < nfrags + 1)) {
		netif_tx_stop_queue(txq);
		return NETDEV_TX_BUSY;
	}

	flags = DESC_FIRST | DESC_INT_EN;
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
		ring->desc[idx].meta_ctrl = 0;
		ring->desc[idx].buf_ptr = cpu_to_le64(dma);
		al_eth_ring_advance(ring);
		flags = 0;
	}

	buf = &ring->tx_buf[first];
	buf->skb = skb;
	buf->ndescs = nfrags + 1;
	netdev_tx_sent_queue(txq, skb->len);
	skb_tx_timestamp(skb);

	/* writel orders the descriptor writes before the doorbell. */
	writel(nfrags + 1, ring->regs + Q_DRTP_INC);

	netif_txq_maybe_stop(txq, al_eth_tx_free(ring), AL_ETH_MAX_TX_DESCS,
			     AL_ETH_TX_WAKE_THRESH);
	return NETDEV_TX_OK;

unmap:
	while (ring->next_to_use != first) {
		ring->next_to_use = (ring->next_to_use - 1) & AL_ETH_RING_MASK;
		if (ring->next_to_use == AL_ETH_RING_MASK)
			ring->ring_id = (ring->ring_id - 1) & 3;
		al_eth_tx_unmap(ddev, &ring->tx_buf[ring->next_to_use]);
	}
drop:
	dev_kfree_skb_any(skb);
	al_eth_ring_stat_inc(ring, &ring->stats.errors);
	return NETDEV_TX_OK;
}

static int al_eth_tx_clean(struct al_eth_ring *ring, int budget)
{
	struct al_eth_adapter *adapter = ring->adapter;
	struct netdev_queue *txq = netdev_get_tx_queue(adapter->netdev, ring->qid);
	u32 head = readl(ring->regs + Q_CRHP) & AL_ETH_RING_MASK;
	unsigned int pkts = 0, bytes = 0;

	while (ring->next_to_clean != head) {
		struct al_eth_tx_buf *buf = &ring->tx_buf[ring->next_to_clean];
		struct sk_buff *skb = buf->skb;
		u32 n = buf->ndescs, i;

		/* The head pointer can stop inside a packet. */
		if (((head - ring->next_to_clean) & AL_ETH_RING_MASK) < n)
			break;
		for (i = 0; i < n; i++) {
			al_eth_tx_unmap(&adapter->pdev->dev,
					&ring->tx_buf[ring->next_to_clean]);
			ring->next_to_clean = (ring->next_to_clean + 1) &
					      AL_ETH_RING_MASK;
		}
		buf->skb = NULL;
		pkts++;
		bytes += skb->len;
		napi_consume_skb(skb, budget);
	}

	al_eth_ring_stat_add(ring, pkts, bytes);
	netif_txq_completed_wake(txq, pkts, bytes, al_eth_tx_free(ring),
				 AL_ETH_TX_WAKE_THRESH);
	return pkts;
}

static int al_eth_tx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_ring *ring = container_of(napi, struct al_eth_ring, napi);

	al_eth_tx_clean(ring, budget);
	if (napi_complete_done(napi, 0))
		al_eth_unmask(ring, IOFIC_GRP_C);
	return 0;
}

static int al_eth_rx_refill(struct al_eth_ring *ring)
{
	u32 avail = (ring->next_to_clean - ring->next_to_use - 1) &
		    AL_ETH_RING_MASK;
	u32 n;

	for (n = 0; n < avail; n++) {
		u32 idx = ring->next_to_use;
		struct page *page = page_pool_dev_alloc_pages(ring->pool);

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

static bool al_eth_l4_hash(u32 flags)
{
	u32 l4 = FIELD_GET(CDESC_L4_PROTO, flags);

	return l4 == PROTO_TCP || l4 == PROTO_UDP;
}

/* Returns true when the descriptor ends a frame. */
static bool al_eth_rx_one(struct al_eth_ring *ring, struct al_eth_cdesc *cd,
			  u32 *bytes)
{
	u32 flags = le32_to_cpu(cd->ctrl_meta);
	u32 len = le32_to_cpu(cd->len) & DESC_RX_LEN;
	struct page *page = ring->rx_page[ring->next_to_clean];
	struct sk_buff *skb = ring->skb;
	void *va = page_address(page);

	ring->rx_page[ring->next_to_clean] = NULL;
	ring->next_to_clean = (ring->next_to_clean + 1) & AL_ETH_RING_MASK;
	page_pool_dma_sync_for_cpu(ring->pool, page, AL_ETH_RX_HEADROOM, len);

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
	} else {
		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page,
				AL_ETH_RX_HEADROOM, len, PAGE_SIZE);
	}

	if (!(flags & DESC_LAST))
		return false;
	ring->skb = NULL;
	if (flags & (CDESC_ERROR | CDESC_ETH_ERROR)) {
		dev_kfree_skb_any(skb);
		al_eth_ring_stat_inc(ring, &ring->stats.errors);
		return true;
	}

	skb->protocol = eth_type_trans(skb, ring->adapter->netdev);
	al_eth_rx_csum(skb, flags);
	if (skb->dev->features & NETIF_F_RXHASH)
		skb_set_hash(skb, FIELD_GET(CDESC_RX_HASH, le32_to_cpu(cd->len)),
			     al_eth_l4_hash(flags) ? PKT_HASH_TYPE_L4 :
			     PKT_HASH_TYPE_L3);
	skb_record_rx_queue(skb, ring->qid);
	*bytes += skb->len;
	napi_gro_receive(&ring->napi, skb);
	return true;

drop_rest:
	if (!(flags & DESC_LAST))
		ring->skb = ERR_PTR(-ENOMEM);
	return flags & DESC_LAST;
}

static int al_eth_rx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_ring *ring = container_of(napi, struct al_eth_ring, napi);
	u32 pkts = 0, bytes = 0;

	while (pkts < budget) {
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
				pkts++;
			}
			continue;
		}
		if (al_eth_rx_one(ring, cd, &bytes))
			pkts++;
	}
	al_eth_ring_stat_add(ring, pkts, bytes);

	if (al_eth_rx_refill(ring))
		return budget;
	if (pkts < budget && napi_complete_done(napi, pkts))
		al_eth_unmask(ring, IOFIC_GRP_B);
	return pkts;
}

static irqreturn_t al_eth_queue_irq(int irq, void *data)
{
	struct al_eth_ring *ring = data;

	napi_schedule_irqoff(&ring->napi);
	return IRQ_HANDLED;
}

static void al_eth_schedule_reset(struct al_eth_adapter *adapter)
{
	if (time_after(jiffies, adapter->last_reset + AL_ETH_RESET_INTERVAL))
		schedule_work(&adapter->reset_task);
}

static irqreturn_t al_eth_mgmt_irq(int irq, void *data)
{
	struct al_eth_adapter *adapter = data;
	u32 m2s, s2m;

	al_eth_udma_errors(adapter, &m2s, &s2m);
	if (m2s || s2m) {
		adapter->m2s_errors |= m2s;
		adapter->s2m_errors |= s2m;
		netdev_err_once(adapter->netdev, "UDMA error: TX %#x RX %#x\n",
				m2s, s2m);
		al_eth_schedule_reset(adapter);
	}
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

static void al_eth_free_irqs(struct al_eth_adapter *adapter)
{
	struct pci_dev *pdev = adapter->pdev;
	int q;

	free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_MGMT), adapter);
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)),
			 &adapter->rx_ring[q]);
		free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_TX(q)),
			 &adapter->tx_ring[q]);
	}
}

static int al_eth_request_irqs(struct al_eth_adapter *adapter)
{
	struct pci_dev *pdev = adapter->pdev;
	const char *name = netdev_name(adapter->netdev);
	int q, ret;

	ret = request_irq(pci_irq_vector(pdev, AL_ETH_MSIX_MGMT),
			  al_eth_mgmt_irq, 0, name, adapter);
	if (ret)
		return ret;
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		ret = request_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)),
				  al_eth_queue_irq, 0, name,
				  &adapter->rx_ring[q]);
		if (ret)
			goto err;
		ret = request_irq(pci_irq_vector(pdev, AL_ETH_MSIX_TX(q)),
				  al_eth_queue_irq, 0, name,
				  &adapter->tx_ring[q]);
		if (ret) {
			free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)),
				 &adapter->rx_ring[q]);
			goto err;
		}
	}
	return 0;
err:
	while (--q >= 0) {
		free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)),
			 &adapter->rx_ring[q]);
		free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_TX(q)),
			 &adapter->tx_ring[q]);
	}
	free_irq(pci_irq_vector(pdev, AL_ETH_MSIX_MGMT), adapter);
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

	al_eth_mac_table_set(adapter, 0, dev->dev_addr, al_eth_mask_all, true);
	al_eth_mac_table_set(adapter, AL_ETH_BC_IDX, dev->broadcast,
			     al_eth_mask_all, true);
	al_eth_set_rx_mode(dev);

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		al_eth_tx_queue_init(&adapter->tx_ring[q]);
		al_eth_rx_queue_init(&adapter->rx_ring[q]);
		al_eth_rx_refill(&adapter->rx_ring[q]);
	}

	al_eth_irq_config(adapter);
	ret = al_eth_request_irqs(adapter);
	if (ret)
		goto err_hw;
	al_eth_napi_enable(adapter, true);
	al_eth_irq_unmask_all(adapter);
	al_eth_mac_start(adapter);
	phylink_start(adapter->phylink);
	netif_tx_start_all_queues(dev);
	return 0;

err_hw:
	al_eth_hw_stop(adapter);
err_rings:
	al_eth_free_rings(adapter);
	return ret;
}

static void al_eth_down(struct al_eth_adapter *adapter)
{
	struct pci_dev *pdev = adapter->pdev;
	int q;

	phylink_stop(adapter->phylink);
	netif_tx_disable(adapter->netdev);
	al_eth_irq_mask_all(adapter);
	synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_MGMT));
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_RX(q)));
		synchronize_irq(pci_irq_vector(pdev, AL_ETH_MSIX_TX(q)));
	}
	al_eth_napi_enable(adapter, false);
	al_eth_hw_stop(adapter);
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

static void al_eth_reset_task(struct work_struct *work)
{
	struct al_eth_adapter *adapter =
		container_of(work, struct al_eth_adapter, reset_task);

	rtnl_lock();
	if (netif_running(adapter->netdev)) {
		adapter->last_reset = jiffies;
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

	if (!ret && netif_running(dev))
		al_eth_mac_table_set(adapter, 0, dev->dev_addr,
				     al_eth_mask_all, true);
	return ret;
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
	unsigned int start;
	int q;

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		struct al_eth_ring_stats *t = &adapter->tx_ring[q].stats;
		struct al_eth_ring_stats *r = &adapter->rx_ring[q].stats;
		u64 pkts, bytes, err, fail;

		do {
			start = u64_stats_fetch_begin(&t->syncp);
			pkts = u64_stats_read(&t->packets);
			bytes = u64_stats_read(&t->bytes);
			err = u64_stats_read(&t->errors);
		} while (u64_stats_fetch_retry(&t->syncp, start));
		s->tx_packets += pkts;
		s->tx_bytes += bytes;
		s->tx_dropped += err;

		do {
			start = u64_stats_fetch_begin(&r->syncp);
			pkts = u64_stats_read(&r->packets);
			bytes = u64_stats_read(&r->bytes);
			err = u64_stats_read(&r->errors);
			fail = u64_stats_read(&r->alloc_fail);
		} while (u64_stats_fetch_retry(&r->syncp, start));
		s->rx_packets += pkts;
		s->rx_bytes += bytes;
		s->rx_errors += err;
		s->rx_dropped += fail;
	}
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
	.ndo_set_rx_mode	= al_eth_set_rx_mode,
	.ndo_set_mac_address	= al_eth_set_mac_address,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_change_mtu		= al_eth_change_mtu,
	.ndo_tx_timeout		= al_eth_tx_timeout,
	.ndo_get_stats64	= al_eth_get_stats64,
	.ndo_eth_ioctl		= al_eth_ioctl,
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

static const struct ethtool_ops al_eth_ethtool_ops = {
	.get_drvinfo		= al_eth_get_drvinfo,
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= al_eth_get_link_ksettings,
	.set_link_ksettings	= al_eth_set_link_ksettings,
	.nway_reset		= al_eth_nway_reset,
	.get_pauseparam		= al_eth_get_pauseparam,
	.set_pauseparam		= al_eth_set_pauseparam,
	.get_ringparam		= al_eth_get_ringparam,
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
	pci_set_master(pdev);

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
	adapter->mac = pcim_iomap_region(pdev, 2, DRV_NAME);
	adapter->ec = pcim_iomap_region(pdev, 4, DRV_NAME);
	if (IS_ERR(adapter->udma) || IS_ERR(adapter->mac) || IS_ERR(adapter->ec))
		return -ENOMEM;
	INIT_WORK(&adapter->reset_task, al_eth_reset_task);
	get_random_bytes(adapter->rss_key, sizeof(adapter->rss_key));

	ret = of_get_phy_mode(np, &adapter->phy_mode);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "no phy-connection-type\n");

	/* The bootloader leaves the address in the MAC table; the FLR clears it. */
	al_eth_get_hw_addr(adapter, hw_addr);
	if (of_get_ethdev_address(np, dev)) {
		if (is_valid_ether_addr(hw_addr))
			eth_hw_addr_set(dev, hw_addr);
		else
			eth_hw_addr_random(dev);
	}

	ret = pci_alloc_irq_vectors(pdev, AL_ETH_MSIX_VECS, AL_ETH_MSIX_VECS,
				    PCI_IRQ_MSIX);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret, "cannot get MSI-X\n");

	al_eth_flr(adapter);

	mdio_np = of_get_available_child_by_name(np, "mdio");
	if (mdio_np) {
		ret = al_eth_mdio_register(adapter, mdio_np);
		of_node_put(mdio_np);
		if (ret) {
			adapter->mdio = NULL;
			goto err_irq;
		}
	}

	dev->netdev_ops = &al_eth_netdev_ops;
	dev->ethtool_ops = &al_eth_ethtool_ops;
	dev->watchdog_timeo = 5 * HZ;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = AL_ETH_MAX_FRAME - ETH_HLEN - ETH_FCS_LEN - VLAN_HLEN;
	dev->hw_features = NETIF_F_SG | NETIF_F_RXCSUM | NETIF_F_RXHASH;
	dev->features = dev->hw_features;
	dev->priv_flags |= IFF_UNICAST_FLT;
	al_eth_rings_init(adapter);

	ret = al_eth_phylink_create(adapter);
	if (ret)
		goto err_irq;
	ret = register_netdev(dev);
	if (ret)
		goto err_phylink;
	return 0;

err_phylink:
	phylink_destroy(adapter->phylink);
err_irq:
	pci_free_irq_vectors(pdev);
	return ret;
}

static void al_eth_remove(struct pci_dev *pdev)
{
	struct net_device *dev = pci_get_drvdata(pdev);
	struct al_eth_adapter *adapter = netdev_priv(dev);

	unregister_netdev(dev);
	cancel_work_sync(&adapter->reset_task);
	phylink_destroy(adapter->phylink);
	pci_free_irq_vectors(pdev);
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
};
module_pci_driver(al_eth_driver);

MODULE_DESCRIPTION("Annapurna Labs Alpine Ethernet driver");
MODULE_LICENSE("GPL");
