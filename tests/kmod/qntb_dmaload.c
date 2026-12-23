// SPDX-License-Identifier: GPL-2.0-only
/*
 * qntb_dmaload: load on the DMA channels of a fabric device, checks that need
 * the registers of a channel rather than the dmaengine API.
 *
 * The module drives channels directly (SPEC §9), beside ntb_hw_qntb, which
 * stays bound and leaves channels alone that no dmaengine client holds. It
 * never sets the IRQ flag and watches the status word of its descriptors in
 * memory. So a running copy needs no BAR0 read, which would wait for a
 * stalled peer (SPEC §4), and the times below are those of the DMA engine.
 *
 * /sys/kernel/debug/qntb_dmaload/
 *   cmd   one command per write:
 *     start <ch> <o> <off> <len> <count>
 *           on channel ch, in a thread: copy a new pattern to offset off of
 *           outbound window o, copy it back, compare; count times, 0: until
 *           stopped. It ends at the first error
 *     stop <ch>      stop it, reset the channel
 *     hold, release  channels that start in between queue their first copy
 *                    at release, all in the same moment
 *     mark           forget the longest gaps
 *     reads <ms>     BAR0 reads for that long, one after the other
 *     abort <ch> <o> <off> <len> <n> [<read>]
 *           stop or reset the channel in the middle of a copy from the
 *           window. After a BAR0 read nothing may be written any more (read
 *           0: MAGIC, 1: PEER_SPAD of peer 0, 2: PEER_SPAD after an invalid
 *           PEER_SEL, which is ignored: the peer selected before, fabric mode
 *           only, 3: 8 bits, an invalid access); and without one, what the
 *           channel does next must come after the abandoned copy. Until n
 *           copies were cut off (those that end before the stop do not count),
 *           at most MAX_TRIES * n rounds. len is one chunk: a late one is seen
 *           in its last 4 KiB
 *     bme <o> <off> <len> <n>
 *           all channels copy from window o, channel c at off + c * len;
 *           clear BME in the middle: nothing may be written after that.
 *           Until n copies were cut off, as for abort
 *     fill <ch> <o> <off> <len>
 *           put 0x5a into that part of outbound window o, with channel ch
 *     flood <ch> <o> <off> <len>
 *           on channel ch, in a thread: copy from outbound window o to the
 *           same buffer, FLOOD copies queued all the time, until stopped. It
 *           ends at the first error
 *     paint          fill the first and the last 4 KiB of every buffer that a
 *                    flood copies to with 0xee
 *     check          count the buffers that changed since
 *     eject <ms> <quiet> [<hammer>]
 *                    wait that long for the attention button of the device's
 *                    slot (QMP device_del pushes it), then power the slot off
 *                    with the channels running: the device goes away during
 *                    that config write. What changes in the buffers in the
 *                    200 ms after it is late. quiet = 1: the floods queue no
 *                    more copies from just before that write on, so that no
 *                    other CPU accesses a register of the device during it;
 *                    the copies queued so far are in progress. hammer: every
 *                    other CPU accesses the device without a pause, from
 *                    before that write to 200 ms after it: bar0r, bar0w, mwr,
 *                    mww (the first low window), msixr, msixw (the table)
 *     fnreset <reg|bus> <o> <off> <len> <n>
 *           as bme, but with a function reset: through the RESET register and
 *           a BAR0 read, or a secondary bus reset of the port above. Each
 *           round enables the link again and waits until a copy works. Until
 *           n copies were cut off, at most FNR_MS: a round in which a channel
 *           was through before the reset doubles the copies queued per channel
 *           (queue in stat), up to NDESC. The driver knows nothing of it: load
 *           it again afterwards
 *     read1 <mask> [<peers> <size> <pidx>]
 *                    a posted write for every peer (or those in the mask
 *                    peers), stop the channels in mask, then one BAR0 read:
 *                    MAGIC, or PEER_SPAD of peer pidx with 4 or 8 bytes; the
 *                    times of both
 *   stat  "now <ms>", a line per started channel:
 *         "ch <c> o <o> <state> rounds <n> bad <n> gap <us> at <ms> err <code>
 *          end <ms> waited <ms>"
 *         (state: run, done, error, stuck; gap: the longest time between two
 *         finished descriptors, and when it ended; waited: from the last
 *         finished descriptor to the error) and the results of reads, abort
 *         and bme. Times are in ms of CLOCK_MONOTONIC
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cpu.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "qntb_hw.h"

static char *dev = "0000:00:04.0";
module_param(dev, charp, 0444);
MODULE_PARM_DESC(dev, "PCI name of the qntb device");

#define NCH		8
#define NDESC		256
#define F_SRC_MW	BIT(1)
#define F_DST_MW	BIT(2)
#define SMALL		SZ_4K
#define STUCK_MS	20000
#define MAX_TRIES	40
#define FNR_QUEUE	16	/* fnreset: copies queued per channel at first */
#define FNR_MS		90000	/* fnreset: longest run */
#define FLOOD		8
#define PEER_SPAD_MAX	16
#define NR_HAMMERS	3

struct hw_desc {
	__le64 src;
	__le64 dst;
	__le32 len;
	__le16 flags;
	u8 src_mw;
	u8 dst_mw;
	__le32 status;
	__le32 rsvd;
} __packed;

struct buf {
	u8 *va;
	dma_addr_t dma;
	size_t len;
};

struct chan {
	int c;
	struct buf ring, src, dst;
	u32 head;
	/* the thread of start */
	struct task_struct *task;
	u32 o, len, count;
	u64 off;
	const char *state;
	u32 rounds, bad, err;
	s64 last_us, gap_us, gap_at_ms, end_ms, waited_ms;
	bool flood;
};

static struct pci_dev *pdev;
static void __iomem *regs;
static struct dentry *dir;
static struct chan chans[NCH];
static u32 nch, npeers;
static DEFINE_MUTEX(cmd_lock);

/* results of reads, abort and bme */
static u32 reads_n, reads_slow;
static s64 reads_worst_ms;
static struct { u32 n, cut, late, order, fail; } ab, bme, fnr;
static u32 fnr_queue;
static struct { u32 abp, busy, left, late, gone, hammers; s64 us; } ej;
static struct { u32 n; s64 wr_ms, rd_ms; } rd1;
static u32 changed;
static bool hush;			/* floods: no more doorbell writes */
static bool held;			/* start: no first copy yet */

static u32 rd(u32 off) { return ioread32(regs + off); }
static void wr(u32 off, u32 v) { iowrite32(v, regs + off); }
static u32 cr(struct chan *c, u32 f)
{
	return rd(QNTB_REG_DMA_BASE + c->c * QNTB_REG_DMA_STRIDE + f);
}

static void cw(struct chan *c, u32 f, u32 v)
{
	wr(QNTB_REG_DMA_BASE + c->c * QNTB_REG_DMA_STRIDE + f, v);
}

static void barrier_rd(void) { rd(QNTB_REG_MAGIC); }

/* The barrier of abort: any BAR0 read must do (SPEC §4) */
static void barrier_by(u32 how)
{
	switch (how) {
	case 1:
	case 2:
		wr(QNTB_REG_PEER_SEL, how == 1 ? 0 : ~0U);
		rd(QNTB_REG_PEER_SPAD);
		break;
	case 3:
		ioread8(regs + QNTB_REG_MAGIC);
		break;
	default:
		barrier_rd();
	}
}

static s64 now_us(void) { return ktime_to_us(ktime_get()); }
static s64 now_ms(void) { return ktime_to_ms(ktime_get()); }

static int buf_alloc(struct buf *b, size_t len)
{
	b->len = len;
	b->va = dma_alloc_coherent(&pdev->dev, len, &b->dma, GFP_KERNEL);
	return b->va ? 0 : -ENOMEM;
}

static void buf_free(struct buf *b)
{
	if (b->va)
		dma_free_coherent(&pdev->dev, b->len, b->va, b->dma);
	b->va = NULL;
}

static void chan_free(struct chan *c)
{
	buf_free(&c->ring);
	buf_free(&c->src);
	buf_free(&c->dst);
}

static int chan_alloc(struct chan *c, size_t src, size_t dst)
{
	if (buf_alloc(&c->ring, NDESC * sizeof(struct hw_desc)) ||
	    buf_alloc(&c->src, src) || buf_alloc(&c->dst, dst)) {
		chan_free(c);
		return -ENOMEM;
	}
	return 0;
}

/* Only posted writes: what was in progress is abandoned, not waited for. */
static void chan_start(struct chan *c)
{
	cw(c, QNTB_DMA_CTRL, 2);		/* RESET */
	cw(c, QNTB_DMA_RING_BASE, lower_32_bits(c->ring.dma));
	cw(c, QNTB_DMA_RING_BASE + 4, upper_32_bits(c->ring.dma));
	cw(c, QNTB_DMA_RING_SIZE, NDESC);
	cw(c, QNTB_DMA_CTRL, 1);		/* ENABLE */
	c->head = 0;
}

/* Queue a descriptor; the device sees it once ring_head() is called. */
static struct hw_desc *put(struct chan *c, u64 src, u64 dst, u32 len,
			   u16 flags, u8 mw)
{
	struct hw_desc *h = (struct hw_desc *)c->ring.va + c->head % NDESC;

	h->src = cpu_to_le64(src);
	h->dst = cpu_to_le64(dst);
	h->len = cpu_to_le32(len);
	h->flags = cpu_to_le16(flags);
	h->src_mw = flags & F_SRC_MW ? mw : 0;
	h->dst_mw = flags & F_DST_MW ? mw : 0;
	h->rsvd = 0;
	WRITE_ONCE(h->status, 0);
	c->head++;
	return h;
}

static void ring_head(struct chan *c)
{
	wmb();		/* the descriptors before HEAD */
	cw(c, QNTB_DMA_HEAD, c->head);
}

static struct hw_desc *post(struct chan *c, u64 src, u64 dst, u32 len,
			    u16 flags, u8 mw)
{
	struct hw_desc *h = put(c, src, dst, len, flags, mw);

	ring_head(c);
	return h;
}

static u32 status(struct hw_desc *h)
{
	return le32_to_cpu(READ_ONCE(h->status));
}

/* 1: done, 2: error, 0: neither after @ms */
static u32 wait_desc(struct hw_desc *h, unsigned int ms)
{
	s64 end = now_ms() + ms;
	u32 st;

	while (!(st = status(h)) && now_ms() < end)
		usleep_range(20, 50);
	rmb();		/* the data after the status */
	return st;
}

/* ---- start: copy, copy back, compare ------------------------------------- */

static void finished_one(struct chan *c)
{
	s64 t = now_us(), gap = t - c->last_us;

	if (gap > c->gap_us) {
		c->gap_us = gap;
		c->gap_at_ms = div_s64(t, 1000);
	}
	c->last_us = t;
}

static const char *one_round(struct chan *c, u32 seq)
{
	u64 *src = (u64 *)c->src.va, *dst = (u64 *)c->dst.va;
	u32 words = c->len / sizeof(u64), i;
	struct hw_desc *h[2];

	for (i = 0; i < words; i++)
		src[i] = ((u64)(c->c + 1) << 56) | ((u64)seq << 24) | i;
	memset(dst, 0, c->len);
	h[0] = post(c, c->src.dma, c->off, c->len, F_DST_MW, c->o);
	h[1] = post(c, c->off, c->dst.dma, c->len, F_SRC_MW, c->o);
	for (i = 0; i < 2; i++) {
		u32 st;
		s64 t0 = now_ms();

		while (!(st = wait_desc(h[i], 100))) {
			if (kthread_should_stop())
				return "done";
			if (now_ms() - t0 > STUCK_MS)
				return "stuck";
		}
		if (st != 1)
			return "error";
		finished_one(c);
	}
	for (i = 0; i < words; i++) {
		if (dst[i] != src[i]) {
			if (!c->bad++)
				pr_info("ch %d round %u: word %u is %#llx, want %#llx\n",
					c->c, seq, i, dst[i], src[i]);
			break;
		}
	}
	c->rounds++;
	return NULL;
}

static int load_thread(void *data)
{
	struct chan *c = data;
	const char *end = NULL;
	u32 seq = 0;

	if (READ_ONCE(held)) {
		while (READ_ONCE(held) && !kthread_should_stop())
			usleep_range(10, 20);
		c->last_us = now_us();
	}
	while (!end && !kthread_should_stop()) {
		end = one_round(c, ++seq & 0xffff);
		if (!end && c->count && seq == c->count)
			end = "done";
	}
	c->end_ms = now_ms();
	c->waited_ms = c->end_ms - div_s64(c->last_us, 1000);
	if (end && !strcmp(end, "error"))
		c->err = cr(c, QNTB_DMA_ERR_INFO);	/* the time is taken */
	/* the results before the state, for stat_show */
	smp_store_release(&c->state, end ?: "done");
	while (!kthread_should_stop())
		msleep(20);
	return 0;
}

static int flood_thread(void *data)
{
	struct chan *c = data;
	struct hw_desc *h[FLOOD];
	const char *end = NULL;
	u32 i, st;

	for (i = 0; i < FLOOD; i++)
		h[i] = post(c, c->off, c->dst.dma, c->len, F_SRC_MW, c->o);
	for (i = 0; !end; i = (i + 1) % FLOOD) {
		while (!(st = wait_desc(h[i], 100)) && !kthread_should_stop())
			;
		if (st != 1) {
			end = st ? "error" : "done";
			break;
		}
		finished_one(c);
		c->rounds++;
		while (READ_ONCE(hush) && !kthread_should_stop())
			msleep(20);
		h[i] = post(c, c->off, c->dst.dma, c->len, F_SRC_MW, c->o);
	}
	c->end_ms = now_ms();
	c->waited_ms = c->end_ms - div_s64(c->last_us, 1000);
	if (!strcmp(end, "error"))
		c->err = cr(c, QNTB_DMA_ERR_INFO);
	/* the results before the state, for stat_show */
	smp_store_release(&c->state, end);
	while (!kthread_should_stop())
		msleep(20);
	return 0;
}

static int load_stop(struct chan *c)
{
	if (!c->task)
		return 0;
	kthread_stop(c->task);
	c->task = NULL;
	cw(c, QNTB_DMA_CTRL, 2);
	if (rd(QNTB_REG_MAGIC) != QNTB_MAGIC) {
		pr_info("ch %d: no barrier, buffers leaked\n", c->c);
		memset(&c->ring, 0, sizeof(c->ring));
		memset(&c->src, 0, sizeof(c->src));
		memset(&c->dst, 0, sizeof(c->dst));
		return -EIO;
	}
	chan_free(c);
	return 0;
}

static int load_start(struct chan *c, u32 o, u64 off, u32 len, u32 count,
		      bool flood)
{
	int ret = load_stop(c);

	if (ret)
		return ret;
	ret = chan_alloc(c, len, len);
	if (ret)
		return ret;
	c->o = o;
	c->off = off;
	c->len = len;
	c->count = count;
	c->rounds = 0;
	c->bad = 0;
	c->err = 0;
	c->gap_us = 0;
	c->gap_at_ms = 0;
	c->end_ms = 0;
	c->waited_ms = 0;
	c->last_us = now_us();
	c->flood = flood;
	c->state = "run";
	chan_start(c);
	c->task = kthread_run(flood ? flood_thread : load_thread, c,
			      "dmaload%d", c->c);
	if (IS_ERR(c->task)) {
		ret = PTR_ERR(c->task);
		c->task = NULL;
		chan_free(c);
	}
	return ret;
}

/* ---- abort, bme ---------------------------------------------------------- */

/* us a whole copy from the window takes; 0: it failed */
static u32 copy_us(struct chan *c, u32 o, u64 off, u32 len)
{
	s64 t0;
	struct hw_desc *h;
	int i;

	for (i = 0; i < 3; i++) {
		chan_start(c);
		t0 = now_us();
		h = post(c, off, c->dst.dma, len, F_SRC_MW, o);
		while (!status(h) && now_us() - t0 < 5 * USEC_PER_SEC)
			cpu_relax();
		if (status(h) != 1)
			return 0;
	}
	return max_t(s64, now_us() - t0, 2);
}

/*
 * The next range for the random delay before the stop: longer if the last
 * stop cut the copy off, shorter if it came too late.
 */
static u32 next_us(u32 us, bool cut)
{
	return cut ? min(us + us / 8 + 1, 20000U) : max(us - us / 8, 2U);
}

/* Puts 0x5a into the window, so that copies from it can be recognized. */
static bool fill_window(struct chan *c, u32 o, u64 off, u32 len)
{
	struct hw_desc *h;

	memset(c->src.va, 0x5a, len);
	chan_start(c);
	h = post(c, c->src.dma, off, len, F_DST_MW, o);
	return wait_desc(h, 5000) == 1;
}

static int do_abort(struct chan *c, u32 o, u64 off, u32 len, u32 n, u32 how)
{
	struct hw_desc *h;
	u32 us, late_us, i;
	bool cut;
	u8 *tail;

	memset(&ab, 0, sizeof(ab));
	if (load_stop(c) || len < 2 * SMALL || chan_alloc(c, len, len))
		return -EINVAL;
	tail = c->dst.va + len - SMALL;
	us = fill_window(c, o, off, len) ? copy_us(c, o, off, len) : 0;
	if (!us) {
		ab.fail++;
		goto out;
	}
	late_us = max(us, 200U);	/* a chunk left running ends by then */
	memset(c->src.va, 0x77, SMALL);
	for (i = 0; i < MAX_TRIES * n && ab.cut < n; i++) {
		/* stopped, and a BAR0 read: nothing is written any more */
		memset(c->dst.va, 0, len);
		chan_start(c);
		h = post(c, off, c->dst.dma, len, F_SRC_MW, o);
		udelay(get_random_u32_below(us));
		cw(c, QNTB_DMA_CTRL, i & 1 ? 2 : 0);
		barrier_by(how);
		cut = !status(h);
		ab.cut += cut;
		memset(tail, 0xee, SMALL);
		usleep_range(late_us, late_us + 100);
		ab.late += !!memchr_inv(tail, 0xee, SMALL);

		/* stopped, no read: the next descriptor comes after the old chunk */
		chan_start(c);
		h = post(c, off, c->dst.dma, len, F_SRC_MW, o);
		udelay(get_random_u32_below(us));
		cw(c, QNTB_DMA_CTRL, i & 1 ? 2 : 0);
		chan_start(c);
		h = post(c, c->src.dma, c->dst.dma + len - SMALL, SMALL, 0, 0);
		if (wait_desc(h, 5000) != 1) {
			ab.fail++;
			break;
		}
		usleep_range(late_us, late_us + 100);
		ab.order += !!memchr_inv(tail, 0x77, SMALL);
		ab.n++;
		us = next_us(us, cut);
		cond_resched();
	}
out:
	cw(c, QNTB_DMA_CTRL, 2);
	barrier_rd();
	chan_free(c);
	return 0;
}

static int do_bme(u32 o, u64 off, u32 len, u32 n)
{
	struct hw_desc *h[NCH];
	u32 us = 0, i, k, cut, mask;
	int ret = 0;

	memset(&bme, 0, sizeof(bme));
	for (k = 0; k < nch; k++) {
		if (!ret)
			ret = load_stop(&chans[k]);
		if (!ret)
			ret = chan_alloc(&chans[k], len, len);
	}
	if (ret || len < SMALL) {
		ret = ret ?: -EINVAL;
		goto out;
	}
	for (k = 0; k < nch; k++)
		if (!fill_window(&chans[k], o, off + k * len, len))
			bme.fail++;
	us = copy_us(&chans[0], o, off, len);
	if (!us || bme.fail) {
		bme.fail++;
		goto out;
	}
	for (i = 0; i < MAX_TRIES * n && bme.cut < n; i++) {
		for (k = 0; k < nch; k++) {
			memset(chans[k].dst.va, 0, len);
			chan_start(&chans[k]);
		}
		for (k = 0; k < nch; k++)
			h[k] = post(&chans[k], off + k * len, chans[k].dst.dma,
				    len, F_SRC_MW, o);
		udelay(get_random_u32_below(us));
		pci_clear_master(pdev);
		for (k = 0; k < nch; k++)
			memset(chans[k].dst.va + len - SMALL, 0xee, SMALL);
		usleep_range(200, 300);
		for (k = 0, cut = 0; k < nch; k++) {
			cut += !status(h[k]);
			bme.late += !!memchr_inv(chans[k].dst.va + len - SMALL,
						 0xee, SMALL);
		}
		pci_set_master(pdev);
		bme.n++;
		bme.cut += cut;
		us = next_us(us, cut);
		cond_resched();
	}
	/* event interrupts sent while BME was 0 are lost: raise them again */
	mask = rd(QNTB_REG_EVENT_MASK);
	wr(QNTB_REG_EVENT_MASK, ~0U);
	wr(QNTB_REG_EVENT_MASK, mask);
out:
	for (k = 0; k < nch; k++)
		cw(&chans[k], QNTB_DMA_CTRL, 2);
	barrier_rd();
	for (k = 0; k < nch; k++)
		chan_free(&chans[k]);
	return ret;
}

static int do_fill(struct chan *c, u32 o, u64 off, u32 len)
{
	int ret = load_stop(c);

	if (!ret)
		ret = chan_alloc(c, len, SMALL);
	if (ret)
		return ret;
	if (!fill_window(c, o, off, len))
		ret = -EIO;
	cw(c, QNTB_DMA_CTRL, 2);
	barrier_rd();
	chan_free(c);
	return ret;
}

/* ---- removal, function reset, one read ----------------------------------- */

static bool flooding(struct chan *c)
{
	return c->task && c->flood && c->dst.va;
}

static void paint(void)
{
	u32 k;

	for (k = 0; k < nch; k++) {
		if (!flooding(&chans[k]))
			continue;
		memset(chans[k].dst.va, 0xee, SMALL);
		memset(chans[k].dst.va + chans[k].len - SMALL, 0xee, SMALL);
	}
}

static u32 n_changed(void)
{
	u32 k, n = 0;

	for (k = 0; k < nch; k++)
		if (flooding(&chans[k]))
			n += memchr_inv(chans[k].dst.va, 0xee, SMALL) ||
			     memchr_inv(chans[k].dst.va + chans[k].len - SMALL,
					0xee, SMALL);
	return n;
}

/* Accesses without a pause from the other CPUs while the device goes away */
static struct hammer {
	struct task_struct *task;
	void __iomem *reg;
	bool write;
	u32 n;
} hammers[NR_HAMMERS];

static int hammer_thread(void *data)
{
	struct hammer *m = data;

	while (!kthread_should_stop()) {
		if (m->write)
			iowrite32(m->n, m->reg);
		else
			ioread32(m->reg);
		m->n++;
		cond_resched();
	}
	return 0;
}

static void hammer_stop(void)
{
	u32 i;

	for (i = 0; i < NR_HAMMERS; i++) {
		if (!hammers[i].task)
			continue;
		kthread_stop(hammers[i].task);
		hammers[i].task = NULL;
		ej.hammers += hammers[i].n;
	}
}

/* On every CPU but this one, which the caller stays on. */
static int hammer_start(const char *what, void __iomem **map)
{
	static const struct { const char *name; int bar; u32 off; } kinds[] = {
		{ "bar0", QNTB_BAR_CTRL, QNTB_REG_SPAD },
		{ "mw", QNTB_BAR_MW0, 0 },
		{ "msix", QNTB_BAR_MSIX, 0 },
	};
	size_t len = strlen(what);
	u32 cpu, k, i = 0;

	for (k = 0; k < ARRAY_SIZE(kinds); k++)
		if (len == strlen(kinds[k].name) + 1 &&
		    !strncmp(what, kinds[k].name, len - 1))
			break;
	if (k == ARRAY_SIZE(kinds) || !strchr("rw", what[len - 1]))
		return -EINVAL;
	*map = ioremap(pci_resource_start(pdev, kinds[k].bar), PAGE_SIZE);
	if (!*map)
		return -ENOMEM;
	for_each_online_cpu(cpu) {
		struct hammer *m = &hammers[i];

		if (cpu == raw_smp_processor_id() || i == NR_HAMMERS)
			continue;
		m->reg = *map + kinds[k].off;
		m->write = what[len - 1] == 'w';
		m->n = 0;
		m->task = kthread_create_on_cpu(hammer_thread, m, cpu,
						"qntb-hammer/%u");
		if (IS_ERR(m->task)) {
			int ret = PTR_ERR(m->task);

			m->task = NULL;
			hammer_stop();
			iounmap(*map);
			return ret;
		}
		i++;
	}
	if (!i) {
		iounmap(*map);
		return -ENODEV;		/* needs a second CPU */
	}
	while (i--)
		wake_up_process(hammers[i].task);
	return 0;
}

static int do_eject(u32 ms, u32 quiet, const char *what)
{
	struct pci_dev *port = pci_upstream_bridge(pdev);
	s64 end = now_ms() + ms, t0;
	void __iomem *map = NULL;
	u16 v = 0;
	int ret;
	u32 k;

	memset(&ej, 0, sizeof(ej));
	if (!port || !pci_is_pcie(port))
		return -ENODEV;
	do {
		pcie_capability_read_word(port, PCI_EXP_SLTSTA, &v);
		ej.abp = !!(v & PCI_EXP_SLTSTA_ABP);
	} while (!ej.abp && now_ms() < end && (usleep_range(500, 1000), 1));
	if (!ej.abp)
		return -ETIMEDOUT;
	if (quiet) {
		WRITE_ONCE(hush, true);
		usleep_range(20, 40);		/* a post() in progress */
	}
	for (k = 0; k < nch; k++)
		ej.busy += flooding(&chans[k]) &&
			   !strcmp(chans[k].state, "run");
	migrate_disable();
	if (*what) {
		ret = hammer_start(what, &map);
		if (ret) {
			migrate_enable();
			return ret;
		}
		usleep_range(5000, 6000);
	}
	t0 = now_us();
	pcie_capability_clear_and_set_word(port, PCI_EXP_SLTCTL,
					   PCI_EXP_SLTCTL_PIC | PCI_EXP_SLTCTL_PCC,
					   PCI_EXP_SLTCTL_PWR_IND_OFF |
					   PCI_EXP_SLTCTL_PWR_OFF);
	ej.us = now_us() - t0;
	paint();
	msleep(200);
	hammer_stop();
	migrate_enable();
	if (map)
		iounmap(map);
	/* with copies that will never finish; an error ends a flood */
	for (k = 0; k < nch; k++)
		ej.left += flooding(&chans[k]) &&
			   !strcmp(chans[k].state, "run");
	ej.late = n_changed();
	ej.gone = rd(QNTB_REG_MAGIC) != QNTB_MAGIC;
	return 0;
}

static int do_fnreset(bool bus, u32 o, u64 off, u32 len, u32 n)
{
	struct pci_dev *port = pci_upstream_bridge(pdev);
	struct hw_desc *h[NCH];
	u32 us = 0, i, k, cut;
	u16 ctl = 0;
	s64 end, stop = now_ms() + FNR_MS;
	int ret = 0;

	memset(&fnr, 0, sizeof(fnr));
	fnr_queue = FNR_QUEUE;
	if (!port)
		return -ENODEV;
	for (k = 0; k < nch; k++) {
		if (!ret)
			ret = load_stop(&chans[k]);
		if (!ret)
			ret = chan_alloc(&chans[k], len, len);
	}
	if (ret)
		goto out;
	for (k = 0; k < nch; k++)
		if (!fill_window(&chans[k], o, off + k * len, len))
			fnr.fail++;
	us = copy_us(&chans[0], o, off, len);
	if (!us || fnr.fail) {
		fnr.fail++;
		goto out;
	}
	us = min(us, 20000U);
	while (fnr.cut < n && now_ms() < stop) {
		pci_save_state(pdev);
		for (k = 0; k < nch; k++) {
			memset(chans[k].dst.va, 0, len);
			chan_start(&chans[k]);
		}
		pci_read_config_word(port, PCI_BRIDGE_CONTROL, &ctl);
		/*
		 * The reset takes milliseconds to come, a copy may take 50 us:
		 * queue many, and ring once per channel. With a doorbell for
		 * every copy the first ones are over before the last is queued.
		 */
		for (k = 0; k < nch; k++)
			for (i = 0; i < fnr_queue; i++)
				h[k] = put(&chans[k], off + k * len,
					   chans[k].dst.dma, len, F_SRC_MW, o);
		for (k = 0; k < nch; k++)
			ring_head(&chans[k]);
		udelay(get_random_u32_below(us));
		if (bus) {
			pci_write_config_word(port, PCI_BRIDGE_CONTROL,
					      ctl | PCI_BRIDGE_CTL_BUS_RESET);
		} else {
			wr(QNTB_REG_RESET, QNTB_RESET_KEY);
			barrier_rd();
		}
		for (k = 0; k < nch; k++)
			memset(chans[k].dst.va + len - SMALL, 0xee, SMALL);
		usleep_range(5000, 6000);
		for (k = 0, cut = 0; k < nch; k++) {
			cut += !status(h[k]);
			fnr.late += !!memchr_inv(chans[k].dst.va + len - SMALL,
						 0xee, SMALL);
		}
		if (bus) {
			pci_write_config_word(port, PCI_BRIDGE_CONTROL, ctl);
			usleep_range(2000, 3000);
		}
		pci_restore_state(pdev);
		wr(QNTB_REG_LINK_CTRL, 1);
		for (end = now_ms() + 10000; ; msleep(5)) {
			chan_start(&chans[0]);
			h[0] = post(&chans[0], off, chans[0].dst.dma, len, F_SRC_MW, o);
			if (wait_desc(h[0], 3000) == 1)
				break;
			if (now_ms() > end) {
				fnr.fail++;
				goto out;
			}
		}
		fnr.order += !!memchr_inv(chans[0].dst.va, 0x5a, len);
		fnr.n++;
		fnr.cut += cut;
		/* some channel was through before the reset came: queue more */
		if (cut < nch)
			fnr_queue = min(2 * fnr_queue, (u32)NDESC);
		cond_resched();
	}
out:
	for (k = 0; k < nch; k++)
		cw(&chans[k], QNTB_DMA_CTRL, 2);
	barrier_rd();
	for (k = 0; k < nch; k++)
		chan_free(&chans[k]);
	return ret;
}

static void do_read1(u32 mask, u32 to, u32 size, u32 pidx)
{
	u32 peers, k;
	static u32 seq;
	s64 t0;

	rd1.wr_ms = 0;
	peers = min_t(u32, npeers, PEER_SPAD_MAX);
	for (k = 0; k < peers; k++) {
		if (!(to & BIT(k)))
			continue;
		t0 = now_ms();
		wr(QNTB_REG_PEER_SEL, k);
		wr(QNTB_REG_PEER_SPAD, ++seq);
		rd1.wr_ms = max(rd1.wr_ms, now_ms() - t0);
	}
	for (k = 0; k < nch; k++)
		if (mask & BIT(k))
			cw(&chans[k], QNTB_DMA_CTRL, 0);
	if (size)
		wr(QNTB_REG_PEER_SEL, pidx);
	t0 = now_ms();
	if (size == 8)
		readq(regs + QNTB_REG_PEER_SPAD);
	else if (size)
		rd(QNTB_REG_PEER_SPAD);
	else
		barrier_rd();
	rd1.rd_ms = now_ms() - t0;
	rd1.n++;
}

static void do_reads(u32 ms)
{
	s64 end = now_ms() + ms, t0, dt;

	reads_n = 0;
	reads_slow = 0;
	reads_worst_ms = 0;
	do {
		t0 = now_ms();
		barrier_rd();
		dt = now_ms() - t0;
		reads_worst_ms = max(reads_worst_ms, dt);
		reads_slow += dt > 200;
		reads_n++;
		usleep_range(500, 1000);
	} while (now_ms() < end);
}

/* ---- debugfs ------------------------------------------------------------- */

static ssize_t cmd_write(struct file *f, const char __user *ubuf, size_t len,
			 loff_t *ppos)
{
	u32 c, o, sz, n;
	char s[80], kind[4], what[8] = "";
	u32 to = ~0U, how = 0, size = 0, pidx = 0;
	int ret = 0;
	u64 off;

	if (len >= sizeof(s))
		return -EINVAL;
	if (copy_from_user(s, ubuf, len))
		return -EFAULT;
	s[len] = '\0';

	if (sscanf(s, "reads %u", &n) == 1) {
		do_reads(n);			/* beside other commands */
		return len;
	}
	mutex_lock(&cmd_lock);
	if (sscanf(s, "start %u %u %llu %u %u", &c, &o, &off, &sz, &n) == 5 &&
	    c < nch && sz >= sizeof(u64) && sz <= SZ_4M) {
		ret = load_start(&chans[c], o, off, sz, n, false);
	} else if (sscanf(s, "flood %u %u %llu %u", &c, &o, &off, &sz) == 4 &&
		   c < nch && sz >= 2 * SMALL && sz <= SZ_4M) {
		ret = load_start(&chans[c], o, off, sz, 0, true);
	} else if (sscanf(s, "fill %u %u %llu %u", &c, &o, &off, &sz) == 4 &&
		   c < nch && sz <= SZ_4M) {
		ret = do_fill(&chans[c], o, off, sz);
	} else if (!strncmp(s, "paint", 5)) {
		paint();
	} else if (!strncmp(s, "check", 5)) {
		changed = n_changed();
	} else if (sscanf(s, "eject %u %u %7s", &n, &c, what) >= 2) {
		ret = do_eject(n, c, what);
	} else if (sscanf(s, "fnreset %3s %u %llu %u %u", kind, &o, &off, &sz, &n) == 5 &&
		   sz >= SMALL && sz <= SZ_4M) {
		ret = do_fnreset(!strcmp(kind, "bus"), o, off, sz, n);
	} else if (sscanf(s, "read1 %u %i %u %u", &n, &to, &size, &pidx) >= 1) {
		do_read1(n, to, size, pidx);
	} else if (sscanf(s, "stop %u", &c) == 1 && c < nch) {
		ret = load_stop(&chans[c]);
	} else if (!strncmp(s, "hold", 4)) {
		WRITE_ONCE(held, true);
	} else if (!strncmp(s, "release", 7)) {
		WRITE_ONCE(held, false);
	} else if (!strncmp(s, "mark", 4)) {
		for (c = 0; c < nch; c++)
			chans[c].gap_us = 0;
	} else if (sscanf(s, "abort %u %u %llu %u %u %u", &c, &o, &off, &sz, &n, &how) >= 5 &&
		   c < nch && sz <= SZ_4M) {
		ret = do_abort(&chans[c], o, off, sz, n, how);
	} else if (sscanf(s, "bme %u %llu %u %u", &o, &off, &sz, &n) == 4 &&
		   sz <= SZ_4M) {
		ret = do_bme(o, off, sz, n);
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&cmd_lock);
	return ret ?: len;
}

static const struct file_operations cmd_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = cmd_write,
};

static int stat_show(struct seq_file *s, void *unused)
{
	u32 i;

	seq_printf(s, "now %lld\n", now_ms());
	for (i = 0; i < nch; i++) {
		struct chan *c = &chans[i];
		/* pairs with the release in load_thread */
		const char *state = smp_load_acquire(&c->state);

		if (!state)
			continue;
		seq_printf(s, "ch %u o %u %s rounds %u bad %u gap %lld at %lld err %u end %lld waited %lld\n",
			   i, c->o, state, c->rounds, c->bad, c->gap_us,
			   c->gap_at_ms, c->err, c->end_ms, c->waited_ms);
	}
	for (i = 0; i < nch; i++)
		if (flooding(&chans[i]))
			seq_printf(s, "buf %u %#llx %u\n", i,
				   (u64)chans[i].dst.dma, chans[i].len);
	seq_printf(s, "eject %lld us button %u busy %u left %u late %u gone %u hammered %u\n",
		   ej.us, ej.abp, ej.busy, ej.left, ej.late, ej.gone, ej.hammers);
	seq_printf(s, "changed %u\n", changed);
	seq_printf(s, "fnreset %u cut %u late %u wrong %u fail %u queue %u\n",
		   fnr.n, fnr.cut, fnr.late, fnr.order, fnr.fail, fnr_queue);
	seq_printf(s, "read1 %u write %lld read %lld\n", rd1.n, rd1.wr_ms,
		   rd1.rd_ms);
	seq_printf(s, "reads %u worst %lld ms slow %u\n", reads_n,
		   reads_worst_ms, reads_slow);
	seq_printf(s, "abort %u cut %u late %u order %u fail %u\n", ab.n, ab.cut,
		   ab.late, ab.order, ab.fail);
	seq_printf(s, "bme %u cut %u late %u fail %u\n", bme.n, bme.cut, bme.late,
		   bme.fail);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stat);

static int __init dmaload_init(void)
{
	unsigned int dom, bus, slot, fn;
	u32 i;

	if (sscanf(dev, "%x:%x:%x.%x", &dom, &bus, &slot, &fn) != 4)
		return -EINVAL;
	pdev = pci_get_domain_bus_and_slot(dom, bus, PCI_DEVFN(slot, fn));
	if (!pdev)
		return -ENODEV;
	/* ntb_hw_qntb owns the BAR; this is a second mapping of it */
	regs = ioremap(pci_resource_start(pdev, 0), pci_resource_len(pdev, 0));
	if (!regs || rd(QNTB_REG_MAGIC) != QNTB_MAGIC) {
		if (regs)
			iounmap(regs);
		pci_dev_put(pdev);
		return -ENODEV;
	}
	nch = min_t(u32, rd(QNTB_REG_DMA_CHAN_COUNT), NCH);
	npeers = rd(QNTB_REG_PEER_COUNT);	/* all ones or 0 in two-node mode */
	if (!npeers || npeers > 7)
		npeers = 1;
	for (i = 0; i < NCH; i++)
		chans[i].c = i;
	dir = debugfs_create_dir(KBUILD_MODNAME, NULL);
	debugfs_create_file("cmd", 0200, dir, NULL, &cmd_fops);
	debugfs_create_file("stat", 0400, dir, NULL, &stat_fops);
	return 0;
}

static void __exit dmaload_exit(void)
{
	u32 i;

	debugfs_remove_recursive(dir);
	for (i = 0; i < nch; i++)
		load_stop(&chans[i]);
	iounmap(regs);
	pci_dev_put(pdev);
}

module_init(dmaload_init);
module_exit(dmaload_exit);
MODULE_DESCRIPTION("DMA channel load and stop tests for qntb");
MODULE_LICENSE("GPL");
