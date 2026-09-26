/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#ifndef AIROHA_PON_REGS_H
#define AIROHA_PON_REGS_H

#include <linux/bits.h>

/* The XG-PON MAC registers, offsets within the MAC window (DT reg, physical
 * 0x1fb65000 on the AN7581).
 */

#define PON_REG_SW_RST			0x000
#define  PON_SW_RST_MAC_N		BIT(0)
#define PON_REG_MBI_MPI_STOP		0x004
#define  PON_STOP_MPI_TX_DONE		BIT(31)
#define  PON_STOP_MPI_RX_DONE		BIT(30)
#define  PON_STOP_MPI_TX		BIT(24)
#define  PON_STOP_MPI_RX		BIT(16)
#define  PON_STOP_MBI_TX_DONE		BIT(15)
#define  PON_STOP_MBI_RX_DONE		BIT(14)
#define  PON_STOP_MBI_TX		BIT(8)
#define  PON_STOP_MBI_RX		BIT(0)

#define PON_REG_VENDOR_ID		0x00c
#define PON_REG_VS_SN			0x010
#define PON_REG_ONU_ID			0x014
#define  PON_ONU_ID_VALID		BIT(15)
#define  PON_ONU_ID_ID			GENMASK(9, 0)

/* Registration id, nine words, high word first. */
#define PON_REG_RGS_ID_BASE		0x018
#define PON_RGS_ID_WORDS		9

/* Interrupt enable and status (status is write-1-to-clear). */
#define PON_REG_INT_ENABLE		0x040
#define PON_REG_INT_STATUS		0x044
#define  PON_INT_PLOAMD_RECV		BIT(0)
#define  PON_INT_PLOAMU_SEND		BIT(1)
#define  PON_INT_SN_REQ_RECV		BIT(2)
#define  PON_INT_SN_SENT		BIT(3)
#define  PON_INT_RANGING_REQ_RECV	BIT(4)
#define  PON_INT_REG_SENT		BIT(5)
#define  PON_INT_US_KEY_SWITCH_DONE	BIT(7)
#define  PON_INT_DYING_GASP_SENT	BIT(12)
#define  PON_INT_BWM_CHK_ERR		BIT(13)
#define  PON_INT_FIFO_ERR		BIT(15)
#define  PON_INT_TX_ERR			BIT(16)
#define  PON_INT_RX_ERR			BIT(17)
#define  PON_INT_KEY_CAL_DONE		BIT(20)
#define  PON_INT_CMAC_DONE(unit)	BIT(21 + (unit))
#define  PON_INT_O9_GNT_RECV		BIT(23)
#define  PON_INT_TURNING_SFC_MATCH	BIT(24)
#define  PON_INT_CAL_GNT_ZERO		BIT(26)
#define  PON_INT_GROUP_ERROR		(PON_INT_BWM_CHK_ERR | \
					 PON_INT_FIFO_ERR | \
					 PON_INT_TX_ERR | PON_INT_RX_ERR)

/* Error status detail registers (all write-1-to-clear). */
#define PON_REG_FIFO_ERR_STS		0x050
#define PON_REG_TX_ERR_STS		0x054
#define  PON_TX_ERR_LATE_START		BIT(1)
#define PON_REG_RX_ERR_STS		0x058

#define PON_REG_ACTIVATION_ST		0x104
#define  PON_ACT_ST			GENMASK(3, 0)

#define PON_REG_RSP_TIME		0x108
#define  PON_RSP_TIME_TRESP		GENMASK(13, 0)

/* Equalization delay, the whole register is the value. */
#define PON_REG_EQD			0x114

#define PON_REG_US_PROF_VLD		0x11c
#define  PON_US_PROFILES		4
#define  PON_US_PROF_VLD_ALL		(BIT(24) | BIT(16) | BIT(8) | BIT(0))
#define  PON_US_PROF_VALID(profile)	BIT(8 * (profile))
#define  PON_US_PROF_VERSION(profile, version) \
	(((u32)(version) & 0xf) << (8 * (profile) + 4))
#define  PON_US_PSBU_LEN_MASK(profile)	\
	(GENMASK(15, 0) << (16 * ((profile) & 1)))
#define  PON_US_PSBU_LEN(profile, len)	\
	(((u32)(len) & GENMASK(15, 0)) << (16 * ((profile) & 1)))
#define PON_REG_US_PSBU_LEN_0_1		0x120
#define PON_REG_US_PSBU_LEN_2_3		0x124

#define PON_REG_US_AES_KEY_CTRL		0x200
#define  PON_TX_KEY_VALID		BIT(31)
#define  PON_TX_KEY_IDX			BIT(0)
#define PON_REG_DS_AES_KEY_VLD		0x204

#define PON_REG_KEY_AES_UC0		0x210
#define PON_REG_KEY_AES_UC1		0x220
#define PON_REG_KEY_AES_BC0		0x230
#define PON_REG_KEY_AES_BC1		0x240

#define PON_REG_TCONT_ID_CFG		0x250
#define  PON_TCONT_CFG_CMD_WRITE	BIT(31)
#define  PON_TCONT_CFG_INDEX		GENMASK(24, 20)
#define  PON_TCONT_CFG_ID_VALID		BIT(16)
#define  PON_TCONT_CFG_ID		GENMASK(13, 0)
#define PON_REG_TCONT_ID_STS		0x254
#define  PON_TCONT_STS_CMD_DONE		BIT(31)
#define  PON_TCONT_STS_ID_VALID		BIT(16)
#define  PON_TCONT_STS_ID		GENMASK(13, 0)

#define PON_REG_GPIDX_TBL_CTRL		0x264
#define  PON_GPIDX_CMD_WRITE		BIT(31)
#define  PON_GPIDX_ADDR			GENMASK(26, 16)
#define  PON_GPIDX_WDATA		GENMASK(8, 0)
#define PON_REG_GPIDX_TBL_STS		0x268
#define  PON_GPIDX_CMD_DONE		BIT(31)

#define PON_REG_GEM_PORT_CFG		0x274
#define  PON_GEM_CFG_CMD_WRITE		BIT(31)
#define  PON_GEM_CFG_VALID		BIT(18)
#define  PON_GEM_CFG_UNICAST		BIT(17)	/* 0 broadcast, 1 unicast */
#define  PON_GEM_CFG_US_ENCRYPT		BIT(16)
#define  PON_GEM_CFG_PORT_ID		GENMASK(15, 0)
#define PON_REG_GEM_PORT_STS		0x278
#define  PON_GEM_STS_CMD_DONE		BIT(31)

#define PON_REG_G_TX_FCS_TBL_INIT	0x27c
#define  PON_G_TX_FCS_TBL_INIT_START	BIT(0)

#define PON_REG_IDLE_GEM_CTRL		0x280
#define  PON_IDLE_GEM_THLD		GENMASK(15, 0)

/* Dying gasp control, EN7581 layout. */
#define PON_REG_US_DYING_GASP		0x284
#define  PON_DG_NUM			GENMASK(31, 12)
#define  PON_DG_SW_TRIG			BIT(4)
#define  PON_DG_HW_EN			BIT(0)

#define PON_REG_EPDROP_EN		0x2f0
#define  PON_EPDROP_EN_DROP		BIT(0)

/* PLOAM message FIFOs. The message words are byte-swapped on access. */
#define PON_REG_PLOAMU_FIFO_STS		0x300
#define  PON_PLOAMU_FIFO_AVAIL		GENMASK(7, 0)
#define  PON_PLOAMU_FIFO_MSG_WORDS	12
#define PON_REG_PLOAMU_WDATA		0x304
#define PON_REG_PLOAMD_FIFO_STS		0x308
#define  PON_PLOAMD_FIFO_OVRN		BIT(31)
#define  PON_PLOAMD_FIFO_USED		GENMASK(7, 0)
#define PON_REG_PLOAMD_RDATA		0x30c
#define  PON_PLOAMD_MIC_OK		BIT(0)

#define PON_REG_KEY_GEN			0x314
#define PON_REG_CUR_KIDX		0x318
#define  PON_CUR_KIDX_OMCI		BIT(16)
#define  PON_CUR_KIDX_PLOAM		BIT(0)
#define PON_REG_KEY_MSK			0x320
#define PON_REG_REGMSK_0		0x330
#define PON_REG_SK_0			0x340
#define PON_REG_HW_GENK_0		0x350
#define PON_REG_KEY_PLOAM_IK0		0x360
#define PON_REG_KEY_PLOAM_IK1		0x370
#define PON_REG_KEY_OMCI_IK0		0x380
#define PON_REG_KEY_OMCI_IK1		0x390
#define PON_REG_KEY_KEK0		0x3a0
#define PON_REG_KEY_KEK1		0x3b0

#define PON_REG_PON_TAG_0		0x3c0
#define PON_REG_PON_TAG_1		0x3c4

#define PON_REG_SW_SET_KIDX		0x3e8
#define  PON_KIDX_OIK_EN		BIT(24)
#define  PON_KIDX_PIK_EN		BIT(16)
#define  PON_KIDX_OIK_IDX		BIT(8)
#define  PON_KIDX_PIK_IDX		BIT(0)

/* CMAC hash units: SW0 at 0x400, SW1 at 0x420, stride 0x20. */
#define PON_REG_CMAC_BASE(unit)		(0x400 + (unit) * 0x20)
#define  PON_CMAC_ENCSTART		0x00
#define   PON_CMAC_START		BIT(0)
#define  PON_CMAC_MADDR			0x04
#define  PON_CMAC_RADDR			0x08
#define  PON_CMAC_KADDR			0x0c
#define  PON_CMAC_ENCLEN		0x10
#define   PON_CMAC_MDTLEN		GENMASK(15, 0)
#define   PON_CMAC_RDTLEN		GENMASK(31, 16)
#define  PON_CMAC_ENCINFO		0x14
#define   PON_CMAC_ENCKIDX		GENMASK(18, 16)
#define   PON_CMAC_ENCDIC		GENMASK(1, 0)

#define PON_REG_MIB_CTRL		0x500
#define  PON_MIB_CTRL_FRAME_TYPE	BIT(8)
#define PON_REG_MIB_TBL_CONFIG		0x504
#define  PON_MIB_TBL_RD_CLR		BIT(16)
#define PON_REG_MIB_CTRL_STS		0x508
#define  PON_MIB_CMD_DONE		BIT(31)
#define  PON_MIB_CMD_WRITE		BIT(20)
#define  PON_MIB_TYPE			GENMASK(17, 16)
#define  PON_MIB_GPID			GENMASK(15, 0)
#define PON_REG_MIB_RDATA_L32		0x510
#define PON_REG_MIB_RDATA_H32		0x514

#define PON_REG_CAP			0x800
#define  PON_CAP_US_AES_SEQ_14B		BIT(9)
#define  PON_CAP_O52_IDLE_ONLY		BIT(8)
#define  PON_CAP_DS_OMCI_MIC_HW		BIT(4)
#define  PON_CAP_US_OMCI_MIC_HW		BIT(3)
#define  PON_CAP_PLOAM_MSG_FLT		BIT(1)
#define  PON_CAP_PLOAM_PROF_FLT		BIT(0)

/* Bandwidth-map check status (write-1-to-clear). */
#define PON_REG_DBG_BWM_CHK_STS		0x808

#define PON_REG_DBG_RESYNC		0x82c
#define  PON_RESYNC_TX_SYNC_RDY		BIT(31)
#define  PON_RESYNC_TX_LATE_START_EN	BIT(12)
#define  PON_RESYNC_EN			BIT(8)
#define  PON_RESYNC_START		BIT(0)

#define PON_REG_CAP1			0x868
#define  PON_CAP1_DS_FEC_MODE		GENMASK(1, 0)
#define   PON_CAP1_DS_FEC_AS_SPEC	0
#define   PON_CAP1_DS_FEC_FORCE_OFF	2
#define   PON_CAP1_DS_FEC_FORCE_ON	3

#define PON_REG_CNT_CLR			0x8f0
#define  PON_CNT_CLR_NORMAL		BIT(8)
#define  PON_CNT_CLR_ERROR		BIT(0)
#define PON_REG_CNT_RX_HLEND_HEC	0x8fc
#define PON_REG_CNT_RX_ALLOC_HEC	0x900
#define PON_REG_CNT_RX_HDR_HEC		0x904
#define  PON_CNT_HEC_3ERR		GENMASK(23, 16)
#define  PON_CNT_HEC_2ERR		GENMASK(15, 8)
#define  PON_CNT_HEC_1ERR		GENMASK(7, 0)
#define PON_REG_CNT_RX_PHY_HEC		0x908
#define  PON_CNT_PHY_HEC_PON_ID		GENMASK(31, 16)
#define  PON_CNT_PHY_HEC_SFC		GENMASK(15, 0)
#define PON_REG_CNT_RX_MIC_ERR		0x90c
#define  PON_CNT_MIC_ERR_OMCI		GENMASK(31, 16)
#define  PON_CNT_MIC_ERR_PLOAM		GENMASK(15, 0)
#define PON_REG_CNT_RX_ETH_FCS_ERR	0x910
#define PON_REG_CNT_RX_KEY_ERR		0x918
#define PON_REG_CNT_RX_LOST_WORDS	0x91c
#define PON_REG_CNT_INVALID_PROF_GRANT	0x920
#define PON_REG_CNT_RX_PLOAMD		0x950
#define PON_REG_CNT_TX_PLOAMU		0x954
#define PON_REG_CNT_TX_XGEM		0x96c
#define PON_REG_CNT_RX_NON_IDLE_BYTES	0x978
#define PON_REG_CNT_TX_NON_IDLE_BYTES	0x97c
#define PON_REG_CNT_TX_NLF_XGEM		0x980
#define PON_REG_CNT_TX_ACK_PLOAMU	0x984
#define  PON_CNT_WHOLE			GENMASK(31, 0)

/* The system control unit registers the PON MAC needs. The WAN mux selects
 * what the serdes carries. The reset holds the MAC across the PHY's own reset
 * so the two come out together.
 */
#define PON_SCU_WAN_CONF		0x070
#define   PON_SCU_WAN_SEL		GENMASK(7, 0)
#define   PON_SCU_WAN_SEL_XGSPON	0x0a
#define PON_SCU_DMTC			0x084
#define   PON_SCU_DYING_GASP_STATUS	BIT(16)
#define PON_SCU_RSTCTRL1		0x834
#define   PON_SCU_PON_MAC_RST		BIT(31)

#endif /* AIROHA_PON_REGS_H */
