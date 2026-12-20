/*
 * Layout smoke test: read fields the config/patches affect and print them, so they can be compared
 * with what userland sees (/proc, /sys). Read-only; no hooks; loads and returns 0.
 *   task_struct   current->comm / pid / tgid            (SCHEDSTATS off etc.)
 *   net_device    eth0, moca0: mtu / flags / dev_addr / ifindex
 *   request_queue sda limits behind the TiVo pad (logical block size, max_hw_sectors, segments)
 *   spinlock      lock/unlock pairs (inlined ll/sc unlock, patches/tivo-spin-unlock-llsc.patch)
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/netdevice.h>
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/spinlock.h>
#include <linux/err.h>

static char *bdev_path = "/dev/sda";
module_param(bdev_path, charp, 0444);

static DEFINE_SPINLOCK(probe_lock);
static unsigned long probe_counter;

static void probe_netdev(const char *name)
{
	struct net_device *dev = dev_get_by_name(&init_net, name);

	if (!dev) {
		printk(KERN_INFO "probe: netdev %s not found\n", name);
		return;
	}
	printk(KERN_INFO "probe: netdev %s ifindex=%d mtu=%u flags=0x%x addr_len=%u addr=%pM tx_queue_len=%lu\n",
	       dev->name, dev->ifindex, dev->mtu, dev->flags, dev->addr_len, dev->dev_addr,
	       dev->tx_queue_len);
	dev_put(dev);
}

static void probe_bdev(void)
{
	struct block_device *bdev = blkdev_get_by_path(bdev_path, FMODE_READ, NULL);
	struct request_queue *q;

	if (IS_ERR(bdev)) {
		printk(KERN_INFO "probe: blkdev_get_by_path(%s) = %ld\n", bdev_path, PTR_ERR(bdev));
		return;
	}
	q = bdev_get_queue(bdev);
	printk(KERN_INFO "probe: %s nr_requests=%lu lbs=%u pbs=%u max_hw_sectors=%u max_sectors=%u max_segments=%u max_segment_size=%u dma_alignment=%d rq_timeout=%u\n",
	       bdev_path, q->nr_requests, queue_logical_block_size(q), queue_physical_block_size(q),
	       queue_max_hw_sectors(q), queue_max_sectors(q), queue_max_segments(q),
	       queue_max_segment_size(q), queue_dma_alignment(q), q->rq_timeout);
	blkdev_put(bdev, FMODE_READ);
}

static int __init probe_init(void)
{
	unsigned long flags;
	int i;

	printk(KERN_INFO "probe: current comm=%s pid=%d tgid=%d\n", current->comm, current->pid, current->tgid);
	for (i = 0; i < 100000; i++) {
		spin_lock_irqsave(&probe_lock, flags);
		probe_counter++;
		spin_unlock_irqrestore(&probe_lock, flags);
		spin_lock(&probe_lock);
		probe_counter++;
		spin_unlock(&probe_lock);
	}
	printk(KERN_INFO "probe: spinlock loops ok counter=%lu lock=0x%08x\n", probe_counter,
	       *(volatile u32 *)&probe_lock);
	probe_netdev("eth0");
	probe_netdev("moca0");
	probe_bdev();
	return 0;
}

static void __exit probe_exit(void)
{
	printk(KERN_INFO "probe: unloaded\n");
}
module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("TiVo Mini kernel layout smoke test");
