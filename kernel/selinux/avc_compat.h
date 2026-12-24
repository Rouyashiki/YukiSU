#ifndef __KSU_H_AVC_COMPAT
#define __KSU_H_AVC_COMPAT

#include <linux/version.h>
#include "avc.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define ksu_avc_has_perm_compat(...) avc_has_perm(__VA_ARGS__)
#define ksu_avc_get_hash_stats_compat(page) avc_get_hash_stats(page)
#define ksu_avc_get_cache_threshold_compat() avc_get_cache_threshold()
#else
#define ksu_avc_has_perm_compat(...) avc_has_perm(&selinux_state, __VA_ARGS__)
#define ksu_avc_get_hash_stats_compat(page)                                    \
	avc_get_hash_stats(selinux_state.avc, (page))
#define ksu_avc_get_cache_threshold_compat()                                   \
	avc_get_cache_threshold(selinux_state.avc)
#endif

#endif
