#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/bitmap.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "klog.h" // IWYU pragma: keep
#include "linux/lsm_audit.h" // IWYU pragma: keep
#include "objsec.h"
#include "selinux.h"
#include "feature/selinux_hide.h"
#include "feature/yukizygisk/fixed_policy.h"
#include <linux/magic.h>
#include "flask.h"
#include "sepolicy.h"
#include "ss/context.h"
#include "ss/services.h"
#include "security.h"
#include "uapi/selinux.h"
#include "xfrm.h"

#define SELINUX_POLICY_INSTEAD_SELINUX_SS

#define ALL NULL

#define ksu_policy_decision(op, action, reason)                                \
	pr_debug("sepolicy_decision op=" op " action=" action " reason=%s\n",  \
		 reason)

struct selinux_policy *backup_sepolicy;

static struct policydb *get_policydb(void)
{
	struct policydb *db;
	struct selinux_policy *policy = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	db = &policy->policydb;
	return db;
}

static DEFINE_MUTEX(ksu_backup_mutex);

struct selinux_policy *ksu_detach_backup_sepolicy(void)
{
	struct selinux_policy *backup;

	mutex_lock(&ksu_backup_mutex);
	backup = backup_sepolicy;
	backup_sepolicy = NULL;
	mutex_unlock(&ksu_backup_mutex);
	return backup;
}

static void reset_avc_cache(u32 seqno, bool notify_userspace);

static int publish_policy_common(struct selinux_policy *pol,
				 struct selinux_policy *old_pol,
				 bool types_changed, bool notify_userspace)
{
	int ret;

	lockdep_assert_held(&selinux_state.policy_mutex);
	ret = ksu_update_sepolicy_len(&pol->policydb, &old_pol->policydb);
	if (ret)
		return ret;
	pol->latest_granting = old_pol->latest_granting + 1;
	ksu_advance_original_types(&pol->policydb, &old_pol->policydb,
				   old_pol->latest_granting,
				   pol->latest_granting);
	rcu_assign_pointer(selinux_state.policy, pol);
	ksu_sid_cache_on_policy_publish(old_pol, pol, types_changed);
	synchronize_rcu();
	ksu_destroy_sepolicy(old_pol);
	reset_avc_cache(pol->latest_granting, notify_userspace);
	return 0;
}

static int publish_policy(struct selinux_policy *pol,
			  struct selinux_policy *old_pol, bool types_changed)
{
	return publish_policy_common(pol, old_pol, types_changed, true);
}

static int publish_temp_policy(struct selinux_policy *pol,
			       struct selinux_policy *old_pol)
{
	return publish_policy_common(pol, old_pol, false, false);
}

static void backup_original_sepolicy(struct selinux_policy *pol,
				     const struct policy_file *snapshot)
{
	struct selinux_policy *backup;
	int ret;

	backup = ksu_read_sepolicy_snapshot(pol, snapshot);
	if (IS_ERR(backup)) {
		pr_err("failed to create backup sepolicy: %ld\n",
		       PTR_ERR(backup));
		return;
	}

	backup->sidtab = kzalloc(sizeof(*backup->sidtab), GFP_KERNEL);
	if (!backup->sidtab) {
		pr_err("failed to alloc backup sidtab\n");
		ksu_destroy_sepolicy(backup);
		return;
	}

	ret = policydb_load_isids(&backup->policydb, backup->sidtab);
	if (ret) {
		pr_err("failed to load isids for backup sepolicy: %d\n", ret);
		kfree(backup->sidtab);
		ksu_destroy_sepolicy(backup);
		return;
	}

	if (!ksu_set_original_types(&pol->policydb, &backup->policydb,
				    pol->latest_granting))
		pr_warn(
		    "original type metadata unavailable, use name lookups\n");
	smp_store_release(&backup_sepolicy, backup);
	pr_info("backup sepolicy success\n");
}

static struct selinux_policy *
dup_policy_for_kernel_rules(struct selinux_policy *old_pol)
{
	struct policy_file snapshot;
	struct selinux_policy *pol;
	int ret;

	lockdep_assert_held(&selinux_state.policy_mutex);
	lockdep_assert_held(&ksu_backup_mutex);
	if (backup_sepolicy) {
		ksu_policy_decision("kernel_rules", "copy", "existing_backup");
		return ksu_dup_sepolicy(old_pol);
	}

	ksu_policy_decision("kernel_rules", "prepare", "first_backup");
	ret = ksu_write_sepolicy_snapshot(old_pol, &snapshot);
	if (ret) {
		pr_err("failed to create backup sepolicy: %d\n", ret);
		ksu_policy_decision("kernel_rules", "copy",
				    "backup_write_failed");
		return ksu_dup_sepolicy(old_pol);
	}

	backup_original_sepolicy(old_pol, &snapshot);
	pol = ksu_read_sepolicy_snapshot(old_pol, &snapshot);
	kvfree(snapshot.data);
	return pol;
}

static const char *ksu_file_load_perms[] = {
    "read", "open", "getattr", "map", "execute",
};

static const char *ksu_dir_load_perms[] = {
    "read",
    "open",
    "getattr",
    "search",
};

static const char *ksu_tmpfs_hook_perms[] = {
    "read", "open", "getattr", "map", "execute",
};

/* Read-only SCM_RIGHTS handoff and source mapping from su-domain zygiskd. */
static const char *ksu_tmpfs_receive_perms[] = {
    "read",
    "open",
    "getattr",
    "map",
};

static const char *ksu_process_execmem_perms[] = {
    "execmem",
};

struct ksu_process_policy_lease {
	struct list_head list;
	u32 process_type;
	u16 process_class;
	u32 added_av;
	u32 users;
};

static LIST_HEAD(ksu_process_policy_leases);

static struct ksu_process_policy_lease *
ksu_find_process_policy_lease(u32 process_type, u16 process_class)
{
	struct ksu_process_policy_lease *lease;

	list_for_each_entry (lease, &ksu_process_policy_leases, list) {
		if (lease->process_type == process_type &&
		    lease->process_class == process_class)
			return lease;
	}
	return NULL;
}

static u32 ksu_file_perm_mask(struct class_datum *cls, const char *perm_name)
{
	struct perm_datum *perm;

	if (!cls || !perm_name)
		return 0;

	perm = symtab_search(&cls->permissions, perm_name);
	if (!perm && cls->comdatum)
		perm = symtab_search(&cls->comdatum->permissions, perm_name);
	if (!perm || perm->value == 0 || perm->value > 32)
		return 0;
	return 1U << (perm->value - 1);
}

static u32 ksu_required_av(struct class_datum *cls, const char *const *perms,
			   int count)
{
	u32 av = 0;
	int i;

	for (i = 0; i < count; i++)
		av |= ksu_file_perm_mask(cls, perms[i]);
	return av;
}

static u32 ksu_direct_allowed_av(struct policydb *db, u32 src_type,
				 u32 tgt_type, u16 target_class)
{
	struct avtab_key key = {};
	struct avtab_node *node;

	key.source_type = src_type;
	key.target_type = tgt_type;
	key.target_class = target_class;
	key.specified = AVTAB_ALLOWED;
	node = avtab_search_node(&db->te_avtab, &key);
	return node ? node->datum.u.data : 0;
}

static u32 ksu_uncond_allowed_av_raw(struct policydb *db, u32 src_type,
				     u32 tgt_type, u16 target_class,
				     u32 exclude_concrete_av)
{
	struct avtab_key key = {
	    .target_class = target_class,
	    .specified = AVTAB_ALLOWED,
	};
	struct ebitmap *sattr, *tattr;
	struct ebitmap_node *snode, *tnode;
	struct avtab_node *node;
	unsigned int i, j;
	u32 allowed;

	if (!db || !src_type || src_type > db->p_types.nprim || !tgt_type ||
	    tgt_type > db->p_types.nprim || !target_class)
		return 0;

	allowed = ksu_direct_allowed_av(db, src_type, tgt_type, target_class) &
		  ~exclude_concrete_av;
	if (!db->type_attr_map_array)
		return allowed;

	sattr = &db->type_attr_map_array[src_type - 1];
	tattr = &db->type_attr_map_array[tgt_type - 1];
	ebitmap_for_each_positive_bit(sattr, snode, i)
	{
		ebitmap_for_each_positive_bit(tattr, tnode, j)
		{
			if (i + 1 == src_type && j + 1 == tgt_type)
				continue;
			key.source_type = i + 1;
			key.target_type = j + 1;
			node = avtab_search_node(&db->te_avtab, &key);
			if (node)
				allowed |= node->datum.u.data;
		}
	}
	return allowed;
}

#define KSU_TEMP_AV_RULE_MAX 64
#define KSU_TEMP_AV_BITS 32

struct ksu_temp_av_key {
	u32 src_type;
	u32 tgt_type;
	u16 tclass;
};

struct ksu_temp_av_rule {
	bool used;
	struct ksu_temp_av_key key;
	u32 refs[KSU_TEMP_AV_BITS];
};

static struct ksu_temp_av_rule ksu_temp_av_rules[KSU_TEMP_AV_RULE_MAX];

static bool ksu_temp_av_key_eq(const struct ksu_temp_av_key *a,
			       const struct ksu_temp_av_key *b)
{
	return a->src_type == b->src_type && a->tgt_type == b->tgt_type &&
	       a->tclass == b->tclass;
}

static struct ksu_temp_av_rule *
ksu_temp_av_find_locked(const struct ksu_temp_av_key *key)
{
	int i;

	for (i = 0; i < KSU_TEMP_AV_RULE_MAX; i++) {
		if (ksu_temp_av_rules[i].used &&
		    ksu_temp_av_key_eq(&ksu_temp_av_rules[i].key, key))
			return &ksu_temp_av_rules[i];
	}
	return NULL;
}

static struct ksu_temp_av_rule *ksu_temp_av_find_free_locked(void)
{
	int i;

	for (i = 0; i < KSU_TEMP_AV_RULE_MAX; i++) {
		if (!ksu_temp_av_rules[i].used)
			return &ksu_temp_av_rules[i];
	}
	return NULL;
}

static int ksu_temp_av_free_count_locked(void)
{
	int count = 0;
	int i;

	for (i = 0; i < KSU_TEMP_AV_RULE_MAX; i++) {
		if (!ksu_temp_av_rules[i].used)
			count++;
	}
	return count;
}

static u32 ksu_temp_av_mask_locked(const struct ksu_temp_av_key *key)
{
	struct ksu_temp_av_rule *rule = ksu_temp_av_find_locked(key);
	u32 mask = 0;
	int i;

	if (!rule)
		return 0;
	for (i = 0; i < KSU_TEMP_AV_BITS; i++) {
		if (rule->refs[i])
			mask |= 1U << i;
	}
	return mask;
}

static int ksu_temp_av_validate_add_locked(const struct ksu_temp_av_key *key,
					   u32 av, u32 refs)
{
	struct ksu_temp_av_rule *rule;
	int i;

	if (!av || !refs)
		return 0;
	rule = ksu_temp_av_find_locked(key);
	if (!rule && !ksu_temp_av_find_free_locked())
		return -ENOSPC;
	if (!rule)
		return 0;
	for (i = 0; i < KSU_TEMP_AV_BITS; i++) {
		if ((av & (1U << i)) && U32_MAX - rule->refs[i] < refs)
			return -EOVERFLOW;
	}
	return 0;
}

static void ksu_temp_av_add_locked(const struct ksu_temp_av_key *key, u32 av,
				   u32 refs)
{
	struct ksu_temp_av_rule *rule;
	int i;

	if (!av || !refs)
		return;
	rule = ksu_temp_av_find_locked(key);
	if (!rule) {
		rule = ksu_temp_av_find_free_locked();
		if (!rule)
			return;
		memset(rule, 0, sizeof(*rule));
		rule->used = true;
		rule->key = *key;
	}
	for (i = 0; i < KSU_TEMP_AV_BITS; i++) {
		if (av & (1U << i))
			rule->refs[i] += refs;
	}
}

static int ksu_temp_av_plan_release_locked(const struct ksu_temp_av_key *key,
					   u32 av, u32 refs, u32 *clear_av)
{
	struct ksu_temp_av_rule *rule;
	u32 clear = 0;
	int i;

	if (clear_av)
		*clear_av = 0;
	if (!av || !refs)
		return 0;
	rule = ksu_temp_av_find_locked(key);
	if (!rule)
		return -ENOENT;
	for (i = 0; i < KSU_TEMP_AV_BITS; i++) {
		if (!(av & (1U << i)))
			continue;
		if (rule->refs[i] < refs)
			return -EINVAL;
		if (rule->refs[i] == refs)
			clear |= 1U << i;
	}
	if (clear_av)
		*clear_av = clear;
	return 0;
}

static void ksu_temp_av_release_locked(const struct ksu_temp_av_key *key,
				       u32 av, u32 refs)
{
	struct ksu_temp_av_rule *rule;
	bool any = false;
	int i;

	if (!av || !refs)
		return;
	rule = ksu_temp_av_find_locked(key);
	if (!rule)
		return;
	for (i = 0; i < KSU_TEMP_AV_BITS; i++) {
		if (av & (1U << i))
			rule->refs[i] -= refs;
		if (rule->refs[i])
			any = true;
	}
	if (!any)
		memset(rule, 0, sizeof(*rule));
}

static u32 ksu_owned_temp_av_locked(u32 src_type, u32 tgt_type,
				    u16 target_class)
{
	struct ksu_temp_av_key key = {
	    .src_type = src_type,
	    .tgt_type = tgt_type,
	    .tclass = target_class,
	};
	u32 owned = ksu_temp_av_mask_locked(&key);

	if (src_type == tgt_type) {
		struct ksu_process_policy_lease *lease =
		    ksu_find_process_policy_lease(src_type, target_class);

		if (lease)
			owned |= lease->added_av;
	}
	return owned;
}

static u32 ksu_permanent_allowed_av(struct policydb *db, u32 src_type,
				    u32 tgt_type, u16 target_class)
{
	u32 allowed = ksu_uncond_allowed_av_raw(
	    db, src_type, tgt_type, target_class,
	    ksu_owned_temp_av_locked(src_type, tgt_type, target_class));
	unsigned int depth;

	if (!allowed || !db->type_val_to_struct)
		return allowed;

	for (depth = 0; depth < 8 && allowed; depth++) {
		struct type_datum *src = db->type_val_to_struct[src_type - 1];
		struct type_datum *tgt = db->type_val_to_struct[tgt_type - 1];

		if (!src)
			return 0;
		if (!src->bounds)
			return allowed;
		if (src->bounds > db->p_types.nprim)
			return 0;
		src_type = src->bounds;
		if (tgt && tgt->bounds) {
			if (tgt->bounds > db->p_types.nprim)
				return 0;
			tgt_type = tgt->bounds;
		}
		allowed &= ksu_uncond_allowed_av_raw(
		    db, src_type, tgt_type, target_class,
		    ksu_owned_temp_av_locked(src_type, tgt_type, target_class));
	}
	if (allowed) {
		struct type_datum *src = db->type_val_to_struct[src_type - 1];

		if (src && src->bounds)
			return 0;
	}
	return allowed;
}

static int ksu_temp_av_plan_allow_locked(struct policydb *db,
					 const struct ksu_temp_av_key *key,
					 u32 required_av, u32 *held_av,
					 u32 *commit_av)
{
	u32 perm_av;
	u32 owned_av;
	u32 held;
	int ret;

	if (held_av)
		*held_av = 0;
	if (commit_av)
		*commit_av = 0;
	if (!required_av)
		return 0;
	owned_av = ksu_temp_av_mask_locked(key);
	perm_av = ksu_permanent_allowed_av(db, key->src_type, key->tgt_type,
					   key->tclass);
	held = required_av & ~perm_av;
	ret = ksu_temp_av_validate_add_locked(key, held, 1);
	if (ret)
		return ret;
	if (held_av)
		*held_av = held;
	if (commit_av)
		*commit_av = held & ~owned_av;
	return 0;
}

static const char *ksu_type_name_by_value(struct policydb *db, u32 type)
{
	if (!db || type == 0 || type > db->p_types.nprim)
		return NULL;
	if (!db->sym_val_to_name[SYM_TYPES])
		return NULL;
	return db->sym_val_to_name[SYM_TYPES][type - 1];
}

static u32 ksu_type_value_by_name(struct policydb *db, const char *name)
{
	struct type_datum *type;

	if (!db || !name)
		return 0;
	type = symtab_search(&db->p_types, name);
	return type ? type->value : 0;
}

static bool ksu_apply_file_av(struct policydb *db, const char *src,
			      const char *tgt, u32 av, bool allow,
			      const char *const *perms, int count)
{
	struct class_datum *cls;
	bool ok = true;
	int i;

	cls = symtab_search(&db->p_classes, "file");
	if (!cls)
		return false;

	for (i = 0; i < count; i++) {
		u32 mask = ksu_file_perm_mask(cls, perms[i]);

		if (!(av & mask))
			continue;
		if (allow)
			ok = ksu_allow(db, src, tgt, "file", perms[i]) && ok;
		else
			ok = ksu_deny(db, src, tgt, "file", perms[i]) && ok;
	}
	return ok;
}

static bool ksu_apply_dir_av(struct policydb *db, const char *src,
			     const char *tgt, u32 av, bool allow)
{
	struct class_datum *cls;
	bool ok = true;
	int i;

	cls = symtab_search(&db->p_classes, "dir");
	if (!cls)
		return false;

	for (i = 0; i < ARRAY_SIZE(ksu_dir_load_perms); i++) {
		u32 mask = ksu_file_perm_mask(cls, ksu_dir_load_perms[i]);

		if (!(av & mask))
			continue;
		if (allow)
			ok = ksu_allow(db, src, tgt, "dir",
				       ksu_dir_load_perms[i]) &&
			     ok;
		else
			ok = ksu_deny(db, src, tgt, "dir",
				      ksu_dir_load_perms[i]) &&
			     ok;
	}
	return ok;
}

static bool ksu_apply_process_av(struct policydb *db, const char *src, u32 av,
				 bool allow)
{
	struct class_datum *cls;
	bool ok = true;
	int i;

	cls = symtab_search(&db->p_classes, "process");
	if (!cls)
		return false;

	for (i = 0; i < ARRAY_SIZE(ksu_process_execmem_perms); i++) {
		const char *perm = ksu_process_execmem_perms[i];
		u32 mask = ksu_file_perm_mask(cls, perm);

		if (!(av & mask))
			continue;
		if (allow)
			ok = ksu_allow(db, src, src, "process", perm) && ok;
		else
			ok = ksu_deny(db, src, src, "process", perm) && ok;
	}
	return ok;
}

static int ksu_file_load_policy_allow_sid(struct file *file, u32 ssid,
					  bool include_dir, bool receive_only,
					  const char *const *tmpfs_perms,
					  int tmpfs_perm_count,
					  struct ksu_file_load_policy *state)
{
	struct selinux_policy *pol, *old_pol;
	struct policydb *db;
	struct inode_security_struct *isec;
	struct context *scontext;
	struct context *tcontext;
	struct class_datum *cls;
	struct class_datum *dir_cls = NULL;
	struct ksu_temp_av_key file_key = {};
	struct ksu_temp_av_key tmpfs_key = {};
	struct ksu_temp_av_key dir_key = {};
	const char *src_name;
	const char *tgt_name;
	char src_log[64];
	char tgt_log[64];
	u32 tsid;
	u32 required_av;
	u32 add_av = 0;
	u32 file_commit_av = 0;
	u32 tmpfs_type;
	u32 tmpfs_required_av;
	u32 tmpfs_add_av = 0;
	u32 tmpfs_commit_av = 0;
	u32 dir_required_av = 0;
	u32 dir_add_av = 0;
	u32 dir_commit_av = 0;
	bool commit_policy;
	int needed_slots = 0;
	int ret = 0;

	if (!file || !state)
		return -EINVAL;
	if (state->added_av || state->tmpfs_added_av || state->dir_added_av ||
	    state->process_added_av || state->file_lease_refs ||
	    state->tmpfs_lease_refs || state->dir_lease_refs ||
	    state->process_lease_refs)
		return -EBUSY;
	memset(state, 0, sizeof(*state));

	isec = ksu_selinux_inode(file_inode(file));
	if (IS_ERR(isec))
		return PTR_ERR(isec);
	if (!isec)
		return -EINVAL;
	tsid = isec->sid;
	if (!ssid || !tsid)
		return -EINVAL;

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = selinux_state.policy;
	db = &old_pol->policydb;
	scontext = sidtab_search(old_pol->sidtab, ssid);
	tcontext = sidtab_search(old_pol->sidtab, tsid);
	if (!scontext || !tcontext) {
		ret = -ENOENT;
		goto out_unlock;
	}
	cls = symtab_search(&db->p_classes, "file");
	if (!cls) {
		ret = -ENOENT;
		goto out_unlock;
	}
	if (include_dir) {
		dir_cls = symtab_search(&db->p_classes, "dir");
		if (!dir_cls) {
			ret = -ENOENT;
			goto out_unlock;
		}
	}
	src_name = ksu_type_name_by_value(db, scontext->type);
	tgt_name = ksu_type_name_by_value(db, tcontext->type);
	if (!src_name || !tgt_name) {
		ret = -ENOENT;
		goto out_unlock;
	}
	strscpy(src_log, src_name, sizeof(src_log));
	strscpy(tgt_log, tgt_name, sizeof(tgt_log));

	required_av = receive_only
			  ? ksu_required_av(cls, ksu_tmpfs_receive_perms,
					    ARRAY_SIZE(ksu_tmpfs_receive_perms))
			  : ksu_required_av(cls, ksu_file_load_perms,
					    ARRAY_SIZE(ksu_file_load_perms));
	if (dir_cls) {
		dir_required_av =
		    ksu_required_av(dir_cls, ksu_dir_load_perms,
				    ARRAY_SIZE(ksu_dir_load_perms));
	}

	tmpfs_type = tmpfs_perms && tmpfs_perm_count > 0
			 ? ksu_type_value_by_name(db, "tmpfs")
			 : 0;
	if (tmpfs_type) {
		tmpfs_required_av =
		    ksu_required_av(cls, tmpfs_perms, tmpfs_perm_count);
		if (tmpfs_type == tcontext->type) {
			/* The tmpfs role is a superset; acquire the key only
			 * once. */
			required_av = 0;
		}
	}

	file_key.src_type = scontext->type;
	file_key.tgt_type = tcontext->type;
	file_key.tclass = cls->value;
	ret = ksu_temp_av_plan_allow_locked(db, &file_key, required_av, &add_av,
					    &file_commit_av);
	if (ret)
		goto out_unlock;
	if (dir_cls) {
		dir_key.src_type = scontext->type;
		dir_key.tgt_type = tcontext->type;
		dir_key.tclass = dir_cls->value;
		ret = ksu_temp_av_plan_allow_locked(
		    db, &dir_key, dir_required_av, &dir_add_av, &dir_commit_av);
		if (ret)
			goto out_unlock;
	}
	if (tmpfs_type) {
		tmpfs_key.src_type = scontext->type;
		tmpfs_key.tgt_type = tmpfs_type;
		tmpfs_key.tclass = cls->value;
		ret = ksu_temp_av_plan_allow_locked(
		    db, &tmpfs_key, tmpfs_required_av, &tmpfs_add_av,
		    &tmpfs_commit_av);
		if (ret)
			goto out_unlock;
	}
	if (add_av && !ksu_temp_av_find_locked(&file_key))
		needed_slots++;
	if (dir_add_av && !ksu_temp_av_find_locked(&dir_key))
		needed_slots++;
	if (tmpfs_add_av && !ksu_temp_av_find_locked(&tmpfs_key))
		needed_slots++;
	if (needed_slots > ksu_temp_av_free_count_locked()) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	state->src_type = scontext->type;
	state->tgt_type = tcontext->type;
	state->tmpfs_type = tmpfs_type;
	state->target_class = cls->value;
	state->dir_class = dir_cls ? dir_cls->value : 0;
	state->added_av = add_av;
	state->tmpfs_added_av = tmpfs_add_av;
	state->dir_added_av = dir_add_av;
	state->file_lease_refs = add_av ? 1 : 0;
	state->tmpfs_lease_refs = tmpfs_add_av ? 1 : 0;
	state->dir_lease_refs = dir_add_av ? 1 : 0;

	if (!add_av && !tmpfs_add_av && !dir_add_av) {
		ksu_policy_decision("file", "skip",
				    (required_av || dir_required_av ||
				     (tmpfs_type && tmpfs_required_av))
					? "direct"
					: "empty");
		goto out_unlock;
	}
	commit_policy = file_commit_av || tmpfs_commit_av || dir_commit_av;
	if (!commit_policy) {
		ksu_policy_decision("file", "skip", "existing_lease");
		goto add_leases;
	}

	ksu_policy_decision("file", "copy", "modify");
	pol = ksu_dup_sepolicy(rcu_dereference_protected(
	    old_pol, lockdep_is_held(&selinux_state.policy_mutex)));
	if (IS_ERR(pol)) {
		ret = PTR_ERR(pol);
		pr_err("file_load_policy: dup failed: %d\n", ret);
		goto out_unlock;
	}
	db = &pol->policydb;
	if (file_commit_av &&
	    !ksu_apply_file_av(db, src_name, tgt_name, file_commit_av, true,
			       ksu_file_load_perms,
			       ARRAY_SIZE(ksu_file_load_perms))) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}
	if (tmpfs_commit_av &&
	    !ksu_apply_file_av(db, src_name, "tmpfs", tmpfs_commit_av, true,
			       tmpfs_perms, tmpfs_perm_count)) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}
	if (dir_commit_av &&
	    !ksu_apply_dir_av(db, src_name, tgt_name, dir_commit_av, true)) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = publish_temp_policy(pol, old_pol);
	if (ret) {
		ksu_destroy_sepolicy(pol);
		goto out_unlock;
	}

add_leases:
	ksu_temp_av_add_locked(&file_key, add_av, 1);
	ksu_temp_av_add_locked(&dir_key, dir_add_av, 1);
	ksu_temp_av_add_locked(&tmpfs_key, tmpfs_add_av, 1);
	pr_info("file_load_policy: allow src=%s tgt=%s file=0x%x "
		"dir=0x%x tmpfs=0x%x committed=0x%x/0x%x/0x%x\n",
		src_log, tgt_log, add_av, dir_add_av, tmpfs_add_av,
		file_commit_av, dir_commit_av, tmpfs_commit_av);

out_unlock:
	if (ret)
		memset(state, 0, sizeof(*state));
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}

int ksu_file_load_policy_allow_current(struct file *file,
				       struct ksu_file_load_policy *state)
{
	if (IS_ENABLED(CONFIG_KSU_YUKIZYGISK) && yz_fixed_policy_active())
		return yz_fixed_policy_check(file, current_cred(), false);
	return ksu_file_load_policy_allow_sid(
	    file, current_sid(), false, false, ksu_tmpfs_hook_perms,
	    ARRAY_SIZE(ksu_tmpfs_hook_perms), state);
}

static u32 ksu_file_load_policy_cred_sid(const struct cred *cred)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
	const struct task_security_struct *tsec;
#else
	const struct cred_security_struct *tsec;
#endif // #if LINUX_VERSION_CODE < KERNEL_VERSION...

	if (!cred)
		return 0;
	tsec = selinux_cred(cred);
	return tsec ? tsec->sid : 0;
}

int ksu_file_load_policy_allow_cred(struct file *file, const struct cred *cred,
				    struct ksu_file_load_policy *state)
{
	u32 sid = ksu_file_load_policy_cred_sid(cred);

	if (IS_ENABLED(CONFIG_KSU_YUKIZYGISK) && yz_fixed_policy_active())
		return yz_fixed_policy_check(file, cred, true);

	if (!sid || !file)
		return -EINVAL;
	if (!S_ISDIR(file_inode(file)->i_mode))
		return ksu_file_load_policy_allow_sid(file, sid, false, true,
						      NULL, 0, state);
	return ksu_file_load_policy_allow_sid(
	    file, sid, true, false, ksu_tmpfs_receive_perms,
	    ARRAY_SIZE(ksu_tmpfs_receive_perms), state);
}

static int
ksu_file_load_policy_allow_execmem_sid(u32 ssid,
				       struct ksu_file_load_policy *state)
{
	struct selinux_policy *pol, *old_pol;
	struct ksu_process_policy_lease *lease;
	struct ksu_process_policy_lease *new_lease = NULL;
	struct policydb *db;
	struct context *scontext;
	struct class_datum *cls;
	const char *src_name;
	u32 src_type;
	u16 process_class;
	u32 required_av;
	u32 direct_av;
	u32 add_av;
	int ret = 0;

	if (!state || !ssid)
		return -EINVAL;

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = selinux_state.policy;
	db = &old_pol->policydb;
	scontext = sidtab_search(old_pol->sidtab, ssid);
	if (!scontext) {
		ret = -ENOENT;
		goto out_unlock;
	}
	cls = symtab_search(&db->p_classes, "process");
	if (!cls) {
		ret = -ENOENT;
		goto out_unlock;
	}
	src_type = scontext->type;
	process_class = cls->value;
	if ((state->src_type && state->src_type != src_type) ||
	    (state->process_lease_refs &&
	     (state->process_type != src_type ||
	      state->process_class != process_class))) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (!!state->process_added_av != !!state->process_lease_refs) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (state->process_lease_refs) {
		ksu_policy_decision("process", "skip", "already_held");
		goto out_unlock;
	}
	src_name = ksu_type_name_by_value(db, src_type);
	if (!src_name) {
		ret = -ENOENT;
		goto out_unlock;
	}

	required_av = ksu_required_av(cls, ksu_process_execmem_perms,
				      ARRAY_SIZE(ksu_process_execmem_perms));
	lease = ksu_find_process_policy_lease(src_type, process_class);
	if (lease) {
		if (lease->added_av != required_av || lease->users == U32_MAX) {
			ret = -EOVERFLOW;
			goto out_unlock;
		}
		lease->users++;
		state->process_type = lease->process_type;
		state->process_class = lease->process_class;
		state->process_added_av = lease->added_av;
		state->process_lease_refs = 1;
		ksu_policy_decision("process", "skip", "existing_lease");
		goto out_unlock;
	}

	direct_av =
	    ksu_permanent_allowed_av(db, src_type, src_type, process_class);
	add_av = required_av & ~direct_av;
	if (!add_av) {
		ksu_policy_decision("process", "skip",
				    required_av ? "direct" : "empty");
		goto out_unlock;
	}

	new_lease = kzalloc(sizeof(*new_lease), GFP_KERNEL);
	if (!new_lease) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	ksu_policy_decision("process", "copy", "modify");
	pol = ksu_dup_sepolicy(rcu_dereference_protected(
	    old_pol, lockdep_is_held(&selinux_state.policy_mutex)));
	if (IS_ERR(pol)) {
		ret = PTR_ERR(pol);
		pr_err("file_load_policy: execmem dup failed: %d\n", ret);
		goto out_unlock;
	}
	db = &pol->policydb;
	if (!ksu_apply_process_av(db, src_name, add_av, true)) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = publish_temp_policy(pol, old_pol);
	if (ret) {
		ksu_destroy_sepolicy(pol);
		goto out_unlock;
	}

	state->process_type = src_type;
	state->process_class = process_class;
	state->process_added_av = add_av;
	state->process_lease_refs = 1;

	INIT_LIST_HEAD(&new_lease->list);
	new_lease->process_type = src_type;
	new_lease->process_class = process_class;
	new_lease->added_av = add_av;
	new_lease->users = 1;
	list_add_tail(&new_lease->list, &ksu_process_policy_leases);
	new_lease = NULL;

	pr_info("file_load_policy: allow src=%s process added=0x%x\n",
		ksu_type_name_by_value(db, src_type) ?: "?", add_av);

out_unlock:
	kfree(new_lease);
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}

int ksu_file_load_policy_allow_execmem_current(
    struct ksu_file_load_policy *state)
{
	if (IS_ENABLED(CONFIG_KSU_YUKIZYGISK) && yz_fixed_policy_active())
		return yz_fixed_policy_check_execmem(current_cred());
	return ksu_file_load_policy_allow_execmem_sid(current_sid(), state);
}

int ksu_file_load_policy_allow_execmem_cred(const struct cred *cred,
					    struct ksu_file_load_policy *state)
{
	u32 sid = ksu_file_load_policy_cred_sid(cred);

	if (IS_ENABLED(CONFIG_KSU_YUKIZYGISK) && yz_fixed_policy_active())
		return yz_fixed_policy_check_execmem(cred);

	if (!sid)
		return -EINVAL;
	return ksu_file_load_policy_allow_execmem_sid(sid, state);
}

int ksu_file_load_policy_restore(const struct ksu_file_load_policy *state)
{
	struct selinux_policy *pol, *old_pol;
	struct ksu_process_policy_lease *lease = NULL;
	struct policydb *db;
	struct ksu_temp_av_key file_key = {};
	struct ksu_temp_av_key tmpfs_key = {};
	struct ksu_temp_av_key dir_key = {};
	const char *src_name;
	const char *tgt_name = NULL;
	const char *tmpfs_name = NULL;
	const char *process_name = NULL;
	u32 file_clear_av = 0;
	u32 tmpfs_clear_av = 0;
	u32 dir_clear_av = 0;
	bool release_process = false;
	bool restore_non_process;
	int ret = 0;

	if (!state)
		return 0;
	if (!!state->added_av != !!state->file_lease_refs ||
	    !!state->tmpfs_added_av != !!state->tmpfs_lease_refs ||
	    !!state->dir_added_av != !!state->dir_lease_refs)
		return -EINVAL;
	if (!!state->process_added_av != !!state->process_lease_refs)
		return -EINVAL;
	if (!state->added_av && !state->tmpfs_added_av &&
	    !state->process_added_av && !state->dir_added_av) {
		ksu_policy_decision("restore", "skip", "empty");
		return 0;
	}

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = selinux_state.policy;
	db = &old_pol->policydb;
	if (state->added_av) {
		file_key.src_type = state->src_type;
		file_key.tgt_type = state->tgt_type;
		file_key.tclass = state->target_class;
		ret = ksu_temp_av_plan_release_locked(
		    &file_key, state->added_av, state->file_lease_refs,
		    &file_clear_av);
		if (ret)
			goto out_unlock;
	}
	if (state->tmpfs_added_av) {
		tmpfs_key.src_type = state->src_type;
		tmpfs_key.tgt_type = state->tmpfs_type;
		tmpfs_key.tclass = state->target_class;
		ret = ksu_temp_av_plan_release_locked(
		    &tmpfs_key, state->tmpfs_added_av, state->tmpfs_lease_refs,
		    &tmpfs_clear_av);
		if (ret)
			goto out_unlock;
	}
	if (state->dir_added_av) {
		dir_key.src_type = state->src_type;
		dir_key.tgt_type = state->tgt_type;
		dir_key.tclass = state->dir_class;
		ret = ksu_temp_av_plan_release_locked(
		    &dir_key, state->dir_added_av, state->dir_lease_refs,
		    &dir_clear_av);
		if (ret)
			goto out_unlock;
	}
	restore_non_process = file_clear_av || tmpfs_clear_av || dir_clear_av;
	if (state->process_lease_refs) {
		lease = ksu_find_process_policy_lease(state->process_type,
						      state->process_class);
		if (!lease || lease->added_av != state->process_added_av ||
		    state->process_lease_refs > lease->users) {
			ret = -EINVAL;
			goto out_unlock;
		}
		release_process = state->process_lease_refs == lease->users;
		if (!restore_non_process && !release_process) {
			ksu_temp_av_release_locked(&file_key, state->added_av,
						   state->file_lease_refs);
			ksu_temp_av_release_locked(&tmpfs_key,
						   state->tmpfs_added_av,
						   state->tmpfs_lease_refs);
			ksu_temp_av_release_locked(&dir_key,
						   state->dir_added_av,
						   state->dir_lease_refs);
			lease->users -= state->process_lease_refs;
			ksu_policy_decision("restore", "skip", "retained");
			pr_info(
			    "file_load_policy: process lease retained type=%u "
			    "users=%u\n",
			    lease->process_type, lease->users);
			goto out_unlock;
		}
	}
	if (!restore_non_process && !release_process) {
		ksu_temp_av_release_locked(&file_key, state->added_av,
					   state->file_lease_refs);
		ksu_temp_av_release_locked(&tmpfs_key, state->tmpfs_added_av,
					   state->tmpfs_lease_refs);
		ksu_temp_av_release_locked(&dir_key, state->dir_added_av,
					   state->dir_lease_refs);
		ksu_policy_decision("restore", "skip", "retained");
		goto out_unlock;
	}

	src_name = restore_non_process
		       ? ksu_type_name_by_value(db, state->src_type)
		       : NULL;
	if (file_clear_av || dir_clear_av)
		tgt_name = ksu_type_name_by_value(db, state->tgt_type);
	if (tmpfs_clear_av)
		tmpfs_name = ksu_type_name_by_value(db, state->tmpfs_type);
	if (release_process)
		process_name = ksu_type_name_by_value(db, state->process_type);
	if ((restore_non_process && !src_name) ||
	    ((file_clear_av || dir_clear_av) && !tgt_name) ||
	    (tmpfs_clear_av && !tmpfs_name) ||
	    (release_process && !process_name)) {
		ret = -ENOENT;
		goto out_unlock;
	}

	ksu_policy_decision("restore", "copy", "last_holder");
	pol = ksu_dup_sepolicy(rcu_dereference_protected(
	    old_pol, lockdep_is_held(&selinux_state.policy_mutex)));
	if (IS_ERR(pol)) {
		ret = PTR_ERR(pol);
		pr_err("file_load_policy: restore dup failed: %d\n", ret);
		goto out_unlock;
	}
	db = &pol->policydb;
	if (file_clear_av &&
	    !ksu_apply_file_av(db, src_name, tgt_name, file_clear_av, false,
			       ksu_file_load_perms,
			       ARRAY_SIZE(ksu_file_load_perms))) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}
	if (tmpfs_clear_av &&
	    !ksu_apply_file_av(db, src_name, tmpfs_name, tmpfs_clear_av, false,
			       ksu_tmpfs_hook_perms,
			       ARRAY_SIZE(ksu_tmpfs_hook_perms))) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}
	if (dir_clear_av &&
	    !ksu_apply_dir_av(db, src_name, tgt_name, dir_clear_av, false)) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}
	if (release_process &&
	    !ksu_apply_process_av(db, process_name, state->process_added_av,
				  false)) {
		ksu_destroy_sepolicy(pol);
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = publish_temp_policy(pol, old_pol);
	if (ret) {
		ksu_destroy_sepolicy(pol);
		goto out_unlock;
	}
	src_name = restore_non_process
		       ? ksu_type_name_by_value(db, state->src_type)
		       : NULL;
	tgt_name = (file_clear_av || dir_clear_av)
		       ? ksu_type_name_by_value(db, state->tgt_type)
		       : NULL;
	process_name = release_process
			   ? ksu_type_name_by_value(db, state->process_type)
			   : NULL;
	pr_info("file_load_policy: restore src=%s tgt=%s file cleared=0x%x "
		"dir=0x%x tmpfs=0x%x process=0x%x refs=%u\n",
		src_name ? src_name : (process_name ?: "-"),
		tgt_name ? tgt_name : "-", file_clear_av, dir_clear_av,
		tmpfs_clear_av, release_process ? state->process_added_av : 0,
		state->process_lease_refs);
	ksu_temp_av_release_locked(&file_key, state->added_av,
				   state->file_lease_refs);
	ksu_temp_av_release_locked(&tmpfs_key, state->tmpfs_added_av,
				   state->tmpfs_lease_refs);
	ksu_temp_av_release_locked(&dir_key, state->dir_added_av,
				   state->dir_lease_refs);
	if (lease) {
		lease->users -= state->process_lease_refs;
		if (!lease->users) {
			list_del(&lease->list);
			kfree(lease);
		}
	}

out_unlock:
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}

static void apply_root_domain_rules(struct policydb *db, const char *domain)
{
	ksu_permissive(db, domain);
	ksu_typeattribute(db, domain, "mlstrustedsubject");
	ksu_typeattribute(db, domain, "netdomain");
	ksu_typeattribute(db, domain, "bluetoothdomain");

	// allow all!
	ksu_allow(db, domain, ALL, ALL, ALL);

	// allow us do any ioctl
	if (db->policyvers >= POLICYDB_VERSION_XPERMS_IOCTL) {
		ksu_allowxperm(db, domain, ALL, "blk_file", ALL);
		ksu_allowxperm(db, domain, ALL, "fifo_file", ALL);
		ksu_allowxperm(db, domain, ALL, "chr_file", ALL);
		ksu_allowxperm(db, domain, ALL, "file", ALL);
	}

	// our ksud triggered by init
	ksu_allow(db, "init", domain, ALL, ALL);

	// copied from Magisk rules
	// suRights
	ksu_allow(db, "servicemanager", domain, "dir", "search");
	ksu_allow(db, "servicemanager", domain, "dir", "read");
	ksu_allow(db, "servicemanager", domain, "file", "open");
	ksu_allow(db, "servicemanager", domain, "file", "read");
	ksu_allow(db, "servicemanager", domain, "process", "getattr");
	ksu_allow(db, ALL, domain, "process", "sigchld");

	// allowLog
	ksu_allow(db, "logd", domain, "dir", "search");
	ksu_allow(db, "logd", domain, "file", "read");
	ksu_allow(db, "logd", domain, "file", "open");
	ksu_allow(db, "logd", domain, "file", "getattr");
	ksu_allow(db, "logd", domain, "process", "getattr");

	// dumpsys
	ksu_allow(db, ALL, domain, "fd", "use");
	ksu_allow(db, ALL, domain, "fifo_file", "write");
	ksu_allow(db, ALL, domain, "fifo_file", "read");
	ksu_allow(db, ALL, domain, "fifo_file", "open");
	ksu_allow(db, ALL, domain, "fifo_file", "getattr");
	ksu_allow(db, ALL, domain, "unix_stream_socket", "read");
	ksu_allow(db, ALL, domain, "unix_stream_socket", "write");
	ksu_allow(db, ALL, domain, "unix_stream_socket", "connectto");
	ksu_allow(db, ALL, domain, "unix_stream_socket", "getopt");
	ksu_allow(db, ALL, domain, "unix_stream_socket", "getattr");

	// Use memfd created by a root domain.
	ksu_allow(db, ALL, domain, "memfd_file", "execute");
	ksu_allow(db, ALL, domain, "memfd_file", "getattr");
	ksu_allow(db, ALL, domain, "memfd_file", "map");
	ksu_allow(db, ALL, domain, "memfd_file", "read");
	ksu_allow(db, ALL, domain, "memfd_file", "write");

	// bootctl
	ksu_allow(db, "hwservicemanager", domain, "dir", "search");
	ksu_allow(db, "hwservicemanager", domain, "file", "read");
	ksu_allow(db, "hwservicemanager", domain, "file", "open");
	ksu_allow(db, "hwservicemanager", domain, "process", "getattr");

	// Allow all binder transactions
	ksu_allow(db, ALL, domain, "binder", ALL);

	// Allow system_server to kill root processes.
	ksu_allow(db, "system_server", domain, "process", "getpgid");
	ksu_allow(db, "system_server", domain, "process", "sigkill");

	// https://android-review.googlesource.com/c/platform/system/logging/+/3725346
	ksu_dontaudit(db, "untrusted_app", domain, "dir", "getattr");
}

struct ksu_avc_auditdeny_saved {
	u32 src;
	u32 tgt;
	u16 cls;
	u32 orig_data;
};

struct ksu_avc_spoof_journal {
	struct ksu_avc_auditdeny_saved *av;
	size_t av_count;
	size_t av_cap;
};

/* Protected by selinux_state.policy_mutex. */
static bool avc_spoof_applied;
static u32 avc_spoof_stock_type_limit;
static struct ksu_avc_spoof_journal avc_spoof_journal;

static const char *const avc_spoof_root_domains[] = {
    KERNEL_SU_DOMAIN,
    KSU_LEGACY_SU_DOMAIN,
    "magisk",
};

static const char *const avc_spoof_all_targets[] = {
    KERNEL_SU_DOMAIN, KSU_LEGACY_SU_DOMAIN, "magisk",
    KERNEL_SU_FILE,   "kagami_image",
};

static const char *const avc_spoof_seed_attrs[] = {
    "domain",
    "file_type",
    "property_type",
    "dev_type",
    "fs_type",
    "service_manager_type",
    "hwservice_manager_type",
    "vndservice_manager_type",
    "port_type",
    "node_type",
    "netif_type",
    "sysfs_type",
    "proc_type",
    "keystore2_key_type",
};

static void avc_spoof_journal_free(struct ksu_avc_spoof_journal *journal)
{
	kvfree(journal->av);
	memset(journal, 0, sizeof(*journal));
}

static int avc_spoof_grow_array(void **buf, size_t *cap, size_t count,
				size_t needed, size_t elem_size)
{
	size_t new_cap;
	size_t bytes;
	void *new_buf;

	if (needed <= *cap)
		return 0;

	new_cap = *cap ? *cap : 256;
	while (new_cap < needed) {
		if (check_mul_overflow(new_cap, (size_t)2, &new_cap)) {
			new_cap = needed;
			break;
		}
	}

	if (check_mul_overflow(new_cap, elem_size, &bytes))
		return -EOVERFLOW;

	new_buf = kvmalloc(bytes, GFP_KERNEL);
	if (!new_buf)
		return -ENOMEM;

	if (count)
		memcpy(new_buf, *buf, count * elem_size);
	kvfree(*buf);
	*buf = new_buf;
	*cap = new_cap;
	return 0;
}

static int avc_spoof_journal_push_av(struct ksu_avc_spoof_journal *journal,
				     u32 src, u32 tgt, u16 cls, u32 orig_data)
{
	int ret;
	struct ksu_avc_auditdeny_saved *entry;

	ret = avc_spoof_grow_array((void **)&journal->av, &journal->av_cap,
				   journal->av_count, journal->av_count + 1,
				   sizeof(*journal->av));
	if (ret)
		return ret;

	entry = &journal->av[journal->av_count++];
	entry->src = src;
	entry->tgt = tgt;
	entry->cls = cls;
	entry->orig_data = orig_data;
	return 0;
}

static u32 avc_spoof_lookup_type(struct policydb *db, const char *name)
{
	struct type_datum *td = symtab_search(&db->p_types, name);

	if (!td || td->value == 0 || td->value > db->p_types.nprim)
		return 0;
	return td->value;
}

static int avc_spoof_apply_pair_av(struct policydb *db,
				   struct ksu_avc_spoof_journal *delta, u32 src,
				   u32 tgt, const u16 *classes, u32 class_count)
{
	u32 i;

	for (i = 0; i < class_count; i++) {
		u32 old_data = ~0U;
		int ret;

		ret = avc_spoof_grow_array((void **)&delta->av, &delta->av_cap,
					   delta->av_count, delta->av_count + 1,
					   sizeof(*delta->av));
		if (ret)
			return ret;

		if (!ksu_set_auditdeny_raw(db, src, tgt, classes[i], 0U,
					   &old_data))
			return -ENOMEM;
		if (old_data == 0U)
			continue;

		ret = avc_spoof_journal_push_av(delta, src, tgt, classes[i],
						old_data);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Build a compact set of existing attributes/types that covers every concrete
 * type in db, including attribute-less types such as security and unlabeled.
 */
static int avc_spoof_build_target_cover(struct policydb *db, u32 **out_cover,
					u32 *out_count)
{
	u32 ntypes = db->p_types.nprim;
	unsigned long *selected;
	u32 *cover;
	u32 count = 0;
	u32 idx;
	size_t i;

	if (!ntypes || !db->type_val_to_struct || !db->type_attr_map_array) {
		*out_cover = NULL;
		*out_count = 0;
		return 0;
	}

	selected =
	    kvcalloc(BITS_TO_LONGS(ntypes), sizeof(*selected), GFP_KERNEL);
	if (!selected)
		return -ENOMEM;

	cover = kvcalloc(ntypes, sizeof(*cover), GFP_KERNEL);
	if (!cover) {
		kvfree(selected);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(avc_spoof_seed_attrs); i++) {
		struct type_datum *td =
		    symtab_search(&db->p_types, avc_spoof_seed_attrs[i]);

		if (!td || !td->attribute || td->value == 0 ||
		    td->value > ntypes)
			continue;
		if (!test_bit(td->value - 1, selected)) {
			__set_bit(td->value - 1, selected);
			cover[count++] = td->value;
		}
	}

	for (idx = 0; idx < ntypes; idx++) {
		struct type_datum *td = db->type_val_to_struct[idx];
		struct ebitmap *attr_map;
		struct ebitmap_node *enode;
		unsigned int bit;
		bool covered = false;
		u32 pick = idx + 1;
		u32 j;

		if (!td || td->attribute)
			continue;

		attr_map = &db->type_attr_map_array[idx];
		for (j = 0; j < count; j++) {
			if (ksu_ebitmap_has_bit(attr_map, cover[j] - 1)) {
				covered = true;
				break;
			}
		}
		if (covered)
			continue;

		ebitmap_for_each_positive_bit(attr_map, enode, bit)
		{
			if (bit < ntypes && bit != idx &&
			    db->type_val_to_struct[bit] &&
			    db->type_val_to_struct[bit]->attribute) {
				pick = bit + 1;
				break;
			}
		}

		if (!test_bit(pick - 1, selected)) {
			__set_bit(pick - 1, selected);
			cover[count++] = pick;
		}
	}

	kvfree(selected);
	*out_cover = cover;
	*out_count = count;
	return 0;
}

static bool avc_spoof_has_type(const u32 *list, u32 count, u32 type_val)
{
	u32 i;

	for (i = 0; i < count; i++) {
		if (list[i] == type_val)
			return true;
	}
	return false;
}

static void avc_spoof_add_unique_type(u32 *list, u32 *count, u32 max_count,
				      u32 type_val)
{
	if (!type_val || *count >= max_count ||
	    avc_spoof_has_type(list, *count, type_val))
		return;
	list[(*count)++] = type_val;
}

/*
 * Collect explicit root/file types plus every concrete type added after stock
 * policy load (e.g. module sepolicy types such as lsposed_files). Module types
 * carrying the "domain" attribute also receive outgoing suppression.
 */
static int avc_spoof_collect_targets(struct policydb *db, u32 **out_targets,
				     u32 *out_target_count, u32 **out_sources,
				     u32 *out_source_count)
{
	u32 ntypes = db->p_types.nprim;
	u32 dynamic_count = 0;
	u32 max_targets;
	u32 max_sources;
	u32 *targets;
	u32 *sources;
	u32 target_count = 0;
	u32 source_count = 0;
	u32 domain_attr;
	u32 idx;
	size_t i;

	if (avc_spoof_stock_type_limit && avc_spoof_stock_type_limit < ntypes)
		dynamic_count = ntypes - avc_spoof_stock_type_limit;

	max_targets = ARRAY_SIZE(avc_spoof_all_targets) + dynamic_count;
	max_sources = ARRAY_SIZE(avc_spoof_root_domains) + dynamic_count;

	targets = kvcalloc(max_targets, sizeof(*targets), GFP_KERNEL);
	if (!targets)
		return -ENOMEM;

	sources = kvcalloc(max_sources, sizeof(*sources), GFP_KERNEL);
	if (!sources) {
		kvfree(targets);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(avc_spoof_all_targets); i++)
		avc_spoof_add_unique_type(
		    targets, &target_count, max_targets,
		    avc_spoof_lookup_type(db, avc_spoof_all_targets[i]));

	for (i = 0; i < ARRAY_SIZE(avc_spoof_root_domains); i++)
		avc_spoof_add_unique_type(
		    sources, &source_count, max_sources,
		    avc_spoof_lookup_type(db, avc_spoof_root_domains[i]));

	domain_attr = avc_spoof_lookup_type(db, "domain");
	if (dynamic_count && db->type_val_to_struct) {
		for (idx = avc_spoof_stock_type_limit; idx < ntypes; idx++) {
			struct type_datum *td = db->type_val_to_struct[idx];

			if (!td || td->attribute || td->value == 0 ||
			    td->value > ntypes)
				continue;

			avc_spoof_add_unique_type(targets, &target_count,
						  max_targets, td->value);
			if (domain_attr && db->type_attr_map_array &&
			    ksu_ebitmap_has_bit(&db->type_attr_map_array[idx],
						domain_attr - 1)) {
				avc_spoof_add_unique_type(
				    sources, &source_count, max_sources,
				    td->value);
			}
		}
	}

	*out_targets = targets;
	*out_target_count = target_count;
	*out_sources = sources;
	*out_source_count = source_count;
	return 0;
}

static int avc_spoof_apply_locked(struct policydb *db,
				  struct ksu_avc_spoof_journal *delta)
{
	u16 *classes = NULL;
	u32 class_count = 0;
	u32 *targets = NULL;
	u32 target_count = 0;
	u32 *sources = NULL;
	u32 source_count = 0;
	u32 *cover = NULL;
	u32 cover_count = 0;
	u32 i;
	u32 t;
	int ret = 0;

	if (!db || !db->p_classes.nprim || !db->class_val_to_struct)
		return 0;

	classes = kvcalloc(db->p_classes.nprim, sizeof(*classes), GFP_KERNEL);
	if (!classes)
		return -ENOMEM;

	for (i = 0; i < db->p_classes.nprim; i++) {
		struct class_datum *cd = db->class_val_to_struct[i];

		if (cd && cd->value > 0 && cd->value <= U16_MAX)
			classes[class_count++] = (u16)cd->value;
	}

	ret = avc_spoof_collect_targets(db, &targets, &target_count, &sources,
					&source_count);
	if (ret)
		goto out;

	ret = avc_spoof_build_target_cover(db, &cover, &cover_count);
	if (ret)
		goto out;

	for (i = 0; i < cover_count; i++) {
		for (t = 0; t < target_count; t++) {
			ret = avc_spoof_apply_pair_av(db, delta, cover[i],
						      targets[t], classes,
						      class_count);
			if (ret)
				goto out;
		}
	}

	for (t = 0; t < source_count; t++) {
		for (i = 0; i < cover_count; i++) {
			ret = avc_spoof_apply_pair_av(db, delta, sources[t],
						      cover[i], classes,
						      class_count);
			if (ret)
				goto out;
		}
	}

	/*
	 * Non-domain custom types (e.g. ksu_file, lsposed_files) act as the
	 * source SID in SECCLASS_FILESYSTEM associate checks against fs types.
	 */
	{
		struct class_datum *fs_cd =
		    symtab_search(&db->p_classes, "filesystem");
		u16 fs_cls =
		    (fs_cd && fs_cd->value > 0 && fs_cd->value <= U16_MAX)
			? (u16)fs_cd->value
			: 0;

		if (fs_cls) {
			for (t = 0; t < target_count; t++) {
				if (avc_spoof_has_type(sources, source_count,
						       targets[t]))
					continue;
				for (i = 0; i < cover_count; i++) {
					ret = avc_spoof_apply_pair_av(
					    db, delta, targets[t], cover[i],
					    &fs_cls, 1);
					if (ret)
						goto out;
				}
			}
		}
	}

out:
	kvfree(cover);
	kvfree(sources);
	kvfree(targets);
	kvfree(classes);
	return ret;
}

static int avc_spoof_restore_locked(struct policydb *db,
				    const struct ksu_avc_spoof_journal *journal)
{
	size_t i;

	for (i = journal->av_count; i > 0; i--) {
		const struct ksu_avc_auditdeny_saved *e = &journal->av[i - 1];

		if (!ksu_set_auditdeny_raw(db, e->src, e->tgt, e->cls,
					   e->orig_data, NULL))
			return -ENOMEM;
	}

	ksu_prune_redundant_auditdeny(db);
	return 0;
}

bool ksu_selinux_get_avc_spoof(void)
{
	return READ_ONCE(avc_spoof_applied);
}

int ksu_selinux_set_avc_spoof(bool enabled)
{
	struct selinux_policy *old_pol;
	struct selinux_policy *pol;
	struct ksu_avc_spoof_journal delta = {};
	int ret = 0;

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	if (enabled == avc_spoof_applied)
		goto out_unlock;

	if (!old_pol || (enabled && !avc_spoof_lookup_type(&old_pol->policydb,
							   KERNEL_SU_DOMAIN))) {
		ret = enabled ? -EAGAIN : 0;
		goto out_unlock;
	}

	if (enabled) {
		pol = ksu_dup_sepolicy(old_pol);
		if (IS_ERR(pol)) {
			ret = PTR_ERR(pol);
			pr_err("avc_spoof: failed to dup policy: %d\n", ret);
			goto out_unlock;
		}

		ret = avc_spoof_apply_locked(&pol->policydb, &delta);
		if (ret) {
			avc_spoof_journal_free(&delta);
			ksu_destroy_sepolicy(pol);
			pr_err(
			    "avc_spoof: failed to apply dontaudit rules: %d\n",
			    ret);
			goto out_unlock;
		}

		ret = publish_policy(pol, old_pol, false);
		if (ret) {
			avc_spoof_journal_free(&delta);
			ksu_destroy_sepolicy(pol);
			goto out_unlock;
		}
		avc_spoof_journal_free(&avc_spoof_journal);
		avc_spoof_journal = delta;
		WRITE_ONCE(avc_spoof_applied, true);
		pr_info("avc_spoof: applied %zu dontaudit rules\n",
			avc_spoof_journal.av_count);
	} else {
		pol = ksu_dup_sepolicy(old_pol);
		if (IS_ERR(pol)) {
			ret = PTR_ERR(pol);
			pr_err(
			    "avc_spoof: failed to dup policy for restore: %d\n",
			    ret);
			goto out_unlock;
		}

		ret = avc_spoof_restore_locked(&pol->policydb,
					       &avc_spoof_journal);
		if (ret) {
			ksu_destroy_sepolicy(pol);
			pr_err("avc_spoof: failed to restore auditdeny state: "
			       "%d\n",
			       ret);
			goto out_unlock;
		}

		ret = publish_policy(pol, old_pol, false);
		if (ret) {
			ksu_destroy_sepolicy(pol);
			goto out_unlock;
		}
		avc_spoof_journal_free(&avc_spoof_journal);
		WRITE_ONCE(avc_spoof_applied, false);
		pr_info("avc_spoof: restored policydb auditdeny state\n");
	}

out_unlock:
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}

static int avc_spoof_reapply_and_publish_locked(struct selinux_policy *pol,
						struct selinux_policy *old_pol,
						bool types_changed)
{
	struct ksu_avc_spoof_journal new_journal = {};
	int ret;

	lockdep_assert_held(&selinux_state.policy_mutex);

	ret = avc_spoof_apply_locked(&pol->policydb, &new_journal);
	if (ret) {
		avc_spoof_journal_free(&new_journal);
		return ret;
	}

	ret = publish_policy(pol, old_pol, types_changed);
	if (ret) {
		avc_spoof_journal_free(&new_journal);
		return ret;
	}
	avc_spoof_journal_free(&avc_spoof_journal);
	avc_spoof_journal = new_journal;
	return 0;
}

void ksu_selinux_exit_avc_spoof(void)
{
	if (ksu_selinux_set_avc_spoof(false)) {
		mutex_lock(&selinux_state.policy_mutex);
		avc_spoof_journal_free(&avc_spoof_journal);
		WRITE_ONCE(avc_spoof_applied, false);
		mutex_unlock(&selinux_state.policy_mutex);
	}
}

void apply_kernelsu_rules(void)
{
	struct selinux_policy *pol, *old_pol;
	struct policydb *db;

	if (!getenforce()) {
		pr_info("SELinux permissive or disabled, apply rules!\n");
	}

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	if (!avc_spoof_stock_type_limit && old_pol)
		avc_spoof_stock_type_limit = old_pol->policydb.p_types.nprim;
	mutex_lock(&ksu_backup_mutex);
	pol = dup_policy_for_kernel_rules(old_pol);
	mutex_unlock(&ksu_backup_mutex);
	if (IS_ERR(pol)) {
		pr_err("failed to dup selinux_policy: %ld\n", PTR_ERR(pol));
		goto out_unlock;
	}
	db = &pol->policydb;

	ksu_type(db, KERNEL_SU_DOMAIN, "domain");
	// Create unconstrained file type
	ksu_type(db, KERNEL_SU_FILE, "file_type");
	ksu_typeattribute(db, KERNEL_SU_FILE, "mlstrustedobject");
	ksu_allow(db, ALL, KERNEL_SU_FILE, ALL, ALL);

	/* Loop I/O runs in kernel workers, outside the root caller's domain. */
	ksu_type(db, "kagami_image", "file_type");
	ksu_allow(db, "kernel", "kagami_image", "file", "read");
	ksu_allow(db, "kernel", "kagami_image", "file", "write");

	apply_root_domain_rules(db, KERNEL_SU_DOMAIN);
	/* Keep explicit legacy custom profiles functional. */
	apply_root_domain_rules(db, KSU_LEGACY_SU_DOMAIN);

	// YukiZygisk system_server trampolines.
	ksu_allow(db, "system_server", "system_server", "process", "execmem");
	if (publish_policy(pol, old_pol, true)) {
		ksu_destroy_sepolicy(pol);
		goto out_unlock;
	}
out_unlock:
	mutex_unlock(&selinux_state.policy_mutex);
}

#define KSU_SEPOLICY_MAX_BATCH_SIZE (8U * 1024U * 1024U)
#define KSU_SEPOLICY_MAX_ARGS 5

struct sepol_data {
	u32 cmd;
	u32 subcmd;
};

struct sepol_batch_cursor {
	const u8 *cur;
	const u8 *end;
};

static size_t sepol_remaining(const struct sepol_batch_cursor *cursor)
{
	return (size_t)(cursor->end - cursor->cur);
}

static int sepol_read_cmd_header(struct sepol_batch_cursor *cursor,
				 struct sepol_data *header)
{
	if (sepol_remaining(cursor) < sizeof(*header))
		return -EINVAL;

	memcpy(header, cursor->cur, sizeof(*header));
	cursor->cur += sizeof(*header);

	return 0;
}

static int sepol_read_string(struct sepol_batch_cursor *cursor,
			     const char **out)
{
	u32 len;
	const char *str;

	if (sepol_remaining(cursor) < sizeof(len))
		return -EINVAL;

	memcpy(&len, cursor->cur, sizeof(len));
	cursor->cur += sizeof(len);

	if (len >= sepol_remaining(cursor))
		return -EINVAL;

	str = (const char *)cursor->cur;
	if (memchr(str, '\0', len) != NULL || str[len] != '\0')
		return -EINVAL;

	cursor->cur += len + 1;
	if (len == 0) {
		*out = ALL;
		return 0;
	}

	*out = str;
	return 0;
}

static int sepol_require_not_all(const char *value, const char *name)
{
	if (value != ALL)
		return 0;

	pr_err("sepol: %s cannot be ALL.\n", name);
	return -EINVAL;
}

static int sepol_expected_argc(u32 cmd)
{
	switch (cmd) {
	case KSU_SEPOLICY_CMD_NORMAL_PERM:
		return 4;
	case KSU_SEPOLICY_CMD_XPERM:
		return 5;
	case KSU_SEPOLICY_CMD_TYPE_STATE:
		return 1;
	case KSU_SEPOLICY_CMD_TYPE:
	case KSU_SEPOLICY_CMD_TYPE_ATTR:
		return 2;
	case KSU_SEPOLICY_CMD_ATTR:
		return 1;
	case KSU_SEPOLICY_CMD_TYPE_TRANSITION:
		return 5;
	case KSU_SEPOLICY_CMD_TYPE_CHANGE:
		return 4;
	case KSU_SEPOLICY_CMD_GENFSCON:
		return 3;
	default:
		return -EINVAL;
	}
}

static int apply_one_sepolicy_cmd(struct policydb *db,
				  const struct sepol_data *header,
				  const char **args)
{
	bool success = false;
	int ret;

	switch (header->cmd) {
	case KSU_SEPOLICY_CMD_NORMAL_PERM:
		if (header->subcmd == KSU_SEPOLICY_SUBCMD_NORMAL_PERM_ALLOW)
			success =
			    ksu_allow(db, args[0], args[1], args[2], args[3]);
		else if (header->subcmd == KSU_SEPOLICY_SUBCMD_NORMAL_PERM_DENY)
			success =
			    ksu_deny(db, args[0], args[1], args[2], args[3]);
		else if (header->subcmd ==
			 KSU_SEPOLICY_SUBCMD_NORMAL_PERM_AUDITALLOW)
			success = ksu_auditallow(db, args[0], args[1], args[2],
						 args[3]);
		else if (header->subcmd ==
			 KSU_SEPOLICY_SUBCMD_NORMAL_PERM_DONTAUDIT)
			success = ksu_dontaudit(db, args[0], args[1], args[2],
						args[3]);
		else
			pr_err("sepol: unknown subcmd: %d\n", header->subcmd);
		return success ? 0 : -EINVAL;

	case KSU_SEPOLICY_CMD_XPERM:
		ret = sepol_require_not_all(args[3], "operation");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[4], "perm_set");
		if (ret < 0)
			return ret;

		if (header->subcmd == KSU_SEPOLICY_SUBCMD_XPERM_ALLOW)
			success = ksu_allowxperm(db, args[0], args[1], args[2],
						 args[4]);
		else if (header->subcmd == KSU_SEPOLICY_SUBCMD_XPERM_AUDITALLOW)
			success = ksu_auditallowxperm(db, args[0], args[1],
						      args[2], args[4]);
		else if (header->subcmd == KSU_SEPOLICY_SUBCMD_XPERM_DONTAUDIT)
			success = ksu_dontauditxperm(db, args[0], args[1],
						     args[2], args[4]);
		else
			pr_err("sepol: unknown subcmd: %d\n", header->subcmd);
		return success ? 0 : -EINVAL;

	case KSU_SEPOLICY_CMD_TYPE_STATE:
		ret = sepol_require_not_all(args[0], "type");
		if (ret < 0)
			return ret;

		if (header->subcmd == KSU_SEPOLICY_SUBCMD_TYPE_STATE_PERMISSIVE)
			success = ksu_permissive(db, args[0]);
		else if (header->subcmd ==
			 KSU_SEPOLICY_SUBCMD_TYPE_STATE_ENFORCE)
			success = ksu_enforce(db, args[0]);
		else
			pr_err("sepol: unknown subcmd: %d\n", header->subcmd);
		return success ? 0 : -EINVAL;

	case KSU_SEPOLICY_CMD_TYPE:
	case KSU_SEPOLICY_CMD_TYPE_ATTR:
		ret = sepol_require_not_all(args[0], "type");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[1], "attribute");
		if (ret < 0)
			return ret;

		if (header->cmd == KSU_SEPOLICY_CMD_TYPE)
			success = ksu_type(db, args[0], args[1]);
		else
			success = ksu_typeattribute(db, args[0], args[1]);
		if (!success) {
			pr_err("sepol: %d failed.\n", header->cmd);
			return -EINVAL;
		}
		return 0;

	case KSU_SEPOLICY_CMD_ATTR:
		ret = sepol_require_not_all(args[0], "attribute");
		if (ret < 0)
			return ret;

		if (!ksu_attribute(db, args[0])) {
			pr_err("sepol: %d failed.\n", header->cmd);
			return -EINVAL;
		}
		return 0;

	case KSU_SEPOLICY_CMD_TYPE_TRANSITION:
		ret = sepol_require_not_all(args[0], "src");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[1], "tgt");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[2], "cls");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[3], "default_type");
		if (ret < 0)
			return ret;

		success = ksu_type_transition(db, args[0], args[1], args[2],
					      args[3], args[4]);
		return success ? 0 : -EINVAL;

	case KSU_SEPOLICY_CMD_TYPE_CHANGE:
		ret = sepol_require_not_all(args[0], "src");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[1], "tgt");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[2], "cls");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[3], "default_type");
		if (ret < 0)
			return ret;

		if (header->subcmd == KSU_SEPOLICY_SUBCMD_TYPE_CHANGE_CHANGE)
			success = ksu_type_change(db, args[0], args[1], args[2],
						  args[3]);
		else if (header->subcmd ==
			 KSU_SEPOLICY_SUBCMD_TYPE_CHANGE_MEMBER)
			success = ksu_type_member(db, args[0], args[1], args[2],
						  args[3]);
		else
			pr_err("sepol: unknown subcmd: %d\n", header->subcmd);
		return success ? 0 : -EINVAL;

	case KSU_SEPOLICY_CMD_GENFSCON:
		ret = sepol_require_not_all(args[0], "name");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[1], "path");
		if (ret < 0)
			return ret;
		ret = sepol_require_not_all(args[2], "context");
		if (ret < 0)
			return ret;

		if (!ksu_genfscon(db, args[0], args[1], args[2])) {
			pr_err("sepol: %d failed.\n", header->cmd);
			return -EINVAL;
		}
		return 0;

	default:
		pr_err("sepol: unknown cmd: %d\n", header->cmd);
		return -EINVAL;
	}
}
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0))
extern int avc_ss_reset(u32 seqno);
#else
extern int avc_ss_reset(struct selinux_avc *avc, u32 seqno);
#endif
static void reset_avc_cache(u32 seqno, bool notify_userspace)
{
	ksu_selinux_hide_on_avc_reset();
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0))
	avc_ss_reset(seqno);
	if (!notify_userspace)
		return;
	selnl_notify_policyload(seqno);
	selinux_status_update_policyload(seqno);
#else
	struct selinux_avc *avc = selinux_state.avc;
	avc_ss_reset(avc, seqno);
	if (!notify_userspace)
		return;
	selnl_notify_policyload(seqno);
	selinux_status_update_policyload(&selinux_state, seqno);
#endif
	selinux_xfrm_notify_policyload();
}

static bool sepol_batch_needs_avc_spoof_sync(const u8 *payload, size_t len)
{
	struct sepol_batch_cursor cursor = {
	    .cur = payload,
	    .end = payload + len,
	};

	while (cursor.cur < cursor.end) {
		struct sepol_data header;
		const char *arg;
		int expected_argc;
		u32 i;

		if (sepol_read_cmd_header(&cursor, &header) < 0)
			return false;
		expected_argc = sepol_expected_argc(header.cmd);
		if (expected_argc < 0 || expected_argc > KSU_SEPOLICY_MAX_ARGS)
			return false;
		for (i = 0; i < (u32)expected_argc; i++) {
			if (sepol_read_string(&cursor, &arg) < 0)
				return false;
		}

		if (header.cmd == KSU_SEPOLICY_CMD_TYPE ||
		    header.cmd == KSU_SEPOLICY_CMD_TYPE_ATTR ||
		    header.cmd == KSU_SEPOLICY_CMD_ATTR ||
		    (header.cmd == KSU_SEPOLICY_CMD_NORMAL_PERM &&
		     header.subcmd ==
			 KSU_SEPOLICY_SUBCMD_NORMAL_PERM_DONTAUDIT))
			return true;
	}

	return false;
}

int handle_sepolicy(void __user *user_data, u64 data_len)
{
	struct selinux_policy *pol, *old_pol;
	struct policydb *db;
	struct sepol_batch_cursor cursor;
	u8 *payload;
	int ret;
	int success_cmd_count;
	u32 cmd_index;
	bool resync_avc_spoof;

	if (!user_data || !data_len)
		return -EINVAL;

	if (data_len > KSU_SEPOLICY_MAX_BATCH_SIZE)
		return -E2BIG;

	payload = kvmalloc((size_t)data_len, GFP_KERNEL);
	if (!payload)
		return -ENOMEM;

	if (copy_from_user(payload, user_data, (size_t)data_len)) {
		ret = -EFAULT;
		goto out_free;
	}

	if (!getenforce()) {
		pr_info("SELinux permissive or disabled when handle policy!\n");
	}

	mutex_lock(&selinux_state.policy_mutex);

	old_pol = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	ksu_policy_decision("batch", "copy", "commands");
	pol = ksu_dup_sepolicy(old_pol);
	if (IS_ERR(pol)) {
		ret = PTR_ERR(pol);
		pr_err("ksu_dup_sepolicy err: %d\n", ret);
		goto out_unlock;
	}
	db = &pol->policydb;

	resync_avc_spoof =
	    avc_spoof_applied &&
	    sepol_batch_needs_avc_spoof_sync(payload, (size_t)data_len);
	if (resync_avc_spoof) {
		ret = avc_spoof_restore_locked(db, &avc_spoof_journal);
		if (ret)
			goto out_drop_new_policy;
	}

	cursor.cur = payload;
	cursor.end = payload + (size_t)data_len;

	ret = 0;
	success_cmd_count = 0;
	cmd_index = 0;
	while (cursor.cur < cursor.end) {
		struct sepol_data header;
		const char *args[KSU_SEPOLICY_MAX_ARGS] = {0};
		int expected_argc;
		u32 arg_index;

		ret = sepol_read_cmd_header(&cursor, &header);
		if (ret < 0) {
			pr_err("sepol: failed to read cmd header #%u.\n",
			       cmd_index);
			goto out_drop_new_policy;
		}

		expected_argc = sepol_expected_argc(header.cmd);
		if (expected_argc < 0 ||
		    expected_argc > KSU_SEPOLICY_MAX_ARGS) {
			ret = -EINVAL;
			pr_err("sepol: invalid cmd header #%u.\n", cmd_index);
			goto out_drop_new_policy;
		}

		for (arg_index = 0; arg_index < (u32)expected_argc;
		     arg_index++) {
			ret = sepol_read_string(&cursor, &args[arg_index]);
			if (ret < 0) {
				pr_err("sepol: failed to read cmd #%u arg "
				       "#%u.\n",
				       cmd_index, arg_index);
				goto out_drop_new_policy;
			}
		}

		ret = apply_one_sepolicy_cmd(db, &header, args);
		if (ret < 0) {
			pr_err("sepol: cmd #%u failed, cmd=%u subcmd=%u.\n",
			       cmd_index, header.cmd, header.subcmd);
		} else {
			success_cmd_count++;
		}
		cmd_index++;
	}

	if (resync_avc_spoof) {
		ret = avc_spoof_reapply_and_publish_locked(pol, old_pol, true);
		if (ret)
			goto out_drop_new_policy;
	} else {
		ret = publish_policy(pol, old_pol, true);
		if (ret)
			goto out_drop_new_policy;
	}
	ret = success_cmd_count;
	mutex_unlock(&selinux_state.policy_mutex);
	cache_sid();
	goto out_free;

out_drop_new_policy:
	ksu_destroy_sepolicy(pol);
out_unlock:
	mutex_unlock(&selinux_state.policy_mutex);
out_free:
	kvfree(payload);
	return ret;
}

#ifdef CONFIG_KSU_YUKIZYGISK
#define yz_fp_search symtab_search
#define yz_fp_insert symtab_insert
#define yz_fp_set_bit ebitmap_set_bit
#define yz_fp_destroy_bitmap ebitmap_destroy
#define yz_fp_state (&selinux_state)
#define yz_fp_cred_sid ksu_file_load_policy_cred_sid
#define yz_fp_sidtab_search sidtab_search
#define yz_fp_inode ksu_selinux_inode

static void yz_fp_compute(u32 source, u32 target, u16 cls,
			  struct av_decision *decision)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	security_compute_av_user(source, target, cls, decision);
#else
	security_compute_av_user(&selinux_state, source, target, cls, decision);
#endif
}

static int yz_fp_context_sid(const char *context, u32 len, u32 *sid,
			     gfp_t flags)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	return security_context_to_sid(context, len, sid, flags);
#else
	return security_context_to_sid(&selinux_state, context, len, sid,
				       flags);
#endif
}

static int yz_fp_allow(struct policydb *db, const char *source,
		       const char *target, const char *cls,
		       const char *permission)
{
	struct class_datum *class = symtab_search(&db->p_classes, cls);

	if (!class || !ksu_file_perm_mask(class, permission))
		return -ENOENT;
	return ksu_allow(db, source, target, cls, permission) ? 0 : -ENOMEM;
}

static int yz_fp_has_rule(struct policydb *db, const char *source,
			  const char *target, const char *class_name,
			  const char *permission)
{
	struct type_datum *src = yz_fp_search(&db->p_types, source);
	struct type_datum *tgt = yz_fp_search(&db->p_types, target);
	struct class_datum *cls = yz_fp_search(&db->p_classes, class_name);
	u32 required;

	if (!src || !tgt || !cls)
		return -ENOENT;
	required = ksu_file_perm_mask(cls, permission);
	return required && (ksu_direct_allowed_av(db, src->value, tgt->value,
						  cls->value) &
			    required) == required
		   ? 0
		   : -EACCES;
}

#include "feature/yukizygisk/policy/database.h"

/* The boot profile is immutable. Only policy_mutex owners use this cache. */
static const struct yz_fixed_policy_config *yz_fixed_boot_config;
static u32 yz_fixed_generation;
static struct yz_fixed_policy_status yz_fixed_rules_status;

static int yz_fixed_live_error(struct selinux_policy *policy,
			       struct yz_fixed_policy_status *detail)
{
	lockdep_assert_held(&selinux_state.policy_mutex);
	if (!policy || !yz_fixed_boot_config)
		return -EAGAIN;
	if (policy->latest_granting != yz_fixed_generation) {
		yz_fixed_rules_status = (struct yz_fixed_policy_status){};
		yz_fixed_rules_status.error = yz_fixed_apply_rules(
		    &policy->policydb, yz_fixed_boot_config, KERNEL_SU_DOMAIN,
		    false, &yz_fixed_rules_status);
		yz_fixed_generation = policy->latest_granting;
	}
	if (detail && yz_fixed_rules_status.error)
		*detail = yz_fixed_rules_status;
	return yz_fixed_rules_status.error;
}

int yz_fixed_policy_live_error(struct yz_fixed_policy_status *detail)
{
	struct selinux_policy *policy;
	int ret;

	mutex_lock(&selinux_state.policy_mutex);
	policy = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	ret = yz_fixed_live_error(policy, detail);
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}

#include "feature/yukizygisk/policy/access.h"

int yz_fixed_policy_apply(const struct yz_fixed_policy_config *config,
			  struct yz_fixed_policy_status *detail)
{
	struct selinux_policy *policy, *old;
	bool published = false;
	int ret;

	if (!smp_load_acquire(&selinux_state.initialized))
		return -EAGAIN;
	ret = ksu_fixed_inode_layout();
	if (ret)
		return ret;
	mutex_lock(&selinux_state.policy_mutex);
	if (!smp_load_acquire(&selinux_state.initialized)) {
		ret = -EAGAIN;
		goto unlock;
	}

	old = rcu_dereference_protected(
	    selinux_state.policy, lockdep_is_held(&selinux_state.policy_mutex));
	if (!old) {
		ret = -EAGAIN;
		goto unlock;
	}
	if (!yz_fixed_apply_rules(&old->policydb, config, KERNEL_SU_DOMAIN,
				  false, NULL)) {
		ret = 0;
		policy = old;
		goto applied;
	}
	policy = ksu_dup_sepolicy(old);
	if (IS_ERR(policy)) {
		ret = PTR_ERR(policy);
		goto unlock;
	}
	ret = yz_fixed_apply_rules(&policy->policydb, config, KERNEL_SU_DOMAIN,
				   true, detail);
	if (ret) {
		ksu_destroy_sepolicy(policy);
		goto unlock;
	}
	if (avc_spoof_applied &&
	    policy->policydb.p_types.nprim != old->policydb.p_types.nprim) {
		ret = avc_spoof_restore_locked(&policy->policydb,
					       &avc_spoof_journal);
		if (!ret)
			ret = avc_spoof_reapply_and_publish_locked(policy, old,
								   true);
		if (ret) {
			ksu_destroy_sepolicy(policy);
			goto unlock;
		}
	} else {
		ret = publish_policy(policy, old, true);
		if (ret) {
			ksu_destroy_sepolicy(policy);
			goto unlock;
		}
	}
	published = true;
applied:
	yz_fixed_boot_config = config;
	yz_fixed_generation = policy->latest_granting;
	yz_fixed_rules_status = (struct yz_fixed_policy_status){};
	mutex_unlock(&selinux_state.policy_mutex);
	if (published)
		cache_sid();
	return ret;
unlock:
	mutex_unlock(&selinux_state.policy_mutex);
	return ret;
}
#endif
