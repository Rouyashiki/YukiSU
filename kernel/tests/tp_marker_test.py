"""Exercise the fork and explicit task marker paths with modeled kernel flags."""

import os
from pathlib import Path
import subprocess
import tempfile


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2]


FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>

struct task_struct {
    bool marked;
    bool traced;
};

static bool sys_enter_handler, ksu_only_listener, tracepoint_reg_lock;
#define set_tsk_thread_flag(t, bit) ((t)->marked = true)
#define clear_tsk_thread_flag(t, bit) ((t)->marked = false)
#define test_tsk_thread_flag(t, bit) ((t)->marked)
#define spin_lock_irqsave(lock, flags) ((flags) = *(lock), assert(!(flags)), *(lock) = true)
#define spin_unlock_irqrestore(lock, flags) (assert(*(lock)), *(lock) = (flags))

static void set_syscall_tracepoint(struct task_struct *task, bool enable)
{
    assert(tracepoint_reg_lock);
    task->traced = enable;
}

@FUNCTIONS@

static void check_fork(bool inherited, bool change_child)
{
    struct task_struct parent = {0};
    ksu_mark_task(&parent, inherited);
    struct task_struct child = parent;

    /* The parent can change between dup_task_struct and syscall_tracepoint_update. */
    if (!change_child)
        ksu_mark_task(&parent, !inherited);
    child.traced = parent.traced;
    if (change_child)
        ksu_mark_task(&child, !inherited);

    sync_fork_tracepoint(NULL, &parent, &child);
    assert(child.marked == (change_child ? !inherited : inherited));
    assert(child.traced == (child.marked || !ksu_only_listener));
}

int main(void)
{
    struct task_struct task = {0};
    ksu_mark_task(&task, true);
    assert(task.marked && !task.traced);

    sys_enter_handler = true;
    ksu_mark_task(&task, true);
    assert(task.marked && task.traced);
    ksu_mark_task(&task, false);
    assert(!task.marked && task.traced);

    for (int mode = 0; mode < 2; ++mode) {
        ksu_only_listener = mode;
        check_fork(false, false);
        check_fork(true, false);
        check_fork(false, true);
        check_fork(true, true);
    }
    assert(!tracepoint_reg_lock);
}
"""


def main():
    hook = Path(__file__).resolve().parents[1] / "hook"
    header = (hook / "tp_marker.h").read_text(encoding="utf-8")
    marker = (hook / "tp_marker.c").read_text(encoding="utf-8")
    functions = [
        function(header, "static inline bool ksu_task_marked("),
        function(marker, "static void mark_task_locked("),
        function(marker, "void ksu_mark_task("),
        function(marker, "static void sync_fork_tracepoint("),
    ]
    with tempfile.TemporaryDirectory(prefix="yukisu-tp-marker-") as tmp:
        source = Path(tmp) / "test.c"
        binary = Path(tmp) / "test"
        source.write_text(FIXTURE.replace("@FUNCTIONS@", "\n".join(functions)), encoding="utf-8")
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror"]
        subprocess.run([os.environ.get("CC", "cc"), *flags, str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
