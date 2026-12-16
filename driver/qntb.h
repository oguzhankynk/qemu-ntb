/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ntb_hw_qntb: shared definitions of the core NTB part and the DMA engine.
 */
#ifndef QNTB_H
#define QNTB_H

#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ntb.h>
#include <linux/pci.h>
#include <linux/ratelimit.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "qntb_hw.h"

#define DRV_NAME	"ntb_hw_qntb"
#define QNTB_MAX_SPADS	128
#define QNTB_MAX_MWS	2
#define QNTB_MAX_DBVEC	32
#define QNTB_MAX_PEERS	7		/* fabric: up to 8 ports */
#define QNTB_MAX_OUT	(2 * QNTB_MAX_PEERS)	/* fabric: K = 2 (ports - 1) */

struct qntb_dev;
struct qntb_dma_chan;

struct qntb_vec {
	struct qntb_dev *q;
	int num;			/* doorbell vector index for ntb_db_event() */
};

struct qntb_mw {
	int bar;
	u32 addr_align;
	u32 size_align;
	resource_size_t size;
	phys_addr_t base;
};

struct qntb_dev {
	struct ntb_dev ntb;
	void __iomem *regs;
	u32 features;
	u32 spad_count;
	u32 mw_count;
	u32 db_vec_count;
	u32 msix_spare;
	u64 db_valid;
	bool db_hi;			/* doorbell bits above 31 exist */
	/*
	 * mw[]: the mw_count outbound windows (two-node: MW[i], fabric:
	 * OUT_MW[o], mw_count = K). in[]: alignment and size of inbound slot
	 * window w, the same for every peer (two-node: MW[w]).
	 */
	struct qntb_mw mw[QNTB_MAX_OUT];
	struct qntb_mw in[QNTB_MAX_OUT];
	struct qntb_vec vec[QNTB_MAX_DBVEC];
	bool force_link_down;		/* report a down before an up (SPEC §10.2) */
	int dead;			/* device stopped answering (set once) */
	struct work_struct dead_work;	/* tell clients in process context */

	/* Fabric mode (multi-port, PCI ID QNTB_PCI_DEVICE_ID_FABRIC) */
	bool fabric;
	u32 port;			/* own port */
	u32 peer_cnt;			/* peers, indexed by pidx */
	u32 peer_port[QNTB_MAX_PEERS];	/* port of each pidx, ascending */
	u32 peer_gen[QNTB_MAX_PEERS];	/* PEER[pidx].LINK_GEN last seen by the ISR */
	struct ratelimit_state link_rs[QNTB_MAX_PEERS];	/* link messages */
	unsigned long force_down;	/* pidx bits reported down for one event */
	spinlock_t peer_sel_lock;	/* PEER_SEL and the access it selects */
	u32 msg_count;			/* message registers, 0: none */
	spinlock_t msg_lock;		/* MSG_OUT[k].DST and .DATA; msg_mask */
	u32 msg_mask;			/* what we wrote to MSG_MASK */

	/* DMA engine (qntb_dma.c) */
	u32 dma_chan_count;
	struct qntb_dma_chan *dchan;
	struct dma_device dma;
	bool dma_registered;
};

static inline struct qntb_dev *ntb_qdev(struct ntb_dev *ntb)
{
	return container_of(ntb, struct qntb_dev, ntb);
}

static inline u32 qr(struct qntb_dev *q, u32 off)
{
	return ioread32(q->regs + off);
}

static inline void qw(struct qntb_dev *q, u32 off, u32 val)
{
	iowrite32(val, q->regs + off);
}

static inline u64 qr64(struct qntb_dev *q, u32 off)
{
	u64 lo = qr(q, off);

	return q->db_hi ? lo | ((u64)qr(q, off + 4) << 32) : lo;
}

/* For 64-bit doorbell registers: skip the high half when it can't matter. */
/* One 8-byte write where possible: the device then treats it as one (SPEC §5.1). */
static inline void qw64_db(struct qntb_dev *q, u32 off, u64 val)
{
#ifdef CONFIG_64BIT
	if (q->db_hi && upper_32_bits(val)) {
		writeq(val, q->regs + off);
		return;
	}
#endif
	qw(q, off, lower_32_bits(val));
	if (q->db_hi && upper_32_bits(val))
		qw(q, off + 4, upper_32_bits(val));
}

static inline u32 mw_reg(int widx, u32 field)
{
	return QNTB_REG_MW_BASE + widx * QNTB_REG_MW_STRIDE + field;
}

/* Register of inbound slot (pidx, widx): MW[widx] or IN_MW[pidx][widx] */
static inline u32 slot_reg(struct qntb_dev *q, int pidx, int widx, u32 field)
{
	if (!q->fabric)
		return mw_reg(widx, field);
	return QNTB_REG_IN_MW_BASE +
	       (pidx * q->mw_count + widx) * QNTB_REG_IN_MW_STRIDE + field;
}

static inline u32 peer_reg(int pidx, u32 field)
{
	return QNTB_REG_PEER_BASE + pidx * QNTB_REG_PEER_STRIDE + field;
}

int qntb_barrier(struct qntb_dev *q);
bool qntb_barrier_atomic(struct qntb_dev *q);
void qntb_mark_dead(struct qntb_dev *q);
int qntb_dma_init(struct qntb_dev *q);
void qntb_dma_remove(struct qntb_dev *q);
void qntb_dma_kill(struct qntb_dev *q);
void qntb_dma_event(struct qntb_dev *q);

#endif /* QNTB_H */
