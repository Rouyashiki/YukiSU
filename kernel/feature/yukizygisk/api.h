#ifndef __KSU_YUKIZYGISK_API_H
#define __KSU_YUKIZYGISK_API_H

#include <linux/types.h>

struct cred;
struct file;
struct mm_struct;
struct pt_regs;
struct task_struct;
struct yz_native_mode_cmd;
struct yz_native_targets_cmd;
struct yz_runtime_query_cmd;
struct yz_runtime_record;
struct yz_runtime_report_cmd;
struct yz_safemode_status_cmd;

void ksu_yukizygisk_init(void);
void ksu_yukizygisk_exit(void);
void ksu_yukizygisk_observe_execve(const struct pt_regs *regs);
void ksu_yukizygisk_observe_execveat(const struct pt_regs *regs);

int ksu_yukizygisk_handoff_module_fds(void __user *arg);
int ksu_yukizygisk_emit_reload(void);
int yz_events_get_channel(void __user *arg);
void ksu_yukizygisk_on_setresuid(uid_t old_uid, uid_t new_uid);

void ksu_yukizygisk_set_linker_offsets(u64 dlopen_off, u64 dlsym_off);
void ksu_yukizygisk_set_compat_linker_offsets(u64 dlopen_off, u64 dlsym_off);
void ksu_yukizygisk_set_first_stage_loader(bool enabled);
int ksu_yukizygisk_set_native_mode(struct yz_native_mode_cmd *cmd);
void ksu_yukizygisk_get_native_mode(struct yz_native_mode_cmd *cmd);
int ksu_yukizygisk_set_native_targets(const struct yz_native_targets_cmd *cmd);
int ksu_yukizygisk_restore_native_load_policy(pid_t tgid);
bool ksu_yukizygisk_is_native_runtime(pid_t pid, u64 start_boottime);
int ksu_yukizygisk_allow_module_load_policy(struct task_struct *task,
					    struct file *dir,
					    const struct cred *cred);
int ksu_yukizygisk_get_safemode(struct yz_safemode_status_cmd *cmd);
int ksu_yukizygisk_get_runtime(struct yz_runtime_record *entries, u32 capacity,
			       struct yz_runtime_query_cmd *query);
int ksu_yukizygisk_report_runtime(const struct yz_runtime_report_cmd *report);
int ksu_yukizygisk_get_exit_history_fd(void __user *arg);
int ksu_yukizygisk_get_health(void __user *arg);
int ksu_yukizygisk_set_clean_mnt_ns(void __user *arg);
int ksu_yukizygisk_install_clean_mnt_ns(void __user *arg);
bool ksu_yukizygisk_consume_clean_mnt_ns(struct task_struct *task);
void yz_mount_ns_on_policy_changed(void);

int yz_endpoint_init(void);
void yz_endpoint_exit(void);
void yz_endpoint_invalidate(void);
void yz_endpoint_enable(void);
void yz_endpoint_suspend(void);
bool yz_endpoint_supported(void);
u8 yz_runtime_task_abi(struct task_struct *task);
int yz_endpoint_install_fd(u32 abi);
int yz_endpoint_get_fd(void __user *arg);
int yz_endpoint_register(void __user *arg);
int yz_endpoint_unregister(void __user *arg);
int yz_endpoint_publish_snapshot(void __user *arg);
void yz_endpoint_refresh_policy(void);
void yz_endpoint_set_clean_mnt_ns_gens(u32 abi, const u32 *generations,
				       u32 count);
void yz_endpoint_set_prctl_auth(u32 option, u64 cookie);
bool yz_endpoint_verify_vma_locked(struct mm_struct *mm, u32 abi,
				   u64 endpoint_addr);

#endif
