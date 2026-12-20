#include <linux/compiler.h>
#include <linux/limits.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>

#include "api.h"
#include "internal.h"
#include "klog.h" // IWYU pragma: keep
#include "uapi/yukizygisk.h"

struct yz_zygote_guard {
	char name[YZ_ZYGOTE_NAME_MAX];
	pid_t last_pid;
	u64 last_start_boottime;
	u32 zygote_crashes;
	bool healthy_exit;
	u64 last_exit_boottime;
	u64 last_crash_boottime;
};

#define YZ_ZYGOTE_GUARD_MAX 8
#define YZ_ZYGOTE_ONDEMAND_SIGKILL_UPTIME_NS (5ULL * NSEC_PER_SEC)
#define YZ_ZYGOTE_ONDEMAND_SIGTERM_UPTIME_NS (2ULL * NSEC_PER_SEC)
#define YZ_ZYGOTE_PRIMARY_HEALTHY_UPTIME_NS (120ULL * NSEC_PER_SEC)
#define YZ_ZYGOTE_IDLE_RESET_NS (60ULL * NSEC_PER_SEC)
#define YZ_ZYGOTE_CRASH_WINDOW_NS (180ULL * NSEC_PER_SEC)
static DEFINE_SPINLOCK(yz_safemode_lock);
static struct yz_zygote_guard yz_zygote_guards[YZ_ZYGOTE_GUARD_MAX];
static bool yz_safemode_active;
static u32 yz_safemode_zygote_crashes;
static char yz_safemode_zygote[YZ_ZYGOTE_NAME_MAX];

static bool yz_is_primary_zygote_name(const char *name)
{
	return !strcmp(name, "zygote") || !strcmp(name, "zygote64") ||
	       !strcmp(name, "zygote32") || !strcmp(name, "zygote_secondary");
}

bool yz_safemode_is_active(void)
{
	return READ_ONCE(yz_safemode_active);
}

static int yz_zygote_guard_slot_locked(const char *name, int *free_slot)
{
	int i;

	if (free_slot)
		*free_slot = -1;

	for (i = 0; i < YZ_ZYGOTE_GUARD_MAX; i++) {
		if (yz_zygote_guards[i].name[0] == '\0') {
			if (free_slot && *free_slot < 0)
				*free_slot = i;
			continue;
		}
		if (!strcmp(yz_zygote_guards[i].name, name))
			return i;
	}
	return -1;
}

static int yz_zygote_guard_evict_slot_locked(void)
{
	int victim = -1;
	u64 oldest_exit = U64_MAX;
	int i;

	for (i = 0; i < YZ_ZYGOTE_GUARD_MAX; i++) {
		const struct yz_zygote_guard *guard = &yz_zygote_guards[i];

		if (!guard->name[0] || !guard->last_exit_boottime ||
		    yz_is_primary_zygote_name(guard->name))
			continue;
		if (guard->last_exit_boottime < oldest_exit) {
			oldest_exit = guard->last_exit_boottime;
			victim = i;
		}
	}
	return victim;
}

bool yz_zygote_safemode_should_skip(const char *name)
{
	unsigned long flags;
	char zygote[YZ_ZYGOTE_NAME_MAX];
	pid_t pid = current->tgid;
	u64 start_ns = READ_ONCE(current->group_leader->start_boottime);
	u32 crashes = 0;
	bool activate = false;
	bool skip = false;
	bool primary;
	int free_slot;
	int slot;

	yz_copy_name(zygote, sizeof(zygote),
		     (name && name[0]) ? name : "zygote");
	primary = yz_is_primary_zygote_name(zygote);

	u64 now_ns = ktime_get_boottime_ns();

	spin_lock_irqsave(&yz_safemode_lock, flags);
	slot = yz_zygote_guard_slot_locked(zygote, &free_slot);
	if (slot < 0 && free_slot < 0)
		free_slot = yz_zygote_guard_evict_slot_locked();
	if (slot < 0 && free_slot >= 0) {
		slot = free_slot;
		memset(&yz_zygote_guards[slot], 0,
		       sizeof(yz_zygote_guards[slot]));
		yz_copy_name(yz_zygote_guards[slot].name,
			     sizeof(yz_zygote_guards[slot].name), zygote);
	}
	if (yz_safemode_active) {
		if (slot >= 0) {
			yz_zygote_guards[slot].last_pid = pid;
			yz_zygote_guards[slot].last_start_boottime = start_ns;
		}
		skip = true;
		crashes = yz_safemode_zygote_crashes;
	} else if (slot >= 0) {
		struct yz_zygote_guard *guard = &yz_zygote_guards[slot];

		if (guard->last_pid == 0) {
			guard->last_pid = pid;
			guard->last_start_boottime = start_ns;
			guard->healthy_exit = false;
			guard->last_exit_boottime = 0;
			guard->last_crash_boottime = 0;
		} else if (guard->last_pid != pid ||
			   guard->last_start_boottime != start_ns) {
			guard->last_pid = pid;
			guard->last_start_boottime = start_ns;
			if (guard->healthy_exit) {
				guard->healthy_exit = false;
				guard->zygote_crashes = 0;
				guard->last_exit_boottime = 0;
				guard->last_crash_boottime = 0;
			} else if (!primary && guard->last_exit_boottime != 0 &&
				   now_ns > guard->last_exit_boottime &&
				   now_ns - guard->last_exit_boottime >
				       YZ_ZYGOTE_IDLE_RESET_NS) {
				guard->zygote_crashes = 0;
				guard->last_exit_boottime = 0;
				guard->last_crash_boottime = 0;
			} else {
				if (guard->last_crash_boottime != 0 &&
				    now_ns > guard->last_crash_boottime &&
				    now_ns - guard->last_crash_boottime >
					YZ_ZYGOTE_CRASH_WINDOW_NS)
					guard->zygote_crashes = 1;
				else
					guard->zygote_crashes++;
				guard->last_crash_boottime = now_ns;
				guard->last_exit_boottime = 0;
				crashes = guard->zygote_crashes;
				if (crashes >= YZ_ZYGOTE_CRASH_THRESHOLD) {
					WRITE_ONCE(yz_safemode_active, true);
					yz_safemode_zygote_crashes = crashes;
					yz_copy_name(yz_safemode_zygote,
						     sizeof(yz_safemode_zygote),
						     zygote);
					activate = true;
					skip = true;
				}
			}
		}
	}
	spin_unlock_irqrestore(&yz_safemode_lock, flags);

	if (activate) {
		pr_warn("yukizygisk: safe mode enabled zygote=%s restarts=%u "
			"pid=%d\n",
			zygote, crashes, pid);
		yz_emit_safemode((u32)pid, crashes);
	} else if (skip) {
		pr_info("yukizygisk: safe mode skipped zygote pid=%d name=%s "
			"restarts=%u\n",
			pid, zygote, crashes);
	}
	return skip;
}

void yz_safemode_note_exit(const char *name, pid_t pid, u64 start_boottime,
			   u8 pre_exit_state, u32 exit_status, u64 uptime_ns)
{
	unsigned long flags;
	char zygote[YZ_ZYGOTE_NAME_MAX];
	u32 sig = exit_status & 0x7f;
	u32 code = (exit_status >> 8) & 0xff;
	u64 exit_ns;
	bool primary;
	bool healthy;
	int slot;

	if (pid <= 0)
		return;
	yz_copy_name(zygote, sizeof(zygote),
		     (name && name[0]) ? name : "zygote");
	primary = yz_is_primary_zygote_name(zygote);
	healthy =
	    pre_exit_state == YZ_RUNTIME_STATE_INJECTED &&
	    ((sig == 0 && code == 0) ||
	     (primary ? ((sig == SIGTERM || sig == SIGKILL) &&
			 uptime_ns >= YZ_ZYGOTE_PRIMARY_HEALTHY_UPTIME_NS)
		      : ((sig == SIGTERM &&
			  uptime_ns >= YZ_ZYGOTE_ONDEMAND_SIGTERM_UPTIME_NS) ||
			 (sig == SIGKILL &&
			  uptime_ns >= YZ_ZYGOTE_ONDEMAND_SIGKILL_UPTIME_NS))));
	exit_ns = ktime_get_boottime_ns();

	spin_lock_irqsave(&yz_safemode_lock, flags);
	if (!yz_safemode_active) {
		slot = yz_zygote_guard_slot_locked(zygote, NULL);
		if (slot >= 0 && yz_zygote_guards[slot].last_pid == pid &&
		    yz_zygote_guards[slot].last_start_boottime ==
			start_boottime) {
			yz_zygote_guards[slot].healthy_exit = healthy;
			yz_zygote_guards[slot].last_exit_boottime = exit_ns;
			if (healthy) {
				yz_zygote_guards[slot].zygote_crashes = 0;
				yz_zygote_guards[slot].last_crash_boottime = 0;
			}
		}
	}
	spin_unlock_irqrestore(&yz_safemode_lock, flags);
}

int ksu_yukizygisk_get_safemode(struct yz_safemode_status_cmd *cmd)
{
	unsigned long flags;

	if (!cmd)
		return -EINVAL;

	memset(cmd, 0, sizeof(*cmd));
	spin_lock_irqsave(&yz_safemode_lock, flags);
	cmd->active = yz_safemode_active ? 1 : 0;
	cmd->zygote_crashes = yz_safemode_zygote_crashes;
	yz_copy_name(cmd->zygote, sizeof(cmd->zygote), yz_safemode_zygote);
	spin_unlock_irqrestore(&yz_safemode_lock, flags);
	return 0;
}

void yz_safemode_fill_runtime_query(struct yz_runtime_query_cmd *query)
{
	unsigned long flags;

	spin_lock_irqsave(&yz_safemode_lock, flags);
	query->safe_mode = yz_safemode_active ? 1 : 0;
	query->zygote_crashes = yz_safemode_zygote_crashes;
	query->capabilities =
	    YZ_RUNTIME_CAP_MODULE_IMAGE_POLICY |
	    YZ_RUNTIME_CAP_ZYGOTE_MODULE_REPORT |
	    YZ_RUNTIME_CAP_INJECTION_STATE |
	    YZ_RUNTIME_CAP_NATIVE_LIBC_BOOTSTRAP_V1 |
	    (yz_endpoint_supported() ? YZ_RUNTIME_CAP_ENDPOINT_STATE : 0);
	yz_copy_name(query->safe_mode_zygote, sizeof(query->safe_mode_zygote),
		     yz_safemode_zygote);
	spin_unlock_irqrestore(&yz_safemode_lock, flags);
}
