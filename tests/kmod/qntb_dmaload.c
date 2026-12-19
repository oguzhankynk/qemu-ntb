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
 *     mark           forget the longest gaps
 *     reads <ms>     BAR0 reads for that long, one after the other
 *     abort <ch> <o> <off> <len> <n>
 *           stop or reset the channel in the middle of a copy from the
 *           window. After a BAR0 read nothing may be written any more; and
 *           without one, what the channel does next must come after the
 *           abandoned copy. Until n copies were cut off (those that end
 *           before the stop do not count), at most MAX_TRIES * n rounds.
 *           len is one chunk: a late one is seen in its last 4 KiB
 *     bme <o> <off> <len> <n>
 *           all channels copy from window o, channel c at off + c * len;
 *           clear BME in the middle: nothing may be written after that.
 *           Until n copies were cut off, as for abort
 *   stat  "now <ms>", a line per started channel:
 *         "ch <c> o <o> <state> rounds <n> bad <n> gap <us> at <ms> err <code>
 *          end <ms> waited <ms>"
 *         (state: run, done, error, stuck; gap: the longest time between two
 *         finished descriptors, and when it ended; waited: from the last
 *         finished descriptor to the error) and the results of reads, abort
 *         and bme. Times are in ms of CLOCK_MONOTONIC
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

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
#define NDESC		16
#define F_SRC_MW	BIT(1)
#define F_DST_MW	BIT(2)
#define SMALL		SZ_4K
#define STUCK_MS	20000
#define MAX_TRIES	40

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
};

static struct pci_dev *pdev;
static void __iomem *regs;
static struct dentry *dir;
static struct chan chans[NCH];
static u32 nch;
static DEFINE_MUTEX(cmd_lock);

/* results of reads, abort and bme */
static u32 reads_n, reads_slow;
static s64 reads_worst_ms;
static struct { u32 n, cut, late, order, fail; } ab, bme;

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

static struct hw_desc *post(struct chan *c, u64 src, u64 dst, u32 len,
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
	wmb();		/* the descriptor before HEAD */
	cw(c, QNTB_DMA_HEAD, c->head);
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

static int load_start(struct chan *c, u32 o, u64 off, u32 len, u32 count)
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
	c->state = "run";
	chan_start(c);
	c->task = kthread_run(load_thread, c, "dmaload%d", c->c);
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

static int do_abort(struct chan *c, u32 o, u64 off, u32 len, u32 n)
{
	struct hw_desc *h;
	u32 us, i;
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
	memset(c->src.va, 0x77, SMALL);
	for (i = 0; i < MAX_TRIES * n && ab.cut < n; i++) {
		/* stopped, and a BAR0 read: nothing is written any more */
		memset(c->dst.va, 0, len);
		chan_start(c);
		h = post(c, off, c->dst.dma, len, F_SRC_MW, o);
		udelay(get_random_u32_below(us));
		cw(c, QNTB_DMA_CTRL, i & 1 ? 2 : 0);
		barrier_rd();
		cut = !status(h);
		ab.cut += cut;
		memset(tail, 0xee, SMALL);
		usleep_range(200, 300);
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
		usleep_range(200, 300);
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
	char s[80];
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
		ret = load_start(&chans[c], o, off, sz, n);
	} else if (sscanf(s, "stop %u", &c) == 1 && c < nch) {
		ret = load_stop(&chans[c]);
	} else if (!strncmp(s, "mark", 4)) {
		for (c = 0; c < nch; c++)
			chans[c].gap_us = 0;
	} else if (sscanf(s, "abort %u %u %llu %u %u", &c, &o, &off, &sz, &n) == 5 &&
		   c < nch && sz <= SZ_4M) {
		ret = do_abort(&chans[c], o, off, sz, n);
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
