#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Kernel uapi headers — single source of truth for ioctl numbers,
// struct layouts, and feature IDs.  Guarded for userspace by
// #ifndef __KERNEL__ blocks in each uapi header.
extern "C" {
#include "uapi/supercall.h"
}

namespace ksud {

// C++ convenience aliases (keep callers unchanged)
using GetInfoCmd = ksu_get_info_cmd;
using ReportEventCmd = ksu_report_event_cmd;
using SetSepolicyCmd = ksu_set_sepolicy_cmd;
using CheckSafemodeCmd = ksu_check_safemode_cmd;
using CheckFastbootdCmd = ksu_check_fastbootd_cmd;
using GetFeatureCmd = ksu_get_feature_cmd;
using SetFeatureCmd = ksu_set_feature_cmd;
using GetWrapperFdCmd = ksu_get_wrapper_fd_cmd;
using GetSulogFdCmd = ksu_get_sulog_fd_cmd;
using GetSuPromptFdCmd = ksu_get_su_prompt_fd_cmd;
using ManageMarkCmd = ksu_manage_mark_cmd;
using NukeExt4SysfsCmd = ksu_nuke_ext4_sysfs_cmd;
using AddTryUmountCmd = ksu_add_try_umount_cmd;
using DynamicManagerSign = ksu_dynamic_manager_sign;
using DynamicManagerCmd = ksu_dynamic_manager_cmd;
using DynamicManagerEntry = ksu_dynamic_manager_entry;

static_assert(sizeof(ksu_get_info_cmd) == 16);
static_assert(sizeof(ksu_get_info_legacy_cmd) == 12);
static_assert(sizeof(ksu_dynamic_manager_sign) == 72);
static_assert(sizeof(ksu_dynamic_manager_entry) == 336);
static_assert(sizeof(ksu_dynamic_manager_config_cmd) == 16);
static_assert(sizeof(ksu_uid_policy) == 8);
static_assert(sizeof(ksu_get_uid_policy_snapshot_cmd) == 32);
static_assert(sizeof(ksu_get_uid_policy_event_fd_cmd) == 16);
static_assert(sizeof(ksu_uid_policy_event) == 8);

static_assert(sizeof(ksu_uts_template) == 400, "ksu_uts_template ABI drift");
static_assert(sizeof(ksu_uts_view_config) == 816, "ksu_uts_view_config ABI drift");
static_assert(sizeof(ksu_uts_view_status) == 832, "ksu_uts_view_status ABI drift");
static_assert(offsetof(ksu_uts_view_config, global) == 16, "UTS config ABI drift");
static_assert(offsetof(ksu_uts_view_status, original) == 32, "UTS status ABI drift");

// YukiSU-only: list umount ioctl (not in upstream uapi)
struct ListTryUmountCmd {
    uint64_t arg;
    uint32_t buf_size;
};
#define KSU_IOCTL_LIST_TRY_UMOUNT _IOC(_IOC_READ | _IOC_WRITE, 'K', 200, 0)

// API functions
// Install the SIGSYS guard used only while trying the legacy reboot syscall
// fallback for driver-fd retrieval. Other SIGSYS deliveries retain the
// previously installed disposition.
void setup_sigsys_handler();
// Probe without caching an absent driver before late-load installs it.
bool has_kernelsu();
int ksuctl(int request, void* arg);
// A fresh file description keeps fd-owned control transactions independent.
int open_driver_fd();
// Claim the scoped fd installed after sucompat's exec; it is already CLOEXEC
// for the target shell. Call only during fresh-exec, single-threaded su startup.
// Returns 1 when claimed, 0 when absent, or -errno.
int claim_inherited_su_driver_fd();

int32_t get_version();
uint32_t get_flags();
uint32_t get_uapi_version();
constexpr uint32_t uapi_version() {
    return KERNEL_SU_UAPI_VERSION;
}
bool lookup_symbols(const std::vector<std::string>& names, std::vector<uint64_t>& addresses);
bool is_lkm();
bool is_lkm_bundled();
bool is_late_load();
const char* runtime_mode();
bool ensure_uapi_version_matched(std::string* error = nullptr);

int grant_root();
int set_ksu_no_new_privs();
void report_post_fs_data();
// Returns 1 to start, 0 to skip, or -1 on error.
int report_services();
void report_boot_complete();
void report_module_mounted();
bool check_kernel_safemode();
bool check_kernel_fastbootd();

int set_sepolicy(const void* payload, uint64_t payload_len);

// Feature management
// Returns: pair<value, supported>
std::pair<uint64_t, bool> get_feature(uint32_t feature_id);
std::optional<uint8_t> get_feature_flags(uint32_t feature_id);
bool is_feature_forced(uint32_t feature_id);
int set_feature(uint32_t feature_id, uint64_t value);
int get_uts_view_config(ksu_uts_view_config* config);
int get_su_path_config(ksu_su_path_config* config);
int set_su_path_config(const ksu_su_path_config& config);
int set_uts_view_config(const ksu_uts_view_config& config);
int get_uts_view_status(ksu_uts_view_status* status);

int get_wrapped_fd(int fd);
int get_sulog_fd();
int get_su_prompt_fd();
// Fills at most entry_count entries; ENOSPC still reports cmd->count.
int get_uid_policy_snapshot(ksu_get_uid_policy_snapshot_cmd* cmd, ksu_uid_policy* entries,
                            uint32_t entry_count);
int get_uid_policy_event_fd(uint64_t generation);

// Mark management
uint32_t mark_get(int32_t pid);
int mark_set(int32_t pid);
int mark_unset(int32_t pid);
int mark_refresh();

int nuke_ext4_sysfs(const std::string& mnt);
int set_init_pgrp();
int set_dynamic_managers(const std::vector<DynamicManagerSign>& signs);
int set_dynamic_manager_config(const std::vector<DynamicManagerEntry>& entries);

// Umount list management
int umount_list_wipe();
int umount_list_add(const std::string& path, uint32_t flags);
int umount_list_del(const std::string& path);
std::optional<std::string> umount_list_list();

int get_manager_uid();

}  // namespace ksud
