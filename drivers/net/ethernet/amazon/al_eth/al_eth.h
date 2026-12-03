/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AL_ETH_H
#define AL_ETH_H

#include <linux/netdevice.h>
#include <linux/phylink.h>

#define AL_ETH_NUM_QUEUES	4
#define AL_ETH_MAX_TX_DESCS	20	/* per packet, UDMA prefetch limit */
#define AL_ETH_MAX_RX_DESCS	19
#define AL_ETH_MIN_FRAME	60

struct al_eth_cdesc {
	__le32 ctrl_meta;
	__le32 len;
	__le32 word2;
	__le32 word3;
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
void al_eth_irq_config(struct al_eth_adapter *adapter);
void al_eth_irq_unmask_all(struct al_eth_adapter *adapter);
void al_eth_irq_mask_all(struct al_eth_adapter *adapter);
void al_eth_udma_errors(struct al_eth_adapter *adapter, u32 *m2s, u32 *s2m);
void al_eth_mdio_hw_init(struct al_eth_adapter *adapter);
int al_eth_mdio_register(struct al_eth_adapter *adapter, struct device_node *np);

#endif
