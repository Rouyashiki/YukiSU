#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include "klog.h" // IWYU pragma: keep
#include "ksu.h"
#include "linux/cred.h"
#include "linux/sched.h"
#include "linux/version.h"
#include "selinux.h"
#include "objsec.h"
#include "ss/services.h"

/*
 * Cached SID values for frequently checked contexts.
 * These are resolved once at init and used for fast u32 comparison
 * instead of expensive string operations on every check.
 *
 * A value of 0 means "no cached SID is available" for that context.
 * This covers both the initial "not yet cached" state and any case
 * where resolving the SID (e.g. via security_secctx_to_secid) failed.
 * In all such cases we intentionally fall back to the slower
 * string-based comparison path; this degrades performance only and
 * does not cause a functional failure.
 */
static u32 cached_ksu_sid __read_mostly = 0;
static u32 cached_legacy_su_sid __read_mostly = 0;
static u32 cached_zygote_sid __read_mostly = 0;
static u32 cached_zygote_next_sid __read_mostly = 0;
static u32 cached_init_sid __read_mostly = 0;
static u32 cached_adbd_sid __read_mostly = 0;
u32 ksu_file_sid __read_mostly = 0;
static const struct selinux_policy *cached_sid_policy __read_mostly;
static u32 cached_sid_seqno __read_mostly;
static bool cached_zygote_next_absent __read_mostly;
static DEFINE_SPINLOCK(sid_cache_lock);

static int transive_to_domain(const char *domain, struct cred *cred,
			      bool clear_exec_sid)
{
	u32 sid;
	int error;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
	struct task_security_struct *tsec;
#else
	struct cred_security_struct *tsec;
#endif // #if LINUX_VERSION_CODE < KERNEL_VERSION...
	tsec = selinux_cred(cred);
	if (!tsec) {
		pr_err("tsec == NULL!\n");
		return -1;
	}
	error = security_secctx_to_secid(domain, strlen(domain), &sid);
	if (error) {
		pr_info("security_secctx_to_secid %s -> sid: %d, error: %d\n",
			domain, sid, error);
	}
	if (!error) {
		tsec->sid = sid;
		tsec->create_sid = 0;
		tsec->keycreate_sid = 0;
		tsec->sockcreate_sid = 0;
		if (clear_exec_sid) {
			tsec->exec_sid = 0;
		}
	}
	return error;
}

int setup_selinux(const char *domain, struct cred *cred)
{
	int ret = transive_to_domain(domain, cred, false);

	if (ret)
		pr_err("transive domain failed.\n");
	return ret;
}

void setup_ksu_cred(void)
{
	if (ksu_cred &&
	    transive_to_domain(KERNEL_SU_CONTEXT, ksu_cred, false)) {
		pr_err("setup ksu cred failed.\n");
	}
}

void setenforce(bool enforce)
{
#ifdef CONFIG_SECURITY_SELINUX_DEVELOP
	selinux_state.enforcing = enforce;
#endif // #ifdef CONFIG_SECURITY_SELINUX_DEVELOP
}

bool getenforce(void)
{
#ifdef CONFIG_SECURITY_SELINUX_DISABLE
	if (selinux_state.disabled) {
		return false;
	}
#endif // #ifdef CONFIG_SECURITY_SELINUX_DISABLE

#ifdef CONFIG_SECURITY_SELINUX_DEVELOP
	return selinux_state.enforcing;
#else
	return true;
#endif // #ifdef CONFIG_SECURITY_SELINUX_DEVELOP
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 14, 0)
struct lsm_context {
	char *context;
	u32 len;
};

static int __security_secid_to_secctx(u32 secid, struct lsm_context *cp)
{
	return security_secid_to_secctx(secid, &cp->context, &cp->len);
}
static void __security_release_secctx(struct lsm_context *cp)
{
	return security_release_secctx(cp->context, cp->len);
}
#else
#define __security_secid_to_secctx security_secid_to_secctx
#define __security_release_secctx security_release_secctx
#endif // #if LINUX_VERSION_CODE < KERNEL_VERSION...

/*
 * Initialize cached SID values for frequently checked SELinux contexts.
 * Called once after SELinux policy is loaded (post-fs-data).
 * This eliminates expensive string comparisons in hot paths.
 */
void cache_sid(void)
{
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		const struct selinux_policy *pol1;
		const struct selinux_policy *pol2;
		u32 seq1;
		u32 seq2;
		u32 ksu_sid = 0;
		u32 legacy_su_sid = 0;
		u32 zygote_sid = 0;
		u32 zygote_next_sid = 0;
		u32 init_sid = 0;
		u32 adbd_sid = 0;
		u32 file_sid = 0;
		bool zygote_next_absent = false;
		int err;

		rcu_read_lock();
		pol1 = rcu_dereference(selinux_state.policy);
		seq1 = pol1 ? READ_ONCE(pol1->latest_granting) : 0;
		rcu_read_unlock();
		if (!pol1)
			return;

		err = security_secctx_to_secid(
		    KERNEL_SU_CONTEXT, strlen(KERNEL_SU_CONTEXT), &ksu_sid);
		if (err) {
			pr_warn("Failed to cache kernel su domain SID: %d\n",
				err);
			ksu_sid = 0;
		}

		err = security_secctx_to_secid(KSU_LEGACY_SU_CONTEXT,
					       strlen(KSU_LEGACY_SU_CONTEXT),
					       &legacy_su_sid);
		if (err)
			legacy_su_sid = 0;

		err = security_secctx_to_secid(
		    ZYGOTE_CONTEXT, strlen(ZYGOTE_CONTEXT), &zygote_sid);
		if (err) {
			pr_warn("Failed to cache zygote SID: %d\n", err);
			zygote_sid = 0;
		}

		err = security_secctx_to_secid(ZYGOTE_NEXT_CONTEXT,
					       strlen(ZYGOTE_NEXT_CONTEXT),
					       &zygote_next_sid);
		if (err) {
			zygote_next_sid = 0;
			zygote_next_absent = (err == -EINVAL);
		}

		err = security_secctx_to_secid(INIT_CONTEXT,
					       strlen(INIT_CONTEXT), &init_sid);
		if (err) {
			pr_warn("Failed to cache init SID: %d\n", err);
			init_sid = 0;
		}

		err = security_secctx_to_secid(ADBD_CONTEXT,
					       strlen(ADBD_CONTEXT), &adbd_sid);
		if (err) {
			pr_warn("Failed to cache adbd SID: %d\n", err);
			adbd_sid = 0;
		}

		err = security_secctx_to_secid(
		    KSU_FILE_CONTEXT, strlen(KSU_FILE_CONTEXT), &file_sid);
		if (err) {
			pr_warn("Failed to cache ksu_file SID: %d\n", err);
			file_sid = 0;
		}

		spin_lock(&sid_cache_lock);
		rcu_read_lock();
		pol2 = rcu_dereference(selinux_state.policy);
		seq2 = pol2 ? READ_ONCE(pol2->latest_granting) : 0;
		rcu_read_unlock();
		if (pol2 != pol1 || seq2 != seq1) {
			spin_unlock(&sid_cache_lock);
			continue;
		}

		smp_store_release(&cached_sid_policy, NULL);
		WRITE_ONCE(cached_ksu_sid, ksu_sid);
		WRITE_ONCE(cached_legacy_su_sid, legacy_su_sid);
		WRITE_ONCE(cached_zygote_sid, zygote_sid);
		WRITE_ONCE(cached_zygote_next_sid, zygote_next_sid);
		WRITE_ONCE(cached_zygote_next_absent, zygote_next_absent);
		WRITE_ONCE(cached_init_sid, init_sid);
		WRITE_ONCE(cached_adbd_sid, adbd_sid);
		WRITE_ONCE(ksu_file_sid, file_sid);
		WRITE_ONCE(cached_sid_seqno, seq1);
		smp_store_release(&cached_sid_policy, pol1);
		spin_unlock(&sid_cache_lock);
		pr_info("Cached SIDs (seq=%u ksu=%u zygote=%u init=%u adbd=%u "
			"file=%u)\n",
			seq1, ksu_sid, zygote_sid, init_sid, adbd_sid,
			file_sid);
		return;
	}
}

void ksu_sid_cache_on_policy_publish(const struct selinux_policy *old_pol,
				     const struct selinux_policy *new_pol,
				     bool types_changed)
{
	spin_lock(&sid_cache_lock);
	if (!types_changed && old_pol && new_pol &&
	    READ_ONCE(cached_sid_policy) == old_pol &&
	    READ_ONCE(cached_sid_seqno) == old_pol->latest_granting) {
		smp_store_release(&cached_sid_policy, NULL);
		WRITE_ONCE(cached_sid_seqno, new_pol->latest_granting);
		smp_store_release(&cached_sid_policy, new_pol);
	} else {
		smp_store_release(&cached_sid_policy, NULL);
	}
	spin_unlock(&sid_cache_lock);
}

static bool cached_bool_if_valid(const bool *slot)
{
	const struct selinux_policy *cached_pol;
	const struct selinux_policy *pol;
	u32 cached_seq;
	bool val;

	rcu_read_lock();
	cached_pol = smp_load_acquire(&cached_sid_policy);
	cached_seq = READ_ONCE(cached_sid_seqno);
	val = READ_ONCE(*slot);
	smp_rmb();
	pol = rcu_dereference(selinux_state.policy);
	if (!cached_pol || smp_load_acquire(&cached_sid_policy) != cached_pol ||
	    pol != cached_pol || READ_ONCE(pol->latest_granting) != cached_seq)
		val = false;
	rcu_read_unlock();
	return val;
}

static u32 cached_sid_if_valid(const u32 *slot)
{
	const struct selinux_policy *cached_pol;
	const struct selinux_policy *pol;
	u32 cached_seq;
	u32 val;

	rcu_read_lock();
	cached_pol = smp_load_acquire(&cached_sid_policy);
	cached_seq = READ_ONCE(cached_sid_seqno);
	val = READ_ONCE(*slot);
	smp_rmb();
	pol = rcu_dereference(selinux_state.policy);
	if (!cached_pol || smp_load_acquire(&cached_sid_policy) != cached_pol ||
	    pol != cached_pol || READ_ONCE(pol->latest_granting) != cached_seq)
		val = 0;
	rcu_read_unlock();
	return val;
}

/*
 * Fast path: compare task's SID directly against cached value.
 * Falls back to string comparison if cache is not initialized.
 */
static bool is_sid_match(const struct cred *cred, u32 cached_sid,
			 const char *fallback_context)
{
	struct lsm_context ctx;
	size_t flen;
	size_t clen;
	bool result;
	if (!cred) {
		return false;
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
	const struct task_security_struct *tsec = selinux_cred(cred);
#else
	const struct cred_security_struct *tsec = selinux_cred(cred);
#endif // #if LINUX_VERSION_CODE < KERNEL_VERSION...
	if (!tsec) {
		return false;
	}
	// Fast path: use cached SID if available
	if (likely(cached_sid != 0)) {
		return tsec->sid == cached_sid;
	}

	// Slow path fallback: string comparison (only before cache is
	// initialized or after a policy reload)
	int err = __security_secid_to_secctx(tsec->sid, &ctx);
	if (err < 0) {
		return false;
	}
	flen = strlen(fallback_context);
	clen = strnlen(ctx.context, ctx.len);
	result =
	    (flen == clen && strncmp(fallback_context, ctx.context, flen) == 0);
	__security_release_secctx(&ctx);
	return result;
}

bool is_primary_ksu_domain(const struct cred *cred)
{
	return is_sid_match(cred, cached_sid_if_valid(&cached_ksu_sid),
			    KERNEL_SU_CONTEXT);
}

bool is_task_ksu_domain(const struct cred *cred)
{
	return is_primary_ksu_domain(cred) ||
	       is_sid_match(cred, cached_sid_if_valid(&cached_legacy_su_sid),
			    KSU_LEGACY_SU_CONTEXT);
}

bool is_ksu_domain()
{
	return is_task_ksu_domain(current_cred());
}

bool is_zygote(const struct cred *cred)
{
	return is_sid_match(cred, cached_sid_if_valid(&cached_zygote_sid),
			    ZYGOTE_CONTEXT);
}

bool is_zygote_next(const struct cred *cred)
{
	if (cached_bool_if_valid(&cached_zygote_next_absent))
		return false;
	return is_sid_match(cred, cached_sid_if_valid(&cached_zygote_next_sid),
			    ZYGOTE_NEXT_CONTEXT);
}

bool is_init(const struct cred *cred)
{
	return is_sid_match(cred, cached_sid_if_valid(&cached_init_sid),
			    INIT_CONTEXT);
}

bool is_adbd(const struct cred *cred)
{
	return is_sid_match(cred, cached_sid_if_valid(&cached_adbd_sid),
			    ADBD_CONTEXT);
}

void escape_to_root_for_adb_root(void)
{
	struct cred *cred = prepare_creds();
	if (!cred) {
		pr_err("Failed to prepare adbd creds\n");
		return;
	}

	if (transive_to_domain(KERNEL_SU_CONTEXT, cred, true)) {
		pr_err("transive domain failed.\n");
		abort_creds(cred);
		return;
	}

	commit_creds(cred);
}

u32 ksu_get_ksu_file_sid()
{
	u32 ksu_file_sid = 0;
	int err = security_secctx_to_secid(
	    KSU_FILE_CONTEXT, strlen(KSU_FILE_CONTEXT), &ksu_file_sid);
	if (err) {
		pr_info("get ksufile sid err %d\n", err);
	}
	return ksu_file_sid;
}
