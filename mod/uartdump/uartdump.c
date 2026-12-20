/*
 * uartdump: export uartsniff's ring as raw records without disturbing it.
 * /proc/uartdump = count records of { s64 ns; u8 dir; u8 b; u8 pad[6] } (16 bytes, LE), oldest first.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/kallsyms.h>
#include <linux/proc_fs.h>
#include <linux/fs.h>
#include <linux/vmalloc.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

struct ev { s64 ns; u8 dir, b; };
#define RING (1 << 16)
static struct ev **p_ring;
static unsigned *p_head, *p_count;
static spinlock_t *p_lock;

struct snap { size_t len; struct ev *d; };

static int d_open(struct inode *i, struct file *f)
{
	struct snap *s = kzalloc(sizeof(*s), GFP_KERNEL);
	unsigned n, start, k;
	unsigned long flags;
	struct ev *tmp;
	if (!s) return -ENOMEM;
	tmp = vmalloc(sizeof(struct ev) * RING);
	if (!tmp) { kfree(s); return -ENOMEM; }
	spin_lock_irqsave(p_lock, flags);
	n = *p_count; start = (*p_head + RING - n) & (RING - 1);
	for (k = 0; k < n; k++) tmp[k] = (*p_ring)[(start + k) & (RING - 1)];
	spin_unlock_irqrestore(p_lock, flags);
	s->d = tmp; s->len = n * sizeof(struct ev);
	f->private_data = s;
	return 0;
}
static ssize_t d_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	struct snap *s = f->private_data;
	return simple_read_from_buffer(u, n, pos, s->d, s->len);
}
static int d_release(struct inode *i, struct file *f)
{
	struct snap *s = f->private_data;
	vfree(s->d); kfree(s);
	return 0;
}
static const struct file_operations fops = { .owner = THIS_MODULE, .open = d_open, .read = d_read, .release = d_release };

static int __init d_init(void)
{
	p_ring = (void *)kallsyms_lookup_name("uartsniff:ring");
	p_head = (void *)kallsyms_lookup_name("uartsniff:head");
	p_count = (void *)kallsyms_lookup_name("uartsniff:count");
	p_lock = (void *)kallsyms_lookup_name("uartsniff:rlock");
	printk(KERN_INFO "uartdump: ring@%p head@%p count@%p lock@%p sizeof(ev)=%u\n", p_ring, p_head, p_count, p_lock, (unsigned)sizeof(struct ev));
	if (!p_ring || !p_head || !p_count || !p_lock || !*p_ring) return -ENOENT;
	printk(KERN_INFO "uartdump: count=%u head=%u\n", *p_count, *p_head);
	proc_create("uartdump", 0400, NULL, &fops);
	return 0;
}
static void __exit d_exit(void) { remove_proc_entry("uartdump", NULL); }
module_init(d_init);
module_exit(d_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("Raw export of uartsniff ring");
