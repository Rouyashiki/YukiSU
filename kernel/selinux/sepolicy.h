#ifndef __KSU_H_SEPOLICY
#define __KSU_H_SEPOLICY

#include <linux/types.h>

#include "ss/policydb.h"

static inline bool ksu_ebitmap_has_bit(const struct ebitmap *map, u32 bit)
{
	struct ebitmap_node *node;

	if (bit >= ebitmap_length(map))
		return false;
	for (node = map->node; node && node->startbit <= bit;
	     node = node->next) {
		if (bit - node->startbit < EBITMAP_SIZE)
			return ebitmap_node_get_bit(node, bit);
	}
	return false;
}

/* Keep the source locked until the last read and kvfree(snapshot->data). */
int ksu_write_sepolicy_snapshot(struct selinux_policy *old_pol,
				struct policy_file *snapshot);
struct selinux_policy *
ksu_read_sepolicy_snapshot(struct selinux_policy *old_pol,
			   const struct policy_file *snapshot);
struct selinux_policy *ksu_dup_sepolicy(struct selinux_policy *old_pol);
int ksu_update_sepolicy_len(struct policydb *db, const struct policydb *old_db);
void ksu_destroy_sepolicy(struct selinux_policy *pol);
/* The caller excludes backup retention and owns the detached policy. */
struct selinux_policy *ksu_detach_backup_sepolicy(void);

// Operation on types
bool ksu_type(struct policydb *db, const char *name, const char *attr);
bool ksu_attribute(struct policydb *db, const char *name);
bool ksu_permissive(struct policydb *db, const char *type);
bool ksu_enforce(struct policydb *db, const char *type);
bool ksu_typeattribute(struct policydb *db, const char *type, const char *attr);
bool ksu_exists(struct policydb *db, const char *type);

bool ksu_set_original_types(struct policydb *db, struct policydb *orig_db,
			    u32 policy_generation);
bool ksu_advance_original_types(struct policydb *db, struct policydb *old_db,
				u32 old_policy_generation,
				u32 policy_generation);
/* Returns -1 when the caller must look up the type by name. */
int ksu_type_is_original(struct policydb *db, u32 policy_generation,
			 u32 type_value);

// Access vector rules
bool ksu_allow(struct policydb *db, const char *src, const char *tgt,
	       const char *cls, const char *perm);
bool ksu_deny(struct policydb *db, const char *src, const char *tgt,
	      const char *cls, const char *perm);
bool ksu_auditallow(struct policydb *db, const char *src, const char *tgt,
		    const char *cls, const char *perm);
bool ksu_dontaudit(struct policydb *db, const char *src, const char *tgt,
		   const char *cls, const char *perm);

// Extended permissions access vector rules
bool ksu_allowxperm(struct policydb *db, const char *src, const char *tgt,
		    const char *cls, const char *range);
bool ksu_auditallowxperm(struct policydb *db, const char *src, const char *tgt,
			 const char *cls, const char *range);
bool ksu_dontauditxperm(struct policydb *db, const char *src, const char *tgt,
			const char *cls, const char *range);

bool ksu_set_auditdeny_raw(struct policydb *db, u32 src, u32 tgt, u16 cls,
			   u32 data, u32 *old_data);
void ksu_prune_redundant_auditdeny(struct policydb *db);

// Type rules
bool ksu_type_transition(struct policydb *db, const char *src, const char *tgt,
			 const char *cls, const char *def, const char *obj);
bool ksu_type_change(struct policydb *db, const char *src, const char *tgt,
		     const char *cls, const char *def);
bool ksu_type_member(struct policydb *db, const char *src, const char *tgt,
		     const char *cls, const char *def);

// File system labeling
bool ksu_genfscon(struct policydb *db, const char *fs_name, const char *path,
		  const char *ctx);

#endif // #ifndef __KSU_H_SEPOLICY
