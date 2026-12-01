/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AL_ETH_H
#define AL_ETH_H

#include <linux/hrtimer.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <linux/spinlock.h>
#include <linux/u64_stats_sync.h>
#include <linux/workqueue.h>
#include <net/page_pool/types.h>

#define AL_ETH_NUM_QUEUES	4
#define AL_ETH_RING_SIZE	512
#define AL_ETH_MAX_TX_DESCS	20	/* per packet, UDMA prefetch limit */
#define AL_ETH_MAX_RX_DESCS	19
#define AL_ETH_MAX_FRAME	10000
#define AL_ETH_MIN_FRAME	60
#define AL_ETH_RX_HEADROOM	(NET_SKB_PAD + NET_IP_ALIGN)
#define AL_ETH_RX_BUF_LEN	(PAGE_SIZE - AL_ETH_RX_HEADROOM - \
				 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
#define AL_ETH_RSS_KEY_SIZE	40
#define AL_ETH_RSS_INDIR_SIZE	256

struct al_eth_desc {
	__le32 len_ctrl;
	__le32 meta_ctrl;	/* buf2 low word on RX */
	__le64 buf_ptr;
};

struct al_eth_cdesc {
	__le32 ctrl_meta;
	__le32 len;
	__le32 word2;
	__le32 word3;
};

struct al_eth_tx_buf {
	struct sk_buff *skb;
	dma_addr_t dma;
	u32 len;
	u32 bytes;		/* on the packet's first slot, as sent */
	u16 pkts;		/* on the packet's first slot */
	u16 ndescs;		/* on the packet's first slot */
	bool is_head;
};

struct al_eth_ring_stats {
	u64_stats_t packets;
	u64_stats_t bytes;
	u64_stats_t errors;		/* RX frames dropped as bad */
	u64_stats_t alloc_fail;
	struct u64_stats_sync syncp;
};

struct al_eth_ring {
	struct al_eth_adapter *adapter;
	struct napi_struct napi;
	struct hrtimer tx_timer;	/* polls TX if its interrupt is lost */
	void __iomem *regs;		/* queue registers */
	struct al_eth_desc *desc;
	dma_addr_t desc_dma;
	u32 next_to_use;
	u32 next_to_clean;
	u8 ring_id;			/* submission phase */
	u8 comp_ring_id;		/* completion phase */
	int qid;
	u32 irqs;			/* vector count, for the stall check */
	u32 irqs_seen;
	bool stall_seen;
	bool refill_pending;		/* RX ring ran empty */
	char irq_name[IFNAMSIZ + 16];
	struct al_eth_ring_stats stats;
	union {
		struct al_eth_tx_buf *tx_buf;
		struct {
			struct page **rx_page;
			struct al_eth_cdesc *cdesc;
			dma_addr_t cdesc_dma;
			u32 cdesc_next;
			struct page_pool *pool;
			struct sk_buff *skb;	/* frame spanning polls */
		};
	};
};

enum al_eth_mac_stat {
	AL_MS_TX_FRAMES,
	AL_MS_RX_FRAMES,
	AL_MS_FCS_ERR,
	AL_MS_ALIGN_ERR,
	AL_MS_TX_OCTETS,
	AL_MS_RX_OCTETS,
	AL_MS_TX_PAUSE,
	AL_MS_RX_PAUSE,
	AL_MS_IN_ERR,
	AL_MS_OUT_ERR,
	AL_MS_RX_MCAST,
	AL_MS_RX_BCAST,
	AL_MS_TX_MCAST,
	AL_MS_TX_BCAST,
	AL_MS_DROP,
	AL_MS_UNDERSIZE,
	AL_MS_OVERSIZE,
	AL_MS_FRAGMENTS,
	AL_MS_JABBERS,
	AL_MS_TOO_LONG,
	AL_MS_IN_RANGE,
	AL_MS_TX_VLAN,
	AL_MS_RX_VLAN,
	AL_MS_HIST,		/* seven length buckets from 64 bytes up */
	AL_MS_NUM = AL_MS_HIST + 7,
};

struct al_eth_adapter {
	struct net_device *netdev;
	struct pci_dev *pdev;
	void __iomem *udma;
	void __iomem *mac;
	void __iomem *ec;
	bool advanced;			/* 10G MAC */
	phy_interface_t phy_mode;
	struct phylink *phylink;
	struct phylink_config phylink_config;
	struct mii_bus *mdio;		/* only on the port that owns the bus */
	u32 mdc_khz;
	struct al_eth_ring tx_ring[AL_ETH_NUM_QUEUES];
	struct al_eth_ring rx_ring[AL_ETH_NUM_QUEUES];
	u8 rss_key[AL_ETH_RSS_KEY_SIZE];
	u8 rss_indir[AL_ETH_RSS_INDIR_SIZE];
	bool up;			/* rings and vectors live */
	bool reset_pending;		/* held back by the rate limit */
	struct work_struct reset_task;
	unsigned long last_reset;
	struct delayed_work service_task;
	char irq_name[IFNAMSIZ + 16];
	spinlock_t stats_lock;		/* MAC counter totals */
	bool stats_live;		/* MAC clocked and counting */
	u64 mac_stats[AL_MS_NUM];
	u64 mac_last[AL_MS_NUM];
	unsigned int service_runs;	/* MAC counters fold every tenth */
};

/* al_eth_hw.c */
int al_eth_flr(struct al_eth_adapter *adapter);
int al_eth_hw_init(struct al_eth_adapter *adapter);
void al_eth_hw_stop(struct al_eth_adapter *adapter);
void al_eth_mac_start(struct al_eth_adapter *adapter);
void al_eth_mac_stop(struct al_eth_adapter *adapter);
void al_eth_mac_link_up(struct al_eth_adapter *adapter, int speed, int duplex,
			bool tx_pause, bool rx_pause);
void al_eth_set_frame_len(struct al_eth_adapter *adapter, int mtu);
void al_eth_mac_table_set(struct al_eth_adapter *adapter, int idx,
			  const u8 *addr, const u8 *mask, bool accept);
void al_eth_mac_table_clear(struct al_eth_adapter *adapter, int idx);
void al_eth_get_hw_addr(struct al_eth_adapter *adapter, u8 *addr);
void al_eth_tx_queue_init(struct al_eth_ring *ring);
void al_eth_rx_queue_init(struct al_eth_ring *ring);
void al_eth_rss_write(struct al_eth_adapter *adapter);
void al_eth_mac_stats_update(struct al_eth_adapter *adapter, bool count);
void al_eth_irq_config(struct al_eth_adapter *adapter);
void al_eth_irq_unmask_all(struct al_eth_adapter *adapter);
void al_eth_irq_mask_all(struct al_eth_adapter *adapter);
void al_eth_udma_errors(struct al_eth_adapter *adapter, u32 *m2s, u32 *s2m);
bool al_eth_udma_aborted(struct al_eth_adapter *adapter);
void al_eth_mdio_hw_init(struct al_eth_adapter *adapter);
int al_eth_mdio_register(struct al_eth_adapter *adapter, struct device_node *np);

#endif
