/*
 * calllog: log which process opens which file, runs which program and connects where, for the whole box.
 * Same source for the TiVo Bolt (3.14.28, ARM) and the Mini (3.3.8, MIPS): keep the copies in bolt-kernel and mini-kernel equal.
 *
 * Unlike strace it stops nobody: it replaces a few sys_call_table entries (like ptrace_on) with functions that make the
 * original call and then write one line of text.
 *
 *   echo on > /proc/calllog               start (loading the module hooks nothing)
 *   cat /proc/calllog                     the log; waits for more, ends once off and drained
 *   echo off > /proc/calllog              stop. EBUSY while a hooked call is still running (see calllog_stat): run it again.
 *                                         On the Mini also while strace follows any process: stop strace first
 *   cat /proc/calllog_stat                state, filters, calls still running
 *   echo "calls open exec net change look" > /proc/calllog    which groups to hook, while off. Default: all but look
 *        open: open openat creat   exec: execve   net: connect   change: unlink rename mkdir (+at) rmdir   look: access stat64 lstat64
 *   echo "comm tivoapp"     > /proc/calllog    only processes or threads whose name starts with one of these; "comm" = all
 *   echo "nocomm sh cat"    > /proc/calllog    not these
 *   echo "path /var /db"    > /proc/calllog    only paths that start with one of these; "path" = all. exec and net are not affected
 *   echo "nopath /proc /sys" > /proc/calllog   not these
 *   echo clear > /proc/calllog            drop what is waiting to be read
 *
 * A line:  02:43:29.123456 tivoapp:Thread[812/845] open "/var/x" O_RDONLY = 17        (UTC, like TiVo's logs; process[pid/tid])
 * A relative path is followed by the directory it is relative to. Paths are as the process gave them: inside a chroot, they are
 * relative to that. Calls that took 10 ms or more say how long. Lines are written when the call returns.
 *
 * Not seen: files passed over sockets, UDP sent without connect(), socketcall(), 32-bit OABI calls, and what the kernel opens.
 * exec lines hold the full command line, so passwords given as arguments end up in the log.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/file.h>
#include <linux/path.h>
#include <linux/dcache.h>
#include <linux/fcntl.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/kallsyms.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/net.h>
#include <linux/socket.h>
#include <linux/un.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <asm/unistd.h>
#ifdef CONFIG_MIPS
#include <asm/ptrace.h>
#include <asm/sim.h>
#define SLOT(nr) (((nr) - __NR_O32_Linux) * 2)		/* 8-byte entries: {function, stack args} */
#else
#define SLOT(nr) (nr)
#endif

/* ---- the log: a ring of text, whole lines only ---- */

#define RING (1 << 20)
static char *ring;
static unsigned head, used;
static unsigned long lines, lost, lost_total;
static DEFINE_SPINLOCK(lock);		/* ring, active[]; process context only */

static void ring_put(const char *s, unsigned n)		/* caller has checked the room */
{
	unsigned a = min(n, (unsigned)RING - head);
	memcpy(ring + head, s, a);
	memcpy(ring, s + a, n - a);
	head = (head + n) % RING;
	used += n;
}

static void log_line(const char *s, unsigned n)
{
	char note[48];
	unsigned k = 0;
	spin_lock(&lock);
	if (lost) k = scnprintf(note, sizeof(note), "-- %lu lines lost here --\n", lost);
	if (used + n + k > RING) { lost++; lost_total++; }
	else {
		if (k) { ring_put(note, k); lost = 0; }
		ring_put(s, n);
		lines++;
	}
	spin_unlock(&lock);
}

/* ---- filters ---- */

#define NPAT 16
struct pats { int n; char s[NPAT][64]; };	/* readers take no lock: every s[] always ends in a 0 */
static struct pats comms, nocomms, paths, nopaths;

static int match(const struct pats *p, const char *s)
{
	int i, n = ACCESS_ONCE(p->n);
	for (i = 0; i < n; i++) if (!strncmp(s, p->s[i], strlen(p->s[i]))) return 1;
	return 0;
}

/* ---- one event ---- */

#define NACT 32
static struct { int pid; const char *call; unsigned long t; } active[NACT];
static atomic_t inflight = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(idle_wq);

struct ev {
	ktime_t t0;
	int act, drop;
	unsigned n;
	char u[512];		/* strings from the process */
	char s[1536];		/* the line */
};
#define TAIL 64			/* room kept for the result */
#define add(e, ...) ((e)->n += scnprintf((e)->s + (e)->n, sizeof((e)->s) - TAIL - (e)->n, __VA_ARGS__))

static void add_quoted(struct ev *e, const char *s)
{
	char *d = e->s + e->n, *end = e->s + sizeof(e->s) - TAIL - 2;
	if (d >= end) return;
	*d++ = '"';
	for (; *s && d < end; s++) *d++ = *s < 32 || *s > 126 ? '?' : *s;
	*d++ = '"';
	*d = 0;
	e->n = d - e->s;
}

/* always paired with ev_end(), also when it returns NULL (not wanted, or no memory). Nothing sleeps before inflight++ */
static struct ev *ev_new(const char *call)
{
	struct task_struct *lead = current->group_leader;
	struct ev *e;
	struct timespec ts;
	struct tm tm;
	int i;

	atomic_inc(&inflight);
	if (comms.n && !match(&comms, current->comm) && !match(&comms, lead->comm)) return NULL;
	if (match(&nocomms, current->comm) || match(&nocomms, lead->comm)) return NULL;
	e = kmalloc(sizeof(*e), GFP_KERNEL);
	if (!e) return NULL;
	e->n = 0; e->drop = 0; e->t0 = ktime_get();
	getnstimeofday(&ts);
	time_to_tm(ts.tv_sec, 0, &tm);
	add(e, "%02d:%02d:%02d.%06ld %s", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000, lead->comm);
	if (strcmp(lead->comm, current->comm)) add(e, ":%s", current->comm);
	add(e, "[%d/%d] %s", current->tgid, current->pid, call);
	spin_lock(&lock);
	for (i = 0; i < NACT; i++) if (!active[i].pid) { active[i].pid = current->pid; active[i].call = call; active[i].t = jiffies; break; }
	spin_unlock(&lock);
	e->act = i;
	return e;
}

static const char *errname(long e)
{
	switch (e) {
#define N(x) case x: return #x
	N(EPERM); N(ENOENT); N(EINTR); N(EIO); N(ENXIO); N(ENOEXEC); N(EAGAIN); N(ENOMEM); N(EACCES); N(EFAULT); N(EBUSY); N(EEXIST);
	N(ENODEV); N(ENOTDIR); N(EISDIR); N(EINVAL); N(EMFILE); N(ENOSPC); N(EROFS); N(ENAMETOOLONG); N(ENOTEMPTY); N(ELOOP);
	N(ENETUNREACH); N(EHOSTUNREACH); N(ETIMEDOUT); N(ECONNREFUSED); N(ECONNRESET); N(EINPROGRESS); N(EALREADY); N(EISCONN);
	N(EAFNOSUPPORT); N(ENOTSOCK); N(EXDEV);
#undef N
	case 512: case 513: case 514: case 516: return "interrupted";	/* ERESTART*: usually made again */
	}
	return NULL;
}

static void ev_end(struct ev *e, long ret)
{
	if (e) {
		unsigned ms = (unsigned)ktime_to_ms(ktime_sub(ktime_get(), e->t0));
		const char *en = ret < 0 ? errname(-ret) : NULL;
		char *p = e->s + e->n;
		unsigned room = sizeof(e->s) - e->n;
		if (e->act < NACT) { spin_lock(&lock); active[e->act].pid = 0; spin_unlock(&lock); }
		if (!e->drop) {
			p += en ? scnprintf(p, room, " = %s", en) : scnprintf(p, room, " = %ld", ret);
			if (ms >= 10) p += scnprintf(p, e->s + sizeof(e->s) - p, " (%u ms)", ms);
			p += scnprintf(p, e->s + sizeof(e->s) - p, "\n");
			log_line(e->s, p - e->s);
		}
		kfree(e);
	}
	if (atomic_dec_and_test(&inflight)) wake_up(&idle_wq);
}

static void add_dir(struct ev *e, int dfd)
{
	struct path p;
	struct file *f = NULL;
	char *d;

	if (dfd == AT_FDCWD) get_fs_pwd(current->fs, &p);
	else {
		f = fget(dfd);
		if (!f) return;
		p = f->f_path;
	}
	d = d_path(&p, e->u, sizeof(e->u));
	if (!IS_ERR(d)) { add(e, " in "); add_quoted(e, d); }
	if (f) fput(f); else path_put(&p);
}

static void add_path(struct ev *e, int dfd, unsigned long up)
{
	long n;
	if (!e) return;
	n = strncpy_from_user(e->u, (const char __user *)up, sizeof(e->u) - 1);
	if (n < 0) { add(e, " (bad pointer)"); return; }
	e->u[sizeof(e->u) - 1] = 0;
	if ((paths.n && !match(&paths, e->u)) || match(&nopaths, e->u)) e->drop = 1;
	add(e, " ");
	add_quoted(e, e->u);
	if (e->u[0] != '/' && !e->drop) add_dir(e, dfd);
}

static void add_flags(struct ev *e, unsigned f)
{
	static const struct { unsigned bit; const char *name; } fl[] = {
		{ O_CREAT, "CREAT" }, { O_EXCL, "EXCL" }, { O_TRUNC, "TRUNC" }, { O_APPEND, "APPEND" }, { O_NONBLOCK, "NONBLOCK" },
		{ O_DIRECTORY, "DIRECTORY" },
	};
	int i;
	if (!e) return;
	add(e, " %s", (f & O_ACCMODE) == O_RDONLY ? "O_RDONLY" : (f & O_ACCMODE) == O_WRONLY ? "O_WRONLY" : "O_RDWR");
	for (i = 0; i < ARRAY_SIZE(fl); i++) if (f & fl[i].bit) add(e, "|%s", fl[i].name);
}

static void add_argv(struct ev *e, unsigned long uargv)
{
	const char __user *const __user *av = (const char __user *const __user *)uargv;
	const char __user *a;
	struct task_struct *par;
	int i;

	if (!e) return;
	add(e, " [");
	for (i = 0; av; i++) {
		if (get_user(a, av + i) || !a) break;
		if (e->n > sizeof(e->s) - TAIL - 80) { add(e, " ..."); break; }
		if (strncpy_from_user(e->u, a, sizeof(e->u) - 1) < 0) break;
		e->u[sizeof(e->u) - 1] = 0;
		if (i) add(e, " ");
		add_quoted(e, e->u);
	}
	add(e, "]");
	rcu_read_lock();
	par = rcu_dereference(current->real_parent);
	add(e, " parent %s[%d]", par->comm, par->tgid);
	rcu_read_unlock();
}

static void add_addr(struct ev *e, int fd, unsigned long uaddr, unsigned len)
{
	union { struct sockaddr sa; struct sockaddr_in in; struct sockaddr_in6 in6; struct sockaddr_un un; char raw[sizeof(struct sockaddr_un) + 1]; } *a;
	struct socket *so;
	int err;

	if (!e) return;
	a = (void *)e->u;
	memset(a, 0, sizeof(*a));
	len = min(len, (unsigned)sizeof(struct sockaddr_un));
	if (len < sizeof(sa_family_t) || copy_from_user(a, (void __user *)uaddr, len)) { add(e, " (bad address)"); return; }
	so = sockfd_lookup(fd, &err);
	if (so) {
		if (a->sa.sa_family == AF_INET || a->sa.sa_family == AF_INET6)
			add(e, " %s", so->type == SOCK_STREAM ? "tcp" : so->type == SOCK_DGRAM ? "udp" : "raw");
		sockfd_put(so);
	}
	switch (a->sa.sa_family) {
	case AF_INET: add(e, " %pI4:%u", &a->in.sin_addr, ntohs(a->in.sin_port)); break;
	case AF_INET6: add(e, " [%pI6c]:%u", &a->in6.sin6_addr, ntohs(a->in6.sin6_port)); break;
	case AF_UNIX:
		add(e, " unix ");
		if (!a->un.sun_path[0] && len > sizeof(sa_family_t)) { add(e, "@"); add_quoted(e, a->un.sun_path + 1); }
		else add_quoted(e, a->un.sun_path);
		break;
	case AF_UNSPEC: add(e, " (disconnect)"); break;
	default: add(e, " family %u", a->sa.sa_family);
	}
}

/* ---- the hooked calls. All arguments fit in registers, so one signature serves them all ---- */

typedef asmlinkage long (*call_t)(unsigned long, unsigned long, unsigned long, unsigned long);
#define ARGS unsigned long a, unsigned long b, unsigned long c, unsigned long d
enum { OPEN = 1, EXEC = 2, NET = 4, CHANGE = 8, LOOK = 16 };
static const char *const groups[] = { "open", "exec", "net", "change", "look" };
enum { H_open, H_openat, H_creat, H_execve, H_connect, H_unlink, H_unlinkat, H_rename, H_renameat, H_mkdir, H_mkdirat, H_rmdir, H_access,
       H_stat64, H_lstat64, NHOOK };
static struct hook { int nr, group; const char *sym; unsigned long fn, orig; int on; } hooks[NHOOK];
#define ORIG(x) (((call_t)hooks[H_##x].orig)(a, b, c, d))
#define HOOKED(x) static asmlinkage long h_##x(ARGS)

HOOKED(open)   { struct ev *e = ev_new("open");   long r; add_path(e, AT_FDCWD, a); add_flags(e, b); r = ORIG(open); ev_end(e, r); return r; }
HOOKED(openat) { struct ev *e = ev_new("open");   long r; add_path(e, a, b); add_flags(e, c); r = ORIG(openat); ev_end(e, r); return r; }
HOOKED(creat)  { struct ev *e = ev_new("creat");  long r; add_path(e, AT_FDCWD, a); r = ORIG(creat); ev_end(e, r); return r; }
HOOKED(connect) { struct ev *e = ev_new("connect"); long r; add_addr(e, a, b, c); r = ORIG(connect); ev_end(e, r); return r; }
HOOKED(unlink) { struct ev *e = ev_new("unlink"); long r; add_path(e, AT_FDCWD, a); r = ORIG(unlink); ev_end(e, r); return r; }
HOOKED(unlinkat) { struct ev *e = ev_new("unlink"); long r; add_path(e, a, b); r = ORIG(unlinkat); ev_end(e, r); return r; }
HOOKED(mkdir)  { struct ev *e = ev_new("mkdir");  long r; add_path(e, AT_FDCWD, a); r = ORIG(mkdir); ev_end(e, r); return r; }
HOOKED(mkdirat) { struct ev *e = ev_new("mkdir"); long r; add_path(e, a, b); r = ORIG(mkdirat); ev_end(e, r); return r; }
HOOKED(rmdir)  { struct ev *e = ev_new("rmdir");  long r; add_path(e, AT_FDCWD, a); r = ORIG(rmdir); ev_end(e, r); return r; }
HOOKED(access) { struct ev *e = ev_new("access"); long r; add_path(e, AT_FDCWD, a); r = ORIG(access); ev_end(e, r); return r; }
HOOKED(stat64) { struct ev *e = ev_new("stat");   long r; add_path(e, AT_FDCWD, a); r = ORIG(stat64); ev_end(e, r); return r; }
HOOKED(lstat64) { struct ev *e = ev_new("lstat"); long r; add_path(e, AT_FDCWD, a); r = ORIG(lstat64); ev_end(e, r); return r; }

/* a rename is logged if either name passes the path filters */
static void add_two(struct ev *e, int d1, unsigned long p1, int d2, unsigned long p2)
{
	int first;
	if (!e) return;
	add_path(e, d1, p1); first = e->drop; e->drop = 0;
	add(e, " ->");
	add_path(e, d2, p2); e->drop &= first;
}
HOOKED(rename) { struct ev *e = ev_new("rename"); long r; add_two(e, AT_FDCWD, a, AT_FDCWD, b); r = ORIG(rename); ev_end(e, r); return r; }
HOOKED(renameat) { struct ev *e = ev_new("rename"); long r; add_two(e, a, b, c, d); r = ORIG(renameat); ev_end(e, r); return r; }

static void exec_begin(struct ev *e, unsigned long file, unsigned long argv)
{
	add_path(e, AT_FDCWD, file);
	add_argv(e, argv);
	if (e) e->drop = 0;		/* path filters are for files */
}

#ifdef CONFIG_MIPS
/*
 * sys_execve finds its arguments in the saved registers on the stack, and exec changes those in place, so it can't be called
 * from a function of ours. This is the stock 3.3 sys_execve (arch/mips/kernel/syscall.c) with the logging added.
 */
static char *(*p_getname)(const char __user *);
static int (*p_do_execve)(const char *, const char __user *const __user *, const char __user *const __user *, struct pt_regs *);
static struct kmem_cache **p_names_cachep;

static asmlinkage int h_execve(nabi_no_regargs struct pt_regs regs)
{
	struct ev *e = ev_new("exec");
	char *file;
	int r;
	exec_begin(e, regs.regs[4], regs.regs[5]);
	file = p_getname((const char __user *)regs.regs[4]);
	r = PTR_ERR(file);
	if (!IS_ERR(file)) {
		r = p_do_execve(file, (const char __user *const __user *)regs.regs[5], (const char __user *const __user *)regs.regs[6], &regs);
		kmem_cache_free(*p_names_cachep, file);		/* putname() */
	}
	ev_end(e, r);
	return r;
}
static int exec_prepare(void)
{
	p_getname = (void *)kallsyms_lookup_name("getname");
	p_do_execve = (void *)kallsyms_lookup_name("do_execve");
	p_names_cachep = (void *)kallsyms_lookup_name("names_cachep");
	return p_getname && p_do_execve && p_names_cachep ? 0 : -ENOENT;
}
#else
HOOKED(execve) { struct ev *e = ev_new("exec"); long r; exec_begin(e, a, b); r = ORIG(execve); ev_end(e, r); return r; }
static int exec_prepare(void) { return 0; }
#endif

#define HOOK(x, g) [H_##x] = { .nr = __NR_##x, .group = g, .sym = "sys_" #x, .fn = (unsigned long)h_##x }
static struct hook hooks[NHOOK] = {
	HOOK(open, OPEN), HOOK(openat, OPEN), HOOK(creat, OPEN), HOOK(execve, EXEC), HOOK(connect, NET),
	HOOK(unlink, CHANGE), HOOK(unlinkat, CHANGE), HOOK(rename, CHANGE), HOOK(renameat, CHANGE), HOOK(mkdir, CHANGE), HOOK(mkdirat, CHANGE),
	HOOK(rmdir, CHANGE),
	HOOK(access, LOOK), HOOK(stat64, LOOK), HOOK(lstat64, LOOK),
};

/* ---- on and off ---- */

static unsigned long *table;
static int hooked, pinned, wanted = OPEN | EXEC | NET | CHANGE;
static DEFINE_MUTEX(ctl_mutex);

static int hook(void)
{
	int i;
	if (hooked) return 0;
	if (pinned) return -EBUSY;		/* still unhooking */
	for (i = 0; i < NHOOK; i++) {
		struct hook *h = &hooks[i];
		unsigned long want = kallsyms_lookup_name(h->sym);
		if (!(h->group & wanted)) continue;
		h->orig = table[SLOT(h->nr)];
		if (!want || h->orig != want) {
			pr_err("calllog: sys_call_table[%d] is %08lx, expected %s %08lx: not hooking\n", h->nr, h->orig, h->sym, want);
			return -EINVAL;
		}
	}
	if (!try_module_get(THIS_MODULE)) return -ENODEV;	/* rmmod got here first */
	pinned = hooked = 1;
	smp_wmb();				/* orig before the pointer to us */
	for (i = 0; i < NHOOK; i++) if (hooks[i].group & wanted) { table[SLOT(hooks[i].nr)] = hooks[i].fn; hooks[i].on = 1; }
	return 0;
}

#ifdef CONFIG_MIPS
/*
 * handle_sys (scall32-o32.S) reads our pointer from the table before it calls syscall_trace_enter(), where a process under strace
 * sleeps. Such a process isn't counted in inflight yet, and would jump into the module after rmmod. (ARM reads the table after that.)
 * Returns the pid of a thread that may be there, or 0.
 */
static int traced_thread(void)
{
	struct task_struct *g, *p;
	int pid = 0;
	rcu_read_lock();
	do_each_thread(g, p) {
		if (p->ptrace && test_tsk_thread_flag(p, TIF_SYSCALL_TRACE)) pid = p->pid;
	} while_each_thread(g, p);
	rcu_read_unlock();
	return pid;
}
#else
static int traced_thread(void) { return 0; }
#endif

/*
 * These kernels aren't preemptible and nothing sleeps between picking up our pointer and inflight++, so once the table is
 * restored, synchronize_sched() leaves only calls that are counted. The second one covers the last instructions after inflight--.
 */
static int unhook(void)
{
	int i, pid;
	if (hooked) {
		for (i = 0; i < NHOOK; i++) if (hooks[i].on && table[SLOT(hooks[i].nr)] != hooks[i].fn) {
			pr_err("calllog: someone else hooked %s after us\n", hooks[i].sym);
			return -EBUSY;
		}
		for (i = 0; i < NHOOK; i++) if (hooks[i].on) { table[SLOT(hooks[i].nr)] = hooks[i].orig; hooks[i].on = 0; }
		smp_wmb();
		hooked = 0;
	}
	if (!pinned) return 0;
	synchronize_sched();
	pid = traced_thread();
	if (pid) {
		pr_err("calllog: thread %d is being straced and may still enter a hooked call: stop strace, then off again\n", pid);
		return -EBUSY;
	}
#ifdef CONFIG_MIPS
	msleep(100);				/* one that strace let go just now: time to run and be counted */
	synchronize_sched();
#endif
	if (!wait_event_timeout(idle_wq, !atomic_read(&inflight), msecs_to_jiffies(5000))) return -EBUSY;
	synchronize_sched();
	pinned = 0;
	module_put(THIS_MODULE);
	return 0;
}

static int pick_calls(char *s)
{
	char *w;
	int i, g = 0;
	if (pinned) return -EBUSY;
	while ((w = strsep(&s, " \t\n"))) {
		if (!*w) continue;
		for (i = 0; i < ARRAY_SIZE(groups) && strcmp(w, groups[i]); i++) ;
		if (i == ARRAY_SIZE(groups)) return -EINVAL;
		g |= 1 << i;
	}
	if (!g) return -EINVAL;
	wanted = g;
	return 0;
}

static int set_pats(struct pats *p, char *s)
{
	char *w, *found[NPAT];
	int i, n = 0;
	while ((w = strsep(&s, " \t\n"))) {
		if (!*w) continue;
		if (n == NPAT || strlen(w) >= sizeof(p->s[0])) return -E2BIG;	/* the old filter stays */
		found[n++] = w;
	}
	ACCESS_ONCE(p->n) = 0;
	smp_wmb();
	for (i = 0; i < n; i++) strncpy(p->s[i], found[i], sizeof(p->s[0]) - 1);
	smp_wmb();
	ACCESS_ONCE(p->n) = n;
	return 0;
}

static ssize_t cl_write(struct file *f, const char __user *u, size_t len, loff_t *pos)
{
	char *buf, *s, *cmd;
	int rc = 0;
	if (len > 2000) return -EINVAL;
	buf = kmalloc(len + 1, GFP_KERNEL);
	if (!buf) return -ENOMEM;
	if (copy_from_user(buf, u, len)) { kfree(buf); return -EFAULT; }
	buf[len] = 0;
	s = buf;
	cmd = strsep(&s, " \t\n");
	mutex_lock(&ctl_mutex);
	if (!strcmp(cmd, "on")) rc = hook();
	else if (!strcmp(cmd, "off")) rc = unhook();
	else if (!strcmp(cmd, "clear")) { spin_lock(&lock); used = 0; lost = lost_total = lines = 0; spin_unlock(&lock); }
	else if (!strcmp(cmd, "calls")) rc = pick_calls(s);
	else if (!strcmp(cmd, "comm")) rc = set_pats(&comms, s);
	else if (!strcmp(cmd, "nocomm")) rc = set_pats(&nocomms, s);
	else if (!strcmp(cmd, "path")) rc = set_pats(&paths, s);
	else if (!strcmp(cmd, "nopath")) rc = set_pats(&nopaths, s);
	else rc = -EINVAL;
	mutex_unlock(&ctl_mutex);
	kfree(buf);
	return rc ? rc : len;
}

static ssize_t cl_read(struct file *f, char __user *u, size_t len, loff_t *pos)
{
	unsigned n, a, tail;
	char *b;
	ssize_t rc;
	if (!len) return 0;
	b = kmalloc(4096, GFP_KERNEL);
	if (!b) return -ENOMEM;
	for (;;) {
		spin_lock(&lock);
		n = min3((unsigned)min(len, (size_t)4096), used, 4096u);
		tail = (head + RING - used) % RING;
		a = min(n, (unsigned)RING - tail);
		memcpy(b, ring + tail, a);
		memcpy(b + a, ring, n - a);
		used -= n;
		spin_unlock(&lock);
		if (n || !pinned) break;		/* not hooked: calls that still run at off have a line to write */
		if (msleep_interruptible(50)) { kfree(b); return -ERESTARTSYS; }
	}
	rc = n;
	if (n && copy_to_user(u, b, n)) rc = -EFAULT;
	kfree(b);
	return rc;
}
static const struct file_operations cl_fops = { .owner = THIS_MODULE, .read = cl_read, .write = cl_write, .llseek = no_llseek };

static void show_pats(struct seq_file *m, const char *name, const struct pats *p)
{
	int i;
	if (!p->n) return;
	seq_puts(m, name);
	for (i = 0; i < p->n; i++) seq_printf(m, " %s", p->s[i]);
	seq_putc(m, '\n');
}

static int st_show(struct seq_file *m, void *v)
{
	int i;
	mutex_lock(&ctl_mutex);
	seq_printf(m, "%s, %d calls running, %lu lines logged, %lu lost, %u bytes waiting\ncalls", hooked ? "on" : pinned ? "stopping" : "off",
		   atomic_read(&inflight), lines, lost_total, used);
	for (i = 0; i < ARRAY_SIZE(groups); i++) if (wanted & 1 << i) seq_printf(m, " %s", groups[i]);
	seq_putc(m, '\n');
	show_pats(m, "comm", &comms); show_pats(m, "nocomm", &nocomms); show_pats(m, "path", &paths); show_pats(m, "nopath", &nopaths);
	mutex_unlock(&ctl_mutex);
	for (i = 0; i < NACT; i++) {
		int pid; const char *call; unsigned long t;
		spin_lock(&lock); pid = active[i].pid; call = active[i].call; t = active[i].t; spin_unlock(&lock);
		if (pid) seq_printf(m, "running: thread %d %s, %u ms\n", pid, call, jiffies_to_msecs(jiffies - t));
	}
	return 0;
}
static int st_open(struct inode *i, struct file *f) { return single_open(f, st_show, NULL); }
static const struct file_operations st_fops = {
	.owner = THIS_MODULE, .open = st_open, .read = seq_read, .llseek = seq_lseek, .release = single_release,
};

static int __init cl_init(void)
{
	table = (unsigned long *)kallsyms_lookup_name("sys_call_table");
	if (!table || exec_prepare()) { pr_err("calllog: this kernel lacks a symbol I need\n"); return -ENOENT; }
	ring = vmalloc(RING);
	if (!ring) return -ENOMEM;
	if (!proc_create("calllog", 0600, NULL, &cl_fops)) goto nomem;
	if (!proc_create("calllog_stat", 0400, NULL, &st_fops)) { remove_proc_entry("calllog", NULL); goto nomem; }
	return 0;
nomem:
	vfree(ring);
	return -ENOMEM;
}
static void __exit cl_exit(void)	/* only reachable while not pinned: nothing is hooked or running */
{
	remove_proc_entry("calllog", NULL);
	remove_proc_entry("calllog_stat", NULL);
	vfree(ring);
}
module_init(cl_init);
module_exit(cl_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("bolt-re");
MODULE_DESCRIPTION("Log file opens, program starts and connections of every process (TiVo Bolt and Mini)");
