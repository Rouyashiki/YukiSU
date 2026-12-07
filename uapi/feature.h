#ifndef __KSU_UAPI_FEATURE_H
#define __KSU_UAPI_FEATURE_H

#ifdef __cplusplus
extern "C" {
#endif // #ifdef __cplusplus

enum ksu_feature_id {
  KSU_FEATURE_SU_COMPAT = 0,
  KSU_FEATURE_KERNEL_UMOUNT = 1,
  KSU_FEATURE_SULOG = 2,
  KSU_FEATURE_ADB_ROOT = 3,
  KSU_FEATURE_SELINUX_HIDE = 4,
  // Keep former webview_zygote_umount ID 5 unused so stale configs cannot
  // apply.
  KSU_FEATURE_SHELL_SU_ADB_ONLY = 6,
  // Former enhanced_security ID 100 remains reserved.
  KSU_FEATURE_MAGISK_COMPAT = 101,
  // YukiSU extensions number from 100 up; 0-99 reserved for upstream KSU.
  KSU_FEATURE_DEFAULT_NO_NEW_PRIVS = 102,
  KSU_FEATURE_YUKIZYGISK = 103,
  KSU_FEATURE_HIDE_BOOTLOADER = 104,
  KSU_FEATURE_KASUMI_SUCOMPAT = 105,
  KSU_FEATURE_KASUMI = 106,
  KSU_FEATURE_UNSHARE_MNT = 107,
  KSU_FEATURE_AVC_SPOOF = 108,

  KSU_FEATURE_MAX
};

#ifdef __cplusplus
}
#endif // #ifdef __cplusplus

#endif // #ifndef __KSU_UAPI_FEATURE_H
