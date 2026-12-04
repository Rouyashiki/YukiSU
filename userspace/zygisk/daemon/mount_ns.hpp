#pragma once

#include <sys/types.h>

#include <string>
#include <string_view>
#include <vector>

namespace yukizygisk::mount_ns {

/* Parse KSU_IOCTL_LIST_TRY_UMOUNT output into mount point paths. */
std::vector<std::string> parse_try_umount_list(std::string_view list_text);

/* Parse /proc/<pid>/mountinfo text and return matched module/root mount
 * targets (plus any extra mount_list paths present in mountinfo) ordered by
 * descending mnt_id for safe detachment. */
std::vector<std::string> collect_module_mount_targets(
    std::string_view mountinfo,
    const std::vector<std::string> &extra_targets = {});

#if defined(__linux__)
/* Build a persistent nsfs file descriptor for a clean copy of zygote_pid's
 * mount namespace, preserving existing mount propagation relationships.
 * Returns >= 0 fd (O_CLOEXEC) on success, or -1 on failure. */
int build_clean_mount_ns_fd(pid_t zygote_pid,
                            const std::vector<std::string> &extra_targets = {});
#endif

} // namespace yukizygisk::mount_ns
