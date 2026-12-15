/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __KSU_TP_MARKER_H
#define __KSU_TP_MARKER_H

#include <linux/sched.h>
#include <linux/thread_info.h>

/* ARM64 thread flags, next to TIF_KSU_DISABLE_ESCAPE_WITH_ROOT. */
#define TIF_KSU_SYSCALL_TRACEPOINT_REDIRECT 62

static inline bool ksu_task_marked(struct task_struct *t)
{
	return test_tsk_thread_flag(t, TIF_KSU_SYSCALL_TRACEPOINT_REDIRECT);
}

typedef void (*ksu_sys_enter_fn)(void *, struct pt_regs *, long);
void ksu_tp_marker_init(ksu_sys_enter_fn handler);
void ksu_tp_marker_exit(void);

void ksu_mark_task(struct task_struct *t, bool mark);
void ksu_mark_all_process(void);
void ksu_unmark_all_process(void);
void ksu_mark_running_process(void);
int ksu_get_task_mark(pid_t pid);
int ksu_set_task_mark(pid_t pid, bool mark);

#endif /* __KSU_TP_MARKER_H */
