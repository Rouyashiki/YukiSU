#pragma once

#include "crash_evidence.hpp"
#include "uapi/fixed_policy.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/file.h>
#include <sys/random.h>

namespace yukizygisk::fixed_policy {

inline constexpr char kDirectory[] = "/data/adb/ksu/yukizygisk/policy";
inline constexpr char kRebootRequired[] =
    "/data/adb/ksu/yukizygisk/policy/reboot-required";
inline constexpr size_t kMaxBootId = 64;

inline std::string parent_directory(const std::string &path) {
  const auto separator = path.find_last_of('/');
  return separator == std::string::npos ? "."
         : separator == 0               ? "/"
                                        : path.substr(0, separator);
}

inline std::string leaf_name(const std::string &path) {
  const auto separator = path.find_last_of('/');
  return separator == std::string::npos ? path : path.substr(separator + 1);
}

inline bool valid_boot_id(std::string_view id) {
  return id.size() < kMaxBootId && crash::valid_id(id);
}

inline bool current_boot_id(std::string *id) {
  *id = crash::boot_id();
  if (!valid_boot_id(*id)) {
    id->clear();
    errno = EIO;
    return false;
  }
  return true;
}

inline bool verify_private_dir_fd(int fd, bool tighten = false) {
  struct stat st{};
  if (fstat(fd, &st) != 0)
    return false;
  if (!S_ISDIR(st.st_mode) || st.st_uid != 0) {
    errno = EPERM;
    return false;
  }
  if ((st.st_mode & 0022) != 0) {
    if (!tighten ||
        fchmod(fd, (st.st_mode & 07777) & ~static_cast<mode_t>(0022)) != 0) {
      if (!tighten)
        errno = EPERM;
      return false;
    }
  }
  return true;
}

inline int open_policy_directory(const std::string &path, bool create) {
  if (path == "." || path == "/") {
    const int fd =
        open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
      return -1;
    if (!verify_private_dir_fd(fd)) {
      const int saved = errno;
      close(fd);
      errno = saved;
      return -1;
    }
    return fd;
  }
  const std::string parent = parent_directory(path);
  const std::string leaf = leaf_name(path);
  if (create && mkdir(parent.c_str(), 0700) != 0 && errno != EEXIST)
    return -1;
  const int parent_fd =
      open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (parent_fd < 0)
    return -1;
  if (!verify_private_dir_fd(parent_fd, true)) {
    const int saved = errno;
    close(parent_fd);
    errno = saved;
    return -1;
  }
  if (create && mkdirat(parent_fd, leaf.c_str(), 0700) != 0 &&
      errno != EEXIST) {
    const int saved = errno;
    close(parent_fd);
    errno = saved;
    return -1;
  }
  const int directory = openat(parent_fd, leaf.c_str(),
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  const int open_error = errno;
  close(parent_fd);
  if (directory < 0) {
    errno = open_error;
    return -1;
  }
  if (!verify_private_dir_fd(directory, false)) {
    const int saved = errno;
    close(directory);
    errno = saved;
    return -1;
  }
  return directory;
}

inline int create_temp_file_at(int dirfd, const std::string &leaf,
                               std::string *temp_name) {
  struct timespec ts{};
  (void)clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t seed = (static_cast<uint64_t>(ts.tv_sec) << 32) ^
                        static_cast<uint64_t>(ts.tv_nsec) ^
                        (static_cast<uint64_t>(getpid()) << 16);
  for (unsigned attempt = 0; attempt < 64; ++attempt) {
    uint64_t suffix = seed + attempt * 0x9e3779b97f4a7c15ULL;
    uint64_t entropy = 0;
    if (getrandom(&entropy, sizeof(entropy), GRND_NONBLOCK) > 0)
      suffix ^= entropy;
    char candidate[128];
    const int n =
        snprintf(candidate, sizeof(candidate), ".%s.tmp.%016llx", leaf.c_str(),
                 static_cast<unsigned long long>(suffix));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(candidate)) {
      errno = ENAMETOOLONG;
      return -1;
    }
    const int fd =
        openat(dirfd, candidate,
               O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      if (fchmod(fd, 0600) != 0) {
        const int saved = errno;
        close(fd);
        (void)unlinkat(dirfd, candidate, 0);
        errno = saved;
        return -1;
      }
      *temp_name = candidate;
      return fd;
    }
    if (errno != EEXIST)
      return -1;
  }
  errno = EEXIST;
  return -1;
}

inline bool read_private_single_link_at(int dirfd, const std::string &leaf,
                                        size_t limit, std::string *out) {
  const int fd = openat(dirfd, leaf.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return false;
  struct stat before{};
  int error = 0;
  if (fstat(fd, &before) != 0)
    error = errno;
  else if (before.st_nlink != 1)
    error = before.st_nlink == 0 ? EAGAIN : EMLINK;
  else if (!S_ISREG(before.st_mode) || before.st_uid != 0 ||
           (before.st_mode & 0022))
    error = EPERM;
  else if (before.st_size < 0 || static_cast<uint64_t>(before.st_size) > limit)
    error = EFBIG;
  out->clear();
  char buffer[256];
  while (!error) {
    const ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR)
      continue;
    if (count == 0)
      break;
    if (count < 0 || out->size() + static_cast<size_t>(count) > limit) {
      error = count < 0 ? errno : EAGAIN;
      break;
    }
    out->append(buffer, static_cast<size_t>(count));
  }
  struct stat after{};
  if (!error) {
    if (fstat(fd, &after) != 0)
      error = errno;
    else if (after.st_nlink != 1)
      error = after.st_nlink == 0 ? EAGAIN : EMLINK;
    else if (before.st_uid != after.st_uid || before.st_size != after.st_size ||
             before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
             before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
             before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
             before.st_ctim.tv_nsec != after.st_ctim.tv_nsec ||
             (after.st_mode & 0022))
      error = EAGAIN;
  }
  close(fd);
  if (error) {
    out->clear();
    errno = error;
  }
  return !error;
}

inline bool domain_name(const std::string &name) {
  if (name.empty() || name.size() >= YZ_FIXED_NAME_MAX || name == "self")
    return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (i != 0 && c >= '0' && c <= '9') || c == '_'))
      return false;
  }
  return true;
}

inline bool encode(const json::Value &root, yz_fixed_policy_config *config) {
  *config = {};
  config->version = YZ_FIXED_POLICY_VERSION;
  const auto &enabled = root.at("fixed_sepolicy");
  if (!enabled.is_null() && !enabled.is_bool()) {
    errno = EINVAL;
    return false;
  }
  config->enabled = enabled.bool_or(false);
  return true;
}

inline bool write_boot(const std::string &path, const json::Value &root,
                       bool once = false,
                       bool (*prepare_file)(const std::string &) = nullptr) {
  yz_fixed_policy_config config{};
  if (!encode(root, &config))
    return false;
  const auto separator = path.find_last_of('/');
  const std::string parent = separator == std::string::npos ? "."
                             : separator == 0 ? "/"
                                              : path.substr(0, separator);
  const int directory =
      open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (directory < 0)
    return false;
  struct stat status{};
  if (fstat(directory, &status) != 0 || status.st_uid != 0 ||
      (status.st_mode & 0022)) {
    close(directory);
    errno = EPERM;
    return false;
  }
  std::string temporary = path + ".tmp.XXXXXX";
  const int fd = mkstemp(temporary.data());
  if (fd < 0) {
    close(directory);
    return false;
  }
  const char *bytes = reinterpret_cast<const char *>(&config);
  size_t written = 0;
  while (written < sizeof(config)) {
    const ssize_t count = write(fd, bytes + written, sizeof(config) - written);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0) {
      if (count == 0)
        errno = EIO;
      break;
    }
    written += static_cast<size_t>(count);
  }
  bool ok = written == sizeof(config) &&
            (!prepare_file || prepare_file(temporary)) && fsync(fd) == 0;
  int saved = errno;
  if (ok) {
    const int result = once ? link(temporary.c_str(), path.c_str())
                            : rename(temporary.c_str(), path.c_str());
    ok = result == 0 || (once && errno == EEXIST);
    if (ok)
      ok = fsync(directory) == 0;
    if (!ok)
      saved = errno;
  }
  close(fd);
  (void)unlink(temporary.c_str());
  close(directory);
  errno = saved;
  return ok;
}

enum class MarkerState { Missing, CurrentBoot, StaleBoot, Untrusted, Error };

inline MarkerState inspect_reboot_marker(const std::string &current) {
  const int dir =
      open_policy_directory(parent_directory(kRebootRequired), false);
  if (dir < 0)
    return errno == ENOENT  ? MarkerState::Missing
           : errno == EPERM ? MarkerState::Untrusted
                            : MarkerState::Error;
  const std::string leaf = leaf_name(kRebootRequired);
  struct stat st{};
  MarkerState state = MarkerState::Untrusted;
  int saved_errno = 0;
  if (fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno == ENOENT) {
      state = MarkerState::Missing;
    } else {
      state = MarkerState::Error;
      saved_errno = errno;
    }
  } else if (S_ISREG(st.st_mode) && st.st_nlink == 1) {
    std::string saved;
    if (read_private_single_link_at(dir, leaf, kMaxBootId + 4, &saved)) {
      const auto trimmed = crash::trim(saved);
      if (valid_boot_id(trimmed))
        state = !current.empty() && trimmed == current
                    ? MarkerState::CurrentBoot
                    : MarkerState::StaleBoot;
    }
  }
  close(dir);
  if (state == MarkerState::Error)
    errno = saved_errno;
  return state;
}

inline bool reboot_required() {
  std::string current;
  const bool have_boot_id = current_boot_id(&current);
  const auto state = inspect_reboot_marker(current);
  if (!have_boot_id)
    return state != MarkerState::Missing;
  return state == MarkerState::CurrentBoot || state == MarkerState::Untrusted ||
         state == MarkerState::Error;
}

inline bool mark_reboot_required() {
  std::string current;
  if (!current_boot_id(&current))
    return false;
  if (inspect_reboot_marker(current) == MarkerState::CurrentBoot)
    return true;
  const std::string leaf = leaf_name(kRebootRequired);
  const int directory =
      open_policy_directory(parent_directory(kRebootRequired), true);
  if (directory < 0)
    return false;
  std::string temporary;
  const int fd = create_temp_file_at(directory, leaf, &temporary);
  if (fd < 0) {
    const int saved = errno;
    close(directory);
    errno = saved;
    return false;
  }
  current.push_back('\n');
  size_t written = 0;
  while (written < current.size()) {
    const ssize_t count =
        write(fd, current.data() + written, current.size() - written);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0) {
      if (count == 0)
        errno = EIO;
      break;
    }
    written += static_cast<size_t>(count);
  }
  bool ok = written == current.size() && fsync(fd) == 0;
  int saved = errno;
  bool renamed = false;
  if (ok) {
    if (renameat(directory, temporary.c_str(), directory, leaf.c_str()) == 0) {
      renamed = true;
      ok = fsync(directory) == 0;
    } else {
      ok = false;
    }
    if (!ok)
      saved = errno;
  }
  close(fd);
  if (!renamed)
    (void)unlinkat(directory, temporary.c_str(), 0);
  close(directory);
  if (!ok)
    errno = saved;
  return ok;
}

inline bool retire_stale_reboot_required() {
  std::string current;
  if (!current_boot_id(&current))
    return false;
  const int dir =
      open_policy_directory(parent_directory(kRebootRequired), false);
  if (dir < 0)
    return errno == ENOENT;
  const std::string leaf = leaf_name(kRebootRequired);
  struct stat marker{};
  bool ok = true;
  int saved_errno = 0;
  if (fstatat(dir, leaf.c_str(), &marker, AT_SYMLINK_NOFOLLOW) == 0) {
    std::string saved;
    if (S_ISREG(marker.st_mode) && marker.st_nlink == 1 &&
        read_private_single_link_at(dir, leaf, kMaxBootId + 4, &saved)) {
      const auto trimmed = crash::trim(saved);
      if (valid_boot_id(trimmed) && trimmed != current) {
        ok = (unlinkat(dir, leaf.c_str(), 0) == 0 || errno == ENOENT) &&
             fsync(dir) == 0;
        if (!ok)
          saved_errno = errno;
      }
    }
  } else if (errno != ENOENT) {
    ok = false;
    saved_errno = errno;
  }
  close(dir);
  if (!ok)
    errno = saved_errno;
  return ok;
}

// The kernel may have latched the preinit profile before /data was restored.
inline bool record_boot_withdrawal(const yz_fixed_policy_config &previous,
                                   const json::Value &settings) {
  if (!previous.enabled)
    return true;
  yz_fixed_policy_config next{};
  if (!encode(settings, &next))
    return false;
  return next.enabled || mark_reboot_required();
}

inline void print_missing_detail(const yz_fixed_policy_status &status) {
  if (status.source[0] || status.target[0] || status.class_name[0] ||
      status.missing_av)
    printf(" source=%.*s target=%.*s class=%.*s missing_av=0x%x",
           static_cast<int>(sizeof(status.source)), status.source,
           static_cast<int>(sizeof(status.target)), status.target,
           static_cast<int>(sizeof(status.class_name)), status.class_name,
           status.missing_av);
}

inline void print_error(const yz_fixed_policy_status &status) {
  printf("Fixed SELinux policy failed (error %d)", status.error);
  print_missing_detail(status);
  putchar('\n');
}

inline void print_denial(const yz_fixed_policy_status &status) {
  printf("Fixed SELinux policy denied access");
  print_missing_detail(status);
  putchar('\n');
}

inline json::Value status_json(const yz_fixed_policy_status &status,
                               bool supported) {
  auto value = json::Value::object();
  value["supported"] = supported;
  value["reboot_required"] = reboot_required();
  value["initialized"] = supported && status.initialized != 0;
  value["requested"] = supported && status.requested != 0;
  value["active"] = supported && status.active != 0;
  value["error"] = supported ? status.error : -EOPNOTSUPP;
  value["missing_source"] =
      std::string(status.source, strnlen(status.source, sizeof(status.source)));
  value["missing_target"] =
      std::string(status.target, strnlen(status.target, sizeof(status.target)));
  value["missing_class"] = std::string(
      status.class_name, strnlen(status.class_name, sizeof(status.class_name)));
  value["missing_av"] = static_cast<double>(status.missing_av);
  return value;
}

} // namespace yukizygisk::fixed_policy
