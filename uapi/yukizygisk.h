#ifndef _UAPI_YUKIZYGISK_H
#define _UAPI_YUKIZYGISK_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define YZ_NETLINK_PROTO 27
#define YZ_NL_GROUP_EVENTS 1
#define YZ_NL_MSG_EVENT 0x10

struct yz_event_channel_cmd {
  __u32 version;
  __u32 generation;
};
#define KSU_IOCTL_YZ_GET_EVENT_CHANNEL _IOC(_IOC_READ, 'K', 87, 0)

enum yz_event_type {
  /* Deprecated: no longer emitted on child UID specialization. */
  YZ_EV_SPECIALIZE = 1,
  YZ_EV_RELOAD = 2,
  YZ_EV_SAFEMODE = 3,
  YZ_EV_ZYGOTE_EXIT = 5,
  YZ_EV_TARGET_EXIT = 7,
};

struct yz_event {
  __u32 type;
  __u32 pid;
  __u32 appid;
};

/* Only YZ_EV_ZYGOTE_EXIT uses this extended payload. */
struct yz_zygote_exit_event {
  struct yz_event event;
  __u32 generation;
  __aligned_u64 start_boottime;
  __aligned_u64 observed_boottime;
  __u8 abi;
  __u8 reserved[7];
};

/* Process-group exit observation; appid carries the observed wait status. */
struct yz_target_exit_event {
  struct yz_event event;
  __u32 generation;
  __aligned_u64 start_boottime;
  __aligned_u64 observed_boottime;
  __u8 abi;
  __u8 kind;
  __u8 reserved[6];
};

#define YZ_MAX_MODULE_FDS 8

#define KSU_IOCTL_YZ_HANDOFF _IOC(_IOC_WRITE, 'K', 50, 0)

struct yz_handoff_cmd {
  __u32 pid;
  __u32 appid;
  __u32 n_fds;
  __u32 flags;
  __s32 fds[YZ_MAX_MODULE_FDS];
};

#define KSU_IOCTL_YZ_SET_DLOPEN _IOC(_IOC_WRITE, 'K', 51, 0)

struct yz_dlopen_cmd {
  __u64 dlopen_offset;
  __u64 dlsym_offset;
};

#define KSU_IOCTL_YZ_RELOAD _IOC(_IOC_WRITE, 'K', 52, 0)

#define KSU_IOCTL_YZ_SET_YUKILINKER _IOC(_IOC_WRITE, 'K', 53, 0)

struct yz_yukilinker_cmd {
  __u32 enabled;
};

/* Command 54 is reserved. */

#define KSU_IOCTL_YZ_UNMAP_PID _IOC(_IOC_WRITE, 'K', 55, 0)

#define YZ_MAX_UNMAP_SEGS 8

struct yz_unmap_pid_cmd {
  __u32 pid;
  __u32 n_segs;
  __u64 addr[YZ_MAX_UNMAP_SEGS];
  __u64 size[YZ_MAX_UNMAP_SEGS];
};

#define KSU_IOCTL_YZ_UNMAP_SELF _IOC(_IOC_WRITE, 'K', 56, 0)

struct yz_unmap_self_cmd {
  __u32 n_segs;
  __u32 reserved;
  __u64 addr[YZ_MAX_UNMAP_SEGS];
  __u64 size[YZ_MAX_UNMAP_SEGS];
};

#define KSU_IOCTL_YZ_PATCH_TEXT _IOC(_IOC_WRITE, 'K', 57, 0)

#define YZ_PATCH_TEXT_MAX 64

struct yz_patch_text_cmd {
  __u32 pid;
  __u32 len;
  __u64 addr;
  __u8 bytes[YZ_PATCH_TEXT_MAX];
};

#define KSU_IOCTL_YZ_PATCH_TEXT_V2 _IOC(_IOC_READ | _IOC_WRITE, 'K', 83, 0)

#define KSU_IOCTL_YZ_REGISTER_ENDPOINT _IOC(_IOC_READ | _IOC_WRITE, 'K', 84, 0)
#define KSU_IOCTL_YZ_UNREGISTER_ENDPOINT _IOC(_IOC_WRITE, 'K', 85, 0)
#define KSU_IOCTL_YZ_GET_ENDPOINT_STATE_FD                                     \
  _IOC(_IOC_READ | _IOC_WRITE, 'K', 86, 0)

#define YZ_ENDPOINT_VERSION 1
#define YZ_ENDPOINT_NAME_LENGTH 32

/* Fixed-width layout shared by ARM32 and ARM64; sequence protects all fields.
 */
struct yz_endpoint_state {
  __u32 sequence;
  __u32 version;
  __u32 size;
  __u32 available;
  __u32 abi;
  __u32 pid;
  __aligned_u64 start_boottime;
  __aligned_u64 generation;
  __u32 name_length;
  __u32 reserved;
  char name[YZ_ENDPOINT_NAME_LENGTH];
};

struct yz_endpoint_register_cmd {
  __u32 abi;
  __s32 listener_fd;
  __aligned_u64 generation;
};

struct yz_endpoint_unregister_cmd {
  __u32 abi;
  __u32 reserved;
  __aligned_u64 generation;
};

struct yz_endpoint_fd_cmd {
  __u32 version;
  __u32 abi;
  __s32 fd;
  __u32 reserved;
};

#define YZ_CHILD_SNAPSHOT_OFFSET 128U
#define YZ_CHILD_SNAPSHOT_VERSION 3U
#define YZ_UID_POLICY_SNAP_MAX 480U
#define YZ_ZYGOTE_VARIANT_MAX 4

#define YZ_SNAP_F_VALID (1U << 0)
#define YZ_SNAP_F_POLICY_COMPLETE (1U << 1)
#define YZ_SNAP_F_DEFAULT_UMOUNT (1U << 2)
#define YZ_SNAP_F_KERNEL_UMOUNT_ENABLED (1U << 3)
#define YZ_SNAP_F_MODULE_MOUNTED (1U << 4)
#define YZ_SNAP_F_DEBUG_CHILD_LOG (1U << 5)
#define YZ_SNAP_F_CLEAN_WEBVIEW_ZYGOTE (1U << 6)

#define YZ_UID_POLICY_F_GRANTED_ROOT (1U << 0)
#define YZ_UID_POLICY_F_SHOULD_UMOUNT (1U << 1)
#define YZ_UID_POLICY_F_IS_MANAGER (1U << 2)
#define YZ_UID_POLICY_F_MANAGER_KNOWN (1U << 3)
#define YZ_UID_POLICY_F_MASK 0xfU

#define YZ_SNAPSHOT_MANAGER_NONE ((__u32)~0U)

struct yz_uid_policy_entry {
  __u32 uid;
  __u32 flags;
};

/* Fixed-width layout shared by ARM32 and ARM64 at YZ_CHILD_SNAPSHOT_OFFSET.
 */
struct yz_child_snapshot {
  __u32 sequence;
  __u32 version;
  __u32 size;
  __u32 flags;
  __u32 yz_config_raw;
  __u32 total_modules;
  __aligned_u64 catalog_cookie;
  __aligned_u64 suspended_mask_low64;
  __aligned_u64 reported_success_masks_low64[YZ_ZYGOTE_VARIANT_MAX];
  __u32 reported_zygote_generations[YZ_ZYGOTE_VARIANT_MAX];
  __u32 clean_mnt_ns_generations[YZ_ZYGOTE_VARIANT_MAX];
  __u32 manager_appid;
  __u32 entry_count;
  __u32 prctl_option;
  __u32 prctl_reserved;
  __aligned_u64 prctl_cookie;
  struct yz_uid_policy_entry entries[YZ_UID_POLICY_SNAP_MAX];
};

#define YZ_SNAP_PUB_F_VALID (1U << 0)
#define YZ_SNAP_PUB_F_DEBUG_CHILD_LOG (1U << 1)
#define YZ_SNAP_PUB_F_CLEAN_WEBVIEW_ZYGOTE (1U << 2)

#define KSU_IOCTL_YZ_PUBLISH_SNAPSHOT _IOC(_IOC_WRITE, 'K', 99, 0)

struct yz_child_snapshot_publish_cmd {
  __u32 abi;
  __u32 flags;
  __u32 yz_config_raw;
  __u32 total_modules;
  __aligned_u64 catalog_cookie;
  __aligned_u64 suspended_mask_low64;
  __aligned_u64 reported_success_masks_low64[YZ_ZYGOTE_VARIANT_MAX];
  __u32 reported_zygote_generations[YZ_ZYGOTE_VARIANT_MAX];
  __u32 manager_appid;
  __u32 reserved;
};

#define YZ_PRCTL_SUBOP_INSTALL_CLEAN_MNT_NS 1U
#define YZ_PRCTL_SUBOP_QUERY_UID_FLAGS 2U
#define YZ_PRCTL_SUBOP_VERIFY_TEXT_PAGE 3U
#define YZ_PRCTL_SUBOP_REMAP_CLEAN_TEXT_VMA 4U
#define YZ_PRCTL_SUBOP_IOAC_GUARD 5U
#define YZ_PRCTL_UID_FLAGS_TAG 0x100U

#define YZ_IOAC_GUARD_SAVE 1U
#define YZ_IOAC_GUARD_RESTORE 2U
#define YZ_IOAC_GUARD_DISCARD 3U

struct yz_prctl_ioac_cmd {
  __aligned_u64 endpoint_addr;
  __u32 action;
  __u32 reserved;
};

#define YZ_REMAP_MADV_HUGEPAGE (1U << 0)
#define YZ_REMAP_MADV_NOHUGEPAGE (1U << 1)
#define YZ_REMAP_MADV_SEQUENTIAL (1U << 2)
#define YZ_REMAP_MADV_RANDOM (1U << 3)
#define YZ_REMAP_MADV_DONTDUMP (1U << 4)
#define YZ_REMAP_MADV_DONTFORK (1U << 5)
#define YZ_REMAP_MADV_WIPEONFORK (1U << 6)

struct yz_prctl_verify_text_cmd {
  __aligned_u64 addr;
  __aligned_u64 endpoint_addr;
  __u32 len;
  __u32 page_size;
  __u8 patched[YZ_PATCH_TEXT_MAX];
  __u8 saved[YZ_PATCH_TEXT_MAX];
};

struct yz_prctl_remap_text_cmd {
  __aligned_u64 addr;
  __aligned_u64 endpoint_addr;
  __u32 len;
  __u32 page_size;
  __u8 patched[YZ_PATCH_TEXT_MAX];
  __u8 saved[YZ_PATCH_TEXT_MAX];
  __aligned_u64 vma_start;
  __aligned_u64 vma_len;
  __u32 restore_madvise;
  __u32 reserved;
};

#define YZ_PATCH_V2_REJECTED 0
#define YZ_PATCH_V2_APPLIED 1
#define YZ_PATCH_V2_INDETERMINATE 2

struct yz_patch_text_v2_cmd {
  __u32 pid;
  __u32 len;
  __u64 addr;
  __u8 expected[YZ_PATCH_TEXT_MAX];
  __u8 replacement[YZ_PATCH_TEXT_MAX];
  __u32 result;
  __u32 reserved;
};

#define KSU_IOCTL_YZ_SET_NATIVE_TARGETS _IOC(_IOC_WRITE, 'K', 58, 0)

#define YZ_NATIVE_TARGET_MAX 64
#define YZ_NATIVE_TARGET_VALUE_MAX 256
#define YZ_NATIVE_MODULE_ID_MAX 64
#define YZ_NATIVE_MODULE_PATH_MAX 512

enum yz_native_target_type {
  YZ_NATIVE_TARGET_NAME = 1,
  YZ_NATIVE_TARGET_PATH = 2,
};

struct yz_native_target {
  __u8 type;
  __u8 reserved[3];
  char value[YZ_NATIVE_TARGET_VALUE_MAX];
};

struct yz_native_targets_cmd {
  __u32 count;
  struct yz_native_target targets[YZ_NATIVE_TARGET_MAX];
};

struct yz_native_mode_cmd {
  __u32 disabled;
  __u32 latched;
};

#define KSU_IOCTL_YZ_SET_NATIVE_MODE _IOC(_IOC_READ | _IOC_WRITE, 'K', 97, 0)
#define KSU_IOCTL_YZ_GET_NATIVE_MODE _IOC(_IOC_READ, 'K', 98, 0)

#define YZ_EARLY_NATIVE_MAGIC 0x59454e5a /* YENZ */
/* v3 requires the native libc bootstrap v1 payload; packet v3 is unchanged. */
#define YZ_EARLY_NATIVE_VERSION 3
#define YZ_EARLY_NATIVE_FLAG_ENABLED (1U << 0)
#define YZ_EARLY_NATIVE_FLAG_ABI32 (1U << 1)
#define YZ_EARLY_NATIVE_FLAG_ABI64 (1U << 2)
#define YZ_EARLY_NATIVE_ENTRY_ABI32 (1U << 0)
#define YZ_EARLY_NATIVE_ENTRY_ABI64 (1U << 1)

#define YZ_LOAD_CONFIG_VALID (1U << 0)
#define YZ_LOAD_YUKILINKER (1U << 1)
#define YZ_LOAD_ANONYMOUS (1U << 2)

struct yz_early_native_snapshot_header {
  __u32 magic;
  __u16 version;
  __u16 header_size;
  __u16 entry_size;
  __u16 load_flags;
  __u32 flags;
  __u32 count;
  __u64 dlopen_offset;
  __u64 dlsym_offset;
  __u64 linker_size;
  __u64 dlopen32_offset;
  __u64 dlsym32_offset;
  __u64 linker32_size;
};

struct yz_early_native_entry {
  __u8 target_type;
  __u8 flags;
  __u16 reserved;
  char module_id[YZ_NATIVE_MODULE_ID_MAX];
  char target[YZ_NATIVE_TARGET_VALUE_MAX];
  char lib_path[YZ_NATIVE_MODULE_PATH_MAX];
};

#define YZ_TANGO_BOOTSTRAP_SIZE 224

#define YZ_BOOTSTRAP_PACKET_MAGIC 0x59504e5a /* YPNZ */
#define YZ_BOOTSTRAP_PACKET_VERSION 3

struct yz_bootstrap_packet_header {
  __u32 magic;
  __u16 version;
  __u16 header_size;
  __u16 entry_size;
  __u16 load_flags;
  __u32 count;
  __s32 endpoint_fd;
  __u32 reserved;
};

struct yz_early_native_packet_entry {
  struct yz_early_native_entry module;
  __s32 fd;
  __u32 reserved;
};

#define KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY _IOC(_IOC_WRITE, 'K', 59, 0)

struct yz_native_load_policy_cmd {
  __u32 pid;
};

#define KSU_IOCTL_YZ_GET_SAFEMODE _IOC(_IOC_READ, 'K', 60, 0)

#define YZ_ZYGOTE_NAME_MAX 64
#define YZ_ZYGOTE_CRASH_THRESHOLD 3

struct yz_safemode_status_cmd {
  __u32 active;
  __u32 zygote_crashes;
  char zygote[YZ_ZYGOTE_NAME_MAX];
};

#define KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY _IOC(_IOC_WRITE, 'K', 61, 0)

struct yz_module_load_policy_cmd {
  __u32 pid;
  __s32 dirfd; // Module directory or read-only source memfd.
};

#define KSU_IOCTL_YZ_SET_DLOPEN32 _IOC(_IOC_WRITE, 'K', 62, 0)

#define YZ_RUNTIME_RECORD_MAX 128
#define YZ_RUNTIME_PROCESS_MAX 256

enum yz_runtime_kind {
  YZ_RUNTIME_KIND_ZYGOTE = 1,
  YZ_RUNTIME_KIND_NATIVE = 2,
};

enum yz_runtime_state {
  YZ_RUNTIME_STATE_DETECTED = 1,
  YZ_RUNTIME_STATE_REDIRECTED = 2,
  YZ_RUNTIME_STATE_INJECTED = 3,
  YZ_RUNTIME_STATE_FAILED = 4,
  YZ_RUNTIME_STATE_SAFEMODE = 5,
  YZ_RUNTIME_STATE_EXITED = 6,
};

enum yz_runtime_abi {
  YZ_RUNTIME_ABI_UNKNOWN = 0,
  YZ_RUNTIME_ABI_32 = 1,
  YZ_RUNTIME_ABI_64 = 2,
};

#define YZ_RUNTIME_F_EARLY_NATIVE (1U << 0)
#define YZ_RUNTIME_F_MODULE_SUCCESS (1U << 1)
#define YZ_RUNTIME_F_MODULE_FAILURE (1U << 2)
#define YZ_RUNTIME_F_MODULE_OUTCOMES                                           \
  (YZ_RUNTIME_F_MODULE_SUCCESS | YZ_RUNTIME_F_MODULE_FAILURE)
/* Saved pre-exit state; meaningful with YZ_RUNTIME_CAP_INJECTION_STATE. */
#define YZ_RUNTIME_F_INJECTION_STATE_SHIFT 8
#define YZ_RUNTIME_F_INJECTION_STATE_MASK                                      \
  (7U << YZ_RUNTIME_F_INJECTION_STATE_SHIFT)

#define YZ_RUNTIME_CAP_MODULE_IMAGE_POLICY (1U << 0)
#define YZ_RUNTIME_CAP_ZYGOTE_MODULE_REPORT (1U << 1)
#define YZ_RUNTIME_CAP_INJECTION_STATE (1U << 2)
#define YZ_RUNTIME_CAP_EXIT_HISTORY (1U << 3)
#define YZ_RUNTIME_CAP_HEALTH (1U << 4)
#define YZ_RUNTIME_CAP_ENDPOINT_STATE (1U << 5)
#define YZ_RUNTIME_CAP_NATIVE_LIBC_BOOTSTRAP_V1 (1U << 6)
#define YZ_RUNTIME_CAP_ZYGOTE_MODULE_OUTCOMES (1U << 7)

#define YZ_HEALTH_VERSION 1
#define YZ_HEALTH_POLICY_NONE 0
#define YZ_HEALTH_POLICY_NATIVE 1
#define YZ_HEALTH_POLICY_MODULE 2

struct yz_health_history {
  __aligned_u64 epoch;
  __aligned_u64 oldest_sequence;
  __aligned_u64 newest_sequence;
  __aligned_u64 coverage_generation;
  __u32 count;
  __u32 observer_active;
};

struct yz_health_policy {
  __u32 enabled;
  __u32 states_current;
  __u32 states_peak;
  __u32 preparing;
  __u32 native_active;
  __u32 module_groups_active;
  __u32 holders_current;
  __u32 holders_peak;
  __u32 retired_current;
  __u32 restore_inflight;
  __u32 retry_waiting;
  __u32 reserved;
  __aligned_u64 oldest_retired_boottime;
  __aligned_u64 last_restore_boottime;
  __aligned_u64 restore_attempts;
  __aligned_u64 restore_failures;
  __aligned_u64 restore_successes;
  __s32 last_restore_errno;
  __u32 last_restore_kind;
};

struct yz_health_cleanup {
  __u32 queued_owners;
  __u32 inflight_owners;
  __u32 queue_peak;
  __u32 reconcile_pending;
  __aligned_u64 queue_enqueued;
  __aligned_u64 queue_overflows;
  __aligned_u64 owner_cleanup_calls;
  __aligned_u64 owner_index_visits;
  __aligned_u64 watch_index_visits;
  __aligned_u64 fullscan_overflow;
  __aligned_u64 fullscan_enable;
  __aligned_u64 fullscan_missing_owner;
  __aligned_u64 fullscan_disable;
  __aligned_u64 fullscan_entries;
  __aligned_u64 alive_checks_publish;
  __aligned_u64 alive_checks_scan;
  __aligned_u64 exit_worker_runs;
  __aligned_u64 retry_worker_runs;
};

/* Sections are coherent separately within this boottime sampling window.
 * Counters survive feature toggles and belong to the loaded kernel component.
 */
struct yz_health_query_cmd {
  __u32 version;
  __u32 size;
  __u32 flags;
  __u32 reserved;
  __aligned_u64 sample_begin_boottime;
  __aligned_u64 sample_end_boottime;
  struct yz_health_history history;
  struct yz_health_policy policy;
  struct yz_health_cleanup cleanup;
};

#define KSU_IOCTL_YZ_GET_HEALTH _IOC(_IOC_READ | _IOC_WRITE, 'K', 66, 0)

#define YZ_EXIT_HISTORY_VERSION 1
#define YZ_EXIT_HISTORY_MAX 128
#define YZ_EXIT_HISTORY_BATCH_MAX 32
#define YZ_EXIT_HISTORY_F_RESET (1U << 0)
#define YZ_EXIT_HISTORY_F_OVERFLOW (1U << 1)

struct yz_exit_history_record {
  __aligned_u64 sequence;
  struct yz_target_exit_event event;
  __u32 runtime_flags;
  __u8 injection_state;
  __u8 target_type;
  __u8 reserved[2];
  char process[YZ_RUNTIME_PROCESS_MAX];
  char target[YZ_NATIVE_TARGET_VALUE_MAX];
};

struct yz_exit_history_header {
  __u32 version;
  __u32 record_size;
  __u32 count;
  __u32 flags;
  __aligned_u64 epoch;
  __aligned_u64 oldest_sequence;
  __aligned_u64 newest_sequence;
  __aligned_u64 next_sequence;
  __aligned_u64 lost_first;
  __aligned_u64 lost_last;
  __aligned_u64 coverage_generation;
  __u32 observer_active;
  __u32 reserved;
};

/* Each successful read returns one header followed by count records. */
struct yz_exit_history_fd_cmd {
  __aligned_u64 epoch;
  __aligned_u64 after_sequence;
  __s32 fd;
  __u32 flags;
};

#define KSU_IOCTL_YZ_GET_EXIT_HISTORY_FD                                       \
  _IOC(_IOC_READ | _IOC_WRITE, 'K', 65, 0)

struct yz_runtime_record {
  __u32 pid;
  __u32 generation;
  __u32 restarts;
  __u8 kind;
  __u8 state;
  __u8 abi;
  __u8 target_type;
  __u32 flags;
  char process[YZ_RUNTIME_PROCESS_MAX];
  char target[YZ_NATIVE_TARGET_VALUE_MAX];
  char module_id[YZ_NATIVE_MODULE_ID_MAX];
};

struct yz_runtime_query_cmd {
  __u32 capacity;
  __u32 count;
  __aligned_u64 entries;
  __u32 generation;
  __u32 safe_mode;
  __u32 zygote_crashes;
  __u32 capabilities; // Zero on kernels with directory-only load policy.
  char safe_mode_zygote[YZ_ZYGOTE_NAME_MAX];
};

struct yz_runtime_report_cmd {
  __u32 pid;
  __u32 generation;
  __u8 kind;
  __u8 module_state; // Zero preserves success-only reports from older
                     // daemons.
  __u8 reserved[2];
  char module_id[YZ_NATIVE_MODULE_ID_MAX];
};

#define KSU_IOCTL_YZ_GET_RUNTIME _IOC(_IOC_READ | _IOC_WRITE, 'K', 63, 0)
#define KSU_IOCTL_YZ_REPORT_RUNTIME _IOC(_IOC_WRITE, 'K', 64, 0)

#include "fixed_policy.h"
#define KSU_IOCTL_YZ_GET_FIXED_POLICY _IOC(_IOC_READ, 'K', 95, 0)

#define KSU_IOCTL_YZ_SET_CLEAN_MNT_NS _IOC(_IOC_WRITE, 'K', 90, 0)

struct yz_clean_mnt_ns_cmd {
  __u32 abi;
  __u32 generation;
  __s32 fd; /* >= 0: set/replace ABI slot; -1: clear ABI slot */
  __u32 reserved;
};

#define KSU_IOCTL_YZ_INSTALL_CLEAN_MNT_NS _IOC(_IOC_WRITE, 'K', 91, 0)

struct yz_install_clean_mnt_ns_cmd {
  __u32 abi;
  __u32 pid;
  __u32 generation;
  __u32 reserved;
  __u64 user_status_ptr; /* pointer to userspace s32 receiving 0 or -errno */
};

enum yz_memory_type {
  /* Zero preserves anonymous loading with older daemons. */
  YZ_MEMORY_ANONYMOUS = 0,
  YZ_MEMORY_FILE = 1,
};

struct yz_config {
  __u8 yukilinker;
  __u8 denylist_mode;
  __u8 dmesg_log;
  __u8 memory_type;
};

#endif /* _UAPI_YUKIZYGISK_H */
