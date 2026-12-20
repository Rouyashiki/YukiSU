#include "mount_ns.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace yukizygisk::mount_ns {

namespace {

struct ParsedMountEntry {
  uint64_t mnt_id = 0;
  std::string_view root;
  std::string_view target;
  std::string_view source;
  std::string_view super_opts;
};

bool starts_with(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

bool matches_path_prefix(std::string_view value, std::string_view prefix) {
  return value == prefix || (value.size() > prefix.size() &&
                             value.compare(0, prefix.size(), prefix) == 0 &&
                             value[prefix.size()] == '/');
}

bool parse_u64(std::string_view text, uint64_t *out) {
  if (text.empty())
    return false;
  uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9')
      return false;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (value > (UINT64_MAX - digit) / 10)
      return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

std::string_view next_token(std::string_view &rest) {
  while (!rest.empty() && rest.front() == ' ')
    rest.remove_prefix(1);
  const size_t space = rest.find(' ');
  if (space == std::string_view::npos) {
    std::string_view token = rest;
    rest = {};
    return token;
  }
  std::string_view token = rest.substr(0, space);
  rest.remove_prefix(space + 1);
  return token;
}

bool super_opts_has_adb_path(std::string_view super_opts) {
  for (size_t i = 0; i < super_opts.size(); ++i) {
    if (super_opts[i] != '/')
      continue;
    if (i > 0 && super_opts[i - 1] != ',' && super_opts[i - 1] != '=' &&
        super_opts[i - 1] != ':')
      continue;
    const size_t end = super_opts.find_first_of(",:", i);
    const std::string_view path = end == std::string_view::npos
                                      ? super_opts.substr(i)
                                      : super_opts.substr(i, end - i);
    if (matches_path_prefix(path, "/adb") ||
        matches_path_prefix(path, "/data/adb"))
      return true;
  }
  return false;
}

std::string unescape_mountinfo_path(std::string_view encoded) {
  std::string out;
  out.reserve(encoded.size());
  for (size_t i = 0; i < encoded.size(); ++i) {
    if (encoded[i] == '\\' && i + 3 < encoded.size() && encoded[i + 1] >= '0' &&
        encoded[i + 1] <= '3' && encoded[i + 2] >= '0' &&
        encoded[i + 2] <= '7' && encoded[i + 3] >= '0' &&
        encoded[i + 3] <= '7') {
      const unsigned val = (static_cast<unsigned>(encoded[i + 1] - '0') * 64u) +
                           (static_cast<unsigned>(encoded[i + 2] - '0') * 8u) +
                           static_cast<unsigned>(encoded[i + 3] - '0');
      if (val != 0 && val <= 255u) {
        out.push_back(static_cast<char>(val));
        i += 3;
        continue;
      }
    }
    out.push_back(encoded[i]);
  }
  return out;
}

bool parse_mountinfo_line(std::string_view line, ParsedMountEntry *out) {
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  if (line.empty())
    return false;

  std::string_view rest = line;
  const std::string_view f0 = next_token(rest);
  (void)next_token(rest); // parent_id
  (void)next_token(rest); // major:minor
  const std::string_view f3 = next_token(rest);
  const std::string_view f4 = next_token(rest);
  if (f0.empty() || f3.empty() || f4.empty())
    return false;

  uint64_t mnt_id = 0;
  if (!parse_u64(f0, &mnt_id))
    return false;

  const std::string_view f5 = next_token(rest);
  if (f5.empty())
    return false;

  bool found_sep = false;
  while (!rest.empty()) {
    const std::string_view tok = next_token(rest);
    if (tok == "-") {
      found_sep = true;
      break;
    }
  }
  if (!found_sep)
    return false;

  const std::string_view fstype = next_token(rest);
  const std::string_view source = next_token(rest);
  const std::string_view super_opts = next_token(rest);
  if (fstype.empty() || source.empty())
    return false;

  out->mnt_id = mnt_id;
  out->root = f3;
  out->target = f4;
  out->source = source;
  out->super_opts = super_opts;
  return true;
}

bool is_module_mount(const ParsedMountEntry &entry,
                     std::string_view unescaped_target,
                     std::string_view ksu_loop_source,
                     const std::vector<std::string> &extra_targets) {
  if (matches_path_prefix(entry.root, "/adb") ||
      matches_path_prefix(entry.root, "/data/adb"))
    return true;
  if (matches_path_prefix(unescaped_target, "/adb") ||
      matches_path_prefix(unescaped_target, "/data/adb"))
    return true;
  if (matches_path_prefix(entry.source, "/adb") ||
      matches_path_prefix(entry.source, "/data/adb"))
    return true;
  if (entry.source == "KSU" || entry.source == "magisk" ||
      entry.source == "APatch" || entry.source == "kpatch")
    return true;
  if (!ksu_loop_source.empty() && entry.source == ksu_loop_source)
    return true;
  if (super_opts_has_adb_path(entry.super_opts))
    return true;
  for (const auto &extra : extra_targets) {
    if (!extra.empty() && unescaped_target == extra)
      return true;
  }
  return false;
}

#if defined(__linux__)
class ChildReapGuard {
public:
  explicit ChildReapGuard(pid_t pid) : pid_(pid) {}
  ~ChildReapGuard() {
    if (pid_ <= 0)
      return;
    (void)kill(pid_, SIGKILL);
    int status = 0;
    while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
  }
  ChildReapGuard(const ChildReapGuard &) = delete;
  ChildReapGuard &operator=(const ChildReapGuard &) = delete;
  ChildReapGuard(ChildReapGuard &&) = delete;
  ChildReapGuard &operator=(ChildReapGuard &&) = delete;

private:
  pid_t pid_ = -1;
};

bool read_file_all(const char *path, std::string *out) {
  constexpr size_t kMaxMountinfoBytes = size_t{2} * 1024U * 1024U;
  out->clear();
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  char buf[8192];
  for (;;) {
    const ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return false;
    }
    if (n == 0)
      break;
    out->append(buf, static_cast<size_t>(n));
    if (out->size() > kMaxMountinfoBytes) {
      close(fd);
      return false;
    }
  }
  close(fd);
  return true;
}
#endif

} // namespace

std::vector<std::string> parse_try_umount_list(std::string_view list_text) {
  std::vector<std::string> result;
  size_t pos = 0;
  while (pos < list_text.size()) {
    const size_t nl = list_text.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? list_text.substr(pos)
                                : list_text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? list_text.size() : nl + 1;
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    if (line.empty() || starts_with(line, "Mount Point") ||
        starts_with(line, "---"))
      continue;
    const size_t tab = line.find('\t');
    const std::string_view path =
        tab == std::string_view::npos ? line : line.substr(0, tab);
    if (!path.empty() && path.front() == '/')
      result.emplace_back(path);
  }
  return result;
}

std::vector<std::string>
collect_module_mount_targets(std::string_view mountinfo,
                             const std::vector<std::string> &extra_targets) {
  std::vector<ParsedMountEntry> entries;
  std::string_view ksu_loop_source;

  size_t pos = 0;
  while (pos < mountinfo.size()) {
    const size_t nl = mountinfo.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? mountinfo.substr(pos)
                                      : mountinfo.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? mountinfo.size() : nl + 1;

    ParsedMountEntry entry{};
    if (!parse_mountinfo_line(line, &entry))
      continue;
    if (ksu_loop_source.empty() && entry.target == "/data/adb/modules" &&
        starts_with(entry.source, "/dev/block/loop")) {
      ksu_loop_source = entry.source;
    }
    entries.push_back(entry);
  }

  struct TargetItem {
    uint64_t mnt_id;
    std::string path;
  };
  std::vector<TargetItem> matched;
  for (const auto &entry : entries) {
    std::string unescaped = unescape_mountinfo_path(entry.target);
    if (is_module_mount(entry, unescaped, ksu_loop_source, extra_targets)) {
      matched.push_back({entry.mnt_id, std::move(unescaped)});
    }
  }

  std::sort(matched.begin(), matched.end(),
            [](const TargetItem &a, const TargetItem &b) {
              return a.mnt_id > b.mnt_id;
            });

  std::vector<std::string> result;
  result.reserve(matched.size());
  for (auto &item : matched) {
    if (!item.path.empty())
      result.push_back(std::move(item.path));
  }
  return result;
}

#if defined(__linux__)
int build_clean_mount_ns_fd(pid_t zygote_pid,
                            const std::vector<std::string> &extra_targets) {
  if (zygote_pid <= 0)
    return -1;

  char mountinfo_path[64];
  char zygote_ns_path[64];
  (void)std::snprintf(mountinfo_path, sizeof(mountinfo_path),
                      "/proc/%d/mountinfo", static_cast<int>(zygote_pid));
  (void)std::snprintf(zygote_ns_path, sizeof(zygote_ns_path), "/proc/%d/ns/mnt",
                      static_cast<int>(zygote_pid));

  struct stat zygote_ns{};
  if (stat(zygote_ns_path, &zygote_ns) != 0)
    return -1;
  struct stat init_ns{};
  if (stat("/proc/1/ns/mnt", &init_ns) == 0 &&
      init_ns.st_dev == zygote_ns.st_dev &&
      init_ns.st_ino == zygote_ns.st_ino) {
    errno = EAGAIN;
    return -1;
  }

  std::string mountinfo;
  if (!read_file_all(mountinfo_path, &mountinfo))
    return -1;

  // Prepare every allocation before fork() so the child calls only
  // async-signal-safe raw syscalls.
  const std::vector<std::string> targets =
      collect_module_mount_targets(mountinfo, extra_targets);
  std::vector<const char *> target_ptrs;
  target_ptrs.reserve(targets.size());
  for (const auto &t : targets)
    target_ptrs.push_back(t.c_str());

  int sync_pipe[2] = {-1, -1};
  if (pipe2(sync_pipe, O_CLOEXEC) != 0)
    return -1;

  const pid_t child = fork();
  if (child < 0) {
    close(sync_pipe[0]);
    close(sync_pipe[1]);
    return -1;
  }

  if (child == 0) {
    // --- Helper child (async-signal-safe syscalls only) ---
    close(sync_pipe[0]);

    const int zfd = open(zygote_ns_path, O_RDONLY | O_CLOEXEC);
    if (zfd < 0)
      _exit(1);
    if (setns(zfd, CLONE_NEWNS) != 0) {
      close(zfd);
      _exit(2);
    }
    close(zfd);

    if (unshare(CLONE_NEWNS) != 0)
      _exit(3);
    if (mount(nullptr, "/", nullptr, MS_SLAVE | MS_REC, nullptr) != 0)
      _exit(6);

    size_t perm_failures = 0;
    for (const char *target_ptr : target_ptrs) {
      if (umount2(target_ptr, MNT_DETACH) != 0) {
        if (errno == EPERM || errno == EACCES)
          ++perm_failures;
      }
    }

    if (!target_ptrs.empty() && perm_failures == target_ptrs.size()) {
      const uint8_t fail = 0;
      (void)write(sync_pipe[1], &fail, 1);
      close(sync_pipe[1]);
      _exit(4);
    }

    const uint8_t ok = 1;
    if (write(sync_pipe[1], &ok, 1) != 1) {
      close(sync_pipe[1]);
      _exit(5);
    }
    close(sync_pipe[1]);

    for (;;)
      pause();
  }

  // --- Parent ---
  close(sync_pipe[1]);
  ChildReapGuard reap_guard(child);

  uint8_t status = 0;
  ssize_t r = -1;
  do {
    r = read(sync_pipe[0], &status, 1);
  } while (r < 0 && errno == EINTR);
  close(sync_pipe[0]);

  if (r != 1 || status != 1)
    return -1;

  char child_ns_path[64];
  (void)std::snprintf(child_ns_path, sizeof(child_ns_path), "/proc/%d/ns/mnt",
                      static_cast<int>(child));
  return open(child_ns_path, O_RDONLY | O_CLOEXEC);
}
#endif

} // namespace yukizygisk::mount_ns
