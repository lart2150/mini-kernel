/*
 * ptrace_on: give the TiVo Mini (3.3.8-2.5) a working ptrace(2).
 *
 * TiVo built sys_ptrace as "return -EPERM" (two instructions: jr ra; li v0,-1). Everything else
 * is stock and intact (arch_ptrace, ptrace_request, ptrace_check_attach, __ptrace_link,
 * __ptrace_may_access, ptrace_stop, exit_ptrace, the signal/wait side; all the same size as a
 * stock 3.3 build); only ptrace_attach/ptrace_traceme were dropped by the compiler as unused.
 *
 * This module carries the stock 3.3 sys_ptrace + ptrace_attach + ptrace_traceme (kernel/ptrace.c,
 * no AUDIT/PROC_EVENTS/SECURITY in this config), calling the kernel's own helpers via kallsyms,
 * and points the o32 sys_call_table entry for __NR_ptrace (4026) at it. rmmod restores the stub.
 * Don't rmmod while something is attaching (it may be sleeping in this module).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/ptrace.h>
#include <linux/kallsyms.h>
#include <linux/err.h>
#include <linux/capability.h>
#include <linux/security.h>
#include <linux/uaccess.h>
#include <asm/unistd.h>

static rwlock_t *p_tasklist_lock;
static int (*p___ptrace_may_access)(struct task_struct *, unsigned int);
static void (*p___ptrace_link)(struct task_struct *, struct task_struct *);
static bool (*p_task_set_jobctl_pending)(struct task_struct *, unsigned int);
static void (*p_signal_wake_up)(struct task_struct *, int);
static int (*p_ptrace_check_attach)(struct task_struct *, bool);
static long (*p_arch_ptrace)(struct task_struct *, long, unsigned long, unsigned long);
static struct task_struct *(*p_find_task_by_vpid)(pid_t);
static int (*p_cap_ptrace_traceme)(struct task_struct *);
static unsigned long *p_sys_call_table;
static unsigned long orig_ptrace;
#define PTRACE_SLOT ((__NR_ptrace - __NR_O32_Linux) * 2)	/* 8-byte entries: {fn, stack args} */

static int ptrace_trapping_sleep_fn(void *flags)
{
	schedule();
	return 0;
}

static int my_ptrace_attach(struct task_struct *task, long request, unsigned long flags)
{
	bool seize = (request == PTRACE_SEIZE);
	int retval;

	retval = -EIO;
	if (seize && !(flags & PTRACE_SEIZE_DEVEL))
		goto out;

	retval = -EPERM;
	if (unlikely(task->flags & PF_KTHREAD))
		goto out;
	if (same_thread_group(task, current))
		goto out;

	retval = -ERESTARTNOINTR;
	if (mutex_lock_interruptible(&task->signal->cred_guard_mutex))
		goto out;

	task_lock(task);
	retval = p___ptrace_may_access(task, PTRACE_MODE_ATTACH);
	task_unlock(task);
	if (retval)
		goto unlock_creds;

	write_lock_irq(p_tasklist_lock);
	retval = -EPERM;
	if (unlikely(task->exit_state))
		goto unlock_tasklist;
	if (task->ptrace)
		goto unlock_tasklist;

	task->ptrace = PT_PTRACED;
	if (seize)
		task->ptrace |= PT_SEIZED;
	if (ns_capable(task_user_ns(task), CAP_SYS_PTRACE))
		task->ptrace |= PT_PTRACE_CAP;

	p___ptrace_link(task, current);

	if (!seize)
		send_sig_info(SIGSTOP, SEND_SIG_FORCED, task);

	spin_lock(&task->sighand->siglock);
	if (task_is_stopped(task) &&
	    p_task_set_jobctl_pending(task, JOBCTL_TRAP_STOP | JOBCTL_TRAPPING))
		p_signal_wake_up(task, 1);
	spin_unlock(&task->sighand->siglock);

	retval = 0;
unlock_tasklist:
	write_unlock_irq(p_tasklist_lock);
unlock_creds:
	mutex_unlock(&task->signal->cred_guard_mutex);
out:
	if (!retval)
		wait_on_bit(&task->jobctl, JOBCTL_TRAPPING_BIT,
			    ptrace_trapping_sleep_fn, TASK_UNINTERRUPTIBLE);
	return retval;
}

static int my_ptrace_traceme(void)
{
	int ret = -EPERM;

	write_lock_irq(p_tasklist_lock);
	if (!current->ptrace) {
		ret = p_cap_ptrace_traceme(current->parent);
		if (!ret && !(current->real_parent->flags & PF_EXITING)) {
			current->ptrace = PT_PTRACED;
			p___ptrace_link(current, current->real_parent);
		}
	}
	write_unlock_irq(p_tasklist_lock);
	return ret;
}

static asmlinkage long my_sys_ptrace(long request, long pid, unsigned long addr, unsigned long data)
{
	struct task_struct *child;
	long ret;

	if (request == PTRACE_TRACEME)
		return my_ptrace_traceme();	/* arch_ptrace_attach is a no-op on MIPS */

	rcu_read_lock();
	child = p_find_task_by_vpid(pid);
	if (child)
		get_task_struct(child);
	rcu_read_unlock();
	if (!child)
		return -ESRCH;

	if (request == PTRACE_ATTACH || request == PTRACE_SEIZE) {
		ret = my_ptrace_attach(child, request, data);
		goto out_put;
	}
	ret = p_ptrace_check_attach(child, request == PTRACE_KILL || request == PTRACE_INTERRUPT);
	if (ret < 0)
		goto out_put;
	ret = p_arch_ptrace(child, request, addr, data);
out_put:
	put_task_struct(child);
	return ret;
}

#define RESOLVE(var, name) do { \
	*(unsigned long *)&(var) = kallsyms_lookup_name(name); \
	if (!(var)) { printk(KERN_ERR "ptrace_on: no symbol %s\n", name); return -ENOENT; } \
} while (0)

static int __init ptrace_on_init(void)
{
	unsigned long stub;

	RESOLVE(p_tasklist_lock, "tasklist_lock");
	RESOLVE(p___ptrace_may_access, "__ptrace_may_access");
	RESOLVE(p___ptrace_link, "__ptrace_link");
	RESOLVE(p_task_set_jobctl_pending, "task_set_jobctl_pending");
	RESOLVE(p_signal_wake_up, "signal_wake_up");
	RESOLVE(p_ptrace_check_attach, "ptrace_check_attach");
	RESOLVE(p_arch_ptrace, "arch_ptrace");
	RESOLVE(p_find_task_by_vpid, "find_task_by_vpid");
	RESOLVE(p_cap_ptrace_traceme, "cap_ptrace_traceme");
	RESOLVE(p_sys_call_table, "sys_call_table");
	stub = kallsyms_lookup_name("sys_ptrace");

	orig_ptrace = p_sys_call_table[PTRACE_SLOT];
	if (orig_ptrace != stub) {
		printk(KERN_ERR "ptrace_on: sys_call_table[%d]=%08lx, expected sys_ptrace %08lx; not patching\n",
		       PTRACE_SLOT / 2, orig_ptrace, stub);
		return -EINVAL;
	}
	p_sys_call_table[PTRACE_SLOT] = (unsigned long)my_sys_ptrace;
	smp_wmb();
	printk(KERN_INFO "ptrace_on: sys_call_table[%d] %08lx -> %p\n", PTRACE_SLOT / 2, orig_ptrace, my_sys_ptrace);
	return 0;
}

static void __exit ptrace_on_exit(void)
{
	p_sys_call_table[PTRACE_SLOT] = orig_ptrace;
	smp_wmb();
	synchronize_sched();
	printk(KERN_INFO "ptrace_on: restored sys_ptrace stub\n");
}
module_init(ptrace_on_init);
module_exit(ptrace_on_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("Restore ptrace(2) on the TiVo Mini");
