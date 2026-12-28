/*
 * crashlog: keep the kernel's last words across a crash reboot on the TiVo Mini (BCM7344).
 *
 *   insmod crashlog.ko       after a crash: picks up what the previous boot left. Then waits for the next crash
 *   cat /proc/crashlog       when, and the trace
 *   echo clear > /proc/crashlog
 *
 * The Mini's kernel stores nothing when it panics (the Bolt's writes its log to flash, and it ends up in /var/log/kernel).
 * RAM is no help: it reads as noise after every reset. What does survive is a 512-byte RAM in the always-on block, AON_CTRL
 * SYSTEM_DATA_RAM at 10408200, until the power goes. The stock kernel uses its first words, for suspend, and the bootloader writes
 * three in the middle at every start. We take the other 468 bytes. That is about 1 KB of compressed text, so only the lines that
 * say most are kept: the panic message, the reason, epc, ra, cause, bad address, process and call trace. Not the registers, the stack dump or the code. If it still doesn't fit, the
 * end of the call trace goes. The log of the time before the crash is on disk anyway, in /var/log/kernel.
 *
 * It must be loaded before the crash. A hang that ends in a watchdog reset leaves nothing: the kernel never got to say anything.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kmsg_dump.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/zlib.h>
#include <linux/crc32.h>
#include <linux/time.h>
#include <linux/ctype.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

#define AON_RAM	0x10408200
#define ROOM	468			/* bytes: 117 of its 128 words */
/* our word i, leaving out 0-7 (the kernel's suspend code) and 83-85 (offset 14c, the bootloader) */
#define WORD(i)	(ram + 8 + (i) + ((i) >= 83 - 8 ? 3 : 0))
#define MAGIC	0x474c5243		/* "CRLG" */

struct saved {
	u32 magic, crc;			/* crc of everything after it */
	u32 time, uptime;		/* seconds */
	u16 rawlen, len;		/* text, deflated */
	u8 data[ROOM - 20];
};
static u32 __iomem *ram;
static union { struct saved s; u32 w[ROOM / 4]; } out;

/* everything the crash path needs is allocated beforehand */
#define TAIL	12288			/* how far back in the log to look */
#define TEXT	3072
static char *tail, *text;
static z_stream z;
#define WBITS	(-12)			/* raw deflate, 4 KB window */
#define MEMLVL	4
static DEFINE_SPINLOCK(busy);

static char *last;			/* what we found at load */
static u32 last_time, last_up;
static int stale;			/* found something, but damaged */
static DEFINE_MUTEX(last_mutex);

/* ---- choosing what to keep ---- */

static int starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }

/* where the interesting part starts. die() prints "<any text>[#1]:", and a register dump without die() starts with "Cpu 0" */
static int is_reason(const char *l)
{
	return strstr(l, "Unable to handle kernel") || strstr(l, "bus error, epc") || strstr(l, "[#") || starts(l, "Cpu ") ||
	       strstr(l, "BUG:") || strstr(l, "Oops") || strstr(l, "Kernel panic");
}

static int is_noise(const char *l)
{
	const char *p = l;
	if (*l == '$' || starts(l, "Hi ") || starts(l, "Lo ") || starts(l, "Stack :") || starts(l, "Code:") || starts(l, "PrId") ||
	    starts(l, "Modules linked") || starts(l, "Cpu ") || starts(l, "Call Trace") || starts(l, "---[") || strstr(l, "ot tainted") || strstr(l, "Tainted"))
		return 1;
	while (isxdigit(*p) || isspace(*p)) p++;	/* more of the stack dump, or an empty line */
	return !*p;
}

static unsigned put(unsigned n, const char *l)
{
	const char *cut;
	while (isspace(*l)) l++;
	if (starts(l, "[<") && (cut = strstr(l, ">] "))) l = cut + 3;		/* the symbol says it all */
	cut = starts(l, "Process ") ? strstr(l, ", threadinfo") : NULL;
	n += scnprintf(text + n, TEXT - n, "%.*s%s\n", cut ? (int)(cut - l) : 200, l, cut ? ")" : "");
	return n;
}

/* tail: whole log lines, each ending in \n. Fills text, returns its length */
static unsigned pick(void)
{
	char *l, *next, *from = NULL, *panic = NULL;
	unsigned n = 0;

	for (l = tail; *l; l = next) {				/* split into strings, drop the <level> */
		next = strchr(l, '\n');
		if (!next) next = l + strlen(l); else *next++ = 0;
		if (l[0] == '<' && isdigit(l[1]) && l[2] == '>') { l[0] = l[1] = l[2] = ' '; l += 3; }
		if (!from && is_reason(l)) from = l;
		if (strstr(l, "Kernel panic")) panic = l;
		if (next == l) break;
	}
	if (!from) return 0;
	if (panic) n = put(n, panic);
	for (l = from; l < tail + TAIL && *l; l = next) {
		next = l + strlen(l) + 1;
		while (next < tail + TAIL && !*next && next[1]) next++;		/* skip empty lines */
		while (*l == ' ' && l[1]) l++;
		if (l != panic && !is_noise(l)) n = put(n, l);
	}
	return n;
}

/* deflate the first n characters of text into out. Returns the size, 0 if it doesn't fit */
static unsigned squeeze(unsigned n)
{
	if (zlib_deflateReset(&z) != Z_OK) return 0;
	z.next_in = text; z.avail_in = n;
	z.next_out = out.s.data; z.avail_out = sizeof(out.s.data);
	return zlib_deflate(&z, Z_FINISH) == Z_STREAM_END ? sizeof(out.s.data) - z.avail_out : 0;
}

static void crash(struct kmsg_dumper *d, enum kmsg_dump_reason why, const char *s1, unsigned long l1, const char *s2, unsigned long l2)
{
	unsigned a, b, lo, hi, n, i;
	unsigned long flags;

	if (why != KMSG_DUMP_PANIC && why != KMSG_DUMP_OOPS) return;
	if (!spin_trylock_irqsave(&busy, flags)) return;
	b = min(l2, (unsigned long)TAIL - 1);
	a = min(l1, (unsigned long)TAIL - 1 - b);
	memset(tail, 0, TAIL + 2);
	memcpy(tail, s1 + l1 - a, a);
	memcpy(tail + a, s2 + l2 - b, b);
	n = pick();
	if (n) {
		for (lo = 0, hi = n; lo < hi; ) {	/* the most text that fits */
			unsigned mid = (lo + hi + 1) / 2;
			if (squeeze(mid)) lo = mid; else hi = mid - 1;
		}
		memset(&out, 0, sizeof(out));
		out.s.len = squeeze(lo);
		out.s.rawlen = lo;
		out.s.time = get_seconds();
		out.s.uptime = (u32)jiffies_to_msecs(jiffies - INITIAL_JIFFIES) / 1000;
		out.s.crc = crc32_le(~0, (u8 *)&out.s.time, ROOM - 8);
		__raw_writel(0, WORD(0));		/* not valid until it is complete */
		for (i = 1; i < ROOM / 4; i++) __raw_writel(out.w[i], WORD(i));
		wmb();
		__raw_writel(MAGIC, WORD(0));
		(void)__raw_readl(WORD(0));
	}
	spin_unlock_irqrestore(&busy, flags);
}
static struct kmsg_dumper dumper = { .dump = crash };

/* ---- the previous crash ---- */

static int pick_up(void)
{
	z_stream in = { };
	int i, rc = 0;

	for (i = 0; i < ROOM / 4; i++) out.w[i] = __raw_readl(WORD(i));
	if (out.s.magic != MAGIC) return 0;
	stale = 1;
	if (out.s.crc != crc32_le(~0, (u8 *)&out.s.time, ROOM - 8) || out.s.len > sizeof(out.s.data) || out.s.rawlen > TEXT) return 0;
	last = kzalloc(out.s.rawlen + 1, GFP_KERNEL);
	in.workspace = vmalloc(zlib_inflate_workspacesize());
	if (!last || !in.workspace) rc = -ENOMEM;
	else if (zlib_inflateInit2(&in, WBITS) == Z_OK) {
		in.next_in = out.s.data; in.avail_in = out.s.len;
		in.next_out = last; in.avail_out = out.s.rawlen;
		if (zlib_inflate(&in, Z_FINISH) == Z_STREAM_END) stale = 0;
		zlib_inflateEnd(&in);
	}
	vfree(in.workspace);
	if (stale) { kfree(last); last = NULL; }
	last_time = out.s.time; last_up = out.s.uptime;
	return rc;
}

static int cl_show(struct seq_file *m, void *v)
{
	struct tm tm;
	mutex_lock(&last_mutex);
	if (last) {
		time_to_tm(last_time, 0, &tm);
		seq_printf(m, "crash at %04ld-%02d-%02d %02d:%02d:%02d UTC, %u s after boot\n%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			   tm.tm_hour, tm.tm_min, tm.tm_sec, last_up, last);
	} else seq_puts(m, stale ? "a crash was saved, but it is damaged\n" : "no crash saved\n");
	mutex_unlock(&last_mutex);
	return 0;
}

static ssize_t cl_write(struct file *f, const char __user *u, size_t len, loff_t *pos)
{
	char cmd[8] = "";
	unsigned long flags;
	if (len > 7 || copy_from_user(cmd, u, len) || strcmp(strim(cmd), "clear")) return -EINVAL;
	mutex_lock(&last_mutex);
	kfree(last); last = NULL; stale = 0;
	spin_lock_irqsave(&busy, flags);
	__raw_writel(0, WORD(0));
	spin_unlock_irqrestore(&busy, flags);
	mutex_unlock(&last_mutex);
	return len;
}

static int cl_open(struct inode *i, struct file *f) { return single_open(f, cl_show, NULL); }
static const struct file_operations cl_fops = {
	.owner = THIS_MODULE, .open = cl_open, .read = seq_read, .write = cl_write, .llseek = seq_lseek, .release = single_release,
};

static void cleanup(void)
{
	kfree(last); vfree(tail); vfree(text); vfree(z.workspace);
	if (ram) iounmap(ram);
}

static int __init cl_init(void)
{
	int rc = -ENOMEM;
	BUILD_BUG_ON(sizeof(struct saved) != ROOM);
	ram = ioremap(AON_RAM, 512);
	tail = vzalloc(TAIL + 2); text = vzalloc(TEXT);
	z.workspace = vzalloc(zlib_deflate_workspacesize(-WBITS, MEMLVL));
	if (!ram || !tail || !text || !z.workspace) goto fail;
	if (zlib_deflateInit2(&z, 9, Z_DEFLATED, WBITS, MEMLVL, Z_DEFAULT_STRATEGY) != Z_OK) { rc = -EINVAL; goto fail; }
	rc = pick_up();
	if (rc) goto fail;
	if (!proc_create("crashlog", 0600, NULL, &cl_fops)) { rc = -ENOMEM; goto fail; }
	rc = kmsg_dump_register(&dumper);
	if (rc) { remove_proc_entry("crashlog", NULL); goto fail; }
	return 0;
fail:
	cleanup();
	return rc;
}
static void __exit cl_exit(void)
{
	kmsg_dump_unregister(&dumper);
	remove_proc_entry("crashlog", NULL);
	cleanup();
}
module_init(cl_init);
module_exit(cl_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("Keep the crash trace of the TiVo Mini across the reboot");
