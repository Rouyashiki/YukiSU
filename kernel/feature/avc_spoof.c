#include <linux/types.h>

#include "feature/avc_spoof.h"
#include "klog.h" // IWYU pragma: keep
#include "policy/feature.h"
#include "selinux/selinux.h"

static int avc_spoof_handler_get(u64 *value)
{
	*value = ksu_selinux_get_avc_spoof() ? 1 : 0;
	return 0;
}

static int avc_spoof_handler_set(u64 value)
{
	bool enable = value != 0;
	int ret;

	ret = ksu_selinux_set_avc_spoof(enable);
	if (ret)
		return ret;

	pr_info("avc_spoof: %s\n", enable ? "enabled" : "disabled");
	return 0;
}

static const struct ksu_feature_handler avc_spoof_handler = {
    .feature_id = KSU_FEATURE_AVC_SPOOF,
    .name = "avc_spoof",
    .get_handler = avc_spoof_handler_get,
    .set_handler = avc_spoof_handler_set,
};

void ksu_avc_spoof_init(void)
{
	if (ksu_register_feature_handler(&avc_spoof_handler))
		pr_err("avc_spoof: failed to register feature handler\n");
}

void ksu_avc_spoof_exit(void)
{
	ksu_unregister_feature_handler(KSU_FEATURE_AVC_SPOOF);
	ksu_selinux_exit_avc_spoof();
}
