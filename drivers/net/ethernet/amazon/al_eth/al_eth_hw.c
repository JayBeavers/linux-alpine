// SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause
/*
 * Annapurna Labs Alpine Ethernet: controller, MAC, UDMA and MDIO setup.
 * Register sequences and parser tables from the Annapurna Labs HAL,
 * Copyright (C) 2013 Annapurna Labs Ltd.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/of_mdio.h>
#include <linux/pci.h>
#include <linux/unaligned.h>
#include "al_eth.h"
#include "al_eth_regs.h"

#define AL_ETH_REF_CLK_KHZ	375000
#define AL_ETH_FSM_ENTRIES	128
#define S2M_COAL_SB_CLOCKS	200
#define MOD_RES_TICKS		15
#define MOD_RX_INTERVAL		7
#define MOD_TX_INTERVAL		13

static const u32 al_eth_epe_p[][3] = {
	{ 0x0, 0x0, 0x0 },
	{ 0x0, 0x0, 0x1 },
	{ 0x0, 0x0, 0x2 },
	{ 0x0, 0x0, 0x3 },
	{ 0x18100, 0xFFFFF, 0x80000004 },
	{ 0x188A8, 0xFFFFF, 0x80000005 },
	{ 0x99100, 0xFFFFF, 0x80000006 },
	{ 0x98100, 0xFFFFF, 0x80000007 },
	{ 0x10800, 0x7FFFF, 0x80000008 },
	{ 0x20000, 0x73FFF, 0x80000009 },
	{ 0x20000, 0x70000, 0x8000000A },
	{ 0x186DD, 0x7FFFF, 0x8000000B },
	{ 0x30600, 0x7FF00, 0x8000000C },
	{ 0x31100, 0x7FF00, 0x8000000D },
	{ 0x32F00, 0x7FF00, 0x8000000E },
	{ 0x32900, 0x7FF00, 0x8000000F },
	{ 0x105DC, 0x7FFFF, 0x80010010 },
	{ 0x188E5, 0x7FFFF, 0x80000011 },
	{ 0x72000, 0x72000, 0x80000012 },
	{ 0x70000, 0x72000, 0x80000013 },
	{ 0x46558, 0x7FFFF, 0x80000001 },
	{ 0x18906, 0x7FFFF, 0x80000015 },
	{ 0x18915, 0x7FFFF, 0x80000016 },
	{ 0x31B00, 0x7FF00, 0x80000017 },
	{ 0x30400, 0x7FF00, 0x80000018 },
	{ 0x0, 0x0, 0x8000001F },
};

static const u32 al_eth_epe_act[][6] = {
	{ 0x2800000, 0x0, 0x0, 0x0, 0x1, 0x400000 },
	{ 0x280004C, 0x746000, 0xA46030, 0xE00000, 0x2, 0x400000 },
	{ 0x2800054, 0x746000, 0xA46030, 0x1600000, 0x2, 0x400000 },
	{ 0x280005C, 0x746000, 0xA46030, 0x1E00000, 0x2, 0x400000 },
	{ 0x2800042, 0xD42000, 0x0, 0x400000, 0x1010412, 0x400000 },
	{ 0x2800042, 0xD42000, 0x0, 0x400000, 0x1010412, 0x400000 },
	{ 0x2800042, 0xE42000, 0x0, 0x400000, 0x2020002, 0x400000 },
	{ 0x2800042, 0xE42000, 0x0, 0x400000, 0x2020002, 0x400000 },
	{ 0x280B046, 0x0, 0x6C1008, 0x0, 0x4, 0x406800 },
	{ 0x2800049, 0xF44060, 0x1744080, 0x14404, 0x6, 0x400011 },
	{ 0x2015049, 0xF44060, 0x1744080, 0x14404, 0x8080007, 0x400011 },
	{ 0x280B046, 0xF60040, 0x6C1004, 0x2800000, 0x6, 0x406811 },
	{ 0x2815042, 0x1F42000, 0x2042010, 0x1414460, 0x10100009, 0x40B800 },
	{ 0x2815042, 0x1F42000, 0x2042010, 0x800000, 0x10100009, 0x40B800 },
	{ 0x280B042, 0x0, 0x0, 0x430400, 0x4040009, 0x0 },
	{ 0x2815580, 0x0, 0x0, 0x0, 0x4040005, 0x0 },
	{ 0x280B000, 0x0, 0x0, 0x0, 0x1, 0x400000 },
	{ 0x2800040, 0x174E000, 0x0, 0x0, 0xE, 0x406800 },
	{ 0x280B000, 0x0, 0x0, 0x600000, 0x1, 0x406800 },
	{ 0x280B000, 0x0, 0x0, 0xE00000, 0x1, 0x406800 },
	{ 0x2800000, 0x0, 0x0, 0x0, 0x1, 0x400000 },
	{ 0x280B046, 0x0, 0x0, 0x2800000, 0x7, 0x400000 },
	{ 0x280B046, 0xF60040, 0x6C1004, 0x2800000, 0x6, 0x406811 },
	{ 0x2815042, 0x1F43028, 0x2000000, 0xC00000, 0x10100009, 0x40B800 },
	{ 0x2815400, 0x0, 0x0, 0x0, 0x4040005, 0x0 },
	{ 0x2800000, 0x0, 0x0, 0x0, 0x1, 0x400000 },
};

/* Counter offsets for the 1G MAC and the 10G MAC of revision 1 parts. */
static const u16 al_eth_mac_stat_regs[AL_MS_NUM][2] = {
	[AL_MS_TX_FRAMES]	= { 0x068, 0x480 },
	[AL_MS_RX_FRAMES]	= { 0x06c, 0x488 },
	[AL_MS_FCS_ERR]		= { 0x070, 0x490 },
	[AL_MS_ALIGN_ERR]	= { 0x074, 0x498 },
	[AL_MS_TX_OCTETS]	= { 0x078, 0x4d0 },	/* 10G: ifOutOctets, 64 bit */
	[AL_MS_RX_OCTETS]	= { 0x07c, 0x4d8 },	/* 10G: ifInOctets, 64 bit */
	[AL_MS_TX_PAUSE]	= { 0x080, 0x4a0 },
	[AL_MS_RX_PAUSE]	= { 0x084, 0x4a8 },
	[AL_MS_IN_ERR]		= { 0x088, 0x590 },
	[AL_MS_OUT_ERR]		= { 0x08c, 0x4f8 },
	[AL_MS_RX_MCAST]	= { 0x094, 0x4e8 },
	[AL_MS_RX_BCAST]	= { 0x098, 0x4f0 },
	[AL_MS_TX_MCAST]	= { 0x0a4, 0x510 },
	[AL_MS_TX_BCAST]	= { 0x0a8, 0x518 },
	[AL_MS_DROP]		= { 0x0ac, 0x520 },
	[AL_MS_UNDERSIZE]	= { 0x0b8, 0x538 },
	[AL_MS_OVERSIZE]	= { 0x0bc, 0x578 },
	[AL_MS_FRAGMENTS]	= { 0x0e0, 0x588 },
	[AL_MS_JABBERS]		= { 0x0dc, 0x580 },
	[AL_MS_TOO_LONG]	= { 0, 0x4b0 },
	[AL_MS_IN_RANGE]	= { 0, 0x4b8 },
	[AL_MS_TX_VLAN]		= { 0, 0x4c0 },
	[AL_MS_RX_VLAN]		= { 0, 0x4c8 },
	[AL_MS_HIST + 0]	= { 0x0c0, 0x540 },
	[AL_MS_HIST + 1]	= { 0x0c4, 0x548 },
	[AL_MS_HIST + 2]	= { 0x0c8, 0x550 },
	[AL_MS_HIST + 3]	= { 0x0cc, 0x558 },
	[AL_MS_HIST + 4]	= { 0x0d0, 0x560 },
	[AL_MS_HIST + 5]	= { 0x0d4, 0x568 },
	[AL_MS_HIST + 6]	= { 0x0d8, 0x570 },
};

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

static void al_eth_mac_config(struct al_eth_adapter *adapter)
{
	void __iomem *mac = adapter->mac;
	u32 mdio_bits = readl(mac + MAC_GEN_CFG) &
			(GEN_CFG_MDIO_1_10 | GEN_CFG_MDIO_POL);

	if (!adapter->advanced) {
		writel(0x40003210, mac + MAC_GEN_CLK_CFG);
		writel(MAC_1G_CMD_DEFAULT, mac + MAC_1G_CMD_CFG);
		writel(0, mac + MAC_1G_RX_SECTION_EMPTY);
		writel(0xc, mac + MAC_1G_RX_SECTION_FULL);
		writel(8, mac + MAC_1G_RX_ALMOST_EMPTY);
		writel(8, mac + MAC_1G_RX_ALMOST_FULL);
		writel(8, mac + MAC_1G_TX_SECTION_EMPTY);
		writel(0xc, mac + MAC_1G_TX_SECTION_FULL);
		writel(8, mac + MAC_1G_TX_ALMOST_EMPTY);
		writel(8, mac + MAC_1G_TX_ALMOST_FULL);
		writel(mdio_bits, mac + MAC_GEN_CFG);
		writel(2, mac + MAC_GEN_MAC_1G_CFG);
		al_rmw(mac + MAC_GEN_MUX_SEL, ~MUX_SEL_KR_IN,
		       0x00063910 & ~MUX_SEL_KR_IN);
		writel(0xf, mac + MAC_GEN_RGMII_SEL);
		return;
	}

	writel(MAC_10G_CMD_DEFAULT, mac + MAC_10G_CMD_CFG);
	writel(mdio_bits | 5, mac + MAC_GEN_CFG);
	writel(7, mac + MAC_GEN_RXAUI_CFG);
	writel(0x1f1, mac + MAC_GEN_SD_CFG);
	writel(0x401, mac + MAC_GEN_XGMII_DFIFO_32_64);
	writel(0x401, mac + MAC_GEN_XGMII_DFIFO_64_32);
	al_rmw(mac + MAC_GEN_MUX_SEL, ~MUX_SEL_KR_IN,
	       0x00073910 & ~MUX_SEL_KR_IN);
	writel(0x10003210, mac + MAC_GEN_CLK_CFG);
	writel(0x4f0, mac + MAC_GEN_SD_FIFO_CTRL);
	writel(0x401, mac + MAC_GEN_SD_FIFO_CTRL);
	al_rmw(mac + MAC_GEN_LED_CFG, 0xf, 0);
}

int al_eth_flr(struct al_eth_adapter *adapter)
{
	u32 scratch_1g, scratch_10g;

	scratch_1g = readl(adapter->mac + MAC_SCRATCH_1G);
	scratch_10g = readl(adapter->mac + MAC_SCRATCH_10G);

	/* The FLR resets this port's MDIO master too. */
	if (adapter->mdio)
		mutex_lock(&adapter->mdio->mdio_lock);
	al_eth_flr_hw(adapter);
	pci_restore_msi_state(adapter->pdev);
	/* The MDIO master needs the MAC clocks set up first. */
	al_eth_mac_config(adapter);
	if (adapter->mdio) {
		al_eth_mdio_hw_init(adapter);
		mutex_unlock(&adapter->mdio->mdio_lock);
	}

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

static void al_eth_epe_init(struct al_eth_adapter *adapter)
{
	void __iomem *ec = adapter->ec;
	int i, j, e;

	for (i = 0; i < ARRAY_SIZE(al_eth_epe_p); i++) {
		writel(al_eth_epe_p[i][0], ec + EC_EPE_P(i) + EPE_P_DATA);
		writel(al_eth_epe_p[i][1], ec + EC_EPE_P(i) + EPE_P_MASK);
		writel(al_eth_epe_p[i][2], ec + EC_EPE_P(i) + EPE_P_CTRL);
		writel(al_eth_epe_p[i][0], ec + EC_MSP_C(i) + EPE_P_DATA);
		writel(al_eth_epe_p[i][1], ec + EC_MSP_C(i) + EPE_P_MASK);
		writel(al_eth_epe_p[i][2], ec + EC_MSP_C(i) + EPE_P_CTRL);
		/* Data word 0 commits the entry, so it goes last. */
		for (e = 0; e < 2; e++) {
			writel(i, ec + EC_EPE(e) + EPE_ACT_TABLE_ADDR);
			for (j = 5; j >= 0; j--)
				writel(al_eth_epe_act[i][j],
				       ec + EC_EPE(e) + EPE_ACT_DATA(j));
		}
	}
	writel(0x08000080, ec + EC_EPE(0) + EPE_RES_DEF);
	writel(0x7, ec + EC_EPE(0) + EPE_RES_IN);
	writel(0x08000080, ec + EC_EPE(1) + EPE_RES_DEF);
	writel(0, ec + EC_EPE(1) + EPE_RES_IN);
	writel(0x00040004, ec + EC_EPE_H8_HDR_LEN);
	writel(RFW_META_L3_LEN_CALC, ec + EC_RFW_META);
	writel(RFW_CHECKSUM_HDR_SEL, ec + EC_RFW_CHECKSUM);
}

static void al_eth_ec_init(struct al_eth_adapter *adapter)
{
	void __iomem *ec = adapter->ec;
	int i;

	for (i = 0; i < 4; i++) {
		writel(i, ec + EC_TSO_CACHE_ADDR);
		writel(0, ec + EC_TSO_CACHE_DATA(0));
		writel(0, ec + EC_TSO_CACHE_DATA(1));
		writel(0, ec + EC_TSO_CACHE_DATA(2));
		writel(0, ec + EC_TSO_CACHE_DATA(3));
	}
	writel(~0, ec + EC_GEN_EN);
	writel(~0, ec + EC_GEN_FIFO_EN);
	al_rmw(ec + EC_GEN_EN_EXT, 0, EC_EN_EXT_CACHE_WORD_SPLIT);
	writel(TSO_MSS_SEL, ec + EC_TSO_CFG_ADD_0);
	writel(0x3f01, ec + EC_TSO_CFG_TUNNEL);
	writel(EC_MAC_GEN_SWAP_INPUT, ec + EC_MAC_GEN);
	writel(TMI_SWAP_BYTES | TMI_EN_FWD_TO_RX, ec + EC_TMI_TX_CFG);
	writel(0x3fb, ec + EC_TFW_UDMA0_FWD_DEC);
	writel(1, ec + EC_RFW_DEFAULT_OPT_1);
	writel(0, ec + EC_RFW_VID_ADDR);
	writel(0, ec + EC_RFW_VID_DATA);
	writel(0, ec + EC_RFW_THASH_CFG_1);
	al_eth_epe_init(adapter);
	al_rmw(ec + EC_TSO_IN_CFG, TSO_IN_CFG_PAD, 0);
}

/* The key is programmed a little-endian word at a time, as the vendor does. */
void al_eth_rss_write(struct al_eth_adapter *adapter)
{
	void __iomem *ec = adapter->ec;
	int i;

	for (i = 0; i < AL_ETH_RSS_KEY_SIZE / 4; i++)
		writel(get_unaligned_le32(&adapter->rss_key[i * 4]),
		       ec + EC_RFW_HASH_KEY(i));
	for (i = 0; i < AL_ETH_RSS_INDIR_SIZE; i++) {
		writel(i, ec + EC_RFW_THASH_ADDR);
		writel(FIELD_PREP(THASH_QUEUE, adapter->rss_indir[i]),
		       ec + EC_RFW_THASH_DATA);
	}
}

static void al_eth_rx_fwd_init(struct al_eth_adapter *adapter)
{
	void __iomem *ec = adapter->ec;
	u32 fsm;
	int i;

	for (i = 0; i < 8; i++) {
		writel(i, ec + EC_RFW_PBITS_ADDR);
		writel(i, ec + EC_RFW_PBITS_DATA);
		writel(i >> 1, ec + EC_RFW_PRIO_QUEUE(i));
	}
	writel(CTRL_DEF_RSS, ec + EC_RFW_CTRL_TABLE_DEF);

	al_eth_rss_write(adapter);
	/* Hash TCP and UDP on four tuples, other IP on two, the rest to queue 0. */
	for (i = 0; i < AL_ETH_FSM_ENTRIES; i++) {
		switch (i & 7) {
		case 0 ... 3:
			fsm = 0x5;
			break;
		case 4 ... 5:
			fsm = 0x4;
			break;
		default:
			fsm = 0x8;
		}
		writel(i, ec + EC_RFW_FSM_ADDR);
		writel(fsm, ec + EC_RFW_FSM_DATA);
	}
}

void al_eth_set_frame_len(struct al_eth_adapter *adapter, int mtu)
{
	u32 max = mtu + ETH_HLEN + ETH_FCS_LEN + VLAN_HLEN;

	writel(AL_ETH_MIN_FRAME, adapter->ec + EC_MAC_MIN_PKT);
	writel(max, adapter->ec + EC_MAC_MAX_PKT);
	writel(max + 16, adapter->mac + (adapter->advanced ?
					 MAC_10G_FRM_LEN : MAC_1G_FRM_LEN));
}

static void al_eth_pause_config(struct al_eth_adapter *adapter, bool tx,
				bool rx)
{
	void __iomem *ec = adapter->ec;

	if (adapter->advanced) {
		writel(0xffff, adapter->mac + MAC_10G_CL01_PAUSE_QUANTA);
		writel(0x8000, adapter->mac + MAC_10G_CL01_QUANTA_THRESH);
	} else {
		writel(0xffff, adapter->mac + MAC_1G_PAUSE_QUANT);
		writel(0x8000, ec + EC_EFC_XOFF_TIMER_1G);
		writel(3, ec + EC_EFC_XON);
	}
	writel(rx, ec + EC_EFC_EC_PAUSE);
	writel(tx ? EFC_XOFF_GEN : 0, ec + EC_EFC_EC_XOFF);
	writel(0x90 | 0x160 << 16, ec + EC_EFC_RX_FIFO_HYST);
	writel(rx, ec + EC_FC_UDMA_Q_PAUSE(0));
	writel(tx, ec + EC_FC_UDMA_Q_XOFF(0));
}

int al_eth_hw_init(struct al_eth_adapter *adapter)
{
	int ret;

	ret = al_eth_udma_init(adapter);
	if (ret)
		return ret;
	al_eth_ec_init(adapter);
	al_eth_rx_fwd_init(adapter);
	al_eth_set_frame_len(adapter, adapter->netdev->mtu);
	al_eth_pause_config(adapter, false, false);
	return 0;
}

void al_eth_mac_start(struct al_eth_adapter *adapter)
{
	al_rmw(adapter->mac + (adapter->advanced ? MAC_10G_CMD_CFG :
			       MAC_1G_CMD_CFG), 0, CMD_TX_ENA | CMD_RX_ENA);
}

void al_eth_mac_stop(struct al_eth_adapter *adapter)
{
	al_rmw(adapter->mac + (adapter->advanced ? MAC_10G_CMD_CFG :
			       MAC_1G_CMD_CFG), CMD_TX_ENA | CMD_RX_ENA, 0);
}

void al_eth_mac_link_up(struct al_eth_adapter *adapter, int speed, int duplex,
			bool tx_pause, bool rx_pause)
{
	u32 cmd;

	if (!adapter->advanced) {
		al_rmw(adapter->mac + MAC_GEN_RGMII_CFG, RGMII_ENA_AUTO |
		       RGMII_SET_1000_SEL | RGMII_SET_10_SEL, 0);
		cmd = readl(adapter->mac + MAC_1G_CMD_CFG);
		cmd &= ~(CMD_HD_EN | CMD_1G_SPD | CMD_10M_SPD);
		if (duplex == DUPLEX_HALF)
			cmd |= CMD_HD_EN;
		if (speed == SPEED_1000)
			cmd |= CMD_1G_SPD;
		else if (speed == SPEED_10)
			cmd |= CMD_10M_SPD;
		writel(cmd, adapter->mac + MAC_1G_CMD_CFG);
	}
	al_eth_pause_config(adapter, tx_pause, rx_pause);
}

/* An RX queue keeps prefetched buffers until its reset, so it only waits for BUSY. */
static void al_eth_queue_reset(struct al_eth_adapter *adapter, void __iomem *q,
			       u32 sw_ctrl, u32 idle)
{
	u32 v;

	al_rmw(q + Q_CFG, Q_CFG_EN_PREF | Q_CFG_EN_STREAM, 0);
	if (readl_poll_timeout(q + Q_STATUS, v, !(v & idle), 10, 10000) ||
	    readl_poll_timeout(q + Q_DCP, v,
			       !((v ^ readl(q + Q_CRHP)) & Q_PTR_OFFSET),
			       10, 10000))
		netdev_warn(adapter->netdev, "UDMA queue did not drain\n");
	writel(Q_SW_CTRL_RST_Q, q + sw_ctrl);
}

void al_eth_hw_stop(struct al_eth_adapter *adapter)
{
	void __iomem *s2m = adapter->udma + UDMA_S2M;
	int q;

	al_eth_mac_stop(adapter);
	/* Let the MAC's FIFO drain into the UDMA. */
	usleep_range(100, 200);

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

	for (q = 0; q < AL_ETH_NUM_QUEUES; q++) {
		al_eth_queue_reset(adapter, adapter->tx_ring[q].regs,
				   M2S_Q_SW_CTRL,
				   Q_STATUS_PREFETCH | Q_STATUS_BUSY);
		al_eth_queue_reset(adapter, adapter->rx_ring[q].regs,
				   S2M_Q_SW_CTRL, Q_STATUS_BUSY);
	}
	al_eth_udma_set_state(adapter, UDMA_M2S, UDMA_CHANGE_DIS);
	al_eth_udma_set_state(adapter, UDMA_S2M, UDMA_CHANGE_DIS);
	al_eth_pause_config(adapter, false, false);
}

static void al_eth_queue_base(struct al_eth_ring *ring)
{
	writel(lower_32_bits(ring->desc_dma), ring->regs + Q_DRBP_LOW);
	writel(upper_32_bits(ring->desc_dma), ring->regs + Q_DRBP_HIGH);
	writel(AL_ETH_RING_SIZE, ring->regs + Q_DRL);
}

void al_eth_tx_queue_init(struct al_eth_ring *ring)
{
	al_rmw(ring->regs + M2S_Q_RLIMIT_MASK, M2S_RLIMIT_INTERNAL_PAUSE_DMB, 0);
	al_rmw(ring->regs + M2S_Q_DWRR_CFG_3, M2S_Q_DWRR_WEIGHT,
	       FIELD_PREP(M2S_Q_DWRR_WEIGHT, 1));
	al_eth_queue_base(ring);
	/* No completion ring: completions are read from the head pointer. */
	al_rmw(ring->regs + M2S_Q_COMP_CFG, Q_COMP_EN_RING_UPDATE,
	       Q_COMP_DIS_COAL);
	al_rmw(ring->regs + Q_CFG, 0, Q_CFG_EN_PREF | Q_CFG_EN_STREAM);
}

void al_eth_rx_queue_init(struct al_eth_ring *ring)
{
	al_eth_queue_base(ring);
	writel(lower_32_bits(ring->cdesc_dma), ring->regs + Q_CRBP_LOW);
	writel(upper_32_bits(ring->cdesc_dma), ring->regs + Q_CRBP_HIGH);
	al_rmw(ring->regs + S2M_Q_COMP_CFG, Q_COMP_DIS_COAL,
	       Q_COMP_EN_RING_UPDATE);
	writel(S2M_COAL_SB_CLOCKS, ring->regs + S2M_Q_COMP_CFG_2);
	al_rmw(ring->regs + Q_CFG, 0, Q_CFG_EN_PREF | Q_CFG_EN_STREAM);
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

/* An aborted engine raises no error cause, so the state is checked too. */
bool al_eth_udma_aborted(struct al_eth_adapter *adapter)
{
	u32 m2s = readl(adapter->udma + UDMA_M2S + UDMA_STATE);
	u32 s2m = readl(adapter->udma + UDMA_S2M + UDMA_STATE);

	return (m2s & UDMA_STATE_ABORT & ~(m2s << 1)) ||
	       (s2m & UDMA_STATE_ABORT & ~(s2m << 1));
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

/* The 10G MAC's octet counters are 64 bit, all others 32. */
static bool al_eth_mac_stat_wide(struct al_eth_adapter *adapter, int i)
{
	return adapter->advanced && (i == AL_MS_TX_OCTETS || i == AL_MS_RX_OCTETS);
}

static u64 al_eth_mac_stat_read(struct al_eth_adapter *adapter, int i)
{
	u16 off = al_eth_mac_stat_regs[i][adapter->advanced];
	u32 hi, lo;

	if (!off)
		return 0;
	if (!al_eth_mac_stat_wide(adapter, i))
		return readl(adapter->mac + off);
	do {
		hi = readl(adapter->mac + off + 4);
		lo = readl(adapter->mac + off);
	} while (hi != readl(adapter->mac + off + 4));
	return (u64)hi << 32 | lo;
}

/* The counters wrap and do not clear on read: add the change since last time. */
void al_eth_mac_stats_update(struct al_eth_adapter *adapter, bool count)
{
	u64 v, delta;
	int i;

	for (i = 0; i < AL_MS_NUM; i++) {
		v = al_eth_mac_stat_read(adapter, i);
		delta = v - adapter->mac_last[i];
		if (!al_eth_mac_stat_wide(adapter, i))
			delta = (u32)delta;
		if (count)
			adapter->mac_stats[i] += delta;
		adapter->mac_last[i] = v;
	}
}

static void al_mac_table_write(struct al_eth_adapter *adapter, int idx,
			       const u8 *a, const u8 *m, u32 ctrl)
{
	void __iomem *e = adapter->ec + EC_FWD_MAC(idx);

	writel((u32)a[2] << 24 | a[3] << 16 | a[4] << 8 | a[5], e + FWD_MAC_DATA_L);
	writel(a[0] << 8 | a[1], e + FWD_MAC_DATA_H);
	writel((u32)m[2] << 24 | m[3] << 16 | m[4] << 8 | m[5], e + FWD_MAC_MASK_L);
	writel(m[0] << 8 | m[1], e + FWD_MAC_MASK_H);
	writel(ctrl, e + FWD_MAC_CTRL);
}

void al_eth_mac_table_set(struct al_eth_adapter *adapter, int idx,
			  const u8 *addr, const u8 *mask, bool accept)
{
	al_mac_table_write(adapter, idx, addr, mask, FWD_MAC_RX_VALID |
			   (accept ? FWD_MAC_UDMA0 : FWD_MAC_DROP));
}

void al_eth_mac_table_clear(struct al_eth_adapter *adapter, int idx)
{
	static const u8 zero[ETH_ALEN];

	al_mac_table_write(adapter, idx, zero, zero, 0);
}

void al_eth_get_hw_addr(struct al_eth_adapter *adapter, u8 *addr)
{
	u32 lo = readl(adapter->ec + EC_FWD_MAC(0) + FWD_MAC_DATA_L);
	u32 hi = readl(adapter->ec + EC_FWD_MAC(0) + FWD_MAC_DATA_H);

	addr[0] = hi >> 8;
	addr[1] = hi;
	addr[2] = lo >> 24;
	addr[3] = lo >> 16;
	addr[4] = lo >> 8;
	addr[5] = lo;
}

/* One lock register, shared by every port's MDIO master. */
static int al_mdio_lock(struct al_eth_adapter *adapter)
{
	u32 v;

	return readl_poll_timeout_atomic(adapter->mac + MAC_GEN_MDIO_CTRL_1, v,
					 !(v & MDIO_LOCK_TAKEN), 1, 600);
}

static void al_mdio_unlock(struct al_eth_adapter *adapter)
{
	writel(0, adapter->mac + MAC_GEN_MDIO_CTRL_1);
	udelay(2);
}

/* A frame is 64 MDC cycles; allow twice that, and at least 150 us. */
static int al_mdio_idle(struct al_eth_adapter *adapter)
{
	u32 us = max(150U, 128000U / adapter->mdc_khz);
	u32 v;

	return readl_poll_timeout_atomic(adapter->mac + MAC_10G_MDIO_CFG, v,
					 !(v & MDIO_BUSY), 1, us);
}

/* Wait for a command to start, or idle could be sampled before it latched. */
static int al_mdio_done(struct al_eth_adapter *adapter)
{
	u32 v;

	readl_poll_timeout_atomic(adapter->mac + MAC_10G_MDIO_CFG, v,
				  v & MDIO_BUSY, 1, 4);
	return al_mdio_idle(adapter);
}

static int al_mdio_xfer(struct al_eth_adapter *adapter, bool c45, int addr,
			int devad, int reg, int val)
{
	void __iomem *mac = adapter->mac;
	bool read = val < 0;
	int ret;

	ret = al_mdio_lock(adapter);
	if (ret)
		return ret;
	al_rmw(mac + MAC_10G_MDIO_CFG, MDIO_CL45, c45 ? MDIO_CL45 : 0);
	ret = al_mdio_idle(adapter);
	if (ret)
		goto out;

	if (c45) {
		writew((devad & 0x1f) | (addr & 0x1f) << 5,
		       mac + MAC_10G_MDIO_CMD);
		writew(reg, mac + MAC_10G_MDIO_REGADDR);
		ret = al_mdio_done(adapter);
		if (ret)
			goto out;
		if (read)
			writew((devad & 0x1f) | (addr & 0x1f) << 5 |
			       MDIO_CMD_READ, mac + MAC_10G_MDIO_CMD);
	} else {
		writew((reg & 0x1f) | (addr & 0x1f) << 5 |
		       (read ? MDIO_CMD_READ : 0), mac + MAC_10G_MDIO_CMD);
	}
	if (!read)
		writew(val, mac + MAC_10G_MDIO_DATA);
	ret = al_mdio_done(adapter);
	if (ret)
		goto out;
	if (readl(mac + MAC_10G_MDIO_CFG) & MDIO_ERROR)
		ret = -EIO;
	else if (read)
		ret = readw(mac + MAC_10G_MDIO_DATA);
out:
	al_mdio_unlock(adapter);
	return ret;
}

static int al_mdio_read_c22(struct mii_bus *bus, int addr, int reg)
{
	return al_mdio_xfer(bus->priv, false, addr, 0, reg, -1);
}

static int al_mdio_write_c22(struct mii_bus *bus, int addr, int reg, u16 val)
{
	return al_mdio_xfer(bus->priv, false, addr, 0, reg, val);
}

static int al_mdio_read_c45(struct mii_bus *bus, int addr, int devad, int reg)
{
	return al_mdio_xfer(bus->priv, true, addr, devad, reg, -1);
}

static int al_mdio_write_c45(struct mii_bus *bus, int addr, int devad, int reg,
			     u16 val)
{
	return al_mdio_xfer(bus->priv, true, addr, devad, reg, val);
}

void al_eth_mdio_hw_init(struct al_eth_adapter *adapter)
{
	u32 div = AL_ETH_REF_CLK_KHZ / (2 * adapter->mdc_khz);

	al_rmw(adapter->mac + MAC_GEN_CFG, 0, GEN_CFG_MDIO_1_10);
	al_rmw(adapter->mac + MAC_10G_MDIO_CFG, MDIO_DIVISOR | MDIO_HOLD_TIME,
	       FIELD_PREP(MDIO_DIVISOR, div) | FIELD_PREP(MDIO_HOLD_TIME, 3));
}

int al_eth_mdio_register(struct al_eth_adapter *adapter, struct device_node *np)
{
	struct device *dev = &adapter->pdev->dev;
	struct mii_bus *bus;
	u32 hz = 2500000;

	of_property_read_u32(np, "clock-frequency", &hz);
	adapter->mdc_khz = clamp(hz / 1000, 400U, 12500U);
	al_eth_mdio_hw_init(adapter);

	bus = devm_mdiobus_alloc(dev);
	if (!bus)
		return -ENOMEM;
	bus->name = "al_eth MDIO";
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s", pci_name(adapter->pdev));
	bus->priv = adapter;
	bus->parent = dev;
	bus->read = al_mdio_read_c22;
	bus->write = al_mdio_write_c22;
	bus->read_c45 = al_mdio_read_c45;
	bus->write_c45 = al_mdio_write_c45;
	adapter->mdio = bus;
	return devm_of_mdiobus_register(dev, bus, np);
}
