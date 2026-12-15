// SPDX-License-Identifier: GPL-2.0-only
/*
 * ntb_hw_qntb: dmaengine provider for the qntb DMA engine (SPEC §9, §10.3).
 *
 * Each hardware channel has a descriptor ring in guest memory. The driver
 * fills ring slots and moves HEAD; the device copies and moves TAIL. A
 * destination or source inside one of our own memory-window BARs becomes an
 * explicit "MW offset" descriptor, so clients can reach the peer with an
 * address from dma_map_resource() on the MW BAR (ntb_perf, ntb_transport).
 *
 * Built on virt-dma: submitted and issued descriptors are kept apart, and
 * completion callbacks run only from the per-channel tasklet, in order.
 *
 * Known limitation: the channels live in device-managed memory, so unbinding
 * the PCI device while a non-NTB client (e.g. dmatest) still holds a channel
 * is not safe. NTB clients release their channels before we unregister.
 */
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "virt-dma.h"
#include "qntb.h"

#define QNTB_DMA_NDESC		256
#define QNTB_DMA_MAX_LEN	SZ_16M

#define DESC_IRQ		BIT(0)
#define DESC_SRC_MW		BIT(1)
#define DESC_DST_MW		BIT(2)

#define DMA_STATUS_ERR		BIT(1)
#define DMA_CTRL_ENABLE		BIT(0)
#define DMA_CTRL_RESET		BIT(1)

/* ERR_INFO codes that belong to the descriptor at TAIL (SPEC §9.5) */
#define DMA_ERR_DESC_LAST	4

/* Hardware descriptor, SPEC §9.3 */
struct qntb_hw_desc {
	__le64 src;
	__le64 dst;
	__le32 len;
	__le16 flags;
	u8 src_mw;
	u8 dst_mw;
	__le32 status;
	__le32 rsvd;
} __packed;
static_assert(sizeof(struct qntb_hw_desc) == 32);

struct qntb_dma_desc {
	struct virt_dma_desc vd;
	u64 src;
	u64 dst;
	u32 len;
	u16 flags;
	u8 src_mw;
	u8 dst_mw;
};

struct qntb_dma_chan {
	struct virt_dma_chan vc;	/* vc.lock protects everything below */
	struct qntb_dev *q;
	u32 reg;			/* BAR0 offset of this channel's block */
	struct qntb_hw_desc *ring;
	dma_addr_t ring_dma;
	struct qntb_dma_desc **slots;	/* descriptor in each ring slot */
	u32 head;			/* producer counter (written to HEAD) */
	u32 tail;			/* consumer counter (last TAIL handled) */
	bool ready;			/* ring allocated and channel enabled */
};

static inline struct qntb_dma_chan *to_qchan(struct dma_chan *chan)
{
	return container_of(to_virt_chan(chan), struct qntb_dma_chan, vc);
}

static inline struct qntb_dma_desc *to_qdesc(struct virt_dma_desc *vd)
{
	return container_of(vd, struct qntb_dma_desc, vd);
}

static inline u32 cr(struct qntb_dma_chan *c, u32 field)
{
	return qr(c->q, c->reg + field);
}

static inline void cw(struct qntb_dma_chan *c, u32 field, u32 val)
{
	qw(c->q, c->reg + field, val);
}

/*
 * Without an IOMMU a dma_addr_t is a bus/physical address, so an address
 * inside one of our MW BARs is a request to reach the peer (SPEC §9.1,
 * §10.3). Returns the outbound window index (fabric: the window also names
 * the peer), -1 for plain local memory, or -EINVAL if the range only partly
 * overlaps a window or touches MW BAR space outside the windows (fabric:
 * the padding of a BAR).
 */
static int qntb_dma_classify(struct qntb_dev *q, dma_addr_t addr, size_t len,
			     u64 *off)
{
	int i;

	for (i = 0; i < q->mw_count; i++) {
		u64 base = q->mw[i].base, size = q->mw[i].size;

		if (addr >= base && addr - base < size) {
			if (len > size - (addr - base))
				return -EINVAL;
			*off = addr - base;
			return i;
		}
		if (addr < base && len > base - addr)
			return -EINVAL;		/* starts below, runs into the BAR */
	}
	for (i = QNTB_BAR_MW0; i <= QNTB_BAR_MW1; i += 2) {
		u64 base = pci_resource_start(q->ntb.pdev, i);
		u64 size = pci_resource_len(q->ntb.pdev, i);

		if (size && addr < base + size &&
		    (addr >= base || base - addr < len))
			return -EINVAL;
	}
	*off = addr;
	return -1;
}

static void qntb_desc_free(struct virt_dma_desc *vd)
{
	dma_descriptor_unmap(&vd->tx);	/* no-op if already unmapped */
	kfree(to_qdesc(vd));
}

/* Complete @d with @result. Unmap before the callback runs. vc.lock held. */
static void qntb_desc_done(struct qntb_dma_desc *d, enum dmaengine_tx_result result)
{
	d->vd.tx_result.result = result;
	d->vd.tx_result.residue = 0;
	dma_descriptor_unmap(&d->vd.tx);
	vchan_cookie_complete(&d->vd);
}

/* Move issued descriptors into free ring slots. vc.lock held. */
static void qntb_dma_push(struct qntb_dma_chan *c)
{
	u32 old_head = c->head;
	struct virt_dma_desc *vd;

	while (c->head - c->tail < QNTB_DMA_NDESC && (vd = vchan_next_desc(&c->vc))) {
		struct qntb_dma_desc *d = to_qdesc(vd);
		u32 slot = c->head & (QNTB_DMA_NDESC - 1);
		struct qntb_hw_desc *hw = &c->ring[slot];

		list_del(&vd->node);
		hw->src = cpu_to_le64(d->src);
		hw->dst = cpu_to_le64(d->dst);
		hw->len = cpu_to_le32(d->len);
		hw->flags = cpu_to_le16(d->flags);
		hw->src_mw = d->src_mw;
		hw->dst_mw = d->dst_mw;
		hw->status = 0;
		hw->rsvd = 0;
		c->slots[slot] = d;
		c->head++;
	}
	if (c->head != old_head)
		cw(c, QNTB_DMA_HEAD, c->head);	/* iowrite32 orders the ring writes */
}

/* Which side of @d failed, for callback_result (SPEC §9.5 codes 1-4). */
static enum dmaengine_tx_result qntb_err_result(struct qntb_dma_desc *d, u32 err)
{
	bool src_failed;

	if (err == 2)		/* local address: the non-MW side */
		src_failed = d->flags & DESC_DST_MW;
	else if (err == 3 || err == 4)	/* the MW side */
		src_failed = d->flags & DESC_SRC_MW;
	else
		src_failed = false;
	return src_failed ? DMA_TRANS_READ_FAILED : DMA_TRANS_WRITE_FAILED;
}

/* Fail every descriptor in the ring from TAIL on. vc.lock held. */
static void qntb_dma_fail_ring(struct qntb_dma_chan *c, u32 err_info)
{
	bool first = true;

	while (c->tail != c->head) {
		u32 slot = c->tail & (QNTB_DMA_NDESC - 1);
		struct qntb_dma_desc *d = c->slots[slot];
		enum dmaengine_tx_result r = DMA_TRANS_ABORTED;

		if (first && err_info && err_info <= DMA_ERR_DESC_LAST)
			r = qntb_err_result(d, err_info);
		first = false;
		c->slots[slot] = NULL;
		c->tail++;
		qntb_desc_done(d, r);
	}
}

/*
 * Complete what the device finished and handle a stopped channel. Callbacks
 * are deferred to the virt-dma tasklet. vc.lock held.
 */
static void qntb_dma_reap(struct qntb_dma_chan *c)
{
	u32 st, hw_tail;

	if (!c->ready)
		return;
	if (READ_ONCE(c->q->dead)) {
		struct virt_dma_desc *vd;

		/* The device is gone: nothing will finish. Abort everything. */
		qntb_dma_fail_ring(c, 0);
		while ((vd = vchan_next_desc(&c->vc))) {
			list_del(&vd->node);
			qntb_desc_done(to_qdesc(vd), DMA_TRANS_ABORTED);
		}
		return;
	}

	/* STATUS first: a later TAIL can only include more good descriptors. */
	st = cr(c, QNTB_DMA_STATUS);
	if (st == ~0U && !qntb_barrier_atomic(c->q)) {
		qntb_dma_reap(c);	/* now dead: aborts everything */
		return;
	}
	hw_tail = cr(c, QNTB_DMA_TAIL);
	if (st == ~0U || hw_tail - c->tail > c->head - c->tail)
		return;		/* transient nonsense; retry later */

	while (c->tail != hw_tail) {
		u32 slot = c->tail & (QNTB_DMA_NDESC - 1);
		struct qntb_dma_desc *d = c->slots[slot];

		c->slots[slot] = NULL;
		c->tail++;
		qntb_desc_done(d, DMA_TRANS_NOERROR);
	}

	if (st & DMA_STATUS_ERR) {
		u32 err = cr(c, QNTB_DMA_ERR_INFO);

		/* Clients may silently retry with the CPU; make failures visible. */
		dev_warn_ratelimited(&c->q->ntb.pdev->dev,
				     "DMA%u error %u, failing %u descriptors\n",
				     c->vc.chan.chan_id, err, c->head - c->tail);
		qntb_dma_fail_ring(c, err);
		/* Restart: RESET clears HEAD/TAIL and keeps the ring setup. */
		cw(c, QNTB_DMA_CTRL, DMA_CTRL_RESET);
		cw(c, QNTB_DMA_CTRL, DMA_CTRL_ENABLE);
		c->head = 0;
		c->tail = 0;
	}
	qntb_dma_push(c);
}

/* Event interrupt (DMA_DONE / DMA_ERR), or a dead device. Any context. */
void qntb_dma_event(struct qntb_dev *q)
{
	unsigned long flags;
	u32 i;

	for (i = 0; i < READ_ONCE(q->dma_chan_count); i++) {
		struct qntb_dma_chan *c = &q->dchan[i];

		spin_lock_irqsave(&c->vc.lock, flags);
		qntb_dma_reap(c);
		spin_unlock_irqrestore(&c->vc.lock, flags);
	}
}

/* ---- dmaengine callbacks -------------------------------------------- */

static struct dma_async_tx_descriptor *
qntb_prep_dma_memcpy(struct dma_chan *chan, dma_addr_t dst, dma_addr_t src,
		     size_t len, unsigned long flags)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	struct qntb_dma_desc *d;
	u64 soff, doff;
	int smw, dmw;

	if (!len || len > QNTB_DMA_MAX_LEN)
		return NULL;
	smw = qntb_dma_classify(c->q, src, len, &soff);
	dmw = qntb_dma_classify(c->q, dst, len, &doff);
	if (smw == -EINVAL || dmw == -EINVAL || (smw >= 0 && dmw >= 0))
		return NULL;

	d = kzalloc_obj(*d, GFP_NOWAIT);
	if (!d)
		return NULL;
	d->src = soff;
	d->dst = doff;
	d->len = len;
	/* Always ask for an interrupt so completions advance without polling. */
	d->flags = DESC_IRQ;
	if (smw >= 0) {
		d->flags |= DESC_SRC_MW;
		d->src_mw = smw;
	}
	if (dmw >= 0) {
		d->flags |= DESC_DST_MW;
		d->dst_mw = dmw;
	}
	return vchan_tx_prep(&c->vc, &d->vd, flags);
}

static void qntb_issue_pending(struct dma_chan *chan)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (vchan_issue_pending(&c->vc) && c->ready) {
		if (READ_ONCE(c->q->dead))
			qntb_dma_reap(c);	/* aborts them */
		else
			qntb_dma_push(c);
	}
	spin_unlock_irqrestore(&c->vc.lock, flags);
}

static enum dma_status qntb_tx_status(struct dma_chan *chan, dma_cookie_t cookie,
				      struct dma_tx_state *state)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	enum dma_status ret;
	unsigned long flags;

	ret = dma_cookie_status(chan, cookie, state);
	if (ret == DMA_COMPLETE)
		return ret;
	/*
	 * Poll, so dma_sync_wait() works without the interrupt. Callbacks
	 * still run only from the tasklet.
	 */
	spin_lock_irqsave(&c->vc.lock, flags);
	qntb_dma_reap(c);
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return dma_cookie_status(chan, cookie, state);
}

/* Stop the channel and drop every descriptor without calling back. */
static int qntb_terminate_all(struct dma_chan *chan)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	unsigned long flags;
	LIST_HEAD(head);
	u32 i;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (c->ready) {
		cw(c, QNTB_DMA_CTRL, 0);
		/*
		 * Posted write: this read makes the device stop before the
		 * buffers are reused (SPEC §4). Atomic context, so no retry
		 * with sleeps; a dead device clears bus mastering instead.
		 */
		qntb_barrier_atomic(c->q);
		cw(c, QNTB_DMA_CTRL, DMA_CTRL_RESET);
		cw(c, QNTB_DMA_CTRL, DMA_CTRL_ENABLE);
	}
	for (i = 0; c->slots && i < QNTB_DMA_NDESC; i++) {
		if (c->slots[i]) {
			list_add_tail(&c->slots[i]->vd.node, &head);
			c->slots[i] = NULL;
		}
	}
	c->head = 0;
	c->tail = 0;
	vchan_get_all_descriptors(&c->vc, &head);
	spin_unlock_irqrestore(&c->vc.lock, flags);

	vchan_dma_desc_free_list(&c->vc, &head);
	return 0;
}

static void qntb_synchronize(struct dma_chan *chan)
{
	vchan_synchronize(to_virt_chan(chan));
}

static int qntb_alloc_chan_resources(struct dma_chan *chan)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	struct device *dev = &c->q->ntb.pdev->dev;
	size_t ring_bytes = QNTB_DMA_NDESC * sizeof(struct qntb_hw_desc);
	struct qntb_dma_desc **slots;
	struct qntb_hw_desc *ring;
	dma_addr_t ring_dma;
	unsigned long flags;
	u32 ctrl;

	if (READ_ONCE(c->q->dead))
		return -ENODEV;
	/* Page-order allocation: aligned well beyond the 64 bytes required. */
	ring = dma_alloc_coherent(dev, ring_bytes, &ring_dma, GFP_KERNEL);
	if (!ring)
		return -ENOMEM;
	slots = kcalloc(QNTB_DMA_NDESC, sizeof(*slots), GFP_KERNEL);
	if (!slots) {
		dma_free_coherent(dev, ring_bytes, ring, ring_dma);
		return -ENOMEM;
	}

	cw(c, QNTB_DMA_CTRL, DMA_CTRL_RESET);
	cw(c, QNTB_DMA_RING_BASE, lower_32_bits(ring_dma));
	cw(c, QNTB_DMA_RING_BASE + 4, upper_32_bits(ring_dma));
	cw(c, QNTB_DMA_RING_SIZE, QNTB_DMA_NDESC);
	cw(c, QNTB_DMA_CTRL, DMA_CTRL_ENABLE);
	ctrl = cr(c, QNTB_DMA_CTRL);
	if (ctrl == ~0U || !(ctrl & DMA_CTRL_ENABLE)) {
		dev_err(dev, "DMA%u: channel did not enable (err %u)\n",
			chan->chan_id, cr(c, QNTB_DMA_ERR_INFO));
		cw(c, QNTB_DMA_CTRL, DMA_CTRL_RESET);
		kfree(slots);
		dma_free_coherent(dev, ring_bytes, ring, ring_dma);
		return -EIO;
	}

	spin_lock_irqsave(&c->vc.lock, flags);
	c->ring = ring;
	c->ring_dma = ring_dma;
	c->slots = slots;
	c->head = 0;
	c->tail = 0;
	dma_cookie_init(chan);
	c->ready = true;
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return QNTB_DMA_NDESC;
}

static void qntb_free_chan_resources(struct dma_chan *chan)
{
	struct qntb_dma_chan *c = to_qchan(chan);
	struct device *dev = &c->q->ntb.pdev->dev;
	struct qntb_dma_desc **slots;
	struct qntb_hw_desc *ring;
	unsigned long flags;

	qntb_terminate_all(chan);
	vchan_synchronize(&c->vc);
	vchan_free_chan_resources(&c->vc);

	spin_lock_irqsave(&c->vc.lock, flags);
	c->ready = false;
	ring = c->ring;
	slots = c->slots;
	c->ring = NULL;
	c->slots = NULL;
	spin_unlock_irqrestore(&c->vc.lock, flags);

	cw(c, QNTB_DMA_CTRL, DMA_CTRL_RESET);
	/* SPEC §10.4: free the ring only once the device provably stopped. */
	if (qntb_barrier(c->q)) {
		dev_err(dev, "DMA%u: ring leaked, device did not confirm stop\n",
			chan->chan_id);
		kfree(slots);
		return;
	}
	kfree(slots);
	dma_free_coherent(dev, QNTB_DMA_NDESC * sizeof(struct qntb_hw_desc),
			  ring, c->ring_dma);
}

/* ---- setup ---------------------------------------------------------- */

int qntb_dma_init(struct qntb_dev *q)
{
	struct pci_dev *pdev = q->ntb.pdev;
	struct iommu_domain *dom = iommu_get_domain_for_dev(&pdev->dev);
	struct dma_device *dd = &q->dma;
	u32 n, i;
	int ret;

	if (!(q->features & QNTB_FEAT_DMA))
		return 0;
	n = qr(q, QNTB_REG_DMA_CHAN_COUNT);
	if (!n)
		return 0;
	if (n > 8) {
		dev_err(&pdev->dev, "bad DMA channel count %u\n", n);
		return -ENODEV;
	}
	/* SPEC §10.3: MW offsets need bus address == physical address. */
	if (dom && dom->type != IOMMU_DOMAIN_IDENTITY) {
		dev_info(&pdev->dev, "behind an IOMMU translation; DMA engine not used\n");
		return 0;
	}

	q->dchan = devm_kcalloc(&pdev->dev, n, sizeof(*q->dchan), GFP_KERNEL);
	if (!q->dchan)
		return -ENOMEM;

	dd->dev = &pdev->dev;
	INIT_LIST_HEAD(&dd->channels);
	dma_cap_set(DMA_MEMCPY, dd->cap_mask);
	dma_cap_set(DMA_PRIVATE, dd->cap_mask);
	dd->copy_align = DMAENGINE_ALIGN_1_BYTE;
	dd->directions = BIT(DMA_MEM_TO_MEM);
	dd->residue_granularity = DMA_RESIDUE_GRANULARITY_DESCRIPTOR;
	dd->device_alloc_chan_resources = qntb_alloc_chan_resources;
	dd->device_free_chan_resources = qntb_free_chan_resources;
	dd->device_prep_dma_memcpy = qntb_prep_dma_memcpy;
	dd->device_issue_pending = qntb_issue_pending;
	dd->device_tx_status = qntb_tx_status;
	dd->device_terminate_all = qntb_terminate_all;
	dd->device_synchronize = qntb_synchronize;

	for (i = 0; i < n; i++) {
		struct qntb_dma_chan *c = &q->dchan[i];

		c->q = q;
		c->reg = QNTB_REG_DMA_BASE + i * QNTB_REG_DMA_STRIDE;
		c->vc.desc_free = qntb_desc_free;
		vchan_init(&c->vc, dd);
	}

	ret = dma_async_device_register(dd);
	if (ret) {
		dev_err(&pdev->dev, "DMA register failed: %d\n", ret);
		return ret;
	}
	WRITE_ONCE(q->dma_chan_count, n);	/* the event ISR may now reap */
	q->dma_registered = true;
	dev_info(&pdev->dev, "DMA engine: %u channels\n", n);
	return 0;
}

/* Unregister the dmaengine device. NTB clients have released channels. */
void qntb_dma_remove(struct qntb_dev *q)
{
	if (!q->dma_registered)
		return;
	dma_async_device_unregister(&q->dma);
	q->dma_registered = false;
}

/* After the event IRQ is freed: no tasklet can be scheduled any more. */
void qntb_dma_kill(struct qntb_dev *q)
{
	u32 i;

	for (i = 0; i < q->dma_chan_count; i++)
		tasklet_kill(&q->dchan[i].vc.task);
	WRITE_ONCE(q->dma_chan_count, 0);
}
