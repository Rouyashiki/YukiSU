#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fcntl.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/net.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/version.h>
#include <linux/pid.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>
#include <linux/shmem_fs.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/swap.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/un.h>
#include <net/sock.h>
#include <net/tcp_states.h>
#include <trace/events/sched.h>

#include "api.h"
#include "internal.h"

struct yz_endpoint_slot {
	struct file *file;
	struct page *page;
	struct yz_endpoint_state *state;
	struct yz_child_snapshot *snapshot;
	struct pid *owner;
	u64 generation;
	u64 start_boottime;
	char name[YZ_ENDPOINT_NAME_LENGTH];
	bool snap_valid;
	u32 snap_pub_flags;
	u32 yz_config_raw;
	u32 total_modules;
	u64 catalog_cookie;
	u64 suspended_mask_low64;
	u64 reported_success_masks_low64[YZ_ZYGOTE_VARIANT_MAX];
	u32 reported_zygote_generations[YZ_ZYGOTE_VARIANT_MAX];
	u32 clean_mnt_ns_generations[YZ_ZYGOTE_VARIANT_MAX];
};

static struct yz_endpoint_slot yz_endpoints[2];
static DEFINE_SPINLOCK(yz_endpoint_lock);
static DEFINE_MUTEX(yz_policy_scratch_lock);
static struct yz_uid_policy_entry yz_policy_scratch[YZ_UID_POLICY_SNAP_MAX];
static struct yz_uid_policy_entry yz_cached_policy[YZ_UID_POLICY_SNAP_MAX];
static u32 yz_cached_policy_count;
static bool yz_cached_policy_default_umount;
static bool yz_cached_policy_complete;
static u32 yz_cached_policy_manager_appid = YZ_SNAPSHOT_MANAGER_NONE;
static bool yz_cached_kernel_umount = true;
static bool yz_cached_module_mounted;
static u32 yz_prctl_option;
static u64 yz_prctl_cookie;
static struct tracepoint *yz_endpoint_exit_tp;
static struct tracepoint *yz_endpoint_exec_tp;
static bool yz_endpoint_ready;
static bool yz_endpoint_accepting;

static struct yz_endpoint_slot *yz_endpoint_slot(u32 abi)
{
	if (abi != YZ_RUNTIME_ABI_32 && abi != YZ_RUNTIME_ABI_64)
		return NULL;
	return &yz_endpoints[abi - 1];
}

static void yz_endpoint_publish_snapshot_locked(struct yz_endpoint_slot *slot)
{
	struct yz_child_snapshot *snap = slot->snapshot;
	u32 seq, flags = 0, i;
	bool valid;

	if (!snap)
		return;
	valid = yz_endpoint_accepting && slot->owner && slot->snap_valid;
	if (valid) {
		flags |= YZ_SNAP_F_VALID;
		if (yz_cached_policy_complete)
			flags |= YZ_SNAP_F_POLICY_COMPLETE;
		if (yz_cached_policy_default_umount)
			flags |= YZ_SNAP_F_DEFAULT_UMOUNT;
		if (yz_cached_kernel_umount)
			flags |= YZ_SNAP_F_KERNEL_UMOUNT_ENABLED;
		if (yz_cached_module_mounted)
			flags |= YZ_SNAP_F_MODULE_MOUNTED;
		if (slot->snap_pub_flags & YZ_SNAP_PUB_F_DEBUG_CHILD_LOG)
			flags |= YZ_SNAP_F_DEBUG_CHILD_LOG;
		if (slot->snap_pub_flags & YZ_SNAP_PUB_F_CLEAN_WEBVIEW_ZYGOTE)
			flags |= YZ_SNAP_F_CLEAN_WEBVIEW_ZYGOTE;
	}

	seq = READ_ONCE(snap->sequence);
	WRITE_ONCE(snap->sequence, seq + 1);
	smp_wmb();
	snap->version = YZ_CHILD_SNAPSHOT_VERSION;
	snap->size = sizeof(*snap);
	snap->flags = flags;
	if (valid) {
		snap->yz_config_raw = slot->yz_config_raw;
		snap->total_modules = slot->total_modules;
		snap->catalog_cookie = slot->catalog_cookie;
		snap->suspended_mask_low64 = slot->suspended_mask_low64;
		memcpy(snap->reported_success_masks_low64,
		       slot->reported_success_masks_low64,
		       sizeof(snap->reported_success_masks_low64));
		memcpy(snap->reported_zygote_generations,
		       slot->reported_zygote_generations,
		       sizeof(snap->reported_zygote_generations));
		memcpy(snap->clean_mnt_ns_generations,
		       slot->clean_mnt_ns_generations,
		       sizeof(snap->clean_mnt_ns_generations));
		snap->manager_appid = yz_cached_policy_manager_appid;
		snap->entry_count = yz_cached_policy_count;
		snap->prctl_option = yz_prctl_option;
		snap->prctl_reserved = 0;
		snap->prctl_cookie = yz_prctl_cookie;
		for (i = 0; i < yz_cached_policy_count; ++i) {
			snap->entries[i].uid = yz_cached_policy[i].uid;
			snap->entries[i].flags = yz_cached_policy[i].flags;
		}
	} else {
		snap->yz_config_raw = 0;
		snap->total_modules = 0;
		snap->catalog_cookie = 0;
		snap->suspended_mask_low64 = 0;
		memset(snap->reported_success_masks_low64, 0,
		       sizeof(snap->reported_success_masks_low64));
		memset(snap->reported_zygote_generations, 0,
		       sizeof(snap->reported_zygote_generations));
		memset(snap->clean_mnt_ns_generations, 0,
		       sizeof(snap->clean_mnt_ns_generations));
		snap->manager_appid = YZ_SNAPSHOT_MANAGER_NONE;
		snap->entry_count = 0;
		snap->prctl_option = 0;
		snap->prctl_reserved = 0;
		snap->prctl_cookie = 0;
	}
	smp_wmb();
	WRITE_ONCE(snap->sequence, seq + 2);
}

static void yz_endpoint_publish(struct yz_endpoint_slot *slot, const char *name)
{
	struct yz_endpoint_state *state = slot->state;
	u32 sequence = READ_ONCE(state->sequence);

	WRITE_ONCE(state->sequence, sequence + 1);
	smp_wmb();
	state->available = name != NULL;
	state->pid = name ? pid_nr(slot->owner) : 0;
	state->start_boottime = name ? slot->start_boottime : 0;
	state->generation = slot->generation;
	state->name_length = name ? YZ_ENDPOINT_NAME_LENGTH : 0;
	if (name)
		memcpy(state->name, name, sizeof(state->name));
	else
		memset(state->name, 0, sizeof(state->name));
	smp_wmb();
	WRITE_ONCE(state->sequence, sequence + 2);
	yz_endpoint_publish_snapshot_locked(slot);
}

static void yz_endpoint_clear(struct yz_endpoint_slot *slot)
{
	if (!slot->state)
		return;
	slot->snap_valid = false;
	slot->snap_pub_flags = 0;
	slot->yz_config_raw = 0;
	slot->total_modules = 0;
	slot->catalog_cookie = 0;
	slot->suspended_mask_low64 = 0;
	memset(slot->reported_success_masks_low64, 0,
	       sizeof(slot->reported_success_masks_low64));
	memset(slot->reported_zygote_generations, 0,
	       sizeof(slot->reported_zygote_generations));
	yz_endpoint_publish(slot, NULL);
	put_pid(slot->owner);
	slot->owner = NULL;
	memset(slot->name, 0, sizeof(slot->name));
	slot->start_boottime = 0;
}

void yz_endpoint_enable(void)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	yz_endpoint_accepting = true;
	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i) {
		struct yz_endpoint_slot *slot = &yz_endpoints[i];

		if (slot->owner)
			yz_endpoint_publish(slot, slot->name);
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

void yz_endpoint_suspend(void)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	yz_endpoint_accepting = false;
	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i)
		if (yz_endpoints[i].state)
			yz_endpoint_publish(&yz_endpoints[i], NULL);
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

void yz_endpoint_invalidate(void)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	yz_endpoint_accepting = false;
	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i)
		yz_endpoint_clear(&yz_endpoints[i]);
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

static void yz_endpoint_retire(struct task_struct *task)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i) {
		struct yz_endpoint_slot *slot = &yz_endpoints[i];

		if (slot->owner && slot->owner == task_tgid(task))
			yz_endpoint_clear(slot);
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

static void yz_endpoint_on_exit(void *data, struct task_struct *task
#ifdef YZ_EXIT_HAS_GROUP_DEAD
				,
				bool group_dead
#endif
)
{
#ifdef YZ_EXIT_HAS_GROUP_DEAD
	if (!group_dead)
		return;
#else
	if (atomic_read(&task->signal->live))
		return;
#endif
	yz_endpoint_retire(task);
}

static void yz_endpoint_on_exec(void *data, struct task_struct *task,
				pid_t old_pid, struct linux_binprm *bprm)
{
	yz_endpoint_retire(task);
}

static void yz_endpoint_find_tp(struct tracepoint *tp, void *data)
{
	if (!strcmp(tp->name, "sched_process_exit"))
		yz_endpoint_exit_tp = tp;
	else if (!strcmp(tp->name, "sched_process_exec"))
		yz_endpoint_exec_tp = tp;
}

bool yz_endpoint_supported(void)
{
	return smp_load_acquire(&yz_endpoint_ready);
}

int yz_endpoint_install_fd(u32 abi)
{
	struct yz_endpoint_slot *slot = yz_endpoint_slot(abi);
	struct file *file;
	int fd;

	if (!slot)
		return -EINVAL;
	if (!yz_endpoint_supported())
		return -EOPNOTSUPP;
	/* Bind FD security to the recipient without widening domain
	 * permissions. */
	file = dentry_open(&slot->file->f_path, O_RDONLY, current_cred());
	if (IS_ERR(file))
		return PTR_ERR(file);
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(file);
		return fd;
	}
	fd_install(fd, file);
	return fd;
}

int yz_endpoint_get_fd(void __user *arg)
{
	struct yz_endpoint_fd_cmd cmd;
	int fd;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	if (cmd.version != YZ_ENDPOINT_VERSION || cmd.reserved)
		return -EINVAL;
	fd = yz_endpoint_install_fd(cmd.abi);
	if (fd < 0)
		return fd;
	cmd.fd = fd;
	if (copy_to_user(arg, &cmd, sizeof(cmd))) {
		yz_close_current_fd(fd);
		return -EFAULT;
	}
	return 0;
}

int yz_endpoint_register(void __user *arg)
{
	struct yz_endpoint_register_cmd cmd;
	struct yz_endpoint_slot *slot;
	struct sockaddr_un address = {0};
	struct socket *socket;
	unsigned long flags;
	int error, length, i;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	slot = yz_endpoint_slot(cmd.abi);
	if (!slot || cmd.generation)
		return -EINVAL;
	if (!yz_endpoint_supported())
		return -EOPNOTSUPP;
	socket = sockfd_lookup(cmd.listener_fd, &error);
	if (!socket)
		return error;
	error = -EINVAL;
	if (socket->type != SOCK_STREAM || !socket->sk ||
	    socket->sk->sk_family != AF_UNIX ||
	    READ_ONCE(socket->sk->sk_state) != TCP_LISTEN)
		goto out;
	length = kernel_getsockname(socket, (struct sockaddr *)&address);
	if (length != offsetof(struct sockaddr_un, sun_path) + 1 +
			  YZ_ENDPOINT_NAME_LENGTH ||
	    address.sun_path[0])
		goto out;
	for (i = 1; i <= YZ_ENDPOINT_NAME_LENGTH; ++i)
		if (!((address.sun_path[i] >= '0' &&
		       address.sun_path[i] <= '9') ||
		      (address.sun_path[i] >= 'a' &&
		       address.sun_path[i] <= 'f')))
			goto out;
	spin_lock_irqsave(&yz_endpoint_lock, flags);
	if (!yz_endpoint_accepting) {
		spin_unlock_irqrestore(&yz_endpoint_lock, flags);
		error = -ESHUTDOWN;
		goto out;
	}
	put_pid(slot->owner);
	slot->owner = get_pid(task_tgid(current));
	if (!++slot->generation)
		++slot->generation;
	cmd.generation = slot->generation;
	slot->start_boottime = current->group_leader->start_boottime;
	memcpy(slot->name, address.sun_path + 1, sizeof(slot->name));
	yz_endpoint_publish(slot, slot->name);
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
	error = 0;
	if (copy_to_user(arg, &cmd, sizeof(cmd))) {
		spin_lock_irqsave(&yz_endpoint_lock, flags);
		if (slot->generation == cmd.generation &&
		    slot->owner == task_tgid(current))
			yz_endpoint_clear(slot);
		spin_unlock_irqrestore(&yz_endpoint_lock, flags);
		error = -EFAULT;
	}
out:
	sockfd_put(socket);
	return error;
}

int yz_endpoint_unregister(void __user *arg)
{
	struct yz_endpoint_unregister_cmd cmd;
	struct yz_endpoint_slot *slot;
	unsigned long flags;
	int ret = -ESTALE;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	slot = yz_endpoint_slot(cmd.abi);
	if (!slot || cmd.reserved || !cmd.generation)
		return -EINVAL;
	spin_lock_irqsave(&yz_endpoint_lock, flags);
	if (slot->generation == cmd.generation &&
	    slot->owner == task_tgid(current)) {
		yz_endpoint_clear(slot);
		ret = 0;
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
	return ret;
}

int yz_endpoint_publish_snapshot(void __user *arg)
{
	struct yz_child_snapshot_publish_cmd cmd;
	struct yz_endpoint_slot *slot;
	unsigned long flags;
	int ret = 0;

	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	slot = yz_endpoint_slot(cmd.abi);
	if (!slot || cmd.reserved != 0 ||
	    (cmd.flags & ~(YZ_SNAP_PUB_F_VALID | YZ_SNAP_PUB_F_DEBUG_CHILD_LOG |
			   YZ_SNAP_PUB_F_CLEAN_WEBVIEW_ZYGOTE)))
		return -EINVAL;
	if (!yz_endpoint_supported())
		return -EOPNOTSUPP;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	if (!yz_endpoint_accepting) {
		ret = -ESHUTDOWN;
	} else if (!slot->owner || slot->owner != task_tgid(current)) {
		ret = -EPERM;
	} else {
		slot->snap_valid = (cmd.flags & YZ_SNAP_PUB_F_VALID) != 0;
		slot->snap_pub_flags = cmd.flags;
		slot->yz_config_raw = cmd.yz_config_raw;
		slot->total_modules = cmd.total_modules;
		slot->catalog_cookie = cmd.catalog_cookie;
		slot->suspended_mask_low64 = cmd.suspended_mask_low64;
		memcpy(slot->reported_success_masks_low64,
		       cmd.reported_success_masks_low64,
		       sizeof(slot->reported_success_masks_low64));
		memcpy(slot->reported_zygote_generations,
		       cmd.reported_zygote_generations,
		       sizeof(slot->reported_zygote_generations));
		yz_endpoint_publish_snapshot_locked(slot);
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
	return ret;
}

void yz_endpoint_refresh_policy(void)
{
	u32 count = 0;
	u32 manager_appid = YZ_SNAPSHOT_MANAGER_NONE;
	bool default_umount = false;
	bool complete = false;
	bool kernel_umount;
	bool module_mounted;
	unsigned long flags;
	unsigned int i;

	if (!yz_endpoint_supported())
		return;

	mutex_lock(&yz_policy_scratch_lock);
	(void)yz_collect_uid_policy_snapshot(
	    yz_policy_scratch, YZ_UID_POLICY_SNAP_MAX, &count, &default_umount,
	    &manager_appid, &complete, &kernel_umount, &module_mounted);

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	if (count > YZ_UID_POLICY_SNAP_MAX) {
		count = YZ_UID_POLICY_SNAP_MAX;
		complete = false;
	}
	yz_cached_policy_count = count;
	yz_cached_policy_default_umount = default_umount;
	yz_cached_policy_complete = complete;
	yz_cached_policy_manager_appid = manager_appid;
	yz_cached_kernel_umount = kernel_umount;
	yz_cached_module_mounted = module_mounted;
	if (count)
		memcpy(yz_cached_policy, yz_policy_scratch,
		       count * sizeof(yz_cached_policy[0]));
	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i)
		yz_endpoint_publish_snapshot_locked(&yz_endpoints[i]);
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
	mutex_unlock(&yz_policy_scratch_lock);
}

void yz_endpoint_set_clean_mnt_ns_gens(u32 abi, const u32 *generations,
				       u32 count)
{
	unsigned long flags;
	unsigned int i;

	if (!yz_endpoint_supported())
		return;
	if (count > YZ_ZYGOTE_VARIANT_MAX)
		count = YZ_ZYGOTE_VARIANT_MAX;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	if (abi == 0) {
		for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i) {
			memset(
			    yz_endpoints[i].clean_mnt_ns_generations, 0,
			    sizeof(yz_endpoints[i].clean_mnt_ns_generations));
			if (generations && count)
				memcpy(yz_endpoints[i].clean_mnt_ns_generations,
				       generations,
				       count * sizeof(generations[0]));
			yz_endpoint_publish_snapshot_locked(&yz_endpoints[i]);
		}
	} else {
		struct yz_endpoint_slot *slot = yz_endpoint_slot(abi);

		if (slot) {
			memset(slot->clean_mnt_ns_generations, 0,
			       sizeof(slot->clean_mnt_ns_generations));
			if (generations && count)
				memcpy(slot->clean_mnt_ns_generations,
				       generations,
				       count * sizeof(generations[0]));
			yz_endpoint_publish_snapshot_locked(slot);
		}
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

void yz_endpoint_set_prctl_auth(u32 option, u64 cookie)
{
	unsigned long flags;
	unsigned int i;

	if ((option == 0) != (cookie == 0)) {
		option = 0;
		cookie = 0;
	}

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	yz_prctl_option = option;
	yz_prctl_cookie = cookie;
	if (smp_load_acquire(&yz_endpoint_ready)) {
		for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i)
			yz_endpoint_publish_snapshot_locked(&yz_endpoints[i]);
	}
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
}

bool yz_endpoint_verify_vma_locked(struct mm_struct *mm, u32 abi,
				   u64 endpoint_addr)
{
	struct yz_endpoint_slot *slot = yz_endpoint_slot(abi);
	struct vm_area_struct *vma;
	struct inode *slot_inode;
	loff_t slot_size = 0;
	unsigned long flags;
	unsigned long addr;

	if (!mm || !slot || !smp_load_acquire(&yz_endpoint_ready))
		return false;
	if (!endpoint_addr || endpoint_addr >= TASK_SIZE ||
	    (endpoint_addr & (SZ_4K - 1)) != 0)
		return false;
	addr = (unsigned long)endpoint_addr;
	vma = find_vma(mm, addr);
	if (!vma || vma->vm_start != addr || vma->vm_pgoff != 0 ||
	    !vma->vm_file)
		return false;
	if ((vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC | VM_SHARED |
			      VM_MAYWRITE | VM_MAYSHARE)) !=
	    (VM_READ | VM_MAYSHARE))
		return false;

	spin_lock_irqsave(&yz_endpoint_lock, flags);
	slot_inode =
	    (yz_endpoint_ready && slot->file) ? file_inode(slot->file) : NULL;
	if (slot_inode)
		slot_size = i_size_read(slot_inode);
	spin_unlock_irqrestore(&yz_endpoint_lock, flags);
	if (!slot_inode || slot_size < (loff_t)SZ_4K ||
	    (vma->vm_end - vma->vm_start != (unsigned long)slot_size &&
	     vma->vm_end - vma->vm_start != SZ_4K))
		return false;
	return file_inode(vma->vm_file) == slot_inode;
}

static void yz_endpoint_free(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i) {
		struct yz_endpoint_slot *slot = &yz_endpoints[i];

		if (slot->state)
			kunmap(slot->page);
		/* Keep optional page-pinner calls inside the kernel. */
		if (slot->page)
			release_pages(&slot->page, 1);
		if (slot->file)
			fput(slot->file);
		memset(slot, 0, sizeof(*slot));
	}
}

int yz_endpoint_init(void)
{
	unsigned int i;
	int ret;

	BUILD_BUG_ON(sizeof(struct yz_uid_policy_entry) != 8);
	BUILD_BUG_ON(offsetof(struct yz_child_snapshot, entries) != 128);
	BUILD_BUG_ON(sizeof(struct yz_child_snapshot) != 3968);
	BUILD_BUG_ON(
	    YZ_CHILD_SNAPSHOT_OFFSET + sizeof(struct yz_child_snapshot) > 4096);
	BUILD_BUG_ON(sizeof(struct yz_child_snapshot) % sizeof(u32) != 0);

	yz_prctl_option = 0;
	yz_prctl_cookie = 0;

	for (i = 0; i < ARRAY_SIZE(yz_endpoints); ++i) {
		struct yz_endpoint_slot *slot = &yz_endpoints[i];
		struct file *writable, *readonly;
		struct page *page;

		writable = shmem_file_setup(YZ_VMA_NAME, PAGE_SIZE, 0);
		if (IS_ERR(writable)) {
			ret = PTR_ERR(writable);
			goto fail;
		}
		/* shmem_kernel_file_setup is not exported by every supported
		 * GKI. */
		file_inode(writable)->i_flags |= S_PRIVATE;
		file_inode(writable)->i_uid = GLOBAL_ROOT_UID;
		file_inode(writable)->i_gid = GLOBAL_ROOT_GID;
		file_inode(writable)->i_mode = S_IFREG | 0400;
		readonly =
		    dentry_open(&writable->f_path, O_RDONLY, current_cred());
		fput(writable);
		if (IS_ERR(readonly)) {
			ret = PTR_ERR(readonly);
			goto fail;
		}
		slot->file = readonly;
		mapping_set_unevictable(readonly->f_mapping);
		ret = mapping_deny_writable(readonly->f_mapping);
		if (ret)
			goto fail;
		/* Seal before publication, including privileged /proc/fd
		 * reopeners. */
		SHMEM_I(file_inode(readonly))->seals |=
		    F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW;
		page = shmem_read_mapping_page_gfp(readonly->f_mapping, 0,
						   GFP_KERNEL);
		if (IS_ERR(page)) {
			ret = PTR_ERR(page);
			goto fail;
		}
		slot->page = page;
		slot->state = kmap(page);
		memset(slot->state, 0, PAGE_SIZE);
		slot->state->version = YZ_ENDPOINT_VERSION;
		slot->state->size = sizeof(*slot->state);
		slot->state->abi = i + 1;
		slot->snapshot =
		    (struct yz_child_snapshot *)((u8 *)slot->state +
						 YZ_CHILD_SNAPSHOT_OFFSET);
		slot->snapshot->version = YZ_CHILD_SNAPSHOT_VERSION;
		slot->snapshot->size = sizeof(*slot->snapshot);
		slot->snapshot->manager_appid = YZ_SNAPSHOT_MANAGER_NONE;
		slot->snapshot->prctl_option = 0;
		slot->snapshot->prctl_reserved = 0;
		slot->snapshot->prctl_cookie = 0;
	}
	for_each_kernel_tracepoint(yz_endpoint_find_tp, NULL);
	if (!yz_endpoint_exit_tp || !yz_endpoint_exec_tp) {
		ret = -EOPNOTSUPP;
		goto fail;
	}
	check_trace_callback_type_sched_process_exit(yz_endpoint_on_exit);
	check_trace_callback_type_sched_process_exec(yz_endpoint_on_exec);
	ret = tracepoint_probe_register(yz_endpoint_exit_tp,
					(void *)yz_endpoint_on_exit, NULL);
	if (ret)
		goto fail;
	ret = tracepoint_probe_register(yz_endpoint_exec_tp,
					(void *)yz_endpoint_on_exec, NULL);
	if (ret) {
		tracepoint_probe_unregister(yz_endpoint_exit_tp,
					    (void *)yz_endpoint_on_exit, NULL);
		tracepoint_synchronize_unregister();
		goto fail;
	}
	yz_endpoint_enable();
	smp_store_release(&yz_endpoint_ready, true);
	return 0;
fail:
	yz_endpoint_free();
	return ret;
}

void yz_endpoint_exit(void)
{
	if (!yz_endpoint_supported())
		return;
	smp_store_release(&yz_endpoint_ready, false);
	yz_endpoint_set_prctl_auth(0, 0);
	tracepoint_probe_unregister(yz_endpoint_exit_tp,
				    (void *)yz_endpoint_on_exit, NULL);
	tracepoint_probe_unregister(yz_endpoint_exec_tp,
				    (void *)yz_endpoint_on_exec, NULL);
	tracepoint_synchronize_unregister();
	yz_endpoint_invalidate();
	/* Only native shmem operations remain reachable through client VMAs. */
	yz_endpoint_free();
}

#ifdef YZ_ENDPOINT_VFS_NS
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS(__stringify(YZ_ENDPOINT_VFS_NS));
#else
MODULE_IMPORT_NS(YZ_ENDPOINT_VFS_NS);
#endif
#endif
