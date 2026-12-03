/* SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause */
/*
 * Register map of the Annapurna Labs Alpine integrated Ethernet.
 * Copyright (C) 2013 Annapurna Labs Ltd.
 */
#ifndef AL_ETH_REGS_H
#define AL_ETH_REGS_H

#include <linux/bits.h>

/* UDMA (BAR0) */
#define UDMA_M2S			0x00000
#define UDMA_S2M			0x10000

#define UDMA_STATE			0x200
#define  UDMA_STATE_FIELDS		0x3333	/* 0 in each field is idle */
#define  UDMA_STATE_ABORT		0x2222	/* a field reading 2 */
#define UDMA_CHANGE_STATE		0x204
#define  UDMA_CHANGE_NORMAL		BIT(0)
#define  UDMA_CHANGE_DIS		BIT(1)

#define M2S_COMP_APP_ACK		0x408
#define S2M_COMP_APP_ACK		0x38c
#define M2S_CFG_LEN			0x254
#define  M2S_CFG_LEN_MAX		GENMASK(19, 0)
#define  M2S_CFG_LEN_ENCODE_64K		BIT(24)
#define M2S_DESC_PREF_CFG_2		0x304
#define  M2S_MAX_DESC_PER_PKT		GENMASK(4, 0)
#define UDMA_DESC_PREF_CFG_3		0x308
#define  PREF_MIN_BURST_ABOVE		GENMASK(7, 4)
#define  PREF_THR			GENMASK(15, 8)
#define M2S_DWRR_CFG_SCHED		0x340
#define  M2S_DWRR_EN			BIT(0)

#define S2M_DESC_WR_CFG_1		0x120
#define  S2M_MAX_AXI_BEATS		GENMASK(7, 0)
#define  S2M_MIN_AXI_BEATS		GENMASK(23, 16)
#define S2M_CLEAR_CTRL			0x244
#define S2M_FIFO_EN			0x24c
#define S2M_STREAM_CFG			0x250
#define  S2M_STREAM_DISABLE		BIT(0)
#define  S2M_STREAM_FLUSH		BIT(4)
#define  S2M_STREAM_STOP_PREFETCH	BIT(8)
#define S2M_COMP_CFG_1C			0x380
#define  S2M_COMP_DESC_SIZE		GENMASK(3, 0)

/* Per-queue registers, at UDMA_M2S or UDMA_S2M plus UDMA_Q(q) */
#define UDMA_Q(q)			(0x1000 + (q) * 0x1000)
#define Q_CFG				0x20
#define  Q_CFG_EN_PREF			BIT(16)
#define  Q_CFG_EN_STREAM		BIT(17)	/* EN_SCHEDULING on M2S */
#define Q_STATUS			0x24
#define  Q_STATUS_PREFETCH		BIT(28)
#define  Q_STATUS_BUSY			BIT(29)	/* scheduler or RX */
#define Q_DRBP_LOW			0x28
#define Q_DRBP_HIGH			0x2c
#define Q_DRL				0x30
#define Q_DRTP_INC			0x38
#define Q_DCP				0x40
#define Q_CRBP_LOW			0x44
#define Q_CRBP_HIGH			0x48
#define Q_CRHP				0x4c
#define  Q_PTR_OFFSET			GENMASK(23, 0)
#define M2S_Q_RLIMIT_MASK		0x74
#define M2S_Q_DWRR_CFG_3		0x88
#define  M2S_Q_DWRR_WEIGHT		GENMASK(7, 0)
#define  M2S_RLIMIT_INTERNAL_PAUSE_DMB	BIT(2)
#define M2S_Q_COMP_CFG			0xa0
#define M2S_Q_SW_CTRL			0xb0
#define S2M_Q_COMP_CFG			0x54
#define S2M_Q_COMP_CFG_2		0x58
#define S2M_Q_SW_CTRL			0x64
#define  Q_COMP_EN_RING_UPDATE		BIT(0)
#define  Q_COMP_DIS_COAL		BIT(1)
#define  Q_SW_CTRL_RST_Q		BIT(8)

/* Interrupt controllers in the UDMA BAR */
#define IOFIC_MAIN			0x1c000
#define IOFIC_M2S_ERR			0x1e000
#define IOFIC_S2M_ERR			0x1e040
#define IOFIC_GRP(g)			((g) * 0x40)
#define IOFIC_GRP_A			0
#define IOFIC_GRP_B			1	/* RX queues */
#define IOFIC_GRP_C			2	/* TX queues */
#define IOFIC_GRP_D			3
#define IOFIC_CAUSE			0x00
#define IOFIC_MASK			0x10
#define IOFIC_MASK_CLEAR		0x18	/* a 0 bit unmasks */
#define IOFIC_CONTROL			0x28
#define  IOFIC_CLEAR_ON_READ		BIT(0)
#define  IOFIC_AUTO_MASK		BIT(1)
#define  IOFIC_AUTO_CLEAR		BIT(2)
#define  IOFIC_SET_ON_POSEDGE		BIT(3)
#define  IOFIC_MASK_MSI_X		BIT(5)
#define  IOFIC_MOD_RES			GENMASK(27, 24)
#define IOFIC_ABORT_MASK		0x30
#define IOFIC_MOD(g, v)			(0x400 + (g) * 0x100 + (v) * 8)

#define IOFIC_A_GRP_D_SUM		BIT_U32(2)
#define IOFIC_D_M2S_ERR			BIT_U32(8)
#define IOFIC_D_S2M_ERR			BIT_U32(9)
#define M2S_ERR_IGNORED			0x480	/* AXI parity */
#define S2M_ERR_IGNORED			0x1e0	/* no-descriptor hints, parity */

/* MSI-X entries */
#define AL_ETH_MSIX_MGMT		2
#define AL_ETH_MSIX_RX(q)		(3 + (q))
#define AL_ETH_MSIX_TX(q)		(7 + (q))
#define AL_ETH_MSIX_VECS		11

/* Descriptors */
#define DESC_CONCAT			BIT(31)
#define DESC_INT_EN			BIT(28)
#define DESC_LAST			BIT(27)
#define DESC_FIRST			BIT(26)
#define DESC_RING_ID			GENMASK(25, 24)
#define DESC_META			BIT(23)
#define DESC_TX_LEN			GENMASK(19, 0)
#define DESC_RX_LEN			GENMASK(15, 0)

#define CDESC_ERROR			BIT(31)
#define CDESC_ETH_ERROR			BIT(16)
#define CDESC_L4_CSUM_ERR		BIT(14)
#define CDESC_L3_CSUM_ERR		BIT(13)
#define CDESC_L4_PROTO			GENMASK(12, 8)
#define CDESC_L3_PROTO			GENMASK(4, 0)
#define CDESC_RX_HASH			GENMASK(31, 16)

#define PROTO_IPV4			8
#define PROTO_IPV6			11
#define PROTO_TCP			12
#define PROTO_UDP			13

/* Word 1 of a packet's first buffer descriptor */
#define TX_L3_PROTO			GENMASK(4, 0)
#define TX_TSO				BIT(7)
#define TX_L4_PROTO			GENMASK(12, 8)
#define TX_IPV4_CSUM			BIT(13)
#define TX_L4_CSUM			BIT(14)
#define TX_L4_PARTIAL			BIT(17)

/* TX meta descriptor: word 0, then word 2 in the buffer pointer's low half */
#define TXMETA_WORDS_VALID		GENMASK(15, 12)
#define  TXMETA_WORD2			BIT(2)
#define TXMETA_MSS_HI			GENMASK(19, 16)
#define TXMETA_L3_LEN			GENMASK(7, 0)
#define TXMETA_L3_OFF			GENMASK(15, 8)
#define TXMETA_L4_LEN			GENMASK(21, 16)
#define TXMETA_MSS_LO			GENMASK(31, 22)
#define AL_ETH_TSO_MSS_MAX		9800

/* Ethernet controller (BAR4) */
#define EC_GEN_EN			0x084
#define EC_GEN_FIFO_EN			0x088
#define EC_GEN_EN_EXT			0x098
#define  EC_EN_EXT_CACHE_WORD_SPLIT	BIT(20)
#define EC_MAC_GEN			0x0c0
#define  EC_MAC_GEN_SWAP_INPUT		BIT(0)
#define EC_MAC_MIN_PKT			0x0c4
#define EC_MAC_MAX_PKT			0x0c8
#define EC_EPE(n)			(0x180 + (n) * 0x40)
#define  EPE_ACT_TABLE_ADDR		0x04
#define  EPE_ACT_DATA(i)		(0x08 + (i) * 4)	/* i = 0..5 */
#define  EPE_RES_DEF			0x20
#define  EPE_RES_IN			0x24
#define EC_EPE_H8_HDR_LEN		0x2a0
#define EC_EPE_P(i)			(0x300 + (i) * 0x1c)
#define EC_MSP_C(i)			(0x17c0 + (i) * 0x1c)
#define  EPE_P_DATA			0x0
#define  EPE_P_MASK			0x4
#define  EPE_P_CTRL			0x8
#define EC_RFW_THASH_CFG_1		0x700	/* 0: Toeplitz, tuples as received */
#define EC_RFW_META			0x718
#define  RFW_META_L3_LEN_CALC		BIT(4)
#define EC_RFW_THASH_ADDR		0x720
#define EC_RFW_THASH_DATA		0x724
#define  THASH_QUEUE			GENMASK(5, 4)
#define EC_RFW_VID_ADDR			0x730
#define EC_RFW_VID_DATA			0x734
#define EC_RFW_PBITS_ADDR		0x738
#define EC_RFW_PBITS_DATA		0x73c
#define EC_RFW_FSM_ADDR			0x75c
#define EC_RFW_FSM_DATA			0x760
#define EC_RFW_CHECKSUM			0x778
#define  RFW_CHECKSUM_HDR_SEL		BIT(1)
#define EC_RFW_CTRL_TABLE_DEF		0x7ac
#define  CTRL_DEF_RSS			0x131c	/* queue by thash, UDMA by MAC table */
#define EC_RFW_HASH_KEY(i)		(0x800 + (i) * 4)
#define EC_RFW_PRIO_QUEUE(i)		(0x828 + (i) * 4)
#define EC_RFW_DEFAULT_OPT_1		0x848
#define EC_FWD_MAC(i)			(0x868 + (i) * 0x14)
#define  FWD_MAC_DATA_L			0x00
#define  FWD_MAC_DATA_H			0x04
#define  FWD_MAC_MASK_L			0x08
#define  FWD_MAC_MASK_H			0x0c
#define  FWD_MAC_CTRL			0x10
#define  FWD_MAC_DROP			BIT(0)
#define  FWD_MAC_UDMA0			BIT(3)
#define  FWD_MAC_RX_VALID		BIT(15)
#define AL_ETH_FWD_MAC_NUM		32
#define EC_TFW_UDMA0_FWD_DEC		0xc70
#define EC_TMI_TX_CFG			0xcc0
#define  TMI_SWAP_BYTES			BIT(0)
#define  TMI_EN_FWD_TO_RX		BIT(1)
#define EC_EFC_EC_PAUSE			0xcd0
#define EC_EFC_EC_XOFF			0xcd4
#define  EFC_XOFF_GEN			BIT(8)
#define EC_EFC_XON			0xcd8
#define EC_EFC_RX_FIFO_HYST		0xce4
#define EC_EFC_XOFF_TIMER_1G		0xcec
#define EC_FC_UDMA_Q_PAUSE(u)		(0xd00 + (u) * 0x80)
#define EC_FC_UDMA_Q_XOFF(u)		(0xd44 + (u) * 0x80)
#define EC_TSO_IN_CFG			0xb00
#define  TSO_IN_CFG_PAD			GENMASK(14, 8)
#define EC_TSO_CACHE_ADDR		0xb04
#define EC_TSO_CACHE_DATA(i)		(0xb08 + (i) * 4)	/* i = 0..3 */
#define EC_TSO_CFG_ADD_0		0xb24
#define  TSO_MSS_SEL			BIT(0)
#define EC_TSO_CFG_TUNNEL		0xb28

/* MAC (BAR2) */
#define MAC_SCRATCH_1G			0x004	/* bootloader board parameters */
#define MAC_1G_CMD_CFG			0x008
#define  CMD_TX_ENA			BIT(0)
#define  CMD_RX_ENA			BIT(1)
#define  CMD_1G_SPD			BIT(3)
#define  CMD_PROMIS_EN			BIT(4)
#define  CMD_HD_EN			BIT(10)
#define  CMD_10M_SPD			BIT(25)
#define  MAC_1G_CMD_DEFAULT		0x01800010
#define MAC_1G_FRM_LEN			0x014
#define MAC_1G_PAUSE_QUANT		0x018
#define MAC_1G_RX_SECTION_EMPTY		0x01c
#define MAC_1G_RX_SECTION_FULL		0x020
#define MAC_1G_TX_SECTION_EMPTY		0x024
#define MAC_1G_TX_SECTION_FULL		0x028
#define MAC_1G_RX_ALMOST_EMPTY		0x02c
#define MAC_1G_RX_ALMOST_FULL		0x030
#define MAC_1G_TX_ALMOST_EMPTY		0x034
#define MAC_1G_TX_ALMOST_FULL		0x038
#define MAC_SCRATCH_10G			0x404
#define MAC_10G_CMD_CFG			0x408
#define  MAC_10G_CMD_DEFAULT		0x01022810
#define MAC_10G_FRM_LEN			0x414
#define MAC_10G_MDIO_CFG		0x430
#define  MDIO_BUSY			BIT(0)
#define  MDIO_ERROR			BIT(1)
#define  MDIO_HOLD_TIME			GENMASK(4, 2)
#define  MDIO_CL45			BIT(6)
#define  MDIO_DIVISOR			GENMASK(15, 7)
#define MAC_10G_MDIO_CMD		0x434
#define  MDIO_CMD_READ			BIT(15)
#define MAC_10G_MDIO_DATA		0x438
#define MAC_10G_MDIO_REGADDR		0x43c
#define MAC_10G_CL01_PAUSE_QUANTA	0x454
#define MAC_10G_CL01_QUANTA_THRESH	0x464
#define MAC_GEN_CFG			0x90c
#define  GEN_CFG_MDIO_1_10		BIT(10)
#define  GEN_CFG_MDIO_POL		BIT(11)
#define MAC_GEN_MAC_1G_CFG		0x910
#define MAC_GEN_RGMII_CFG		0x918
#define  RGMII_SET_1000_SEL		BIT(0)
#define  RGMII_SET_10_SEL		BIT(4)
#define  RGMII_ENA_AUTO			BIT(8)
#define MAC_GEN_RXAUI_CFG		0x930
#define MAC_GEN_SD_CFG			0x938
#define MAC_GEN_MDIO_CTRL_1		0x93c	/* hardware lock shared by all ports */
#define  MDIO_LOCK_TAKEN		BIT(0)
#define MAC_GEN_XGMII_DFIFO_32_64	0x94c
#define MAC_GEN_XGMII_DFIFO_64_32	0x954
#define MAC_GEN_SD_FIFO_CTRL		0x95c
#define  SD_FIFO_RESET			GENMASK(7, 4)
#define MAC_GEN_MUX_SEL			0x964
#define  MUX_SEL_KR_IN			GENMASK_U32(15, 14)
#define MAC_GEN_CLK_CFG			0x968
#define MAC_GEN_RGMII_SEL		0x974
#define MAC_GEN_LED_CFG			0x978
#define MAC_SGMII_CLK_DIV		0xb08

/* PCI config space of each function */
#define PCI_AL_ADAPTER_CTRL_0		0x1e0
#define  ADAPTER_RESET_1GMAC		BIT(18)
#define  ADAPTER_RESET_1GMAC_ON_FLR	BIT(26)
#define PCI_AL_SMCC			0x110
#define PCI_AL_SMCC_CONF_2		0x114
#define PCI_AL_EXP_DEVCTL		0x48

#endif
