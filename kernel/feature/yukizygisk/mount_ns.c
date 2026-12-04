#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/magic.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/task_work.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <uapi/linux/sched.h>

#include "api.h"
#include "feature/kernel_umount.h"
#include "infra/mount_policy.h"
#include "infra/task_work.h"
#include "internal.h"
#include "klog.h" // IWYU pragma: keep
#include "ksu.h"
#include "runtime/ksud_boot.h"
#include "selinux/selinux.h"
#include "uapi/yukizygisk.h"
#include "util.h"

#define YZ_CLEAN_MNT_NS_SLOT_MAX 8
#define YZ_CLEAN_MNT_NS_MARK_MAX 64

struct yz_clean_mnt_ns_slot {
	u32 abi;
	u32 generation;
	u64 policy_generation;
	u64 seq;
	struct file *file;
};

struct yz_clean_mnt_ns_mark {
	pid_t tgid;
	u64 start_boottime;
};

static DEFINE_SPINLOCK(yz_clean_mnt_ns_lock);
static struct yz_clean_mnt_ns_slot
    yz_clean_mnt_ns_slots[YZ_CLEAN_MNT_NS_SLOT_MAX];
static u64 yz_clean_mnt_ns_seq;
static struct yz_clean_mnt_ns_mark
    yz_clean_mnt_ns_marks[YZ_CLEAN_MNT_NS_MARK_MAX];
static unsigned int yz_clean_mnt_ns_mark_cursor;

static bool yz_clean_mnt_ns_valid_abi(u32 abi)
{
	return abi == YZ_RUNTIME_ABI_64 || abi == YZ_RUNTIME_ABI_32;
}

static int yz_clean_mnt_ns_find_slot_locked(u32 abi, u32 generation)
{
	int i;

	for (i = 0; i < YZ_CLEAN_MNT_NS_SLOT_MAX; i++) {
		if (yz_clean_mnt_ns_slots[i].file &&
		    yz_clean_mnt_ns_slots[i].abi == abi &&
		    yz_clean_mnt_ns_slots[i].generation == generation)
			return i;
	}
	return -1;
}

static int yz_clean_mnt_ns_select_slot_locked(u32 abi, u32 generation)
{
	int existing = yz_clean_mnt_ns_find_slot_locked(abi, generation);
	int oldest_same_abi = -1;
	int oldest_any = 0;
	int i;

	if (existing >= 0)
		return existing;

	for (i = 0; i < YZ_CLEAN_MNT_NS_SLOT_MAX; i++) {
		if (!yz_clean_mnt_ns_slots[i].file)
			return i;
		if (yz_clean_mnt_ns_slots[i].seq <
		    yz_clean_mnt_ns_slots[oldest_any].seq)
			oldest_any = i;
		if (yz_clean_mnt_ns_slots[i].abi == abi &&
		    (oldest_same_abi < 0 ||
		     yz_clean_mnt_ns_slots[i].seq <
			 yz_clean_mnt_ns_slots[oldest_same_abi].seq))
			oldest_same_abi = i;
	}
	return oldest_same_abi >= 0 ? oldest_same_abi : oldest_any;
}

static bool yz_is_nsfs_file(struct file *file)
{
	struct inode *inode;

	if (!file)
		return false;
	inode = file_inode(file);
	if (!inode || !inode->i_sb)
		return false;
	return inode->i_sb->s_magic == NSFS_MAGIC && S_ISREG(inode->i_mode);
}

static void yz_clean_mnt_ns_mark_task(struct task_struct *task)
{
	pid_t tgid = task->tgid;
	u64 start = READ_ONCE(task->group_leader->start_boottime);
	unsigned long flags;
	int free_idx = -1;
	int i;

	spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
	for (i = 0; i < YZ_CLEAN_MNT_NS_MARK_MAX; i++) {
		if (yz_clean_mnt_ns_marks[i].tgid == tgid &&
		    yz_clean_mnt_ns_marks[i].start_boottime == start) {
			spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);
			return;
		}
		if (free_idx < 0 && yz_clean_mnt_ns_marks[i].tgid == 0)
			free_idx = i;
	}
	if (free_idx < 0) {
		free_idx = (int)(yz_clean_mnt_ns_mark_cursor++ %
				 YZ_CLEAN_MNT_NS_MARK_MAX);
	}
	yz_clean_mnt_ns_marks[free_idx].tgid = tgid;
	yz_clean_mnt_ns_marks[free_idx].start_boottime = start;
	spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);
}

bool ksu_yukizygisk_consume_clean_mnt_ns(struct task_struct *task)
{
	pid_t tgid;
	u64 start;
	unsigned long flags;
	bool found = false;
	int i;

	if (!task)
		return false;

	tgid = task->tgid;
	start = READ_ONCE(task->group_leader->start_boottime);
	spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
	for (i = 0; i < YZ_CLEAN_MNT_NS_MARK_MAX; i++) {
		if (yz_clean_mnt_ns_marks[i].tgid == tgid &&
		    yz_clean_mnt_ns_marks[i].start_boottime == start) {
			yz_clean_mnt_ns_marks[i].tgid = 0;
			yz_clean_mnt_ns_marks[i].start_boottime = 0;
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);
	return found;
}

void yz_mount_ns_release_task(struct task_struct *task)
{
	(void)ksu_yukizygisk_consume_clean_mnt_ns(task);
}

int ksu_yukizygisk_set_clean_mnt_ns(void __user *arg)
{
	struct yz_clean_mnt_ns_cmd cmd;
	struct file *new_file = NULL;
	struct file *old_files[YZ_CLEAN_MNT_NS_SLOT_MAX] = {};
	u64 policy_gen = 0;
	unsigned long flags;
	int old_count = 0;
	int slot_idx;
	int i;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	if (cmd.reserved != 0 || !yz_clean_mnt_ns_valid_abi(cmd.abi))
		return -EINVAL;

	if (cmd.fd == -1) {
		spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
		for (i = 0; i < YZ_CLEAN_MNT_NS_SLOT_MAX; i++) {
			if (!yz_clean_mnt_ns_slots[i].file ||
			    yz_clean_mnt_ns_slots[i].abi != cmd.abi)
				continue;
			if (cmd.generation != 0 &&
			    yz_clean_mnt_ns_slots[i].generation !=
				cmd.generation)
				continue;
			old_files[old_count++] = yz_clean_mnt_ns_slots[i].file;
			memset(&yz_clean_mnt_ns_slots[i], 0,
			       sizeof(yz_clean_mnt_ns_slots[i]));
		}
		spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);
		for (i = 0; i < old_count; i++)
			fput(old_files[i]);
		pr_info("yukizygisk: clean mnt_ns cleared abi=%u gen=%u\n",
			cmd.abi, cmd.generation);
		return 0;
	}

	if (cmd.fd < 0 || cmd.generation == 0)
		return -EINVAL;
	if (!READ_ONCE(yukizygisk_enabled))
		return -ECANCELED;

	policy_gen = ksu_mount_policy_generation();
	if (policy_gen & 1)
		return -EAGAIN;

	new_file = fget((unsigned int)cmd.fd);
	if (!new_file)
		return -EBADF;
	if (!yz_is_nsfs_file(new_file)) {
		fput(new_file);
		return -EINVAL;
	}

	spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
	if (!READ_ONCE(yukizygisk_enabled)) {
		spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);
		fput(new_file);
		return -ECANCELED;
	}
	slot_idx = yz_clean_mnt_ns_select_slot_locked(cmd.abi, cmd.generation);
	if (yz_clean_mnt_ns_slots[slot_idx].file)
		old_files[old_count++] = yz_clean_mnt_ns_slots[slot_idx].file;
	yz_clean_mnt_ns_slots[slot_idx].abi = cmd.abi;
	yz_clean_mnt_ns_slots[slot_idx].generation = cmd.generation;
	yz_clean_mnt_ns_slots[slot_idx].policy_generation = policy_gen;
	yz_clean_mnt_ns_slots[slot_idx].seq = ++yz_clean_mnt_ns_seq;
	yz_clean_mnt_ns_slots[slot_idx].file = new_file;
	spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);

	for (i = 0; i < old_count; i++)
		fput(old_files[i]);

	pr_info(
	    "yukizygisk: clean mnt_ns cached abi=%u gen=%u policy_gen=%llu\n",
	    cmd.abi, cmd.generation, policy_gen);
	return 0;
}

struct yz_install_ns_tw {
	struct callback_head cb;
	struct mm_struct *mm;
	struct file *file;
	u64 user_status_ptr;
};

static void yz_install_ns_tw_func(struct callback_head *cb)
{
	struct yz_install_ns_tw *tw =
	    container_of(cb, struct yz_install_ns_tw, cb);
	s32 __user *uptr;
	s32 result = -ECANCELED;
	int fd;

	if ((current->flags & PF_EXITING) || current->mm != tw->mm)
		goto out;

	if (READ_ONCE(yukizygisk_enabled) && ksu_module_mounted &&
	    ksu_is_kernel_umount_enabled() && ksu_cred) {
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			result = (s32)fd;
		} else {
			const struct cred *saved;
			long ret;

			fd_install(fd, tw->file);
			tw->file = NULL;

			/* Switch into the persistent clean mnt_ns without an
			 * extra transient unshare: SpecializeCommon() reopens
			 * detached FDs (such as /dev/null) before its own
			 * unshare(CLONE_NEWNS), and tearing down a transient
			 * mnt_ns would detach their vfsmount and truncate
			 * /dev/null to /null in app_zygote Restat(). */
			saved = override_creds(ksu_cred);
			ret = ksyscall(setns, fd, CLONE_NEWNS);
			ksu_close_fd(fd);
			revert_creds(saved);
			result = (s32)ret;
			if (ret == 0)
				yz_clean_mnt_ns_mark_task(current);
		}
	}

	uptr = u64_to_user_ptr(tw->user_status_ptr);
	if (access_ok(uptr, sizeof(s32)))
		(void)put_user(result, uptr);

out:
	if (tw->file)
		fput(tw->file);
	mmdrop(tw->mm);
	kfree(tw);
	module_put(THIS_MODULE);
}

int ksu_yukizygisk_install_clean_mnt_ns(void __user *arg)
{
	struct yz_install_clean_mnt_ns_cmd cmd;
	struct task_struct *task;
	const struct cred *cred;
	struct file *clean_file = NULL;
	struct file *stale_file = NULL;
	struct yz_install_ns_tw *tw;
	u64 policy_gen;
	unsigned long flags;
	bool trusted;
	int slot_idx;
	int ret;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	if (cmd.reserved != 0 || !yz_clean_mnt_ns_valid_abi(cmd.abi) ||
	    cmd.pid == 0 || cmd.generation == 0 || cmd.user_status_ptr == 0)
		return -EINVAL;

	if (!READ_ONCE(yukizygisk_enabled) || !ksu_module_mounted ||
	    !ksu_is_kernel_umount_enabled() || !ksu_cred)
		return -ECANCELED;

	rcu_read_lock();
	task = get_pid_task(find_vpid((pid_t)cmd.pid), PIDTYPE_PID);
	rcu_read_unlock();
	if (!task)
		return -ESRCH;

	if (yz_runtime_task_abi(task) != cmd.abi) {
		put_task_struct(task);
		return -EPERM;
	}

	cred = get_task_cred(task);
	trusted = cred && uid_eq(cred->uid, GLOBAL_ROOT_UID) &&
		  uid_eq(cred->euid, GLOBAL_ROOT_UID) && is_zygote(cred);
	if (cred)
		put_cred(cred);
	if (!trusted) {
		put_task_struct(task);
		return -EPERM;
	}

	policy_gen = ksu_mount_policy_generation();
	spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
	slot_idx = yz_clean_mnt_ns_find_slot_locked(cmd.abi, cmd.generation);
	if (slot_idx >= 0) {
		if ((policy_gen & 1) ||
		    yz_clean_mnt_ns_slots[slot_idx].policy_generation !=
			policy_gen) {
			stale_file = yz_clean_mnt_ns_slots[slot_idx].file;
			memset(&yz_clean_mnt_ns_slots[slot_idx], 0,
			       sizeof(yz_clean_mnt_ns_slots[slot_idx]));
		} else {
			yz_clean_mnt_ns_slots[slot_idx].seq =
			    ++yz_clean_mnt_ns_seq;
			clean_file =
			    get_file(yz_clean_mnt_ns_slots[slot_idx].file);
		}
	}
	spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);

	if (stale_file) {
		fput(stale_file);
		put_task_struct(task);
		return -ESTALE;
	}
	if (!clean_file) {
		put_task_struct(task);
		return -ENOENT;
	}

	tw = kzalloc(sizeof(*tw), GFP_KERNEL);
	if (!tw) {
		fput(clean_file);
		put_task_struct(task);
		return -ENOMEM;
	}

	task_lock(task);
	tw->mm = task->mm;
	if (tw->mm)
		mmgrab(tw->mm);
	task_unlock(task);
	if (!tw->mm) {
		kfree(tw);
		fput(clean_file);
		put_task_struct(task);
		return -ESRCH;
	}

	tw->file = clean_file;
	tw->user_status_ptr = cmd.user_status_ptr;
	init_task_work(&tw->cb, yz_install_ns_tw_func);
	ret = ksu_task_work_add(task, &tw->cb);
	if (ret) {
		mmdrop(tw->mm);
		kfree(tw);
		fput(clean_file);
		put_task_struct(task);
		return ret;
	}

	put_task_struct(task);
	return 0;
}

void yz_mount_ns_clear_all(void)
{
	struct file *files[YZ_CLEAN_MNT_NS_SLOT_MAX] = {};
	unsigned long flags;
	int i;

	spin_lock_irqsave(&yz_clean_mnt_ns_lock, flags);
	for (i = 0; i < YZ_CLEAN_MNT_NS_SLOT_MAX; i++) {
		files[i] = yz_clean_mnt_ns_slots[i].file;
		memset(&yz_clean_mnt_ns_slots[i], 0,
		       sizeof(yz_clean_mnt_ns_slots[i]));
	}
	yz_clean_mnt_ns_seq = 0;
	memset(yz_clean_mnt_ns_marks, 0, sizeof(yz_clean_mnt_ns_marks));
	yz_clean_mnt_ns_mark_cursor = 0;
	spin_unlock_irqrestore(&yz_clean_mnt_ns_lock, flags);

	for (i = 0; i < YZ_CLEAN_MNT_NS_SLOT_MAX; i++) {
		if (files[i])
			fput(files[i]);
	}
}
