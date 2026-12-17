// SPDX-License-Identifier: GPL-2.0-only
/*
 * ntb_hw_qntb: Linux NTB hardware driver for the qntb virtual NTB device.
 *
 * Register model: docs/SPEC.md (v0.3; fabric mode 0.4). The DMA engine
 * lives in qntb_dma.c. The device model runs in user space (ntbd), so every
 * value read from the device is validated before use.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/ntb.h>
#include <linux/log2.h>
#include <linux/pci.h>
#include <linux/sizes.h>

#include "qntb.h"

/*
 * BAR writes are posted (SPEC §4). A read that returns MAGIC guarantees that
 * all earlier writes from this function have taken effect, including their
 * effect on the peer. Called only from process context.
 *
 * If the device does not answer, we can no longer prove that it stopped
 * using memory that clients are about to free. Disable bus mastering (a
 * non-posted config write, so the device sees it before we return) and mark
 * the device dead so later calls fail fast.
 */
void qntb_mark_dead(struct qntb_dev *q)
{
	if (xchg(&q->dead, 1))
		return;
	/* Config write: non-posted, the device has seen it when we return. */
	pci_clear_master(q->ntb.pdev);
	dev_err(&q->ntb.pdev->dev,
		"device stopped responding; bus mastering disabled\n");
	/* Callers may hold DMA channel locks: notify from a work item. */
	schedule_work(&q->dead_work);
}

static void qntb_dead_work(struct work_struct *work)
{
	struct qntb_dev *q = container_of(work, struct qntb_dev, dead_work);

	ntb_link_event(&q->ntb);	/* link_is_up() now reports down */
	qntb_dma_event(q);		/* abort descriptors that can't finish */
}

int qntb_barrier(struct qntb_dev *q)
{
	int i;

	if (READ_ONCE(q->dead))
		return -ENODEV;
	for (i = 0; i < 3; i++) {
		if (qr(q, QNTB_REG_MAGIC) == QNTB_MAGIC)
			return 0;
		msleep(20);
	}
	qntb_mark_dead(q);
	return -ENODEV;
}

/* Same as qntb_barrier() for atomic context. Returns true on success. */
bool qntb_barrier_atomic(struct qntb_dev *q)
{
	int i;

	if (READ_ONCE(q->dead))
		return false;
	for (i = 0; i < 3; i++) {
		if (qr(q, QNTB_REG_MAGIC) == QNTB_MAGIC)
			return true;
		udelay(20);
	}
	qntb_mark_dead(q);
	return false;
}

/* ---- link ------------------------------------------------------------ */

static u64 qntb_link_is_up(struct ntb_dev *ntb, enum ntb_speed *speed,
			   enum ntb_width *width)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u32 st = READ_ONCE(q->dead) || READ_ONCE(q->force_link_down) ?
		 0 : qr(q, QNTB_REG_LINK_STATUS);

	if (st == ~0U || !(st & QNTB_LINK_UP)) {
		if (speed)
			*speed = NTB_SPEED_NONE;
		if (width)
			*width = NTB_WIDTH_NONE;
		return 0;
	}
	if (speed)
		*speed = (st & QNTB_LINK_SPEED_MASK) >> QNTB_LINK_SPEED_SHIFT;
	if (width)
		*width = (st & QNTB_LINK_WIDTH_MASK) >> QNTB_LINK_WIDTH_SHIFT;
	return 1;	/* exactly 1: ntb_transport compares with == 1 */
}

static int qntb_link_enable(struct ntb_dev *ntb, enum ntb_speed max_speed,
			    enum ntb_width max_width)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw(q, QNTB_REG_LINK_CTRL, QNTB_LINK_ENABLE);
	return 0;
}

static int qntb_link_disable(struct ntb_dev *ntb)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw(q, QNTB_REG_LINK_CTRL, 0);
	return qntb_barrier(q);
}

/* ---- memory windows -------------------------------------------------- */

/*
 * Inbound window (pidx, widx) is the receiving end of peer pidx's outbound
 * window widx (the meaning IDT gives mw_count(pidx)). Two-node mode has one
 * peer; fabric mode has mw_count slots for every peer.
 */
static bool qntb_slot_valid(struct qntb_dev *q, int pidx, int widx)
{
	int peers = q->fabric ? q->peer_cnt : 1;

	return pidx >= 0 && pidx < peers && widx >= 0 && widx < q->mw_count;
}

static int qntb_mw_count(struct ntb_dev *ntb, int pidx)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (!qntb_slot_valid(q, pidx, 0))
		return -EINVAL;
	return q->mw_count;
}

static int qntb_mw_get_align(struct ntb_dev *ntb, int pidx, int widx,
			     resource_size_t *addr_align,
			     resource_size_t *size_align,
			     resource_size_t *size_max)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (!qntb_slot_valid(q, pidx, widx))
		return -EINVAL;
	if (addr_align)
		*addr_align = q->in[widx].addr_align;
	if (size_align)
		*size_align = q->in[widx].size_align;
	if (size_max)
		*size_max = q->in[widx].size;
	return 0;
}

static int qntb_mw_clear_trans(struct ntb_dev *ntb, int pidx, int widx)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (!qntb_slot_valid(q, pidx, widx))
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_CTRL), 0);
	/* Callers free the buffer right after we return (SPEC §7.2, §10.4). */
	return qntb_barrier(q);
}

static int qntb_mw_set_trans(struct ntb_dev *ntb, int pidx, int widx,
			     dma_addr_t addr, resource_size_t size)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u32 st;
	int ret;

	ret = qntb_mw_clear_trans(ntb, pidx, widx);
	if (ret)
		return ret;
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_ADDR), lower_32_bits(addr));
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_ADDR) + 4,
	   upper_32_bits(addr));
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_SIZE), lower_32_bits(size));
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_SIZE) + 4,
	   upper_32_bits(size));
	qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_CTRL), QNTB_XLAT_ENABLE);

	st = qr(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_STATUS));
	if (st == ~0U || (st & QNTB_XLAT_ERR) || !(st & QNTB_XLAT_ACTIVE)) {
		qw(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_CTRL), 0);
		dev_err(&ntb->pdev->dev,
			"peer %d MW%d translation rejected (status %#x, addr %pad, size %pa)\n",
			pidx, widx, st, &addr, &size);
		return st == ~0U ? -ENODEV : -EINVAL;
	}
	return 0;
}

static int qntb_peer_mw_count(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->mw_count;
}

static int qntb_peer_mw_get_addr(struct ntb_dev *ntb, int widx,
				 phys_addr_t *base, resource_size_t *size)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (widx < 0 || widx >= q->mw_count)
		return -EINVAL;
	if (base)
		*base = q->mw[widx].base;
	if (size)
		*size = q->mw[widx].size;
	return 0;
}

/* ---- doorbells ------------------------------------------------------- */

static u64 qntb_db_valid_mask(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->db_valid;
}

static int qntb_db_vector_count(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->db_vec_count;
}

static u64 qntb_db_vector_mask(struct ntb_dev *ntb, int db_vector)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u64 mask = 0;
	int i;

	if (db_vector < 0 || db_vector >= q->db_vec_count)
		return 0;
	for (i = db_vector; i < 64; i += q->db_vec_count)
		mask |= BIT_ULL(i);
	return mask & q->db_valid;
}

static u64 qntb_db_read(struct ntb_dev *ntb)
{
	return qr64(ntb_qdev(ntb), QNTB_REG_DB_STATUS);
}

static int qntb_db_clear(struct ntb_dev *ntb, u64 db_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw64_db(q, QNTB_REG_DB_STATUS, db_bits & q->db_valid);
	return 0;
}

static int qntb_db_set(struct ntb_dev *ntb, u64 db_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw64_db(q, QNTB_REG_DB_SET, db_bits & q->db_valid);
	return 0;
}

static u64 qntb_db_read_mask(struct ntb_dev *ntb)
{
	return qr64(ntb_qdev(ntb), QNTB_REG_DB_MASK);
}

static int qntb_db_set_mask(struct ntb_dev *ntb, u64 db_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw64_db(q, QNTB_REG_DB_MASK_SET, db_bits & q->db_valid);
	return 0;
}

static int qntb_db_clear_mask(struct ntb_dev *ntb, u64 db_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw64_db(q, QNTB_REG_DB_MASK_CLR, db_bits & q->db_valid);
	return 0;
}

static int qntb_peer_db_set(struct ntb_dev *ntb, u64 db_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	/*
	 * Clients write data through write-combined MW mappings before ringing
	 * the doorbell; flush those writes to the device first (SPEC §13.2).
	 */
	wmb();
	qw64_db(q, QNTB_REG_PEER_DB_SET, db_bits & q->db_valid);
	return 0;
}

/* ---- scratchpads ----------------------------------------------------- */

static int qntb_spad_count(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->spad_count;
}

static u32 qntb_spad_read(struct ntb_dev *ntb, int sidx)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (sidx < 0 || sidx >= q->spad_count)
		return 0;
	return qr(q, QNTB_REG_SPAD + 4 * sidx);
}

static int qntb_spad_write(struct ntb_dev *ntb, int sidx, u32 val)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (sidx < 0 || sidx >= q->spad_count)
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	qw(q, QNTB_REG_SPAD + 4 * sidx, val);
	return 0;
}

static u32 qntb_peer_spad_read(struct ntb_dev *ntb, int pidx, int sidx)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (pidx != NTB_DEF_PEER_IDX || sidx < 0 || sidx >= q->spad_count)
		return ~0U;	/* as fabric mode and a dead device */
	return qr(q, QNTB_REG_PEER_SPAD + 4 * sidx);
}

static int qntb_peer_spad_write(struct ntb_dev *ntb, int pidx, int sidx, u32 val)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (pidx != NTB_DEF_PEER_IDX || sidx < 0 || sidx >= q->spad_count)
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	/* Order earlier write-combined MW writes before the spad (SPEC §13). */
	wmb();
	qw(q, QNTB_REG_PEER_SPAD + 4 * sidx, val);
	return 0;
}

/* ---- fabric mode (multi-port) ----------------------------------------- */

/*
 * A fabric device owns one port of N. Its peers are the other ports in
 * ascending order: pidx is the rank of the peer's port. The masks have one
 * bit per pidx. PEER_SEL selects the peer that the peer scratchpads reach.
 * A peer doorbell write rings every peer whose link is up; clients split
 * the bits among the ports (ntb_pingpong: bit = port number), so the
 * device must have a doorbell bit for every port. Each outbound window
 * reaches one fixed peer (OUT_MW[o].TARGET); every peer has mw_count
 * inbound slots, of which only those its windows reach us through receive
 * anything.
 */
static bool qntb_pidx_valid(struct qntb_dev *q, int pidx)
{
	return pidx >= 0 && pidx < q->peer_cnt;
}

static u64 qntb_fabric_link_is_up(struct ntb_dev *ntb, enum ntb_speed *speed,
				  enum ntb_width *width)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	/* The device keeps every bit clear while the local link is disabled. */
	u32 up = READ_ONCE(q->dead) ? 0 : qr(q, QNTB_REG_LINK_UP_MASK);
	u32 st = 0;

	if (up == ~0U)		/* the device does not answer */
		up = 0;
	up &= GENMASK(q->peer_cnt - 1, 0) & ~READ_ONCE(q->force_down);
	if (up && (speed || width)) {
		st = qr(q, QNTB_REG_LINK_STATUS);
		if (st == ~0U)
			up = 0;
	}
	if (!up) {
		if (speed)
			*speed = NTB_SPEED_NONE;
		if (width)
			*width = NTB_WIDTH_NONE;
		return 0;
	}
	if (speed)
		*speed = (st & QNTB_LINK_SPEED_MASK) >> QNTB_LINK_SPEED_SHIFT;
	if (width)
		*width = (st & QNTB_LINK_WIDTH_MASK) >> QNTB_LINK_WIDTH_SHIFT;
	return up;
}

static int qntb_port_number(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->port;
}

static int qntb_peer_port_count(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->peer_cnt;
}

static int qntb_peer_port_number(struct ntb_dev *ntb, int pidx)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (!qntb_pidx_valid(q, pidx))
		return -EINVAL;
	return q->peer_port[pidx];
}

static int qntb_peer_port_idx(struct ntb_dev *ntb, int port)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	int pidx;

	for (pidx = 0; pidx < q->peer_cnt; pidx++)
		if (q->peer_port[pidx] == port)
			return pidx;
	return -EINVAL;
}

/*
 * PEER_SEL selects the peer that PEER_SPAD reaches. Select and access under
 * one lock: callers include hrtimer and hardirq context.
 *
 * Read latency: like every BAR0 read, a PEER_SPAD read is a barrier (SPEC
 * §4). The device first waits for each peer that still has a posted write
 * of ours in flight (after a peer doorbell: every peer that is up), then
 * for the selected peer's answer. A peer that has stopped answering holds
 * the read until the device's call deadline (QEMU device: call-timeout-ms,
 * 2.5 s by default in fabric mode) and is then dropped, so the worst case
 * is (the number of stalled peers + 1) times that deadline: the selected
 * peer may come back, still stalled, while the read waits for another one.
 * The device takes a peer back only after a damping wait, which bounds how
 * often one stalled peer costs that again. Here the wait runs
 * with interrupts off, and other CPUs spin on peer_sel_lock meanwhile. That
 * is safe with the default lockup and RCU stall timeouts (10 s and more),
 * not with a watchdog_thresh of 1-2 s or short expedited RCU stall timeouts
 * (SPEC Annex A).
 */
static u32 qntb_fabric_peer_spad_read(struct ntb_dev *ntb, int pidx, int sidx)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	unsigned long flags;
	u32 val;

	if (!qntb_pidx_valid(q, pidx) || sidx < 0 || sidx >= q->spad_count)
		return ~0U;
	spin_lock_irqsave(&q->peer_sel_lock, flags);
	qw(q, QNTB_REG_PEER_SEL, pidx);
	val = qr(q, QNTB_REG_PEER_SPAD + 4 * sidx);
	spin_unlock_irqrestore(&q->peer_sel_lock, flags);
	return val;
}

static int qntb_fabric_peer_spad_write(struct ntb_dev *ntb, int pidx, int sidx,
				       u32 val)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	unsigned long flags;

	if (!qntb_pidx_valid(q, pidx) || sidx < 0 || sidx >= q->spad_count)
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	/* Order earlier write-combined MW writes before the spad (SPEC §13). */
	wmb();
	spin_lock_irqsave(&q->peer_sel_lock, flags);
	qw(q, QNTB_REG_PEER_SEL, pidx);
	qw(q, QNTB_REG_PEER_SPAD + 4 * sidx, val);
	spin_unlock_irqrestore(&q->peer_sel_lock, flags);
	return 0;
}

/*
 * Message registers: msg_count inbound ones, and as many outbound ones, each
 * of which names its target (MSG_OUT[k].DST), so no PEER_SEL is involved.
 * MSG_STS has the inbound "full" bits at 0 and the outbound "not delivered"
 * bits at 16, as msg_inbits()/msg_outbits() say. A read of MSG_STS right
 * after peer_msg_write() sees whether the message was delivered (ntb_perf
 * relies on that): the device answers a BAR0 read only after the target
 * has stored or refused the message.
 */
static int qntb_msg_count(struct ntb_dev *ntb)
{
	return ntb_qdev(ntb)->msg_count;
}

static u64 qntb_msg_inbits(struct ntb_dev *ntb)
{
	return GENMASK_ULL(ntb_qdev(ntb)->msg_count - 1, 0);
}

static u64 qntb_msg_outbits(struct ntb_dev *ntb)
{
	return qntb_msg_inbits(ntb) << QNTB_MSG_STS_OUT_SHIFT;
}

static u64 qntb_msg_valid(struct ntb_dev *ntb)
{
	return qntb_msg_inbits(ntb) | qntb_msg_outbits(ntb);
}

static u64 qntb_msg_read_sts(struct ntb_dev *ntb)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u32 sts = READ_ONCE(q->dead) ? 0 : qr(q, QNTB_REG_MSG_STS);

	return sts == ~0U ? 0 : sts & qntb_msg_valid(ntb);
}

static int qntb_msg_clear_sts(struct ntb_dev *ntb, u64 sts_bits)
{
	struct qntb_dev *q = ntb_qdev(ntb);

	if (READ_ONCE(q->dead))
		return -ENODEV;
	/* Bits that do not exist count as clear, as on IDT. */
	qw(q, QNTB_REG_MSG_STS, sts_bits & qntb_msg_valid(ntb));
	return 0;
}

/* MSG_MASK: 1 = that status bit raises no message event. */
static int qntb_msg_update_mask(struct ntb_dev *ntb, u64 set, u64 clear)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	unsigned long flags;

	if ((set | clear) & ~qntb_msg_valid(ntb))
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	spin_lock_irqsave(&q->msg_lock, flags);
	q->msg_mask = (q->msg_mask | set) & ~clear;
	qw(q, QNTB_REG_MSG_MASK, q->msg_mask);
	spin_unlock_irqrestore(&q->msg_lock, flags);
	return 0;
}

static int qntb_msg_set_mask(struct ntb_dev *ntb, u64 mask_bits)
{
	return qntb_msg_update_mask(ntb, mask_bits, 0);
}

static int qntb_msg_clear_mask(struct ntb_dev *ntb, u64 mask_bits)
{
	return qntb_msg_update_mask(ntb, 0, mask_bits);
}

/*
 * DATA (low half) and SRC (high half) of inbound register midx. One 64-bit
 * read takes both from the same message. With two 32-bit reads they can come
 * from two: a sender's link going down empties its register, and another
 * peer's message may then be stored between the reads. The client has no way
 * to tell, as MSG_STS reads the same before and after.
 */
static u64 qntb_msg_in(struct qntb_dev *q, int midx)
{
	u32 base = QNTB_REG_MSG_IN_BASE + midx * QNTB_REG_MSG_STRIDE;
#ifdef CONFIG_64BIT
	return readq(q->regs + base);
#else
	u64 src = qr(q, base + QNTB_MSG_IN_SRC);

	return src << 32 | qr(q, base + QNTB_MSG_IN_DATA);
#endif
}

/*
 * SRC is the sender's pidx; before the first message it is all ones, and
 * the pidx reported is then 0, as IDT does for an unknown source, so that a
 * client indexing its peers by it stays in bounds.
 */
static u32 qntb_msg_read(struct ntb_dev *ntb, int *pidx, int midx)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u64 in;

	if (midx < 0 || midx >= q->msg_count)
		return ~0U;
	in = qntb_msg_in(q, midx);
	if (pidx)
		*pidx = qntb_pidx_valid(q, upper_32_bits(in)) ?
			upper_32_bits(in) : 0;
	return lower_32_bits(in);
}

/* Callers include hrtimer context (ntb_pingpong). */
static int qntb_peer_msg_write(struct ntb_dev *ntb, int pidx, int midx, u32 msg)
{
	struct qntb_dev *q = ntb_qdev(ntb);
	u32 base = QNTB_REG_MSG_OUT_BASE + midx * QNTB_REG_MSG_STRIDE;
	unsigned long flags;

	if (!qntb_pidx_valid(q, pidx) || midx < 0 || midx >= q->msg_count)
		return -EINVAL;
	if (READ_ONCE(q->dead))
		return -ENODEV;
	/* Order earlier write-combined MW writes before the message (SPEC §13). */
	wmb();
	spin_lock_irqsave(&q->msg_lock, flags);
	qw(q, base + QNTB_MSG_OUT_DST, pidx);
	qw(q, base + QNTB_MSG_OUT_DATA, msg);
	spin_unlock_irqrestore(&q->msg_lock, flags);
	/* The client checks MSG_STS for the outcome. */
	return 0;
}

static struct device *qntb_get_dma_dev(struct ntb_dev *ntb)
{
	return &ntb->pdev->dev;
}

static const struct ntb_dev_ops qntb_ops = {
	.link_is_up		= qntb_link_is_up,
	.link_enable		= qntb_link_enable,
	.link_disable		= qntb_link_disable,
	.mw_count		= qntb_mw_count,
	.mw_get_align		= qntb_mw_get_align,
	.mw_set_trans		= qntb_mw_set_trans,
	.mw_clear_trans		= qntb_mw_clear_trans,
	.peer_mw_count		= qntb_peer_mw_count,
	.peer_mw_get_addr	= qntb_peer_mw_get_addr,
	.db_valid_mask		= qntb_db_valid_mask,
	.db_vector_count	= qntb_db_vector_count,
	.db_vector_mask		= qntb_db_vector_mask,
	.db_read		= qntb_db_read,
	.db_clear		= qntb_db_clear,
	.db_set			= qntb_db_set,
	.db_read_mask		= qntb_db_read_mask,
	.db_set_mask		= qntb_db_set_mask,
	.db_clear_mask		= qntb_db_clear_mask,
	.peer_db_set		= qntb_peer_db_set,
	.spad_count		= qntb_spad_count,
	.spad_read		= qntb_spad_read,
	.spad_write		= qntb_spad_write,
	.peer_spad_read		= qntb_peer_spad_read,
	.peer_spad_write	= qntb_peer_spad_write,
	.get_dma_dev		= qntb_get_dma_dev,
};

/*
 * Fabric mode: port ops, per-peer link, local scratchpads, PEER_SEL for
 * peer scratchpads. Doorbells are one local register; PEER_DB_SET reaches
 * every peer whose link is up. A device with message registers gets
 * qntb_fabric_msg_ops: the same and the msg ops.
 */
#define QNTB_FABRIC_OPS					\
	.port_number		= qntb_port_number,		\
	.peer_port_count	= qntb_peer_port_count,		\
	.peer_port_number	= qntb_peer_port_number,	\
	.peer_port_idx		= qntb_peer_port_idx,		\
	.link_is_up		= qntb_fabric_link_is_up,	\
	.link_enable		= qntb_link_enable,		\
	.link_disable		= qntb_link_disable,		\
	.mw_count		= qntb_mw_count,		\
	.mw_get_align		= qntb_mw_get_align,		\
	.mw_set_trans		= qntb_mw_set_trans,		\
	.mw_clear_trans		= qntb_mw_clear_trans,		\
	.peer_mw_count		= qntb_peer_mw_count,		\
	.peer_mw_get_addr	= qntb_peer_mw_get_addr,	\
	.db_valid_mask		= qntb_db_valid_mask,		\
	.db_vector_count	= qntb_db_vector_count,		\
	.db_vector_mask		= qntb_db_vector_mask,		\
	.db_read		= qntb_db_read,			\
	.db_clear		= qntb_db_clear,		\
	.db_set			= qntb_db_set,			\
	.db_read_mask		= qntb_db_read_mask,		\
	.db_set_mask		= qntb_db_set_mask,		\
	.db_clear_mask		= qntb_db_clear_mask,		\
	.peer_db_set		= qntb_peer_db_set,		\
	.spad_count		= qntb_spad_count,		\
	.spad_read		= qntb_spad_read,		\
	.spad_write		= qntb_spad_write,		\
	.peer_spad_read		= qntb_fabric_peer_spad_read,	\
	.peer_spad_write	= qntb_fabric_peer_spad_write,	\
	.get_dma_dev		= qntb_get_dma_dev

static const struct ntb_dev_ops qntb_fabric_ops = {
	QNTB_FABRIC_OPS,
};

static const struct ntb_dev_ops qntb_fabric_msg_ops = {
	QNTB_FABRIC_OPS,
	.msg_count		= qntb_msg_count,
	.msg_inbits		= qntb_msg_inbits,
	.msg_outbits		= qntb_msg_outbits,
	.msg_read_sts		= qntb_msg_read_sts,
	.msg_clear_sts		= qntb_msg_clear_sts,
	.msg_set_mask		= qntb_msg_set_mask,
	.msg_clear_mask		= qntb_msg_clear_mask,
	.msg_read		= qntb_msg_read,
	.peer_msg_write		= qntb_peer_msg_write,
};

/* ---- interrupts ------------------------------------------------------ */

static void qntb_report_link(struct qntb_dev *q, u32 ev)
{
	/*
	 * LINK_UP and LINK_DOWN are sticky. If the link went down and came back
	 * before we got here, show the client the down first so it resets its
	 * state (SPEC §5.4, §10.2).
	 */
	if ((ev & QNTB_EVT_LINK_DOWN) &&
	    (qr(q, QNTB_REG_LINK_STATUS) & QNTB_LINK_UP)) {
		WRITE_ONCE(q->force_link_down, true);
		ntb_link_event(&q->ntb);
		WRITE_ONCE(q->force_link_down, false);
	}
	ntb_link_event(&q->ntb);
}

/*
 * Fabric mode: PEER_LINK_CHG (read after EVENT_STATUS was cleared, so a
 * later change raises a new event) names the peers whose link changed.
 * PEER[pidx].LINK_GEN starts at 0 with the link down and counts every
 * change, so an even value means down. If a peer's link went down since the
 * last event, report that peer down once before its current state, as
 * qntb_report_link() does for the single link; other peers are not touched.
 * The current state is read again by the clients, and may be up already.
 */
static void qntb_fabric_report_link(struct qntb_dev *q)
{
	u32 chg = qr(q, QNTB_REG_PEER_LINK_CHG);
	unsigned long down = 0;
	int i;

	if (chg == ~0U)
		chg = 0;
	chg &= GENMASK(q->peer_cnt - 1, 0);
	if (chg)
		qw(q, QNTB_REG_PEER_LINK_CHG, chg);
	for (i = 0; i < q->peer_cnt; i++) {
		u32 gen, old = q->peer_gen[i];

		if (!(chg & BIT(i)))
			continue;
		gen = qr(q, peer_reg(i, QNTB_PEER_LINK_GEN));
		if (gen == ~0U || gen == old)
			continue;
		if (gen - old >= 2 || !(gen & 1))
			down |= BIT(i);
		/*
		 * hardirq: a flapping peer must not flood the console, nor
		 * hide the lines of the other peers: a limit per peer
		 */
		if (__ratelimit(&q->link_rs[i]))
			dev_info(&q->ntb.pdev->dev, "peer %d (port %u): link %s\n",
				 i, q->peer_port[i], !(gen & 1) ? "down" :
				 gen - old >= 2 ? "down and up" : "up");
		q->peer_gen[i] = gen;
	}
	if (down) {
		WRITE_ONCE(q->force_down, down);
		ntb_link_event(&q->ntb);
		WRITE_ONCE(q->force_down, 0);
	}
	ntb_link_event(&q->ntb);
}

static irqreturn_t qntb_event_isr(int irq, void *data)
{
	struct qntb_dev *q = data;
	u32 ev = qr(q, QNTB_REG_EVENT_STATUS);

	if (!ev || ev == ~0U)
		return IRQ_NONE;
	ev &= q->fabric ? QNTB_EVT_ALL_FABRIC : QNTB_EVT_ALL;
	qw(q, QNTB_REG_EVENT_STATUS, ev);
	if ((ev & (QNTB_EVT_LINK_UP | QNTB_EVT_LINK_DOWN)) && q->fabric)
		qntb_fabric_report_link(q);
	else if (ev & (QNTB_EVT_LINK_UP | QNTB_EVT_LINK_DOWN))
		qntb_report_link(q, ev);
	if (ev & (QNTB_EVT_DMA_DONE | QNTB_EVT_DMA_ERR))
		qntb_dma_event(q);
	/* The client reads and clears MSG_STS itself. */
	if (ev & QNTB_EVT_MSG)
		ntb_msg_event(&q->ntb);
	return IRQ_HANDLED;
}

static irqreturn_t qntb_db_isr(int irq, void *data)
{
	struct qntb_vec *vec = data;

	/* Report only; the client clears and masks (SPEC §10.2). */
	ntb_db_event(&vec->q->ntb, vec->num);
	return IRQ_HANDLED;
}

static void qntb_free_irqs(struct qntb_dev *q, int ndb)
{
	struct pci_dev *pdev = q->ntb.pdev;

	while (--ndb >= 0)
		pci_free_irq(pdev, QNTB_VEC_DB_FIRST + ndb, &q->vec[ndb]);
	pci_free_irq(pdev, QNTB_VEC_EVENT, q);
	/* Vectors themselves are released by the managed PCI device. */
}

static int qntb_setup_irqs(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;
	int nvec = 1 + q->db_vec_count + q->msix_spare;
	int i, ret;

	ret = pci_alloc_irq_vectors(pdev, nvec, nvec, PCI_IRQ_MSIX);
	if (ret < 0) {
		dev_err(&pdev->dev, "need exactly %d MSI-X vectors: %d\n", nvec, ret);
		return ret;
	}
	ret = pci_request_irq(pdev, QNTB_VEC_EVENT, qntb_event_isr, NULL, q,
			      "%s-event", pci_name(pdev));
	if (ret)
		return ret;
	for (i = 0; i < q->db_vec_count; i++) {
		q->vec[i].q = q;
		q->vec[i].num = i;
		ret = pci_request_irq(pdev, QNTB_VEC_DB_FIRST + i, qntb_db_isr, NULL,
				      &q->vec[i], "%s-db%d", pci_name(pdev), i);
		if (ret) {
			qntb_free_irqs(q, i);
			return ret;
		}
	}
	/* Spare vectors stay without a handler for ntb_msi (SPEC §10.2). */
	return 0;
}

/* ---- probe / remove -------------------------------------------------- */

static void qntb_mask_all(struct qntb_dev *q)
{
	qw(q, QNTB_REG_EVENT_MASK,
	   q->fabric ? QNTB_EVT_ALL_FABRIC : QNTB_EVT_ALL);
	qw64_db(q, QNTB_REG_DB_MASK_SET, q->db_valid);
}

/* Link down and every inbound window closed (fabric: every peer's slots) */
static void qntb_stop(struct qntb_dev *q)
{
	int peers = q->fabric ? q->peer_cnt : 1;
	int pidx, i;

	qw(q, QNTB_REG_LINK_CTRL, 0);
	for (pidx = 0; pidx < peers; pidx++)
		for (i = 0; i < q->mw_count; i++)
			qw(q, slot_reg(q, pidx, i, QNTB_MW_XLAT_CTRL), 0);
	qntb_barrier(q);
}

/*
 * Fabric mode: own port and the peers' ports. The peers are the other ports
 * in ascending order. MW_COUNT reads 0: the windows are in OUT_MW/IN_MW.
 */
static int qntb_read_fabric_config(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;
	u32 ports, port;
	int i;

	q->port = qr(q, QNTB_REG_PORT);
	ports = qr(q, QNTB_REG_PORTS);
	q->peer_cnt = qr(q, QNTB_REG_PEER_COUNT);
	if (!(q->features & QNTB_FEAT_FABRIC) || q->mw_count ||
	    ports < 2 || ports > QNTB_MAX_PEERS + 1 || q->port >= ports ||
	    q->peer_cnt != ports - 1) {
		dev_err(&pdev->dev, "bad fabric configuration (port %u of %u, %u peers)\n",
			q->port, ports, q->peer_cnt);
		return -ENODEV;
	}
	/* One doorbell bit per port at least (contiguous mask, checked above) */
	if (hweight64(q->db_valid) < ports) {
		dev_err(&pdev->dev, "%u doorbells for %u ports\n",
			(unsigned int)hweight64(q->db_valid), ports);
		return -ENODEV;
	}
	for (i = 0; i < q->peer_cnt; i++) {
		port = qr(q, peer_reg(i, QNTB_PEER_PORT));
		if (port != (i < q->port ? i : i + 1)) {
			dev_err(&pdev->dev, "bad port %u for peer %d\n", port, i);
			return -ENODEV;
		}
		q->peer_port[i] = port;
		ratelimit_state_init(&q->link_rs[i], DEFAULT_RATELIMIT_INTERVAL,
				     DEFAULT_RATELIMIT_BURST);
		q->peer_gen[i] = qr(q, peer_reg(i, QNTB_PEER_LINK_GEN));
	}
	/* Message registers: none (msg=off) or QNTB_MSG_REGS, reset masked */
	if (q->features & QNTB_FEAT_MSG) {
		u32 n = qr(q, QNTB_REG_MSG_COUNT);

		q->msg_mask = qr(q, QNTB_REG_MSG_MASK);
		if (!n || n > QNTB_MSG_REGS ||
		    q->msg_mask != (GENMASK(n - 1, 0) |
				    GENMASK(n - 1, 0) << QNTB_MSG_STS_OUT_SHIFT)) {
			dev_err(&pdev->dev, "bad message registers (%u, mask %#x)\n",
				n, q->msg_mask);
			return -ENODEV;
		}
		q->msg_count = n;
		q->ntb.ops = &qntb_fabric_msg_ops;
	}
	return 0;
}

static u64 qr_u64(struct qntb_dev *q, u32 off)
{
	return qr(q, off) | ((u64)qr(q, off + 4) << 32);
}

/* Size and alignment of inbound slot (pidx, widx) */
static int qntb_read_slot(struct qntb_dev *q, int pidx, int widx,
			  struct qntb_mw *m)
{
	struct pci_dev *pdev = q->ntb.pdev;

	m->size = qr_u64(q, slot_reg(q, pidx, widx, QNTB_MW_SIZE));
	m->addr_align = qr(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_ALIGN));
	m->size_align = qr(q, slot_reg(q, pidx, widx, QNTB_MW_XLAT_SIZE_ALIGN));
	if (!m->size || !is_power_of_2(m->addr_align) || m->addr_align < SZ_4K ||
	    !is_power_of_2(m->size_align) || m->size_align < SZ_4K ||
	    m->addr_align > m->size || m->size_align > m->size) {
		dev_err(&pdev->dev, "bad peer %d MW%d (size %#llx, alignment %#x, %#x)\n",
			pidx, widx, (u64)m->size, m->addr_align, m->size_align);
		return -ENODEV;
	}
	return 0;
}

/* Two-node mode: MW[i] is outbound window i and inbound window i. */
static int qntb_read_two_node_mws(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;
	int i;

	for (i = 0; i < q->mw_count; i++) {
		u32 bar = qr(q, mw_reg(i, QNTB_MW_BAR));

		if (qntb_read_slot(q, 0, i, &q->in[i]))
			return -ENODEV;
		if (bar != QNTB_BAR_MW0 + 2 * i ||
		    !(pci_resource_flags(pdev, bar) & IORESOURCE_MEM) ||
		    q->in[i].size > pci_resource_len(pdev, bar)) {
			dev_err(&pdev->dev, "bad MW%d (bar %u, size %#llx)\n",
				i, bar, (u64)q->in[i].size);
			return -ENODEV;
		}
		q->mw[i] = q->in[i];
		q->mw[i].bar = bar;
		q->mw[i].base = pci_resource_start(pdev, bar);
		/* Clients ioremap the window themselves; just claim it. */
		if (pcim_request_region(pdev, bar, DRV_NAME))
			return -EBUSY;
	}
	return 0;
}

/*
 * Fabric mode: K = 2 (ports - 1) outbound windows, each reaching one peer
 * (OUT_MW), and K inbound slots per peer (IN_MW), the same for every peer.
 */
static int qntb_read_fabric_mws(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;
	struct qntb_mw m;
	int o, pidx;
	u32 k;

	k = qr(q, QNTB_REG_OUT_MW_COUNT);
	if (k != 2 * q->peer_cnt || k > QNTB_MAX_OUT ||
	    qr(q, QNTB_REG_IN_MW_PER_PEER) != k) {
		dev_err(&pdev->dev, "bad window count %u for %u peers\n", k,
			q->peer_cnt);
		return -ENODEV;
	}
	q->mw_count = k;
	for (o = 0; o < k; o++) {
		u32 base = QNTB_REG_OUT_MW_BASE + o * QNTB_REG_OUT_MW_STRIDE;
		u32 bar = qr(q, base + QNTB_OUT_MW_BAR);
		u32 target = qr(q, base + QNTB_OUT_MW_TARGET);
		u64 off = qr_u64(q, base + QNTB_OUT_MW_OFFSET);
		u64 size = qr_u64(q, base + QNTB_OUT_MW_SIZE);
		u32 pidx = target & QNTB_OUT_MW_TARGET_PIDX;

		if ((bar != QNTB_BAR_MW0 && bar != QNTB_BAR_MW1) ||
		    !(pci_resource_flags(pdev, bar) & IORESOURCE_MEM) ||
		    pidx >= q->peer_cnt ||
		    (target >> QNTB_OUT_MW_TARGET_WIN_SHIFT) != o || !size ||
		    size > pci_resource_len(pdev, bar) ||
		    off > pci_resource_len(pdev, bar) - size) {
			dev_err(&pdev->dev, "bad outbound MW%d (bar %u, target %#x, offset %#llx, size %#llx)\n",
				o, bar, target, off, size);
			return -ENODEV;
		}
		q->mw[o].bar = bar;
		q->mw[o].size = size;
		q->mw[o].base = pci_resource_start(pdev, bar) + off;
	}
	for (pidx = 0; pidx < q->peer_cnt; pidx++) {
		for (o = 0; o < k; o++) {
			if (qntb_read_slot(q, pidx, o, pidx ? &m : &q->in[o]))
				return -ENODEV;
			if (pidx && (m.size != q->in[o].size ||
				     m.addr_align != q->in[o].addr_align ||
				     m.size_align != q->in[o].size_align)) {
				dev_err(&pdev->dev, "peer %d MW%d differs from peer 0\n",
					pidx, o);
				return -ENODEV;
			}
		}
	}
	/* Clients ioremap the windows themselves; just claim the BARs. */
	if (pcim_request_region(pdev, QNTB_BAR_MW0, DRV_NAME) ||
	    pcim_request_region(pdev, QNTB_BAR_MW1, DRV_NAME))
		return -EBUSY;
	return 0;
}

static int qntb_read_config(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;

	q->features = qr(q, QNTB_REG_FEATURES);
	q->spad_count = qr(q, QNTB_REG_SPAD_COUNT);
	q->mw_count = qr(q, QNTB_REG_MW_COUNT);
	q->db_vec_count = qr(q, QNTB_REG_DB_VEC_COUNT);
	q->msix_spare = (q->features & QNTB_FEAT_MSI_FWD) ?
			qr(q, QNTB_REG_MSIX_SPARE) : 0;
	q->db_hi = true;
	q->db_valid = qr64(q, QNTB_REG_DB_VALID);
	q->db_hi = upper_32_bits(q->db_valid) != 0;

	if (q->spad_count > QNTB_MAX_SPADS || (!q->mw_count && !q->fabric) ||
	    q->mw_count > QNTB_MAX_MWS || !q->db_vec_count ||
	    q->db_vec_count > QNTB_MAX_DBVEC || !q->db_valid ||
	    q->msix_spare > QNTB_MSIX_MAX_VECTORS ||
	    1 + q->db_vec_count + q->msix_spare > QNTB_MSIX_MAX_VECTORS ||
	    (q->db_valid & (q->db_valid + 1)) ||	/* contiguous low mask */
	    (q->features & (QNTB_FEAT_SPAD | QNTB_FEAT_PEER_SPAD_READ)) !=
	    (QNTB_FEAT_SPAD | QNTB_FEAT_PEER_SPAD_READ)) {
		dev_err(&pdev->dev, "bad device configuration\n");
		return -ENODEV;
	}
	if (q->fabric)
		return qntb_read_fabric_config(q) ?: qntb_read_fabric_mws(q);
	return qntb_read_two_node_mws(q);
}

static int qntb_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct qntb_dev *q;
	u32 magic, ver;
	int ret;

	q = devm_kzalloc(&pdev->dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->ntb.pdev = pdev;
	q->fabric = id->device == QNTB_PCI_DEVICE_ID_FABRIC;
	if (q->fabric) {
		q->ntb.topo = NTB_TOPO_SWITCH;
		q->ntb.ops = &qntb_fabric_ops;
	} else {
		q->ntb.topo = NTB_TOPO_NONE;	/* single peer, like ntb_hw_epf */
		q->ntb.ops = &qntb_ops;
	}
	spin_lock_init(&q->peer_sel_lock);
	spin_lock_init(&q->msg_lock);
	INIT_WORK(&q->dead_work, qntb_dead_work);

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;
	if (pci_resource_len(pdev, QNTB_BAR_CTRL) < QNTB_BAR0_SIZE)
		return -ENODEV;
	q->regs = pcim_iomap_region(pdev, QNTB_BAR_CTRL, DRV_NAME);
	if (IS_ERR(q->regs))
		return PTR_ERR(q->regs);

	magic = qr(q, QNTB_REG_MAGIC);
	ver = qr(q, QNTB_REG_VERSION);
	if (magic != QNTB_MAGIC || (ver >> 16) != (QNTB_VERSION >> 16) ||
	    (q->fabric && ver < QNTB_VERSION_FABRIC)) {
		dev_err(&pdev->dev, "unsupported device (magic %#x, version %#x)\n",
			magic, ver);
		return -ENODEV;
	}

	/* Start from a clean BAR0 state with the link disabled (SPEC §10.4). */
	qw(q, QNTB_REG_RESET, QNTB_RESET_KEY);
	ret = qntb_barrier(q);
	if (ret)
		return ret;
	ret = qntb_read_config(q);
	if (ret)
		return ret;

	qntb_mask_all(q);
	pci_set_master(pdev);
	ret = qntb_setup_irqs(q);
	if (ret)
		goto err_stop;

	/* DMA channels must exist before NTB clients probe and ask for them. */
	ret = qntb_dma_init(q);
	if (ret)
		goto err_irqs;

	pci_set_drvdata(pdev, q);
	ret = ntb_register_device(&q->ntb);
	if (ret)
		goto err_dma;

	/*
	 * Unmask link events only now that the ntb_dev is registered. Events
	 * raised while MSI-X was off are not resent (SPEC §5.5), so report the
	 * current link state once explicitly.
	 */
	qw(q, QNTB_REG_EVENT_MASK, q->dma_registered ? 0 :
	   QNTB_EVT_DMA_DONE | QNTB_EVT_DMA_ERR);
	ntb_link_event(&q->ntb);

	if (q->fabric)
		dev_info(&pdev->dev,
			 "qntb %u.%u fabric port %u of %u: %u MW, %u spads, %u doorbells, %u db vectors\n",
			 ver >> 16, ver & 0xffff, q->port, q->peer_cnt + 1,
			 q->mw_count, q->spad_count,
			 (unsigned int)hweight64(q->db_valid), q->db_vec_count);
	else
		dev_info(&pdev->dev,
			 "qntb %u.%u side %c: %u MW, %u spads, %u doorbells, %u db vectors\n",
			 ver >> 16, ver & 0xffff,
			 (qr(q, QNTB_REG_LINK_STATUS) & QNTB_LINK_SIDE) ? 'B' : 'A',
			 q->mw_count, q->spad_count, (unsigned int)hweight64(q->db_valid),
			 q->db_vec_count);
	return 0;

err_dma:
	qntb_dma_remove(q);
err_irqs:
	qntb_mask_all(q);
	qntb_free_irqs(q, q->db_vec_count);
	qntb_dma_kill(q);
err_stop:
	qntb_stop(q);
	pci_clear_master(pdev);
	return ret;
}

static void qntb_remove(struct pci_dev *pdev)
{
	struct qntb_dev *q = pci_get_drvdata(pdev);

	cancel_work_sync(&q->dead_work);
	ntb_unregister_device(&q->ntb);
	qntb_dma_remove(q);	/* clients have released their channels */
	/* No interrupts past this point: mask, flush, then free handlers. */
	qntb_mask_all(q);
	qntb_barrier(q);
	qntb_free_irqs(q, q->db_vec_count);
	qntb_dma_kill(q);	/* no ISR can schedule a tasklet now */
	qntb_stop(q);
	/*
	 * Fabric: doorbell bits of other ports stay set while masked. Clear them
	 * last, once the link is disabled: peers stop ringing a port whose link
	 * is down, and the next probe's reset clears them anyway.
	 */
	if (q->fabric) {
		qw64_db(q, QNTB_REG_DB_STATUS, q->db_valid);
		qntb_barrier(q);
	}
	cancel_work_sync(&q->dead_work);
	pci_clear_master(pdev);
}

static void qntb_shutdown(struct pci_dev *pdev)
{
	struct qntb_dev *q = pci_get_drvdata(pdev);

	/* Close all windows before kexec or power-off (SPEC §8). */
	qw(q, QNTB_REG_RESET, QNTB_RESET_KEY);
	qntb_barrier(q);
	pci_clear_master(pdev);
}

static const struct pci_device_id qntb_pci_ids[] = {
	{ PCI_DEVICE(QNTB_PCI_VENDOR_ID, QNTB_PCI_DEVICE_ID) },
	{ PCI_DEVICE(QNTB_PCI_VENDOR_ID, QNTB_PCI_DEVICE_ID_FABRIC) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, qntb_pci_ids);

static struct pci_driver qntb_pci_driver = {
	.name		= DRV_NAME,
	.id_table	= qntb_pci_ids,
	.probe		= qntb_probe,
	.remove		= qntb_remove,
	.shutdown	= qntb_shutdown,
};
module_pci_driver(qntb_pci_driver);

MODULE_DESCRIPTION("NTB hardware driver for the qntb virtual NTB device");
MODULE_LICENSE("GPL");
