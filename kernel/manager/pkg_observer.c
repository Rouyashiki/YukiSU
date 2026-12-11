// SPDX-License-Identifier: GPL-2.0
#include "klog.h" // IWYU pragma: keep
#include "ksu.h"
#include "manager/manager_observer.h"
#include "manager/throne_tracker.h"
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/rculist.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/task_work.h>
#include <linux/version.h>
#include <linux/fsnotify_backend.h>

#define MASK_SYSTEM (FS_CREATE | FS_MOVE | FS_EVENT_ON_CHILD)

struct watch_dir {
	const char *path;
	u32 mask;
	struct path kpath;
	struct inode *inode;
	struct fsnotify_mark *mark;
};

static struct fsnotify_group *g;

static void ksu_track_throne_tw_func(struct callback_head *cb)
{
	kfree(cb);
	// Exit task_work runs after exit_fs().
	if (!(current->flags & PF_EXITING))
		ksu_request_manager_rescan();
	module_put(THIS_MODULE);
}

// Scan after fsnotify releases its locks, in the caller's namespaces and
// before the package operation returns to userspace.
static void ksu_defer_track_throne(void)
{
	struct callback_head *cb;

	if (!(current->flags & PF_KTHREAD)) {
		cb = kzalloc(sizeof(*cb), GFP_KERNEL);
		if (cb) {
			if (!try_module_get(THIS_MODULE)) {
				kfree(cb);
				return;
			}
			cb->func = ksu_track_throne_tw_func;
			if (!task_work_add(current, cb, TWA_RESUME))
				return;
			module_put(THIS_MODULE);
			kfree(cb);
		}
	}
	pr_warn("defer track_throne failed, run it inline\n");
	ksu_request_manager_rescan();
}

static int ksu_handle_inode_event(struct fsnotify_mark *mark, u32 mask,
				  struct inode *inode, struct inode *dir,
				  const struct qstr *file_name, u32 cookie)
{
	if (!file_name)
		return 0;
	if (mask & FS_ISDIR)
		return 0;
	if (file_name->len == 13 &&
	    !memcmp(file_name->name, "packages.list", 13)) {
		pr_info("packages.list detected: %d\n", mask);
		ksu_defer_track_throne();
	}
	return 0;
}

static void ksu_free_mark(struct fsnotify_mark *mark)
{
	kfree(mark);
}

static const struct fsnotify_ops ksu_ops = {
    .handle_inode_event = ksu_handle_inode_event,
    .free_mark = ksu_free_mark,
};

static int add_mark_on_inode(struct inode *inode, u32 mask,
			     struct fsnotify_mark **out)
{
	struct fsnotify_mark *m;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	fsnotify_init_mark(m, g);
	m->mask = mask;

	if (fsnotify_add_inode_mark(m, inode, 0)) {
		fsnotify_put_mark(m);
		return -EINVAL;
	}
	*out = m;
	return 0;
}

static int watch_one_dir(struct watch_dir *wd)
{
	int ret = kern_path(wd->path, LOOKUP_FOLLOW, &wd->kpath);
	if (ret) {
		pr_info("path not ready: %s (%d)\n", wd->path, ret);
		return ret;
	}
	wd->inode = d_inode(wd->kpath.dentry);
	ihold(wd->inode);

	ret = add_mark_on_inode(wd->inode, wd->mask, &wd->mark);
	if (ret) {
		pr_err("Add mark failed for %s (%d)\n", wd->path, ret);
		path_put(&wd->kpath);
		iput(wd->inode);
		wd->inode = NULL;
		return ret;
	}
	pr_info("watching %s\n", wd->path);
	return 0;
}

static void unwatch_one_dir(struct watch_dir *wd)
{
	if (wd->mark) {
		fsnotify_destroy_mark(wd->mark, g);
		fsnotify_put_mark(wd->mark);
		wd->mark = NULL;
	}
	if (wd->inode) {
		iput(wd->inode);
		wd->inode = NULL;
	}
	if (wd->kpath.dentry) {
		path_put(&wd->kpath);
		memset(&wd->kpath, 0, sizeof(wd->kpath));
	}
}

static struct watch_dir g_watch = {.path = "/data/system", .mask = MASK_SYSTEM};

int ksu_observer_init(void)
{
	struct fsnotify_group *group;
	int ret = 0;

	if (g)
		return 0;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0)
	group = fsnotify_alloc_group(&ksu_ops, 0);
#else
	group = fsnotify_alloc_group(&ksu_ops);
#endif // #if LINUX_VERSION_CODE >= KERNEL_VERSIO...
	if (IS_ERR(group))
		return PTR_ERR(group);

	g = group;
	ret = watch_one_dir(&g_watch);
	pr_info("observer init done\n");
	return 0;
}

void ksu_observer_exit(void)
{
	if (!g)
		return;
	unwatch_one_dir(&g_watch);
	// Wait for mark callbacks before module code is freed.
	fsnotify_destroy_group(g);
	g = NULL;
	pr_info("observer exit done\n");
}
