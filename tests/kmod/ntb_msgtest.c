// SPDX-License-Identifier: GPL-2.0-only
/*
 * ntb_msgtest: NTB client for the message register guarantees that a shell
 * test is too slow to check: what the first register read after a message
 * says, and what memory holds at the moment a message arrives.
 *
 * Per NTB device, in /sys/kernel/debug/ntb_msgtest/<device>/:
 *   link   write: Y enables the link, N disables it; read: up mask in hex
 *   send   write "<pidx> <midx> <value>": clears the outbound status bits,
 *          sends the message and reads the message status, then the link
 *          state, in that order, with nothing in between;
 *          read: "<status> <up mask> <us>" in hex, hex, decimal (the time
 *          both operations took)
 *   order  write "<pidx> <count>": count rounds of: fill the outbound window
 *          to pidx with the round number (it goes on from one write of this
 *          file to the next), send it in message 0, wait for the answer
 *          (message 1); read: "<rounds answered> <bad>"
 *   poll   write "<count>": receive count messages 0 by polling MSG_STS with
 *          the event masked, at most poll_s seconds (module parameter);
 *          read: 1 while it polls. It sees a message a few us after
 *          it arrived, much earlier than an interrupt handler
 *   rx     read: "<messages 0 received> <bad>"
 * Every device opens an inbound window of BUF_SIZE bytes for every peer. When
 * message 0 arrives (message event in hardirq, or poll), it compares the
 * sender's whole window with the number in it, the word written last first,
 * before it clears the status bit; a difference counts as bad and is
 * reported in bit 31 of the answer.
 *
 * Needs ntb_hw_qntb in fabric mode: outbound window pidx reaches peer pidx,
 * and lands there in the slot ntb_peer_resource_idx().
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/ntb.h>
#include <linux/pci.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define BUF_SIZE	SZ_4K
#define WORDS		(BUF_SIZE / sizeof(u32))
#define MAX_PEERS	8
#define BAD		BIT(31)

struct msgtest_peer {
	u32 *in;		/* the peer's inbound window */
	dma_addr_t in_dma;
	u32 __iomem *out;	/* our outbound window to it */
};

struct msgtest {
	struct ntb_dev *ntb;
	struct dentry *dir;
	struct msgtest_peer peer[MAX_PEERS];
	unsigned int rx, rx_bad;	/* message event, or poll */
	bool polling;
	struct completion answered;
	u32 answer;
	/* results of the last send and order */
	u64 sts, up;
	s64 us;
	unsigned int done, bad;
	u32 round;
};

static struct dentry *msgtest_root;

static unsigned int poll_s = 120;
module_param(poll_s, uint, 0644);
MODULE_PARM_DESC(poll_s, "longest time one write to poll may take, seconds");

/* Message 0 has arrived: check the window behind it and answer. */
static void msgtest_rx(struct msgtest *mt)
{
	int pidx = 0, i;
	u32 val;

	val = ntb_msg_read(mt->ntb, &pidx, 0);
	for (i = WORDS - 1; i >= 0; i--)
		if (READ_ONCE(mt->peer[pidx].in[i]) != val)
			break;
	mt->rx++;
	if (i >= 0) {
		if (!mt->rx_bad++)
			pr_info("round %u from peer %d: word %d was not written yet\n",
				val, pidx, i);
		val |= BAD;
	}
	ntb_msg_clear_sts(mt->ntb, BIT(0));
	ntb_peer_msg_write(mt->ntb, pidx, 1, val);
}

static void msgtest_event(void *ctx)
{
	struct msgtest *mt = ctx;
	u64 sts = ntb_msg_read_sts(mt->ntb);
	int pidx;

	if ((sts & BIT(0)) && !READ_ONCE(mt->polling))
		msgtest_rx(mt);
	if (sts & BIT(1)) {
		mt->answer = ntb_msg_read(mt->ntb, &pidx, 1);
		ntb_msg_clear_sts(mt->ntb, BIT(1));
		complete(&mt->answered);
	}
}

static const struct ntb_ctx_ops msgtest_ops = {
	.msg_event = msgtest_event,
};

/* Copies a short command from user space. */
static int get_cmd(char *buf, size_t size, const char __user *ubuf, size_t len)
{
	if (len >= size)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	return 0;
}

static int link_show(struct seq_file *s, void *unused)
{
	struct msgtest *mt = s->private;

	seq_printf(s, "%llx\n", ntb_link_is_up(mt->ntb, NULL, NULL));
	return 0;
}

static ssize_t link_write(struct file *f, const char __user *ubuf, size_t len,
			  loff_t *off)
{
	struct msgtest *mt = file_inode(f)->i_private;
	bool enable;
	int ret = kstrtobool_from_user(ubuf, len, &enable);

	if (!ret)
		ret = enable ? ntb_link_enable(mt->ntb, NTB_SPEED_AUTO, NTB_WIDTH_AUTO) :
			       ntb_link_disable(mt->ntb);
	return ret ?: len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(link);

static int send_show(struct seq_file *s, void *unused)
{
	struct msgtest *mt = s->private;

	seq_printf(s, "%llx %llx %lld\n", mt->sts, mt->up, mt->us);
	return 0;
}

static ssize_t send_write(struct file *f, const char __user *ubuf, size_t len,
			  loff_t *off)
{
	struct msgtest *mt = file_inode(f)->i_private;
	int pidx, midx, ret;
	char buf[64];
	ktime_t t0;
	u32 val;

	ret = get_cmd(buf, sizeof(buf), ubuf, len);
	if (ret)
		return ret;
	if (sscanf(buf, "%d %d %i", &pidx, &midx, &val) != 3)
		return -EINVAL;
	ntb_msg_clear_sts(mt->ntb, ntb_msg_outbits(mt->ntb));
	t0 = ktime_get();
	ret = ntb_peer_msg_write(mt->ntb, pidx, midx, val);
	mt->sts = ntb_msg_read_sts(mt->ntb);
	mt->up = ntb_link_is_up(mt->ntb, NULL, NULL);
	mt->us = ktime_us_delta(ktime_get(), t0);
	return ret ?: len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(send);

static int poll_show(struct seq_file *s, void *unused)
{
	struct msgtest *mt = s->private;

	seq_printf(s, "%d\n", READ_ONCE(mt->polling));
	return 0;
}

static ssize_t poll_write(struct file *f, const char __user *ubuf, size_t len,
			  loff_t *off)
{
	struct msgtest *mt = file_inode(f)->i_private;
	unsigned long end = jiffies + poll_s * HZ;
	unsigned int count;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &count);
	if (ret)
		return ret;
	ntb_msg_set_mask(mt->ntb, BIT(0));
	WRITE_ONCE(mt->polling, true);
	while (count && time_before(jiffies, end)) {
		if (ntb_msg_read_sts(mt->ntb) & BIT(0)) {
			msgtest_rx(mt);
			count--;
		}
		cond_resched();
	}
	WRITE_ONCE(mt->polling, false);
	ntb_msg_clear_mask(mt->ntb, BIT(0));
	return count ? -ETIMEDOUT : len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(poll);

static int order_show(struct seq_file *s, void *unused)
{
	struct msgtest *mt = s->private;

	seq_printf(s, "%u %u\n", mt->done, mt->bad);
	return 0;
}

static ssize_t order_write(struct file *f, const char __user *ubuf, size_t len,
			   loff_t *off)
{
	struct msgtest *mt = file_inode(f)->i_private;
	unsigned int count, n;
	int pidx, ret, i;
	char buf[64];

	ret = get_cmd(buf, sizeof(buf), ubuf, len);
	if (ret)
		return ret;
	if (sscanf(buf, "%d %u", &pidx, &count) != 2 || pidx < 0 ||
	    pidx >= ntb_peer_port_count(mt->ntb))
		return -EINVAL;
	mt->done = 0;
	mt->bad = 0;
	for (n = 0; n < count; n++) {
		u32 val = ++mt->round;

		reinit_completion(&mt->answered);
		for (i = 0; i < WORDS; i++)
			iowrite32(val, &mt->peer[pidx].out[i]);
		ret = ntb_peer_msg_write(mt->ntb, pidx, 0, val);
		if (ret)
			return ret;
		if (!wait_for_completion_timeout(&mt->answered, 10 * HZ))
			return -ETIMEDOUT;
		if ((mt->answer & ~BAD) != val)
			return -EPROTO;
		mt->done++;
		mt->bad += !!(mt->answer & BAD);
	}
	return len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(order);

static int rx_show(struct seq_file *s, void *unused)
{
	struct msgtest *mt = s->private;

	seq_printf(s, "%u %u\n", mt->rx, mt->rx_bad);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rx);

static void msgtest_free(struct msgtest *mt)
{
	struct ntb_dev *ntb = mt->ntb;
	int i;

	for (i = 0; i < ntb_peer_port_count(ntb); i++) {
		struct msgtest_peer *p = &mt->peer[i];

		if (p->out)
			iounmap(p->out);
		if (p->in) {
			ntb_mw_clear_trans(ntb, i, ntb_peer_resource_idx(ntb, i));
			dma_free_coherent(&ntb->pdev->dev, BUF_SIZE, p->in, p->in_dma);
		}
	}
	kfree(mt);
}

static int msgtest_probe(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct msgtest *mt;
	int i, ret = -EINVAL;

	if (ntb_msg_count(ntb) < 2 || ntb_peer_port_count(ntb) > MAX_PEERS)
		return -EINVAL;
	mt = kzalloc(sizeof(*mt), GFP_KERNEL);
	if (!mt)
		return -ENOMEM;
	mt->ntb = ntb;
	init_completion(&mt->answered);
	for (i = 0; i < ntb_peer_port_count(ntb); i++) {
		struct msgtest_peer *p = &mt->peer[i];
		resource_size_t size;
		phys_addr_t phys;

		ret = ntb_peer_mw_get_addr(ntb, i, &phys, &size);
		if (ret)
			goto err;
		ret = -ENOMEM;
		p->out = ioremap_wc(phys, BUF_SIZE);
		if (!p->out)
			goto err;
		p->in = dma_alloc_coherent(&ntb->pdev->dev, BUF_SIZE, &p->in_dma,
					   GFP_KERNEL);
		if (!p->in)
			goto err;
		ret = ntb_mw_set_trans(ntb, i, ntb_peer_resource_idx(ntb, i),
				       p->in_dma, BUF_SIZE);
		if (ret)
			goto err;
	}
	ret = ntb_set_ctx(ntb, mt, &msgtest_ops);
	if (ret)
		goto err;
	ntb_msg_clear_sts(ntb, ntb_msg_inbits(ntb) | ntb_msg_outbits(ntb));
	ntb_msg_clear_mask(ntb, BIT(0) | BIT(1));
	mt->dir = debugfs_create_dir(dev_name(&ntb->dev), msgtest_root);
	debugfs_create_file("link", 0600, mt->dir, mt, &link_fops);
	debugfs_create_file("send", 0600, mt->dir, mt, &send_fops);
	debugfs_create_file("order", 0600, mt->dir, mt, &order_fops);
	debugfs_create_file("poll", 0600, mt->dir, mt, &poll_fops);
	debugfs_create_file("rx", 0400, mt->dir, mt, &rx_fops);
	return 0;

err:
	msgtest_free(mt);
	return ret;
}

static void msgtest_remove(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct msgtest *mt = ntb->ctx;

	debugfs_remove_recursive(mt->dir);
	ntb_msg_set_mask(ntb, ntb_msg_inbits(ntb));
	ntb_clear_ctx(ntb);	/* no callback runs after this */
	ntb_link_disable(ntb);
	msgtest_free(mt);
}

static struct ntb_client msgtest_client = {
	.ops = {
		.probe = msgtest_probe,
		.remove = msgtest_remove,
	},
};

static int __init msgtest_init(void)
{
	int ret;

	msgtest_root = debugfs_create_dir(KBUILD_MODNAME, NULL);
	ret = ntb_register_client(&msgtest_client);
	if (ret)
		debugfs_remove_recursive(msgtest_root);
	return ret;
}
module_init(msgtest_init);

static void __exit msgtest_exit(void)
{
	ntb_unregister_client(&msgtest_client);
	debugfs_remove_recursive(msgtest_root);
}
module_exit(msgtest_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NTB client that checks message status and ordering");
