#include <linux/cred.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/syscalls.h>
#include <linux/version.h>

#include "endpoint_impl.c"

void yz_close_current_fd(int fd) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
  ksys_close(fd);
#else
  close_fd(fd);
#endif
}

bool yz_collect_uid_policy_snapshot(struct yz_uid_policy_entry *entries,
                                    u32 capacity, u32 *out_count,
                                    bool *out_default_umount,
                                    u32 *out_manager_appid, bool *out_complete,
                                    bool *out_kernel_umount,
                                    bool *out_module_mounted) {
  (void)entries;
  (void)capacity;
  if (out_count)
    *out_count = 0;
  if (out_default_umount)
    *out_default_umount = false;
  if (out_manager_appid)
    *out_manager_appid = YZ_SNAPSHOT_MANAGER_NONE;
  if (out_complete)
    *out_complete = true;
  if (out_kernel_umount)
    *out_kernel_umount = true;
  if (out_module_mounted)
    *out_module_mounted = false;
  return true;
}

struct endpoint_verify_vma_query {
  u32 abi;
  u32 reserved;
  u64 addr;
};

static long endpoint_ioctl(struct file *file, unsigned int command,
                           unsigned long argument) {
  if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
    return -EPERM;
  switch (command) {
  case KSU_IOCTL_YZ_REGISTER_ENDPOINT:
    return yz_endpoint_register((void __user *)argument);
  case KSU_IOCTL_YZ_UNREGISTER_ENDPOINT:
    return yz_endpoint_unregister((void __user *)argument);
  case KSU_IOCTL_YZ_GET_ENDPOINT_STATE_FD:
    return yz_endpoint_get_fd((void __user *)argument);
  case KSU_IOCTL_YZ_PUBLISH_SNAPSHOT:
    return yz_endpoint_publish_snapshot((void __user *)argument);
  case _IO('E', 0):
    yz_endpoint_suspend();
    return 0;
  case _IO('E', 1):
    yz_endpoint_enable();
    return 0;
  case _IOW('E', 2, struct endpoint_verify_vma_query): {
    struct endpoint_verify_vma_query query;
    bool ok;

    if (copy_from_user(&query, (const void __user *)argument, sizeof(query)))
      return -EFAULT;
    if (query.reserved || !current->mm)
      return -EINVAL;
    mmap_read_lock(current->mm);
    ok = yz_endpoint_verify_vma_locked(current->mm, query.abi, query.addr);
    mmap_read_unlock(current->mm);
    return ok ? 0 : -EACCES;
  }
  default:
    return -ENOTTY;
  }
}

static const struct file_operations endpoint_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = endpoint_ioctl,
    .compat_ioctl = endpoint_ioctl,
};

static struct miscdevice endpoint_device = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "endpoint_probe",
    .fops = &endpoint_fops,
};

static int __init endpoint_probe_init(void) {
  int ret = yz_endpoint_init();

  if (ret)
    return ret;
  ret = misc_register(&endpoint_device);
  if (ret)
    yz_endpoint_exit();
  return ret;
}

static void __exit endpoint_probe_exit(void) {
  misc_deregister(&endpoint_device);
  yz_endpoint_exit();
}

module_init(endpoint_probe_init);
module_exit(endpoint_probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Endpoint lifecycle test fixture");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
#else
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
#endif
