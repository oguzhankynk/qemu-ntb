/* SPDX-License-Identifier: (GPL-2.0-only OR MIT) */
/*
 * qntb: register definitions for the virtual PCIe NTB device.
 * Source of truth: docs/SPEC.md (v0.3). Shared by ntbd (user space) and the
 * Linux ntb_hw_qntb driver, so it uses only plain integer constants.
 */
#ifndef QNTB_HW_H
#define QNTB_HW_H

#define QNTB_PCI_VENDOR_ID      0x1af4
#define QNTB_PCI_DEVICE_ID      0x10f0
#define QNTB_PCI_DEVICE_ID_FABRIC 0x10f1  /* fabric mode (multi-port) */
#define QNTB_PCI_SUBSYS_VENDOR  0x1af4
#define QNTB_PCI_SUBSYS_ID      0x1100
#define QNTB_PCI_CLASS          0x068000

#define QNTB_MAGIC              0x42544E51u   /* "QNTB" little-endian */
#define QNTB_VERSION            0x00000003u   /* 0.3 */
#define QNTB_VERSION_FABRIC     0x00000004u   /* 0.4, fabric mode */
#define QNTB_RESET_KEY          0x52535421u

/* BARs */
#define QNTB_BAR_CTRL           0
#define QNTB_BAR_MSIX           1
#define QNTB_BAR_MW0            2
#define QNTB_BAR_MW1            4
#define QNTB_BAR0_SIZE          0x4000
#define QNTB_BAR1_SIZE          0x1000
#define QNTB_MSIX_TABLE_OFF     0x000
#define QNTB_MSIX_PBA_OFF       0x800
#define QNTB_MSIX_MAX_VECTORS   128

/* BAR0 registers */
#define QNTB_REG_MAGIC          0x000
#define QNTB_REG_VERSION        0x004
#define QNTB_REG_FEATURES       0x008
#define QNTB_REG_DEV_STATUS     0x00C
#define QNTB_REG_LINK_CTRL      0x010
#define QNTB_REG_LINK_STATUS    0x014
#define QNTB_REG_EVENT_STATUS   0x018
#define QNTB_REG_EVENT_MASK     0x01C
#define QNTB_REG_RESET          0x020
#define QNTB_REG_LINK_GEN       0x024
#define QNTB_REG_DB_VALID       0x040   /* LO, HI at +4 */
#define QNTB_REG_DB_STATUS      0x048
#define QNTB_REG_DB_MASK        0x050
#define QNTB_REG_DB_MASK_SET    0x058
#define QNTB_REG_DB_MASK_CLR    0x060
#define QNTB_REG_DB_SET         0x068
#define QNTB_REG_PEER_DB_SET    0x070
#define QNTB_REG_DB_VEC_COUNT   0x078
#define QNTB_REG_MSIX_SPARE     0x07C
#define QNTB_REG_SPAD_COUNT     0x080
#define QNTB_REG_MW_COUNT       0x084
#define QNTB_REG_DMA_CHAN_COUNT 0x088
#define QNTB_REG_MW_BASE        0x100
#define QNTB_REG_MW_STRIDE      0x40
#define QNTB_REG_DMA_BASE       0x200
#define QNTB_REG_DMA_STRIDE     0x40
#define QNTB_REG_SPAD           0x400
#define QNTB_REG_PEER_SPAD      0x600

/*
 * Fabric mode only (QNTB_FEAT_FABRIC); in two-node mode 0x800 and up is
 * reserved (reads 0, writes ignored). Masks: bit i = peer index i, the
 * rank of the peer's port among the ports other than PORT.
 */
#define QNTB_REG_PORT           0x800   /* own port */
#define QNTB_REG_PEER_SEL       0x804   /* RW: peer index for PEER_SPAD */
#define QNTB_REG_PORTS          0x808   /* ports in the fabric */
#define QNTB_REG_PEER_COUNT     0x80C   /* PORTS - 1 */
#define QNTB_REG_LINK_UP_MASK   0x810
#define QNTB_REG_PRESENT_MASK   0x814
#define QNTB_REG_ENABLED_MASK   0x818
#define QNTB_REG_MISMATCH_MASK  0x81C
#define QNTB_REG_PEER_LINK_CHG  0x820   /* W1C: the peer's UP changed */
#define QNTB_REG_PEER_DROP_MASK 0x824   /* W1C: per-peer PEER_DROP */
#define QNTB_REG_OUT_MW_COUNT   0x830   /* outbound windows K = 2 (PORTS - 1) */
#define QNTB_REG_IN_MW_PER_PEER 0x834   /* inbound window slots per peer: K */
/*
 * Message registers (QNTB_FEAT_MSG): MSG_COUNT inbound and as many outbound
 * ones. Writing MSG_OUT[k].DATA sends DATA to inbound register k of peer
 * MSG_OUT[k].DST. MSG_STS: bit k = inbound register k is full, bit 16 + k =
 * a message from outbound register k was not delivered (both W1C; clearing
 * bit k empties inbound register k). MSG_MASK: 1 = that status bit raises
 * no QNTB_EVT_MSG.
 */
#define QNTB_REG_MSG_COUNT      0x840   /* QNTB_MSG_REGS, 0 if msg=off */
#define QNTB_REG_MSG_STS        0x844
#define QNTB_REG_MSG_MASK       0x848   /* reset QNTB_MSG_MASK_RESET */
#define QNTB_REG_MSG_IN_BASE    0x850   /* MSG_IN[k] */
#define QNTB_REG_MSG_OUT_BASE   0x870   /* MSG_OUT[k] */
#define QNTB_REG_MSG_STRIDE     0x8
#define QNTB_REG_PEER_BASE      0x900   /* PEER[i] */
#define QNTB_REG_PEER_STRIDE    0x10
#define QNTB_REG_OUT_MW_BASE    0xA00   /* OUT_MW[o] */
#define QNTB_REG_OUT_MW_STRIDE  0x20
#define QNTB_REG_IN_MW_BASE     0x1000  /* IN_MW[pidx][w]: MW block layout */
#define QNTB_REG_IN_MW_STRIDE   0x40    /* at BASE + (pidx * K + w) * STRIDE */

/* MW block (offset from QNTB_REG_MW_BASE + i * QNTB_REG_MW_STRIDE) */
#define QNTB_MW_BAR             0x00
#define QNTB_MW_FLAGS           0x04
#define QNTB_MW_SIZE            0x08    /* LO, HI */
#define QNTB_MW_XLAT_ALIGN      0x10
#define QNTB_MW_XLAT_SIZE_ALIGN 0x14
#define QNTB_MW_XLAT_ADDR       0x18    /* LO, HI */
#define QNTB_MW_XLAT_SIZE       0x20    /* LO, HI */
#define QNTB_MW_XLAT_CTRL       0x28
#define QNTB_MW_XLAT_STATUS     0x2C

/* PEER block (offset from QNTB_REG_PEER_BASE + i * QNTB_REG_PEER_STRIDE) */
#define QNTB_PEER_PORT          0x00    /* the peer's port */
#define QNTB_PEER_LINK_GEN      0x04    /* changes of this peer's UP */
#define QNTB_PEER_CFG           0x08    /* QNTB_PEER_CFG_*: what differs */

/*
 * OUT_MW block (offset from QNTB_REG_OUT_MW_BASE + o * QNTB_REG_OUT_MW_STRIDE).
 * Outbound window o reaches one peer: o < PORTS - 1 is a low window (BAR2)
 * to pidx o, the others are high windows (BAR4) to pidx K - 1 - o. At the
 * target it lands in inbound slot (the sender's pidx there, o).
 */
#define QNTB_OUT_MW_BAR         0x00
#define QNTB_OUT_MW_TARGET      0x04    /* QNTB_OUT_MW_TARGET_* */
#define QNTB_OUT_MW_OFFSET      0x08    /* in the BAR, LO, HI */
#define QNTB_OUT_MW_SIZE        0x10    /* LO, HI */
#define QNTB_OUT_MW_TARGET_PIDX 0xFFu   /* the peer it reaches */
#define QNTB_OUT_MW_TARGET_WIN_SHIFT 8  /* the slot window there (= o) */

/* MSG_IN[k] block, at QNTB_REG_MSG_IN_BASE + k * QNTB_REG_MSG_STRIDE */
#define QNTB_MSG_IN_DATA        0x00
#define QNTB_MSG_IN_SRC         0x04    /* pidx of the sender, ~0: none yet */
/* MSG_OUT[k] block, at QNTB_REG_MSG_OUT_BASE + k * QNTB_REG_MSG_STRIDE */
#define QNTB_MSG_OUT_DST        0x00    /* pidx to send to */
#define QNTB_MSG_OUT_DATA       0x04    /* a write sends it */

#define QNTB_MSG_REGS           4
#define QNTB_MSG_STS_OUT_SHIFT  16
#define QNTB_MSG_MASK_RESET     0x000F000Fu

/* PEER_CFG */
#define QNTB_PEER_CFG_MW        (1u << 0)
#define QNTB_PEER_CFG_SPADS     (1u << 1)
#define QNTB_PEER_CFG_DOORBELLS (1u << 2)
#define QNTB_PEER_CFG_MSG       (1u << 3)

/* DMA block (offset from QNTB_REG_DMA_BASE + c * QNTB_REG_DMA_STRIDE) */
#define QNTB_DMA_RING_BASE      0x00    /* LO, HI */
#define QNTB_DMA_RING_SIZE      0x08
#define QNTB_DMA_CTRL           0x0C
#define QNTB_DMA_HEAD           0x10
#define QNTB_DMA_TAIL           0x14
#define QNTB_DMA_STATUS         0x18
#define QNTB_DMA_ERR_INFO       0x1C

/* FEATURES */
#define QNTB_FEAT_SPAD          (1u << 0)
#define QNTB_FEAT_PEER_SPAD_READ (1u << 1)
#define QNTB_FEAT_DMA           (1u << 2)
#define QNTB_FEAT_MSG           (1u << 3)   /* message registers (fabric) */
#define QNTB_FEAT_MSI_FWD       (1u << 4)
#define QNTB_FEAT_FABRIC        (1u << 5)   /* multi-port, VERSION 0.4 */

/* DEV_STATUS */
#define QNTB_DEV_BAD_ACCESS     (1u << 0)
#define QNTB_DEV_PEER_DROP      (1u << 1)

/* LINK_CTRL */
#define QNTB_LINK_ENABLE        (1u << 0)

/* LINK_STATUS */
#define QNTB_LINK_UP            (1u << 0)
#define QNTB_LINK_PEER_PRESENT  (1u << 1)
#define QNTB_LINK_PEER_ENABLED  (1u << 2)
#define QNTB_LINK_CFG_MISMATCH  (1u << 3)
#define QNTB_LINK_SIDE          (1u << 4)
#define QNTB_LINK_SPEED_SHIFT   8
#define QNTB_LINK_SPEED_MASK    (0xFu << 8)
#define QNTB_LINK_WIDTH_SHIFT   16
#define QNTB_LINK_WIDTH_MASK    (0x3Fu << 16)
#define QNTB_LINK_SPEED_VALUE   3
#define QNTB_LINK_WIDTH_VALUE   16

/* EVENT_STATUS / EVENT_MASK */
#define QNTB_EVT_LINK_UP        (1u << 0)
#define QNTB_EVT_LINK_DOWN      (1u << 1)
#define QNTB_EVT_DMA_DONE       (1u << 2)
#define QNTB_EVT_DMA_ERR        (1u << 3)
#define QNTB_EVT_ALL            0xFu
#define QNTB_EVT_MSG            (1u << 4)   /* fabric mode only */
#define QNTB_EVT_ALL_FABRIC     0x1Fu

/* XLAT_CTRL / XLAT_STATUS */
#define QNTB_XLAT_ENABLE        (1u << 0)
#define QNTB_XLAT_ACTIVE        (1u << 0)
#define QNTB_XLAT_ERR           (1u << 1)

/* MSI-X vector layout */
#define QNTB_VEC_EVENT          0
#define QNTB_VEC_DB_FIRST       1

#endif /* QNTB_HW_H */
