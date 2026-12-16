// SPDX-License-Identifier: GPL-2.0-only
/*
 * ntb_linkrec: NTB client that records what clients see at link events.
 *
 * At every link_event callback it stores ntb_link_is_up(), the peer link
 * mask a client gets inside the callback, so a test can check exactly which
 * peers a client saw go down, including a down that is reported only for
 * the length of one callback. Per NTB device, in
 * /sys/kernel/debug/ntb_linkrec/<device>/:
 *   link    read: one Y/N per pidx (as ntb_tool), write: Y enables the
 *           link, N disables it
 *   record  one line per callback since probe: "<n> <mask in hex>"
 *   badidx  read: what the peer scratchpad ops return for a bad index,
 *           which no in-tree client passes: "<r1> <r2> <r3> <w1> <w2> <w3>",
 *           r = ntb_peer_spad_read() in hex, w = ntb_peer_spad_write(),
 *           for (pidx, sidx) = (peer count, 0), (-1, 0), (0, spad count)
 *   badmsg  read: the same for the message ops:
 *           "<count> <in> <out> <w1> <w2> <w3> <r1> <r2>",
 *           count, in, out = ntb_msg_count(), _inbits(), _outbits() (hex),
 *           w = ntb_peer_msg_write() for (pidx, midx) = (peer count, 0),
 *           (-1, 0), (0, msg count), r = ntb_msg_read() in hex for midx =
 *           msg count, -1
 * The record keeps the first RECORD_LEN callbacks and counts the rest.
 */
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/ntb.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define RECORD_LEN	4096
#define MAX_PEERS	64

struct linkrec {
	struct ntb_dev *ntb;
	struct dentry *dir;
	spinlock_t lock;	/* the record; link_event runs in hardirq */
	unsigned int n;		/* callbacks so far */
	u64 rec[RECORD_LEN];
};

static struct dentry *linkrec_root;

static void linkrec_event(void *ctx)
{
	struct linkrec *lr = ctx;
	u64 up = ntb_link_is_up(lr->ntb, NULL, NULL);
	unsigned long flags;

	spin_lock_irqsave(&lr->lock, flags);
	if (lr->n < RECORD_LEN)
		lr->rec[lr->n] = up;
	lr->n++;
	spin_unlock_irqrestore(&lr->lock, flags);
}

static const struct ntb_ctx_ops linkrec_ops = {
	.link_event = linkrec_event,
};

static int record_show(struct seq_file *s, void *unused)
{
	struct linkrec *lr = s->private;
	unsigned int i, n;
	u64 *copy;

	copy = kmalloc_array(RECORD_LEN, sizeof(*copy), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	spin_lock_irq(&lr->lock);
	n = lr->n;
	memcpy(copy, lr->rec, min(n, RECORD_LEN) * sizeof(*copy));
	spin_unlock_irq(&lr->lock);
	for (i = 0; i < min(n, RECORD_LEN); i++)
		seq_printf(s, "%u %llx\n", i, copy[i]);
	if (n > RECORD_LEN)
		seq_printf(s, "%u callbacks not recorded\n", n - RECORD_LEN);
	kfree(copy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(record);

static ssize_t link_read(struct file *f, char __user *ubuf, size_t len,
			 loff_t *off)
{
	struct linkrec *lr = f->private_data;
	int i, peers = ntb_peer_port_count(lr->ntb);
	u64 up = ntb_link_is_up(lr->ntb, NULL, NULL);
	char buf[MAX_PEERS + 2] = {};

	for (i = 0; i < peers && i < MAX_PEERS; i++)
		buf[i] = up & BIT_ULL(i) ? 'Y' : 'N';
	buf[i] = '\n';
	return simple_read_from_buffer(ubuf, len, off, buf, i + 1);
}

static ssize_t link_write(struct file *f, const char __user *ubuf, size_t len,
			  loff_t *off)
{
	struct linkrec *lr = f->private_data;
	bool enable;
	int ret;

	ret = kstrtobool_from_user(ubuf, len, &enable);
	if (ret)
		return ret;
	ret = enable ? ntb_link_enable(lr->ntb, NTB_SPEED_AUTO, NTB_WIDTH_AUTO) :
		       ntb_link_disable(lr->ntb);
	return ret ?: len;
}

static const struct file_operations link_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = link_read,
	.write = link_write,
};

static int badidx_show(struct seq_file *s, void *unused)
{
	struct linkrec *lr = s->private;
	struct ntb_dev *ntb = lr->ntb;
	int pc = ntb_peer_port_count(ntb), sc = ntb_spad_count(ntb);

	seq_printf(s, "%x %x %x %d %d %d\n",
		   ntb_peer_spad_read(ntb, pc, 0),
		   ntb_peer_spad_read(ntb, -1, 0),
		   ntb_peer_spad_read(ntb, 0, sc),
		   ntb_peer_spad_write(ntb, pc, 0, 1),
		   ntb_peer_spad_write(ntb, -1, 0, 1),
		   ntb_peer_spad_write(ntb, 0, sc, 1));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(badidx);

static int badmsg_show(struct seq_file *s, void *unused)
{
	struct linkrec *lr = s->private;
	struct ntb_dev *ntb = lr->ntb;
	int pc = ntb_peer_port_count(ntb), mc = ntb_msg_count(ntb), pidx;

	seq_printf(s, "%d %llx %llx %d %d %d %x %x\n", mc,
		   ntb_msg_inbits(ntb), ntb_msg_outbits(ntb),
		   ntb_peer_msg_write(ntb, pc, 0, 1),
		   ntb_peer_msg_write(ntb, -1, 0, 1),
		   ntb_peer_msg_write(ntb, 0, mc, 1),
		   ntb_msg_read(ntb, &pidx, mc),
		   ntb_msg_read(ntb, &pidx, -1));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(badmsg);

static int linkrec_probe(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct linkrec *lr;
	int ret;

	lr = kzalloc(sizeof(*lr), GFP_KERNEL);
	if (!lr)
		return -ENOMEM;
	lr->ntb = ntb;
	spin_lock_init(&lr->lock);
	ret = ntb_set_ctx(ntb, lr, &linkrec_ops);
	if (ret) {
		kfree(lr);
		return ret;
	}
	lr->dir = debugfs_create_dir(dev_name(&ntb->dev), linkrec_root);
	debugfs_create_file("link", 0600, lr->dir, lr, &link_fops);
	debugfs_create_file("record", 0400, lr->dir, lr, &record_fops);
	debugfs_create_file("badidx", 0400, lr->dir, lr, &badidx_fops);
	debugfs_create_file("badmsg", 0400, lr->dir, lr, &badmsg_fops);
	return 0;
}

static void linkrec_remove(struct ntb_client *client, struct ntb_dev *ntb)
{
	struct linkrec *lr = ntb->ctx;

	debugfs_remove_recursive(lr->dir);
	ntb_clear_ctx(ntb);	/* no callback runs after this */
	ntb_link_disable(ntb);
	kfree(lr);
}

static struct ntb_client linkrec_client = {
	.ops = {
		.probe = linkrec_probe,
		.remove = linkrec_remove,
	},
};

static int __init linkrec_init(void)
{
	int ret;

	linkrec_root = debugfs_create_dir(KBUILD_MODNAME, NULL);
	ret = ntb_register_client(&linkrec_client);
	if (ret)
		debugfs_remove_recursive(linkrec_root);
	return ret;
}
module_init(linkrec_init);

static void __exit linkrec_exit(void)
{
	ntb_unregister_client(&linkrec_client);
	debugfs_remove_recursive(linkrec_root);
}
module_exit(linkrec_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NTB client that records the link state at link events");
