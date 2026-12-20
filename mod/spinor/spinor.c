/*
 * spinor: raw, read-only access to the TiVo Mini's boot SPI NOR through the BCM7344 HIF_MSPI
 * controller (the same path Broadcom's spi-brcmstb uses), instead of the BSPI memory-mapped
 * boot window. The device kernel has no SPI/MTD, so this pokes the registers directly.
 *
 * Only read opcodes are ever sent (0x9F RDID, 0x05/0x35 RDSR, 0x5A SFDP, 0x03 READ); there is
 * no write path. Per chunk: wait BSPI idle, MAST_N_BOOT=1 (MSPI owns the pins), run the MSPI
 * queue in <=16-byte batches with CS held via CONT, then restore MSPI regs, flush the BSPI
 * prefetch buffers and hand the bus back (MAST_N_BOOT=0). IRQs off for the chunk so nothing on
 * this CPU touches the boot window meanwhile.
 *
 *   /proc/spinor       raw flash image (size from JEDEC capacity byte, or size= param)
 *   /proc/spinor_info  register dump, JEDEC ID, status, SFDP
 *
 * Registers (bchp_common: BCHP_PHYSICAL_OFFSET 0x10000000):
 *   BSPI 0x10003000, HIF_MSPI 0x10003200 (WRITE_LOCK 0x10003380), EBI_CS_SPI_SELECT 0x10000920
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

#define REG_BASE	0x10003000UL	/* BSPI .. HIF_MSPI .. WRITE_LOCK */
#define REG_LEN		0x400
#define EBI_CS_SEL	0x10000920UL

/* BSPI */
#define BSPI_REV	0x000
#define BSPI_MNB	0x008	/* MAST_N_BOOT_CTRL: 1 = MSPI owns the pins */
#define BSPI_BUSY	0x00c
#define BSPI_INTR	0x010
#define BSPI_B0_STAT	0x014
#define BSPI_B0_CTRL	0x018
#define BSPI_B1_STAT	0x01c
#define BSPI_B1_CTRL	0x020
#define BSPI_STRAP	0x024
#define BSPI_FLEX	0x028
#define BSPI_BPC	0x02c
#define BSPI_BPP	0x030
#define BSPI_CMDMODE	0x034
#define BSPI_UPPER	0x038
/* HIF_MSPI */
#define M		0x200
#define SPCR0_LSB	(M + 0x000)
#define SPCR0_MSB	(M + 0x004)
#define SPCR1_LSB	(M + 0x008)
#define SPCR1_MSB	(M + 0x00c)
#define NEWQP		(M + 0x010)
#define ENDQP		(M + 0x014)
#define SPCR2		(M + 0x018)
#define MSTATUS		(M + 0x020)
#define CPTQP		(M + 0x024)
#define TXRAM(i)	(M + 0x040 + 4 * (i))
#define RXRAM(i)	(M + 0x0c0 + 4 * (i))
#define CDRAM(i)	(M + 0x140 + 4 * (i))
#define WRITE_LOCK	0x380

static void __iomem *regs, *ebi;
static DEFINE_MUTEX(spinor_mutex);
static DEFINE_SPINLOCK(spinor_hw_lock);

static int spbr = 8;		/* SCK = 27 MHz / (2 * spbr): 8 -> 1.69 MHz (driver's max) */
module_param(spbr, int, 0444);
static int cs = -1;		/* -1: the CS currently selected in EBI_CS_SPI_SELECT */
module_param(cs, int, 0444);
static uint size;		/* 0: from JEDEC ID */
module_param(size, uint, 0444);

static u8 jedec[3], sr1, sr2;
static u8 sfdp[256];
static struct proc_dir_entry *pde_img;

static inline u32 rd(unsigned off) { return __raw_readl(regs + off); }
static inline void wr(unsigned off, u32 v) { __raw_writel(v, regs + off); (void)__raw_readl(regs + off); }

static int bspi_idle(void)
{
	int i;
	for (i = 0; i < 1000; i++) {
		if (!(rd(BSPI_BUSY) & 1))
			return 0;
		udelay(1);
	}
	return -EIO;
}

/*
 * One SPI transaction (CS asserted throughout): send tx[0..txlen), then clock rxlen bytes
 * into rx. Caller holds spinor_mutex.
 */
static int mspi_txn(const u8 *tx, int txlen, u8 *rx, int rxlen)
{
	unsigned long flags;
	u32 s0l, s0m, s1l, s1m, s2, ebisel;
	int total = txlen + rxlen, done = 0, ret = 0;
	u32 sel;

	spin_lock_irqsave(&spinor_hw_lock, flags);
	if (bspi_idle()) { ret = -EBUSY; goto out_unlocked_bspi; }
	wr(BSPI_MNB, 1);
	udelay(1);

	s0l = rd(SPCR0_LSB); s0m = rd(SPCR0_MSB); s1l = rd(SPCR1_LSB); s1m = rd(SPCR1_MSB);
	s2 = rd(SPCR2);
	ebisel = __raw_readl(ebi);
	sel = (cs >= 0) ? (1u << cs) : (ebisel & 0xff);
	if (!sel)
		sel = 1;
	if ((ebisel & 0xff) != sel) {
		__raw_writel((ebisel & ~0xffu) | sel, ebi);
		(void)__raw_readl(ebi);
		udelay(10);
	}

	wr(SPCR2, 0);
	wr(SPCR1_LSB, 0); wr(SPCR1_MSB, 0);
	wr(SPCR0_LSB, clamp(spbr, 8, 255));
	wr(SPCR0_MSB, 0x80 | (8 << 2) | 3);	/* MSTR, 8 bits, SPI mode 3 */
	wr(MSTATUS, 0);

	while (done < total) {
		int n = min(16, total - done), i, t;
		for (i = 0; i < n; i++) {
			int k = done + i;
			wr(TXRAM(i << 1), k < txlen ? tx[k] : 0xff);
			wr(CDRAM(i), 0x8e);		/* CONT (hold CS) | PCS0 */
		}
		if (done + n == total)
			wr(CDRAM(n - 1), 0x0e);		/* last byte: release CS */
		wr(NEWQP, 0);
		wr(ENDQP, n - 1);
		wr(WRITE_LOCK, 1);
		wr(SPCR2, 0xc0);			/* CONT_AFTER_CMD | SPE, no irq */
		for (t = 0; !(rd(MSTATUS) & 1); t++) {
			if (t > 100000) { ret = -ETIMEDOUT; goto out; }
			udelay(1);
		}
		for (i = 0; i < n; i++) {
			int k = done + i;
			if (k >= txlen)
				rx[k - txlen] = rd(RXRAM((i << 1) + 1)) & 0xff;
		}
		wr(MSTATUS, 0);
		done += n;
	}
out:
	wr(WRITE_LOCK, 0);
	wr(SPCR2, s2);
	wr(SPCR0_LSB, s0l); wr(SPCR0_MSB, s0m); wr(SPCR1_LSB, s1l); wr(SPCR1_MSB, s1m);
	if ((ebisel & 0xff) != sel) {
		__raw_writel(ebisel, ebi);
		(void)__raw_readl(ebi);
		udelay(10);
	}
	/* flush BSPI prefetch (rising edge on b0/b1 flush), give the pins back */
	wr(BSPI_B0_CTRL, 1); wr(BSPI_B1_CTRL, 1); wr(BSPI_B0_CTRL, 0); wr(BSPI_B1_CTRL, 0);
	udelay(1);
	wr(BSPI_MNB, 0);
out_unlocked_bspi:
	spin_unlock_irqrestore(&spinor_hw_lock, flags);
	return ret;
}

static int flash_read(u32 addr, u8 *buf, int len)
{
	u8 cmd[4] = { 0x03, addr >> 16, addr >> 8, addr };
	return mspi_txn(cmd, 4, buf, len);
}

#define CHUNK 4096
static ssize_t img_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	u8 *buf;
	ssize_t ret;
	int n;

	if (*ppos >= size)
		return 0;
	n = min_t(size_t, count, min_t(loff_t, CHUNK, size - *ppos));
	buf = kmalloc(CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	mutex_lock(&spinor_mutex);
	ret = flash_read(*ppos, buf, n);
	mutex_unlock(&spinor_mutex);
	if (!ret) {
		if (copy_to_user(ubuf, buf, n))
			ret = -EFAULT;
		else {
			*ppos += n;
			ret = n;
		}
	}
	kfree(buf);
	return ret;
}

static const struct file_operations img_fops = {
	.owner = THIS_MODULE,
	.read = img_read,
	.llseek = default_llseek,
};

static int info_show(struct seq_file *m, void *v)
{
	int i;
	seq_printf(m, "BSPI rev=%08x mast_n_boot=%08x busy=%08x intr=%08x b0=%08x/%08x b1=%08x/%08x\n",
		   rd(BSPI_REV), rd(BSPI_MNB), rd(BSPI_BUSY), rd(BSPI_INTR), rd(BSPI_B0_STAT),
		   rd(BSPI_B0_CTRL), rd(BSPI_B1_STAT), rd(BSPI_B1_CTRL));
	seq_printf(m, "BSPI strap_override=%08x flex=%08x bpc=%08x bpp=%08x cmd_mode=%08x upper=%08x\n",
		   rd(BSPI_STRAP), rd(BSPI_FLEX), rd(BSPI_BPC), rd(BSPI_BPP), rd(BSPI_CMDMODE), rd(BSPI_UPPER));
	seq_printf(m, "MSPI spcr0=%02x/%02x spcr1=%02x/%02x spcr2=%02x status=%02x newqp=%x endqp=%x write_lock=%x\n",
		   rd(SPCR0_LSB), rd(SPCR0_MSB), rd(SPCR1_LSB), rd(SPCR1_MSB), rd(SPCR2), rd(MSTATUS),
		   rd(NEWQP), rd(ENDQP), rd(WRITE_LOCK));
	seq_printf(m, "EBI_CS_SPI_SELECT=%08x\n", __raw_readl(ebi));
	seq_printf(m, "JEDEC %02x %02x %02x  SR1=%02x SR2=%02x  size=%u (spbr=%d)\nSFDP:\n",
		   jedec[0], jedec[1], jedec[2], sr1, sr2, size, spbr);
	for (i = 0; i < 256; i++)
		seq_printf(m, "%s%02x%s", (i & 15) ? "" : "  ", sfdp[i], (i & 15) == 15 ? "\n" : " ");
	return 0;
}
static int info_open(struct inode *inode, struct file *file) { return single_open(file, info_show, NULL); }
static const struct file_operations info_fops = {
	.owner = THIS_MODULE, .open = info_open, .read = seq_read, .llseek = seq_lseek, .release = single_release,
};

static int __init spinor_init(void)
{
	static const u8 rdid = 0x9f, rdsr = 0x05, rdsr2 = 0x35;
	static const u8 rdsfdp[5] = { 0x5a, 0, 0, 0, 0 };	/* addr 0 + 1 dummy */
	int ret;

	regs = ioremap(REG_BASE, REG_LEN);
	ebi = ioremap(EBI_CS_SEL, 4);
	if (!regs || !ebi) { ret = -ENOMEM; goto fail; }

	printk(KERN_INFO "spinor: BSPI rev=%08x mnb=%08x strap=%08x flex=%08x  MSPI spcr0=%02x/%02x spcr2=%02x  EBI_CS_SPI_SELECT=%08x\n",
	       rd(BSPI_REV), rd(BSPI_MNB), rd(BSPI_STRAP), rd(BSPI_FLEX), rd(SPCR0_LSB), rd(SPCR0_MSB),
	       rd(SPCR2), __raw_readl(ebi));

	mutex_lock(&spinor_mutex);
	ret = mspi_txn(&rdid, 1, jedec, 3);
	if (!ret) ret = mspi_txn(&rdsr, 1, &sr1, 1);
	if (!ret) ret = mspi_txn(&rdsr2, 1, &sr2, 1);
	if (!ret) ret = mspi_txn(rdsfdp, 5, sfdp, 256);
	mutex_unlock(&spinor_mutex);
	if (ret) {
		printk(KERN_ERR "spinor: MSPI transaction failed %d\n", ret);
		goto fail;
	}
	printk(KERN_INFO "spinor: JEDEC %02x %02x %02x SR1=%02x SR2=%02x SFDP sig %02x %02x %02x %02x\n",
	       jedec[0], jedec[1], jedec[2], sr1, sr2, sfdp[0], sfdp[1], sfdp[2], sfdp[3]);
	if (!size) {
		if (jedec[2] >= 0x10 && jedec[2] <= 0x18)	/* 64 KiB .. 16 MiB, 3-byte addressing */
			size = 1u << jedec[2];
		else
			size = 1u << 20;
	}
	pde_img = proc_create("spinor", 0400, NULL, &img_fops);
	if (pde_img)
		pde_img->size = size;
	proc_create("spinor_info", 0444, NULL, &info_fops);
	printk(KERN_INFO "spinor: /proc/spinor %u bytes\n", size);
	return 0;
fail:
	if (regs) iounmap(regs);
	if (ebi) iounmap(ebi);
	return ret;
}

static void __exit spinor_exit(void)
{
	remove_proc_entry("spinor_info", NULL);
	remove_proc_entry("spinor", NULL);
	iounmap(regs);
	iounmap(ebi);
}
module_init(spinor_init);
module_exit(spinor_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("TiVo Mini raw read-only SPI NOR via HIF_MSPI");
