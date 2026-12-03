// SPDX-License-Identifier: GPL-2.0-only
/*
 * Annapurna Labs Alpine integrated Ethernet driver.
 */

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/pci.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define DRV_NAME		"al_eth"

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

static int al_eth_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device_node *np = pdev->dev.of_node, *mdio_np;
	struct al_eth_adapter *adapter;
	struct net_device *dev;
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

	ret = of_get_phy_mode(np, &adapter->phy_mode);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "no phy-connection-type\n");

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

	ret = al_eth_phylink_create(adapter);
	if (ret)
		return ret;
	return 0;
}

static void al_eth_remove(struct pci_dev *pdev)
{
	struct net_device *dev = pci_get_drvdata(pdev);
	struct al_eth_adapter *adapter = netdev_priv(dev);

	phylink_destroy(adapter->phylink);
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
