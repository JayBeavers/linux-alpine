// SPDX-License-Identifier: GPL-2.0-only
/*
 * Annapurna Labs Alpine integrated Ethernet driver.
 */

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define DRV_NAME		"al_eth"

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

	mdio_np = of_get_available_child_by_name(np, "mdio");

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
	return 0;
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
};
module_pci_driver(al_eth_driver);

MODULE_DESCRIPTION("Annapurna Labs Alpine Ethernet driver");
MODULE_LICENSE("GPL");
