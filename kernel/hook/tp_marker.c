// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/kprobes.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/version.h>
#include <trace/events/sched.h>
#include <trace/events/syscalls.h>

#include "arch.h"
#include "hook/tp_marker.h"
#include "infra/symbol_resolver.h"
#include "klog.h" // IWYU pragma: keep
#include "policy/allowlist.h"
#include "selinux/selinux.h"

static DEFINE_SPINLOCK(tracepoint_reg_lock);
static ksu_sys_enter_fn sys_enter_handler;
static bool ksu_only_listener;

static void set_syscall_tracepoint(struct task_struct *t, bool enable)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	if (enable)
		set_task_syscall_work(t, SYSCALL_TRACEPOINT);
	else
		clear_task_syscall_work(t, SYSCALL_TRACEPOINT);
#else
	if (enable)
		set_tsk_thread_flag(t, TIF_SYSCALL_TRACEPOINT);
	else
		clear_tsk_thread_flag(t, TIF_SYSCALL_TRACEPOINT);
#endif
}

static void set_only_listener_locked(bool only_listener)
{
	struct task_struct *p;
	struct task_struct *t;

	if (ksu_only_listener == only_listener)
		return;

	// Preserve manual marks when another listener joins or leaves.
	ksu_only_listener = only_listener;
	read_lock(&tasklist_lock);
	for_each_process_thread(p, t)
	{
		set_syscall_tracepoint(t, !only_listener || ksu_task_marked(t));
	}
	read_unlock(&tasklist_lock);
}

static void mark_task_locked(struct task_struct *t, bool mark)
{
	if (mark)
		set_tsk_thread_flag(t, TIF_KSU_SYSCALL_TRACEPOINT_REDIRECT);
	else
		clear_tsk_thread_flag(t, TIF_KSU_SYSCALL_TRACEPOINT_REDIRECT);

	if (ksu_only_listener || (mark && sys_enter_handler))
		set_syscall_tracepoint(t, mark);
}

// Serialize private and shared flag changes with listener transitions.
void ksu_mark_task(struct task_struct *t, bool mark)
{
	unsigned long flags;

	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	mark_task_locked(t, mark);
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
}

static void handle_process_mark(bool mark)
{
	struct task_struct *p;
	struct task_struct *t;
	unsigned long flags;

	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	read_lock(&tasklist_lock);
	for_each_process_thread(p, t)
	{
		mark_task_locked(t, mark);
	}
	read_unlock(&tasklist_lock);
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
}

void ksu_mark_all_process(void)
{
	handle_process_mark(true);
}

void ksu_unmark_all_process(void)
{
	handle_process_mark(false);
}

void ksu_mark_running_process(void)
{
	struct task_struct *p;
	struct task_struct *t;
	unsigned long flags;

	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	read_lock(&tasklist_lock);
	for_each_process_thread(p, t)
	{
		if (t->pid != 1 && !t->mm)
			continue;
		const struct cred *cred = get_task_cred(t);
		int uid = cred->uid.val;
		bool ksu_root_process = uid == 0 && is_task_ksu_domain(cred);
		bool is_zygote_process =
		    is_zygote(cred) || is_zygote_next(cred);
		bool is_shell = uid == 2000;
		bool is_init = t->pid == 1;
		mark_task_locked(t, ksu_root_process || is_zygote_process ||
					is_shell || is_init ||
					ksu_is_allow_uid(uid));
		put_cred(cred);
	}
	read_unlock(&tasklist_lock);
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
}

int ksu_get_task_mark(pid_t pid)
{
	struct task_struct *task;
	int marked = -ESRCH;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task)
		marked = ksu_task_marked(task);
	rcu_read_unlock();

	return marked;
}

int ksu_set_task_mark(pid_t pid, bool mark)
{
	struct task_struct *task;
	int ret = -ESRCH;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task) {
		ksu_mark_task(task, mark);
		ret = 0;
	}
	rcu_read_unlock();

	return ret;
}

#if defined(CONFIG_HAVE_SYSCALL_TRACEPOINTS) && defined(CONFIG_TRACEPOINTS)
#ifdef CONFIG_KRETPROBES
enum {
	TP_ADD_PROBE,
	TP_REMOVE_PROBE,
	TP_PROBE_COUNT,
};

static struct kretprobe *tp_probes;
static unsigned int pending_changes;

static void sync_fork_tracepoint(void *data, struct task_struct *parent,
				 struct task_struct *child)
{
	unsigned long flags;

	(void)data;
	(void)parent;

	/*
	 * fork copies the private mark before resampling the parent's
	 * shared flag. Honor any later mark applied to the child itself.
	 */
	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	if (ksu_only_listener)
		set_syscall_tracepoint(child, ksu_task_marked(child));
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
}

static void update_marker_mode_locked(void)
{
	struct tracepoint_func *enter;
	bool only_listener;

	if (!sys_enter_handler || !tp_probes || pending_changes)
		return;

	// sys_enter and sys_exit share the same per-thread tracepoint flag.
	rcu_read_lock();
	enter = rcu_dereference(__tracepoint_sys_enter.funcs);
	// The callback array ends with a NULL function.
	only_listener = enter &&
			READ_ONCE(enter[0].func) == sys_enter_handler &&
			!READ_ONCE(enter[1].func) &&
			!rcu_access_pointer(__tracepoint_sys_exit.funcs);
	rcu_read_unlock();

	set_only_listener_locked(only_listener);
}

static int tp_change_begin(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct tracepoint *tp = (struct tracepoint *)PT_REGS_PARM1(regs);
	unsigned long flags;

	(void)ri;
	if (tp != &__tracepoint_sys_enter && tp != &__tracepoint_sys_exit)
		return 1;

	// Restore all threads before the kernel publishes a new probe.
	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	pending_changes++;
	set_only_listener_locked(false);
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
	return 0;
}

static int tp_change_end(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	unsigned long flags;

	(void)ri;
	(void)regs;
	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	pending_changes--;
	update_marker_mode_locked();
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
	return 0;
}

static void free_tp_probes(unsigned int count)
{
	while (count)
		unregister_kretprobe(&tp_probes[--count]);
	kfree(tp_probes);
	tp_probes = NULL;
}

static void remove_tp_probes(void)
{
	if (!tp_probes)
		return;

	unregister_trace_sched_process_fork(sync_fork_tracepoint, NULL);
	free_tp_probes(TP_PROBE_COUNT);
}

static void init_tp_probes(void)
{
	const char *add_name = "tracepoint_add_func";
	unsigned int i;
	int ret;

	// Early GKI builds may inline tracepoint_add_func.
	if (!find_kernel_symbol_exact(add_name)) {
		// The prio probe alone would miss the BPF may_exist path.
		if (find_kernel_symbol_exact(
			"tracepoint_probe_register_prio_may_exist"))
			goto shared;
		add_name = "tracepoint_probe_register_prio";
	}

	tp_probes = kcalloc(TP_PROBE_COUNT, sizeof(*tp_probes), GFP_KERNEL);
	if (!tp_probes)
		goto shared;

	tp_probes[TP_ADD_PROBE].kp.symbol_name = add_name;
	tp_probes[TP_REMOVE_PROBE].kp.symbol_name =
	    "tracepoint_probe_unregister";

	for (i = 0; i < TP_PROBE_COUNT; i++) {
		struct kretprobe *rp = &tp_probes[i];

		rp->entry_handler = tp_change_begin;
		rp->handler = tp_change_end;
		ret = register_kretprobe(rp);
		if (ret) {
			pr_warn("tp_marker: cannot track %s: %d\n",
				rp->kp.symbol_name, ret);
			free_tp_probes(i);
			goto shared;
		}
	}
	ret = register_trace_sched_process_fork(sync_fork_tracepoint, NULL);
	if (ret) {
		pr_warn("tp_marker: cannot track forks: %d\n", ret);
		free_tp_probes(TP_PROBE_COUNT);
		goto shared;
	}
	return;

shared:
	pr_warn("tp_marker: cannot track probes, keeping shared tracing\n");
}
#else
static void init_tp_probes(void)
{
	pr_warn("tp_marker: no kretprobes, keeping shared tracing\n");
}

static inline void update_marker_mode_locked(void)
{
}
static inline void remove_tp_probes(void)
{
}
#endif

void ksu_tp_marker_init(ksu_sys_enter_fn handler)
{
	unsigned long flags;
	int ret;

	init_tp_probes();
	ksu_mark_running_process();
	ret = register_trace_prio_sys_enter(handler, NULL, INT_MIN);
	if (ret) {
		pr_err("tp_marker: failed to register sys_enter: %d\n", ret);
		remove_tp_probes();
		tracepoint_synchronize_unregister();
		ksu_unmark_all_process();
		return;
	}

	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	sys_enter_handler = handler;
	update_marker_mode_locked();
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
	pr_info("tp_marker: sys_enter registered\n");
}

void ksu_tp_marker_exit(void)
{
	ksu_sys_enter_fn handler;
	unsigned long flags;

	spin_lock_irqsave(&tracepoint_reg_lock, flags);
	handler = sys_enter_handler;
	sys_enter_handler = NULL;
	set_only_listener_locked(false);
	spin_unlock_irqrestore(&tracepoint_reg_lock, flags);
	if (!handler)
		return;

	remove_tp_probes();
	unregister_trace_sys_enter(handler, NULL);
	tracepoint_synchronize_unregister();
}
#endif
