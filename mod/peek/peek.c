/*
 * peek: read-only register / kernel-memory inspector for the TiVo Mini (BCM7344).
 *
 *   echo "10404100 18" > /proc/peek; cat /proc/peek    # 0x18 words of phys regs (0x10000000-0x10ffffff)
 *   echo "sym brcm_base_baud0 1" > /proc/peek          # words at a kallsyms symbol (kernel memory)
 *   cat /proc/uarts                                    # UARTA/B/C config + baud, pinmux, UART router
 *
 * Reads only, except /proc/uarts, which flips LCR.DLAB for ~1 us (IRQs off) to read the divisor.
 * Beware read side effects on some registers (RX FIFOs, clear-on-read status).
 *
 * A word that can't be read shows as --------: a register that doesn't exist, or unmapped memory. Such a read ends in a bus
 * error, on which the stock kernel panics ("Bus error induced panic"). do_be() first asks board_be_handler, which is unused on
 * the Mini, so that is where we catch the errors of our own reads; anyone else's go on to the kernel. get_dbe() covers the
 * precise ones (the exception points at our load), and for one that arrives later the handler just returns. All seen so far
 * were late. About 1 in 600 went to the CPU that didn't do the read, so stop_machine() parks that one, and during a read we take
 * the errors of both. Each word is read alone, with interrupts off and a sync after it, so an error in that window is ours.
 * Not covered: a read that the bus never answers. That still hangs the CPU.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/kallsyms.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/stop_machine.h>
#include <asm/paccess.h>
#include <asm/traps.h>

#define REG_LO 0x10000000UL
#define REG_HI 0x11000000UL
#define MAXW   1024

static DEFINE_MUTEX(peek_mutex);
static unsigned long req_addr = 0x10404100;	/* SUN_TOP_CTRL_PIN_MUX_CTRL_0 */
static unsigned int req_count = 0x18;
static int req_is_sym;
static char req_sym[KSYM_NAME_LEN];

/* ---- reads that survive a bus error ---- */

static int (**p_be_handler)(struct pt_regs *regs, int is_fixup);	/* board_be_handler: not exported */
static struct { int on; atomic_t hits; unsigned long epc, cause; } guard;	/* the read in progress */
static struct { unsigned precise, late; unsigned long epc, cause; } seen;	/* all errors so far, and the last one */

static int on_bus_error(struct pt_regs *regs, int is_fixup)
{
	/* what do_be() does without a handler. The hits limit is for an error that keeps coming back */
	if (!ACCESS_ONCE(guard.on) || atomic_inc_return(&guard.hits) > 100) return is_fixup ? MIPS_BE_FIXUP : MIPS_BE_FATAL;
	guard.epc = regs->cp0_epc; guard.cause = regs->cp0_cause;
	return is_fixup ? MIPS_BE_FIXUP : MIPS_BE_DISCARD;
}

struct word { void __iomem *p; u32 val; };
static int read_stopped(void *arg)		/* interrupts are off, on both CPUs. 0, or -EIO for a bus error */
{
	struct word *w = arg;
	int err;

	w->val = 0;
	atomic_set(&guard.hits, 0);
	__sync();				/* anything still on its way is not ours */
	ACCESS_ONCE(guard.on) = 1;
	__sync();
	err = get_dbe(w->val, (u32 __force *)w->p);
	__sync();
	udelay(2);
	ACCESS_ONCE(guard.on) = 0;
	__sync();
	if (!atomic_read(&guard.hits)) return 0;
	if (err) seen.precise++; else seen.late++;
	seen.epc = guard.epc; seen.cause = guard.cause;
	return -EIO;
}

static int read_word(void __iomem *p, u32 *val)
{
	struct word w = { .p = p };
	int err = stop_machine(read_stopped, &w, NULL);
	*val = w.val;
	return err;
}

static int peek_show(struct seq_file *m, void *v)
{
	unsigned int i, bad = 0;
	u32 w;
	mutex_lock(&peek_mutex);
	if (req_is_sym) {
		unsigned long a = kallsyms_lookup_name(req_sym);
		if (!a) {
			seq_printf(m, "symbol %s not found\n", req_sym);
		} else {
			seq_printf(m, "%s = %08lx\n", req_sym, a);
			for (i = 0; i < req_count; i++) {
				if (!(i & 3)) seq_printf(m, "%08lx:", a + 4 * i);
				if (probe_kernel_read(&w, (void *)(a + 4 * i), 4)) seq_puts(m, " --------");
				else seq_printf(m, " %08x", w);
				if ((i & 3) == 3 || i == req_count - 1) seq_putc(m, '\n');
			}
		}
	} else {
		void __iomem *p = ioremap(req_addr, req_count * 4);
		if (!p) {
			seq_printf(m, "ioremap %08lx failed\n", req_addr);
		} else {
			for (i = 0; i < req_count; i++) {
				if (!(i & 3)) seq_printf(m, "%08lx:", req_addr + 4 * i);
				if (read_word(p + 4 * i, &w)) { seq_puts(m, " --------"); bad++; }
				else seq_printf(m, " %08x", w);
				if ((i & 3) == 3 || i == req_count - 1) seq_putc(m, '\n');
			}
			iounmap(p);
			if (bad) seq_printf(m, "%u bus errors (since loading: %u precise, %u late; last epc %08lx cause %08lx)\n",
					    bad, seen.precise, seen.late, seen.epc, seen.cause);
		}
	}
	mutex_unlock(&peek_mutex);
	return 0;
}

static ssize_t peek_write(struct file *f, const char __user *ubuf, size_t len, loff_t *ppos)
{
	char buf[KSYM_NAME_LEN + 32], name[KSYM_NAME_LEN];
	unsigned long a; unsigned int c = 1;
	size_t n = min(len, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = 0;
	mutex_lock(&peek_mutex);
	if (sscanf(buf, "sym %127s %x", name, &c) >= 1) {
		strlcpy(req_sym, name, sizeof(req_sym));
		req_is_sym = 1;
		req_count = clamp(c, 1u, 256u);
	} else if (sscanf(buf, "%lx %x", &a, &c) >= 1) {
		a &= ~3UL;
		if (a < REG_LO || a >= REG_HI) { mutex_unlock(&peek_mutex); return -EINVAL; }
		c = clamp(c, 1u, (unsigned int)MAXW);
		if (a + 4 * c > REG_HI) c = (REG_HI - a) / 4;
		req_addr = a; req_count = c; req_is_sym = 0;
	} else {
		mutex_unlock(&peek_mutex);
		return -EINVAL;
	}
	mutex_unlock(&peek_mutex);
	return len;
}

/* ---- UARTs (8250, 4-byte register stride) ---- */
static const struct { const char *name; unsigned long base; } uarts[] = {
	{ "UARTA(ttyS0)", 0x10406900 }, { "UARTB(ttyS1)", 0x10406940 }, { "UARTC(ttyS2)", 0x10406980 },
};
#define U_DLL 0x00
#define U_DLH 0x04
#define U_IER 0x04
#define U_LCR 0x0c
#define U_MCR 0x10
#define U_MSR 0x18
#define U_SCR 0x1c

static int uarts_show(struct seq_file *m, void *v)
{
	unsigned long *bb = (unsigned long *)kallsyms_lookup_name("brcm_base_baud0");
	unsigned long base_baud = bb ? *bb : 0;
	void __iomem *sun = ioremap(0x10404100, 0x300), *aon = ioremap(0x10408500, 0x20);
	int i;

	seq_printf(m, "brcm_base_baud0=%lu (UART clock %lu Hz)\n", base_baud, base_baud * 16);
	for (i = 0; i < ARRAY_SIZE(uarts); i++) {
		void __iomem *u = ioremap(uarts[i].base, 0x20);
		unsigned long flags;
		u32 lcr, dll, dlh, ier, mcr, msr, scr, div;
		if (!u) continue;
		local_irq_save(flags);
		lcr = __raw_readl(u + U_LCR) & 0xff;
		ier = __raw_readl(u + U_IER) & 0xff;
		__raw_writel(lcr | 0x80, u + U_LCR);
		dll = __raw_readl(u + U_DLL) & 0xff;
		dlh = __raw_readl(u + U_DLH) & 0xff;
		__raw_writel(lcr, u + U_LCR);
		(void)__raw_readl(u + U_LCR);
		local_irq_restore(flags);
		mcr = __raw_readl(u + U_MCR) & 0xff;
		msr = __raw_readl(u + U_MSR) & 0xff;
		scr = __raw_readl(u + U_SCR) & 0xff;
		div = (dlh << 8) | dll;
		seq_printf(m, "%s @%08lx: LCR=%02x (%d%c%d) IER=%02x MCR=%02x MSR=%02x SCR=%02x div=%u -> %lu baud\n",
			   uarts[i].name, uarts[i].base, lcr, 5 + (lcr & 3),
			   (lcr & 8) ? ((lcr & 0x10) ? 'E' : 'O') : 'N', (lcr & 4) ? 2 : 1,
			   ier, mcr, msr, scr, div, div ? base_baud / div : 0);
		iounmap(u);
	}
	if (sun) {
		u32 p17 = __raw_readl(sun + 0x44);
		seq_printf(m, "SUN_TOP PIN_MUX_CTRL_17=%08x: txdb=%x rxdb=%x txda=%x rxda=%x (0 = UART function)\n",
			   p17, p17 >> 28, (p17 >> 24) & 0xf, (p17 >> 12) & 0xf, (p17 >> 8) & 0xf);
		seq_printf(m, "SUN_TOP UART_ROUTER_SEL=%08x (per-port nibble: 0 = CPU UART, 1 AUDIO_FP, 2-4 SVD0, 5 SID)\n",
			   __raw_readl(sun + 0x29c));
		seq_printf(m, "SUN_TOP TEST_PORT_CTRL=%08x\n", __raw_readl(sun + 0x280));
		iounmap(sun);
	}
	if (aon) {
		u32 a0 = __raw_readl(aon);
		seq_printf(m, "AON PIN_MUX_CTRL_0=%08x: aon_gpio_00=%x aon_gpio_01=%x aon_gpio_02=%x aon_gpio_03=%x (3 = UARTC RXD/TXD/CTS/RTS)\n",
			   a0, a0 & 0xf, (a0 >> 4) & 0xf, (a0 >> 8) & 0xf, (a0 >> 12) & 0xf);
		iounmap(aon);
	}
	return 0;
}

/* a full request is up to 11.8 KB of text. seq_file would start with 4 KB and call show again with a bigger buffer each time, which
 * reads every register again: so hand it a buffer that is big enough (3.3 has no single_open_size) */
static int peek_open(struct inode *i, struct file *f)
{
	char *buf = kmalloc(16384, GFP_KERNEL);
	int rc;
	if (!buf) return -ENOMEM;
	rc = single_open(f, peek_show, NULL);
	if (rc) { kfree(buf); return rc; }
	((struct seq_file *)f->private_data)->buf = buf;
	((struct seq_file *)f->private_data)->size = 16384;
	return 0;
}
static int uarts_open(struct inode *i, struct file *f) { return single_open(f, uarts_show, NULL); }
static const struct file_operations peek_fops = {
	.owner = THIS_MODULE, .open = peek_open, .read = seq_read, .write = peek_write,
	.llseek = seq_lseek, .release = single_release,
};
static const struct file_operations uarts_fops = {
	.owner = THIS_MODULE, .open = uarts_open, .read = seq_read, .llseek = seq_lseek, .release = single_release,
};

static int __init peek_init(void)
{
	p_be_handler = (void *)kallsyms_lookup_name("board_be_handler");
	if (!p_be_handler || *p_be_handler) {
		pr_err("peek: board_be_handler is %s: not loading\n", p_be_handler ? "in use" : "missing");
		return -EBUSY;
	}
	*p_be_handler = on_bus_error;
	proc_create("peek", 0600, NULL, &peek_fops);
	proc_create("uarts", 0400, NULL, &uarts_fops);
	return 0;
}
static void __exit peek_exit(void)
{
	remove_proc_entry("uarts", NULL);
	remove_proc_entry("peek", NULL);
	*p_be_handler = NULL;
	synchronize_sched();		/* a CPU with a bus error of its own may still be in on_bus_error() */
}
module_init(peek_init);
module_exit(peek_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("TiVo Mini read-only register/kernel peek");
