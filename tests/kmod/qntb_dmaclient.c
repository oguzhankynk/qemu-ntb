// SPDX-License-Identifier: GPL-2.0-only
/*
 * qntb_dmaclient: dmaengine client that exercises the ntb_hw_qntb DMA
 * provider (driver/qntb_dma.c), including its error path.
 *
 * Loopback setup: ntb_hw_qntb drives both ends, ntb_tool provides the
 * peer's inbound window. Run as one insmod per step:
 *   step=good  copy 4 KiB to the peer through MW0 -> NOERROR
 *   step=fail  (peer window closed) three descriptors queued together:
 *              first -> WRITE_FAILED, the rest -> ABORTED; then a new copy
 *              must succeed (channel restarted)
 *   step=read  copy 4 KiB from the peer through the window, compare it
 *              with the pattern
 * bar and off select the window (fabric: BAR2 or BAR4 at the offset of
 * the outbound window); pattern is the byte written and expected.
 * Results: "qntb_dmaclient: PASS|FAIL ..." and a SUMMARY line. The test
 * runs in module init; rmmod after each step. (A failing init is not used:
 * insmod tools retry a failed load through a second syscall.)
 */
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/module.h>
#include <linux/pci.h>

static char *dev = "0000:00:04.0";
module_param(dev, charp, 0444);
MODULE_PARM_DESC(dev, "PCI name of the qntb end that issues DMA");
static char *step = "good";
module_param(step, charp, 0444);
MODULE_PARM_DESC(step, "good, fail or read");
static int bar = 2;
module_param(bar, int, 0444);
MODULE_PARM_DESC(bar, "MW BAR (2 or 4)");
static ulong off;
module_param(off, ulong, 0444);
MODULE_PARM_DESC(off, "offset in the MW BAR");
static int pattern = 0xa5;
module_param(pattern, int, 0444);
MODULE_PARM_DESC(pattern, "byte to write and expect");

#define LEN	SZ_4K
#define PATTERN	((u8)pattern)

static int passes, fails;

#define CHECK(cond, name, fmt, ...) do {					\
	if (cond) { passes++; pr_info("qntb_dmaclient: PASS %s\n", name); }	\
	else { fails++; pr_info("qntb_dmaclient: FAIL %s: " fmt "\n", name, ##__VA_ARGS__); } \
} while (0)

struct xfer {
	struct completion done;
	enum dmaengine_tx_result result;
	bool called;
};

static void xfer_cb(void *param, const struct dmaengine_result *res)
{
	struct xfer *x = param;

	x->result = res->result;
	x->called = true;
	complete(&x->done);
}

static bool filter(struct dma_chan *chan, void *param)
{
	return !strcmp(dev_name(chan->device->dev), param);
}

static const char *res_name(enum dmaengine_tx_result r)
{
	switch (r) {
	case DMA_TRANS_NOERROR:		return "NOERROR";
	case DMA_TRANS_READ_FAILED:	return "READ_FAILED";
	case DMA_TRANS_WRITE_FAILED:	return "WRITE_FAILED";
	case DMA_TRANS_ABORTED:		return "ABORTED";
	default:			return "?";
	}
}

static int submit(struct dma_chan *chan, dma_addr_t d, dma_addr_t s, struct xfer *x)
{
	struct dma_async_tx_descriptor *tx;

	init_completion(&x->done);
	x->called = false;
	x->result = -1;
	tx = dmaengine_prep_dma_memcpy(chan, d, s, LEN, DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!tx)
		return -EIO;
	tx->callback_result = xfer_cb;
	tx->callback_param = x;
	return dma_submit_error(dmaengine_submit(tx)) ? -EIO : 0;
}

static bool wait_x(struct xfer *x)
{
	return wait_for_completion_timeout(&x->done, 5 * HZ) > 0;
}

static int __init qdc_init(void)
{
	struct dma_chan *chan;
	struct device *d;
	struct pci_dev *pdev;
	dma_cap_mask_t mask;
	dma_addr_t src_dma, dst_dma, mw_dma = DMA_MAPPING_ERROR;
	u8 *src, *dst;
	struct xfer x[4];
	int i;

	dma_cap_zero(mask);
	dma_cap_set(DMA_MEMCPY, mask);
	chan = dma_request_channel(mask, filter, dev);
	if (!chan) {
		pr_info("qntb_dmaclient: FAIL no DMA channel on %s\n", dev);
		pr_info("qntb_dmaclient: SUMMARY 0 passed, 1 failed\n");
		return 0;
	}
	d = chan->device->dev;
	pdev = to_pci_dev(d);
	src = dma_alloc_coherent(d, LEN, &src_dma, GFP_KERNEL);
	dst = dma_alloc_coherent(d, LEN, &dst_dma, GFP_KERNEL);
	if ((bar != 2 && bar != 4) || off + LEN > pci_resource_len(pdev, bar)) {
		CHECK(0, "setup", "bad bar %d off %#lx", bar, off);
		goto out;
	}
	mw_dma = dma_map_resource(d, pci_resource_start(pdev, bar) + off, LEN,
				  DMA_BIDIRECTIONAL, 0);
	if (!src || !dst || dma_mapping_error(d, mw_dma)) {
		CHECK(0, "setup", "allocation or mapping failed");
		goto out;
	}
	memset(src, PATTERN, LEN);

	if (!strcmp(step, "good")) {
		/* Peer window open: copy into it. The shell checks the data. */
		submit(chan, mw_dma, src_dma, &x[0]);
		dma_async_issue_pending(chan);
		CHECK(wait_x(&x[0]) && x[0].result == DMA_TRANS_NOERROR,
		      "local->peer copy NOERROR", "called %d result %s", x[0].called,
		      res_name(x[0].result));
	} else if (!strcmp(step, "read")) {
		/* Peer window open and filled with the pattern: read it back. */
		memset(dst, 0, LEN);
		submit(chan, dst_dma, mw_dma, &x[0]);
		dma_async_issue_pending(chan);
		CHECK(wait_x(&x[0]) && x[0].result == DMA_TRANS_NOERROR &&
		      !memchr_inv(dst, PATTERN, LEN),
		      "peer->local copy", "called %d result %s byte0 %#x",
		      x[0].called, res_name(x[0].result), dst[0]);
	} else {
		/* Peer window closed: first fails, the queued ones are aborted. */
		submit(chan, mw_dma, src_dma, &x[0]);
		submit(chan, dst_dma, src_dma, &x[1]);
		submit(chan, dst_dma, src_dma, &x[2]);
		dma_async_issue_pending(chan);
		for (i = 0; i < 3; i++)
			wait_x(&x[i]);
		CHECK(x[0].called && x[0].result == DMA_TRANS_WRITE_FAILED,
		      "closed window -> WRITE_FAILED", "called %d result %s",
		      x[0].called, res_name(x[0].result));
		CHECK(x[1].called && x[1].result == DMA_TRANS_ABORTED &&
		      x[2].called && x[2].result == DMA_TRANS_ABORTED,
		      "queued behind error -> ABORTED", "%s/%s",
		      res_name(x[1].result), res_name(x[2].result));
		/* The provider restarted the channel: a new copy works. */
		memset(dst, 0, LEN);
		submit(chan, dst_dma, src_dma, &x[3]);
		dma_async_issue_pending(chan);
		CHECK(wait_x(&x[3]) && x[3].result == DMA_TRANS_NOERROR &&
		      !memchr_inv(dst, PATTERN, LEN),
		      "copy after error", "called %d result %s", x[3].called,
		      res_name(x[3].result));
	}
	dmaengine_terminate_sync(chan);

out:
	if (!dma_mapping_error(d, mw_dma))
		dma_unmap_resource(d, mw_dma, LEN, DMA_BIDIRECTIONAL, 0);
	if (src)
		dma_free_coherent(d, LEN, src, src_dma);
	if (dst)
		dma_free_coherent(d, LEN, dst, dst_dma);
	dma_release_channel(chan);
	pr_info("qntb_dmaclient: SUMMARY %d passed, %d failed\n", passes, fails);
	return 0;
}

static void __exit qdc_exit(void)
{
}

module_init(qdc_init);
module_exit(qdc_exit);
MODULE_DESCRIPTION("dmaengine client test for ntb_hw_qntb");
MODULE_LICENSE("GPL");
