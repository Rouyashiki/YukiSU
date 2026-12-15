// SPDX-License-Identifier: GPL-2.0-only
/*
 * TSR (Tracepoint Syscall Redirect) hook manager.
 *
 * The sys_enter tracepoint handler only rewrites the syscall number to
 * redirect execution to our dispatcher installed at an unused sys_ni_syscall
 * slot.  All actual hook logic runs in normal process context via the
 * dispatcher, not in the atomic tracepoint context.
 */

#include "linux/printk.h"
#include <asm/syscall.h>
#include <linux/compat.h>
#include <linux/mutex.h>
#include <linux/ptrace.h>
#include <linux/sched/task_stack.h>

#include "arch.h"
#include "hook/syscall_event_bridge.h"
#include "hook/syscall_hook.h"
#include "klog.h" // IWYU pragma: keep
#include "hook/setuid_hook.h"
#include "feature/sucompat.h"
#include "hook/syscall_hook_manager.h"
#include "hook/tp_marker.h"

// ---------------------------------------------------------------
// Tracepoint redirect handler
// ---------------------------------------------------------------

#if defined(CONFIG_HAVE_SYSCALL_TRACEPOINTS) && defined(CONFIG_TRACEPOINTS)
static void ksu_sys_enter_handler(void *data, struct pt_regs *regs, long id)
{
	struct pt_regs *current_regs;

	if (!ksu_task_marked(current))
		return;

#ifdef CONFIG_COMPAT
	/* arm64-only: do not redirect 32-bit compat syscalls. */
	if (unlikely(is_compat_task()))
		return;
#endif // #ifdef CONFIG_COMPAT
	if (ksu_dispatcher_nr < 0)
		return;
	if (!ksu_has_syscall_hook(id))
		return;

	/* Redirect the real task pt_regs, not a tracepoint-local view. */
	current_regs = task_pt_regs(current);

	PT_REGS_ORIG_SYSCALL(current_regs) = id;
	current_regs->syscallno = ksu_dispatcher_nr;
}
#endif

// ---------------------------------------------------------------
// Init / Exit
// ---------------------------------------------------------------

static DEFINE_MUTEX(sucompat_path_hooks_lock);
static bool sucompat_path_hooks_registered;

int ksu_set_sucompat_legacy_path_hooks(bool enabled)
{
	int ret = 0;

	mutex_lock(&sucompat_path_hooks_lock);
	if (enabled == sucompat_path_hooks_registered)
		goto out;

	if (enabled) {
		ret = ksu_register_syscall_hook(__NR_newfstatat,
						ksu_hook_newfstatat);
		if (ret)
			goto out;
		ret = ksu_register_syscall_hook(__NR_faccessat,
						ksu_hook_faccessat);
		if (ret) {
			ksu_unregister_syscall_hook(__NR_newfstatat);
			goto out;
		}
		sucompat_path_hooks_registered = true;
	} else {
		ksu_unregister_syscall_hook(__NR_newfstatat);
		ksu_unregister_syscall_hook(__NR_faccessat);
		sucompat_path_hooks_registered = false;
	}

out:
	mutex_unlock(&sucompat_path_hooks_lock);
	return ret;
}

void ksu_syscall_hook_manager_init(void)
{
	int ret;

	pr_info("hook_manager: initializing TSR hook manager\n");

	/* Register individual syscall hooks via dispatcher */
	ksu_register_syscall_hook(__NR_setresuid, ksu_hook_setresuid);
	ksu_register_syscall_hook(__NR_execve, ksu_hook_execve);
	ksu_register_syscall_hook(__NR_execveat, ksu_hook_execveat);
	ret = ksu_set_sucompat_legacy_path_hooks(true);
	if (ret)
		pr_err("hook_manager: failed to register legacy sucompat path "
		       "hooks: %d\n",
		       ret);
#if defined(CONFIG_HAVE_SYSCALL_TRACEPOINTS) && defined(CONFIG_TRACEPOINTS)
	ksu_tp_marker_init(ksu_sys_enter_handler);
#endif
	ksu_setuid_hook_init();
	ksu_sucompat_init();
}

void ksu_syscall_hook_manager_exit(void)
{
	pr_info("hook_manager: cleaning up TSR hook manager\n");
	/*
	 * Withdraw the vnode provider while the exec route can still recognize
	 * already-open vnode fds and fail them closed.
	 */
	ksu_sucompat_exit();

#if defined(CONFIG_HAVE_SYSCALL_TRACEPOINTS) && defined(CONFIG_TRACEPOINTS)
	ksu_tp_marker_exit();
#endif

	/* Unregister dispatcher routes before restoring the syscall table. */
	ksu_unregister_syscall_hook(__NR_setresuid);
	ksu_unregister_syscall_hook(__NR_execve);
	ksu_unregister_syscall_hook(__NR_execveat);
	ksu_set_sucompat_legacy_path_hooks(false);
	/* Restore the syscall table after every dispatcher route has drained.
	 */
	ksu_syscall_hook_exit();
	/* Wait for dispatchers that can still mark tasks. */
	ksu_unmark_all_process();
	ksu_setuid_hook_exit();
}
