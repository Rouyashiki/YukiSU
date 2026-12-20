#ifndef __KSU_H_ALLOWLIST
#define __KSU_H_ALLOWLIST

#include "policy/app_profile.h"
#include <linux/types.h>
#include <linux/uidgid.h>

struct ksu_get_uid_policy_snapshot_cmd;
struct ksu_uid_policy;

#define PER_USER_RANGE 100000
#define WEBVIEW_ZYGOTE_UID 1053
#define FIRST_APPLICATION_UID 10000
#define LAST_APPLICATION_UID 19999
#define FIRST_APP_ZYGOTE_ISOLATED_UID 90000
#define FIRST_ISOLATED_UID 99000
#define LAST_ISOLATED_UID 99999

void ksu_allowlist_init(void);

void ksu_allowlist_exit(void);

void ksu_load_allow_list(void);

// Check if the uid is in allow list
bool __ksu_is_allow_uid(uid_t uid);
#define ksu_is_allow_uid(uid) unlikely(__ksu_is_allow_uid(uid))

// Query the grant; uid 0 retains the current root-domain check.
bool ksu_is_uid_granted_root(uid_t uid);

// Authorize current, including any shell ancestry restriction.
bool __ksu_is_allow_uid_for_current(uid_t uid);
#define ksu_is_allow_uid_for_current(uid)                                      \
	unlikely(__ksu_is_allow_uid_for_current(uid))

bool ksu_get_allow_list(int *array, u16 length, u16 *out_length, u16 *out_total,
			bool allow);

void ksu_prune_allowlist(bool (*is_uid_exist)(uid_t, char *, void *),
			 void *data);

struct app_profile *ksu_get_app_profile(uid_t uid);
void ksu_put_app_profile(struct app_profile *profile);
bool ksu_set_app_profile(struct app_profile *, bool persist);

bool ksu_uid_should_umount(uid_t uid);
int ksu_get_uid_policy_snapshot(struct ksu_get_uid_policy_snapshot_cmd *cmd,
				struct ksu_uid_policy *entries);
struct root_profile *ksu_get_root_profile(uid_t uid);
void ksu_put_root_profile(struct root_profile *profile);

struct ksu_uid_policy_snap_entry {
	u32 uid;
	u32 flags;
};

#define KSU_UID_POLICY_F_GRANTED_ROOT (1U << 0)
#define KSU_UID_POLICY_F_SHOULD_UMOUNT (1U << 1)
#define KSU_SNAPSHOT_MANAGER_NONE ((u32)~0U)

bool ksu_export_uid_policy_snapshot(struct ksu_uid_policy_snap_entry *entries,
				    u32 capacity, u32 *out_count,
				    bool *out_default_umount,
				    u32 *out_manager_appid, bool *out_complete);

static inline bool is_appuid(uid_t uid)
{
	uid_t appid = uid % PER_USER_RANGE;
	return appid >= FIRST_APPLICATION_UID && appid <= LAST_APPLICATION_UID;
}

static inline bool is_isolated_process(uid_t uid)
{
	uid_t appid = uid % PER_USER_RANGE;
	return appid >= FIRST_APP_ZYGOTE_ISOLATED_UID &&
	       appid <= LAST_ISOLATED_UID;
}

extern bool allow_shell;

#endif // #ifndef __KSU_H_ALLOWLIST
