// SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause
/*
 * Annapurna Labs Alpine Ethernet: controller, MAC, UDMA and MDIO setup.
 * Register sequences and parser tables from the Annapurna Labs HAL,
 * Copyright (C) 2013 Annapurna Labs Ltd.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/pci.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define MOD_RES_TICKS		15
#define MOD_RX_INTERVAL		7
#define MOD_TX_INTERVAL		13

static void al_rmw(void __iomem *reg, u32 clear, u32 set)
{
	writel((readl(reg) & ~clear) | set, reg);
}

static const int al_eth_flr_saved[] = { PCI_COMMAND, PCI_CACHE_LINE_SIZE,
	PCI_BASE_ADDRESS_0, PCI_BASE_ADDRESS_2, PCI_BASE_ADDRESS_4,
	PCI_AL_SMCC, PCI_AL_SMCC_CONF_2 };

static void al_eth_flr_hw(struct al_eth_adapter *adapter)
{
	struct pci_dev *pdev = adapter->pdev;
	u32 saved[ARRAY_SIZE(al_eth_flr_saved)];
	u32 ctrl, mux_sel;
	int i;

	/* Keep the 1G MAC out of the FLR and reset it separately. */
	pci_read_config_dword(pdev, PCI_AL_ADAPTER_CTRL_0, &ctrl);
	pci_write_config_dword(pdev, PCI_AL_ADAPTER_CTRL_0,
			       ctrl | ADAPTER_RESET_1GMAC);
	usleep_range(1000, 2000);
	ctrl &= ~(ADAPTER_RESET_1GMAC | ADAPTER_RESET_1GMAC_ON_FLR);
	pci_write_config_dword(pdev, PCI_AL_ADAPTER_CTRL_0, ctrl);

	mux_sel = readl(adapter->mac + MAC_GEN_MUX_SEL);
	for (i = 0; i < ARRAY_SIZE(saved); i++)
		pci_read_config_dword(pdev, al_eth_flr_saved[i], &saved[i]);

	pci_write_config_dword(pdev, PCI_AL_EXP_DEVCTL, PCI_EXP_DEVCTL_BCR_FLR);
	usleep_range(1000, 2000);

	for (i = 0; i < ARRAY_SIZE(saved); i++)
		pci_write_config_dword(pdev, al_eth_flr_saved[i], saved[i]);
	al_rmw(adapter->mac + MAC_GEN_MUX_SEL, MUX_SEL_KR_IN,
	       mux_sel & MUX_SEL_KR_IN);

	/* Reset the 1G MAC with its clock at 125 MHz, then flush its FIFO. */
	writel(0x03320501, adapter->mac + MAC_SGMII_CLK_DIV);
	pci_write_config_dword(pdev, PCI_AL_ADAPTER_CTRL_0,
			       ctrl | ADAPTER_RESET_1GMAC);
	usleep_range(1000, 2000);
	pci_write_config_dword(pdev, PCI_AL_ADAPTER_CTRL_0, ctrl);
	writel(0x00320501, adapter->mac + MAC_SGMII_CLK_DIV);
	usleep_range(1000, 2000);
	al_rmw(adapter->mac + MAC_GEN_SD_FIFO_CTRL, 0, SD_FIFO_RESET);
	al_rmw(adapter->mac + MAC_GEN_SD_FIFO_CTRL, SD_FIFO_RESET, 0);
}

int al_eth_flr(struct al_eth_adapter *adapter)
{
	u32 scratch_1g, scratch_10g;

	scratch_1g = readl(adapter->mac + MAC_SCRATCH_1G);
	scratch_10g = readl(adapter->mac + MAC_SCRATCH_10G);

	al_eth_flr_hw(adapter);
	pci_restore_msi_state(adapter->pdev);

	writel(scratch_1g, adapter->mac + MAC_SCRATCH_1G);
	writel(scratch_10g, adapter->mac + MAC_SCRATCH_10G);
	return 0;
}

static int al_eth_udma_set_state(struct al_eth_adapter *adapter, u32 dir,
				 u32 state)
{
	void __iomem *base = adapter->udma + dir;
	u32 v;
	int ret;

	writel(state, base + UDMA_CHANGE_STATE);
	ret = readl_poll_timeout(base + UDMA_STATE, v,
				 !(v & UDMA_STATE_FIELDS), 1, 1000);
	if (ret)
		netdev_err(adapter->netdev, "%s UDMA state %#x stuck\n",
			   dir == UDMA_M2S ? "TX" : "RX", v);
	return ret;
}

static int al_eth_udma_init(struct al_eth_adapter *adapter)
{
	void __iomem *m2s = adapter->udma + UDMA_M2S;
	void __iomem *s2m = adapter->udma + UDMA_S2M;
	int ret;

	writel(0, m2s + M2S_COMP_APP_ACK);
	writel(M2S_CFG_LEN_ENCODE_64K | M2S_CFG_LEN_MAX, m2s + M2S_CFG_LEN);
	ret = al_eth_udma_set_state(adapter, UDMA_M2S, UDMA_CHANGE_NORMAL);
	if (ret)
		return ret;
	writel(0, s2m + S2M_COMP_APP_ACK);
	ret = al_eth_udma_set_state(adapter, UDMA_S2M, UDMA_CHANGE_NORMAL);
	if (ret)
		return ret;
	/* Undo the stream stop of al_eth_hw_stop(); queues enable their own. */
	al_rmw(s2m + S2M_STREAM_CFG, S2M_STREAM_DISABLE | S2M_STREAM_FLUSH |
	       S2M_STREAM_STOP_PREFETCH, 0);

	/* Round robin takes one packet per ring, so a ring of 64 KB TSO bursts
	 * holds a ring of ACKs to its own packet rate; weigh rings by bytes. */
	al_rmw(m2s + M2S_DWRR_CFG_SCHED, 0, M2S_DWRR_EN);
	al_rmw(m2s + M2S_DESC_PREF_CFG_2, M2S_MAX_DESC_PER_PKT,
	       FIELD_PREP(M2S_MAX_DESC_PER_PKT, AL_ETH_MAX_TX_DESCS));
	al_rmw(m2s + UDMA_DESC_PREF_CFG_3, PREF_THR | PREF_MIN_BURST_ABOVE,
	       FIELD_PREP(PREF_THR, AL_ETH_MAX_TX_DESCS) |
	       FIELD_PREP(PREF_MIN_BURST_ABOVE, 8));
	al_rmw(s2m + UDMA_DESC_PREF_CFG_3, PREF_THR | PREF_MIN_BURST_ABOVE,
	       FIELD_PREP(PREF_THR, AL_ETH_MAX_RX_DESCS) |
	       FIELD_PREP(PREF_MIN_BURST_ABOVE, 8));
	/* Completion writes in 64-byte bursts. */
	al_rmw(s2m + S2M_DESC_WR_CFG_1, S2M_MAX_AXI_BEATS | S2M_MIN_AXI_BEATS,
	       FIELD_PREP(S2M_MAX_AXI_BEATS, 4) |
	       FIELD_PREP(S2M_MIN_AXI_BEATS, 4));
	al_rmw(s2m + S2M_COMP_CFG_1C, S2M_COMP_DESC_SIZE,
	       FIELD_PREP(S2M_COMP_DESC_SIZE, sizeof(struct al_eth_cdesc) / 4));
	return 0;
}

int al_eth_hw_init(struct al_eth_adapter *adapter)
{
	int ret;

	ret = al_eth_udma_init(adapter);
	if (ret)
		return ret;
	return 0;
}

void al_eth_hw_stop(struct al_eth_adapter *adapter)
{
	void __iomem *s2m = adapter->udma + UDMA_S2M;
	int q;

	/* An RX engine still taking frames never idles: stop and flush it. */
	al_rmw(s2m + S2M_STREAM_CFG, 0, S2M_STREAM_DISABLE | S2M_STREAM_FLUSH |
	       S2M_STREAM_STOP_PREFETCH);
	for (q = 0; q < AL_ETH_NUM_QUEUES; q++)
		al_rmw(s2m + UDMA_Q(q) + Q_CFG, Q_CFG_EN_STREAM, 0);
	udelay(1);
	writel(0, s2m + S2M_FIFO_EN);
	writel(~0, s2m + S2M_CLEAR_CTRL);
	udelay(1);
	writel(~0, s2m + S2M_FIFO_EN);
	writel(~0, s2m + S2M_CLEAR_CTRL);
	udelay(1);

	al_eth_udma_set_state(adapter, UDMA_M2S, UDMA_CHANGE_DIS);
	al_eth_udma_set_state(adapter, UDMA_S2M, UDMA_CHANGE_DIS);
}

void al_eth_irq_config(struct al_eth_adapter *adapter)
{
	void __iomem *main = adapter->udma + IOFIC_MAIN;
	u32 per_q = IOFIC_CLEAR_ON_READ | IOFIC_AUTO_MASK | IOFIC_AUTO_CLEAR |
		    FIELD_PREP(IOFIC_MOD_RES, MOD_RES_TICKS);
	int q;

	writel(IOFIC_SET_ON_POSEDGE | IOFIC_AUTO_MASK | IOFIC_AUTO_CLEAR,
	       main + IOFIC_GRP(IOFIC_GRP_A) + IOFIC_CONTROL);
	writel(per_q, main + IOFIC_GRP(IOFIC_GRP_B) + IOFIC_CONTROL);
	writel(per_q, main + IOFIC_GRP(IOFIC_GRP_C) + IOFIC_CONTROL);
	writel(IOFIC_SET_ON_POSEDGE | IOFIC_CLEAR_ON_READ | IOFIC_MASK_MSI_X,
	       main + IOFIC_GRP(IOFIC_GRP_D) + IOFIC_CONTROL);

	writel(M2S_ERR_IGNORED, adapter->udma + IOFIC_M2S_ERR + IOFIC_MASK_CLEAR);
	writel(M2S_ERR_IGNORED, adapter->udma + IOFIC_M2S_ERR + IOFIC_ABORT_MASK);
	writel(S2M_ERR_IGNORED, adapter->udma + IOFIC_S2M_ERR + IOFIC_MASK_CLEAR);
	writel(S2M_ERR_IGNORED, adapter->udma + IOFIC_S2M_ERR + IOFIC_ABORT_MASK);

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		writel(MOD_RX_INTERVAL, main + IOFIC_MOD(IOFIC_GRP_B, q));
		writel(MOD_TX_INTERVAL, main + IOFIC_MOD(IOFIC_GRP_C, q));
	}
}

void al_eth_irq_unmask_all(struct al_eth_adapter *adapter)
{
	void __iomem *main = adapter->udma + IOFIC_MAIN;
	u32 queues = GENMASK(AL_ETH_NUM_QUEUES - 1, 0);

	writel(~IOFIC_A_GRP_D_SUM, main + IOFIC_GRP(IOFIC_GRP_A) + IOFIC_MASK_CLEAR);
	writel(~queues, main + IOFIC_GRP(IOFIC_GRP_B) + IOFIC_MASK_CLEAR);
	writel(~queues, main + IOFIC_GRP(IOFIC_GRP_C) + IOFIC_MASK_CLEAR);
	writel(~(IOFIC_D_M2S_ERR | IOFIC_D_S2M_ERR),
	       main + IOFIC_GRP(IOFIC_GRP_D) + IOFIC_MASK_CLEAR);
}

void al_eth_irq_mask_all(struct al_eth_adapter *adapter)
{
	void __iomem *main = adapter->udma + IOFIC_MAIN;
	int g;

	for (g = IOFIC_GRP_A; g <= IOFIC_GRP_D; g++)
		writel(~0, main + IOFIC_GRP(g) + IOFIC_MASK);
}

/* Clear the secondary causes until both read zero, so no edge is lost.
 * Masked causes latch too, so they are left out. */
void al_eth_udma_errors(struct al_eth_adapter *adapter, u32 *m2s, u32 *s2m)
{
	void __iomem *tx = adapter->udma + IOFIC_M2S_ERR + IOFIC_CAUSE;
	void __iomem *rx = adapter->udma + IOFIC_S2M_ERR + IOFIC_CAUSE;
	u32 t, r;
	int i;

	*m2s = 0;
	*s2m = 0;
	for (i = 0; i < 4; i++) {
		t = readl(tx) & ~M2S_ERR_IGNORED;
		r = readl(rx) & ~S2M_ERR_IGNORED;
		if (!t && !r)
			break;
		writel(~t, tx);
		writel(~r, rx);
		*m2s |= t;
		*s2m |= r;
	}
	readl(adapter->udma + IOFIC_MAIN + IOFIC_GRP(IOFIC_GRP_D) + IOFIC_CAUSE);
}
