#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/mutex.h>

#include "internal.h"
#include "fixed_policy.h"
#include "feature/kernel_umount.h"
#include "policy/allowlist.h"
#include "runtime/ksud.h"
#include "runtime/ksud_boot.h"
#include "klog.h" // IWYU pragma: keep

bool yz_collect_uid_policy_snapshot(struct yz_uid_policy_entry *entries,
				    u32 capacity, u32 *out_count,
				    bool *out_default_umount,
				    u32 *out_manager_appid, bool *out_complete,
				    bool *out_kernel_umount,
				    bool *out_module_mounted)
{
	BUILD_BUG_ON(sizeof(struct yz_uid_policy_entry) !=
		     sizeof(struct ksu_uid_policy_snap_entry));
	BUILD_BUG_ON(offsetof(struct yz_uid_policy_entry, uid) !=
		     offsetof(struct ksu_uid_policy_snap_entry, uid));
	BUILD_BUG_ON(offsetof(struct yz_uid_policy_entry, flags) !=
		     offsetof(struct ksu_uid_policy_snap_entry, flags));

	if (out_kernel_umount)
		*out_kernel_umount = ksu_is_kernel_umount_enabled();
	if (out_module_mounted)
		*out_module_mounted = READ_ONCE(ksu_module_mounted);
	return ksu_export_uid_policy_snapshot(
	    (struct ksu_uid_policy_snap_entry *)entries, capacity, out_count,
	    out_default_umount, out_manager_appid, out_complete);
}

static DEFINE_MUTEX(yz_feature_lock);
static bool yz_early_ready;

bool yz_early_native_ready(void)
{
	return smp_load_acquire(&yz_early_ready);
}

void yz_early_native_clear_ready(void)
{
	smp_store_release(&yz_early_ready, false);
}

int yz_feature_enable_early(void)
{
	int ret = 0;

	mutex_lock(&yz_feature_lock);
	if (ksu_is_safe_mode_requested()) {
		ret = -ECANCELED;
		goto out;
	}
	if (READ_ONCE(yukizygisk_enabled) || yz_early_native_ready() ||
	    !yz_early_native_active())
		goto out;
	if (!yz_endpoint_supported()) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	ret = yz_fixed_policy_boot(false);
	if (ret)
		goto out;
	ret = yz_events_init();
	if (ret)
		goto out;
	ret = yz_process_exit_enable();
	if (ret)
		goto undo_events;
	yz_load_policy_enable();
	ret = yz_exec_enable();
	if (ret) {
		yz_load_policy_disable();
		yz_process_exit_disable();
		goto undo_events;
	}
	yz_endpoint_enable();
	smp_store_release(&yz_early_ready, true);
	goto out;
undo_events:
	yz_events_exit();
out:
	mutex_unlock(&yz_feature_lock);
	return ret;
}

int yz_feature_set_enabled(bool enabled)
{
	int ret = 0;

	mutex_lock(&yz_feature_lock);
	if (enabled && ksu_is_safe_mode_requested()) {
		ret = -ECANCELED;
		goto out;
	}
	if (enabled && READ_ONCE(yukizygisk_enabled))
		goto out;

	if (enabled) {
		if (!yz_endpoint_supported()) {
			ret = -EOPNOTSUPP;
			goto out;
		}
		ret = yz_fixed_policy_boot(true);
		if (ret)
			goto out;
		ret = yz_events_init();
		if (ret)
			goto out;
		ret = yz_process_exit_enable();
		if (ret)
			goto undo_exit;
		yz_load_policy_enable();
		ret = yz_exec_enable();
		if (ret)
			goto undo_exit;

		ret = yz_lifecycle_enable();
		if (ret) {
			if (!yz_early_native_ready())
				yz_exec_disable();
			goto undo_exit;
		}
		yz_endpoint_enable();
		yz_mount_ns_enable();
		yz_endpoint_refresh_policy();
		WRITE_ONCE(yukizygisk_enabled, true);
	} else {
		WRITE_ONCE(yukizygisk_enabled, false);
		yz_mount_ns_disable();
		yz_mount_ns_clear_all();
		smp_store_release(&yz_early_ready, false);
		yz_endpoint_suspend();
		yz_early_native_disable();
		yz_load_policy_disable();
		yz_exec_disable();
		yz_lifecycle_disable();
		yz_process_exit_disable();
		yz_events_exit();
	}

	pr_info("yukizygisk: enabled=%d\n", enabled);
	goto out;
undo_exit:
	if (!yz_early_native_ready()) {
		yz_load_policy_disable();
		yz_process_exit_disable();
		yz_events_exit();
	}
out:
	mutex_unlock(&yz_feature_lock);
	return ret;
}

void ksu_yukizygisk_init(void)
{
	int ret = yz_endpoint_init();

	if (ret)
		pr_err("yukizygisk: endpoint initialization failed: %d\n", ret);
	yz_exit_history_init();
	yz_fd_handoff_init();
	yz_exec_init();
}

void ksu_yukizygisk_exit(void)
{
	yz_feature_set_enabled(false);
	yz_mount_ns_clear_all();
	yz_exec_exit();
	yz_load_policy_exit();
	yz_exit_history_exit();
	yz_events_exit();
	yz_fd_handoff_exit();
	yz_endpoint_exit();
}
