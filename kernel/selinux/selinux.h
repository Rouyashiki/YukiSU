#ifndef __KSU_H_SELINUX
#define __KSU_H_SELINUX

#include "linux/cred.h"
#include "linux/types.h"
#include "linux/version.h"

struct file;
struct cred;

#define KERNEL_SU_DOMAIN "ksu"
#define KSU_LEGACY_SU_DOMAIN "su"
#define KERNEL_SU_FILE "ksu_file"

#define KERNEL_SU_CONTEXT "u:r:" KERNEL_SU_DOMAIN ":s0"
#define KSU_LEGACY_SU_CONTEXT "u:r:" KSU_LEGACY_SU_DOMAIN ":s0"
#define KSU_FILE_CONTEXT "u:object_r:" KERNEL_SU_FILE ":s0"
#define ZYGOTE_CONTEXT "u:r:zygote:s0"
#define ZYGOTE_NEXT_CONTEXT "u:r:zygote_next:s0"
#define INIT_CONTEXT "u:r:init:s0"
#define ADBD_CONTEXT "u:r:adbd:s0"

int setup_selinux(const char *, struct cred *);

void setenforce(bool);

bool getenforce(void);

bool is_primary_ksu_domain(const struct cred *cred);
bool is_task_ksu_domain(const struct cred *cred);

bool is_ksu_domain(void);

bool is_zygote(const struct cred *cred);
bool is_zygote_next(const struct cred *cred);

bool is_init(const struct cred *cred);
bool is_adbd(const struct cred *cred);

void apply_kernelsu_rules(void);
void cache_sid(void);
struct selinux_policy;
void ksu_sid_cache_on_policy_publish(const struct selinux_policy *old_pol,
				     const struct selinux_policy *new_pol,
				     bool types_changed);
bool ksu_selinux_get_avc_spoof(void);
int ksu_selinux_set_avc_spoof(bool enabled);
void ksu_selinux_exit_avc_spoof(void);

u32 ksu_get_ksu_file_sid(void);

struct ksu_file_load_policy {
	u32 src_type;
	u32 tgt_type;
	u32 tmpfs_type;
	u32 process_type;
	u16 target_class;
	u16 process_class;
	u16 dir_class;
	u16 reserved;
	u32 added_av;
	u32 tmpfs_added_av;
	u32 process_added_av;
	u32 dir_added_av;
	u32 file_lease_refs;
	u32 tmpfs_lease_refs;
	u32 dir_lease_refs;
	u32 process_lease_refs;
};

int ksu_file_load_policy_allow_current(struct file *file,
				       struct ksu_file_load_policy *state);
int ksu_file_load_policy_allow_cred(struct file *file, const struct cred *cred,
				    struct ksu_file_load_policy *state);
int ksu_file_load_policy_allow_execmem_current(
    struct ksu_file_load_policy *state);
int ksu_file_load_policy_allow_execmem_cred(const struct cred *cred,
					    struct ksu_file_load_policy *state);
int ksu_file_load_policy_restore(const struct ksu_file_load_policy *state);

int handle_sepolicy(void __user *user_data, u64 data_len);

void setup_ksu_cred(void);
void escape_to_root_for_adb_root(void);

struct inode;
struct inode_security_struct;
int ksu_fixed_inode_layout(void);
struct inode_security_struct *ksu_selinux_inode(const struct inode *inode);

struct super_block;
struct superblock_security_struct;
struct superblock_security_struct *
ksu_selinux_superblock(const struct super_block *sb);

#if defined(MODULE) && defined(CONFIG_DEBUG_INFO_BTF)
int __init ksu_selinux_inode_init(void);
#else
static inline int ksu_selinux_inode_init(void)
{
	return 0;
}
#endif

#if defined(MODULE) && defined(CONFIG_DEBUG_INFO_BTF) &&                       \
    LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
int ksu_selinux_superblock_init(void);
#else
static inline int ksu_selinux_superblock_init(void)
{
	return 0;
}
#endif

#endif // #ifndef __KSU_H_SELINUX
