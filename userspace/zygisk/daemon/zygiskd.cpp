#include "zygiskd.hpp"
#include "catalog.hpp"
#include "crash_monitor.hpp"
#include "exit_history.hpp"
#include "log.hpp"
#include "mount_ns.hpp"
#include "native_modules.hpp"
#include "uapi/feature.h"
#include "uapi/supercall.h"
#include "uapi/yukizygisk.h"
#include "userspace/zygisk/daemon_state.hpp"
#include "userspace/zygisk/endpoint.hpp"
#include "userspace/zygisk/load_policy.hpp"
#include "userspace/zygisk/settings.hpp"

#include "core/json.hpp"
#include "core/restorecon.hpp"
#include "defs.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__aarch64__) || defined(__arm__)
#include <asm/ptrace.h>
#endif

#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <csignal>
#include <cstdio>
#include <cstdlib>

namespace ksud {
int ksuctl(int request, void *arg);
bool uid_granted_root(uint32_t uid);
bool uid_should_umount(uint32_t uid);
} // namespace ksud

namespace {

#define DLOGE(...)                                                             \
  zygiskd::logging::writef(zygiskd::LogLevel::Error,                           \
                           zygiskd::LogSource::Daemon, __VA_ARGS__)
#define DLOGI(...)                                                             \
  zygiskd::logging::writef(zygiskd::LogLevel::Info,                            \
                           zygiskd::LogSource::Daemon, __VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif // #ifndef MFD_CLOEXEC
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif // #ifndef MFD_ALLOW_SEALING

#if defined(__LP64__)
constexpr char kAbi[] = "arm64-v8a";
constexpr char kLinkerPath[] = "/system/bin/linker64";
constexpr int kSetDlopenRequest = KSU_IOCTL_YZ_SET_DLOPEN;
#else
constexpr char kAbi[] = "armeabi-v7a";
constexpr char kLinkerPath[] = "/system/bin/linker";
constexpr int kSetDlopenRequest = KSU_IOCTL_YZ_SET_DLOPEN32;
#endif // #if defined(__LP64__)

constexpr char kModulesDir[] = "/data/adb/modules";
constexpr int kZnApiVersion3 = 3;
constexpr int kZnApiVersion4 = 4;

yukizygisk::catalog::Catalog g_catalog;

struct CachedModuleImage {
  int ro_fd = -1;
  struct stat source_stat{};
  struct stat dir_stat{};
  bool have_dir_stat = false;
  std::string sha256;
  std::vector<std::pair<std::string, struct stat>> private_dep_stats;
  bool has_private_deps = false;
  bool fixed_labeled = false;

  CachedModuleImage() = default;
  CachedModuleImage(const CachedModuleImage &) = delete;
  CachedModuleImage &operator=(const CachedModuleImage &) = delete;
  CachedModuleImage(CachedModuleImage &&other) noexcept
      : ro_fd(std::exchange(other.ro_fd, -1)), source_stat(other.source_stat),
        dir_stat(other.dir_stat), have_dir_stat(other.have_dir_stat),
        sha256(std::move(other.sha256)),
        private_dep_stats(std::move(other.private_dep_stats)),
        has_private_deps(other.has_private_deps),
        fixed_labeled(other.fixed_labeled) {
    other.source_stat = {};
    other.dir_stat = {};
    other.have_dir_stat = false;
    other.has_private_deps = false;
    other.fixed_labeled = false;
  }
  CachedModuleImage &operator=(CachedModuleImage &&other) noexcept {
    if (this != &other) {
      reset();
      ro_fd = std::exchange(other.ro_fd, -1);
      source_stat = other.source_stat;
      dir_stat = other.dir_stat;
      have_dir_stat = other.have_dir_stat;
      sha256 = std::move(other.sha256);
      private_dep_stats = std::move(other.private_dep_stats);
      has_private_deps = other.has_private_deps;
      fixed_labeled = other.fixed_labeled;
      other.source_stat = {};
      other.dir_stat = {};
      other.have_dir_stat = false;
      other.has_private_deps = false;
      other.fixed_labeled = false;
    }
    return *this;
  }
  ~CachedModuleImage() { reset(); }

  void reset() noexcept {
    if (ro_fd >= 0)
      close(ro_fd);
    ro_fd = -1;
    source_stat = {};
    dir_stat = {};
    have_dir_stat = false;
    sha256.clear();
    private_dep_stats.clear();
    has_private_deps = false;
    fixed_labeled = false;
  }
};

struct Module {
  std::string name;
  std::string lib_path; // <id>/zygisk/<abi>.so
  CachedModuleImage cache;
};

std::vector<Module> g_modules;
uint32_t g_catalog_epoch = 1;

void bump_catalog_epoch() noexcept {
  if (++g_catalog_epoch == 0)
    g_catalog_epoch = 1;
}

uint32_t daemon_instance_nonce() noexcept {
  static const uint32_t nonce = []() noexcept {
    uint32_t value = 0;
    if (syscall(__NR_getrandom, &value, sizeof(value), 0) !=
            static_cast<ssize_t>(sizeof(value)) ||
        value == 0) {
      const auto ticks = static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count());
      value = static_cast<uint32_t>(ticks ^ (ticks >> 32)) ^
              static_cast<uint32_t>(getpid());
      if (value == 0)
        value = 1;
    }
    return value;
  }();
  return nonce;
}

uint64_t current_catalog_cookie() noexcept {
  if (g_catalog.reboot_required() || g_catalog.error() != 0)
    return 0;
  return (static_cast<uint64_t>(daemon_instance_nonce()) << 32) |
         g_catalog_epoch;
}

using NativeModule = yukizygisk::native::NativeModule;

std::vector<NativeModule> g_native_modules;
std::vector<NativeModule> g_native_targets;
bool g_native_modules_disabled = false;
int g_lifetime_lock = -1;
uint64_t g_start_ticks = 0;
uint64_t g_poll_returns = 0;
uint64_t g_poll_timeouts = 0;
bool have_live_runtime_consumers();
void retire_companions_for_library(const std::string &path);

yukizygisk::crash::Monitor
    g_crash_monitor("/data/tombstones", [](const char *message) {
      DLOGI("crash monitor: %s", message);
    });

int consume_ready_fd() {
  const char *env = getenv("YUKIZYGISK_READY_FD");
  if (env == nullptr || *env == '\0')
    return -1;

  errno = 0;
  char *end = nullptr;
  long fd = strtol(env, &end, 10);
  unsetenv("YUKIZYGISK_READY_FD");
  if (errno || end == env || *end != '\0' || fd < 0 || fd > INT32_MAX)
    return -1;
  return static_cast<int>(fd);
}

void notify_ready_code(int fd, char byte) {
  if (fd < 0)
    return;
  ssize_t w;
  do {
    w = write(fd, &byte, 1);
  } while (w < 0 && errno == EINTR);
  (void)w;
  close(fd);
}

void notify_ready(int fd, bool ok) {
  notify_ready_code(fd, ok ? yukizygisk::health::kReady
                           : yukizygisk::health::kFailed);
}

/* Enabled zygisk modules for this ABI. */
std::vector<Module> scan_modules() {
  std::vector<Module> mods;
  DIR *d = opendir(kModulesDir);
  if (d == nullptr)
    return mods;

  while (dirent *e = readdir(d)) {
    if (e->d_name[0] == '.')
      continue;
    std::string base = std::string(kModulesDir) + "/" + e->d_name;
    if (access((base + "/disable").c_str(), F_OK) == 0 ||
        access((base + "/remove").c_str(), F_OK) == 0)
      continue;
    std::string lib = base + "/zygisk/" + kAbi + ".so";
    if (access(lib.c_str(), F_OK) != 0)
      continue;
    mods.push_back(Module{e->d_name, std::move(lib)});
  }
  closedir(d);
  return mods;
}

// Bulk read; the stream version copied through streambuf a character at a time.
bool read_text_file(const std::string &path, std::string *out) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  out->clear();
  char buffer[65536];
  bool ok = true;
  for (;;) {
    const ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count > 0) {
      out->append(buffer, static_cast<size_t>(count));
      continue;
    }
    if (count == 0)
      break;
    if (errno == EINTR)
      continue;
    ok = false;
    break;
  }
  close(fd);
  if (!ok)
    out->clear();
  return ok;
}

// Same line set as std::getline: a trailing newline yields no empty final line.
template <typename Fn>
void for_each_manifest_line(const std::string &text, const Fn &fn) {
  size_t begin = 0;
  while (begin < text.size()) {
    size_t end = text.find('\n', begin);
    const bool last = (end == std::string::npos);
    if (last)
      end = text.size();
    fn(text.substr(begin, end - begin));
    begin = last ? text.size() : end + 1;
  }
}

std::vector<NativeModule> scan_native_modules() {
  std::vector<NativeModule> mods;
  DIR *d = opendir(kModulesDir);
  if (d == nullptr)
    return mods;

  while (dirent *e = readdir(d)) {
    if (e->d_name[0] == '.')
      continue;
    std::string module_id = e->d_name;
    std::string base = std::string(kModulesDir) + "/" + module_id;
    if (access((base + "/disable").c_str(), F_OK) == 0 ||
        access((base + "/remove").c_str(), F_OK) == 0)
      continue;

    std::string manifest;
    if (!read_text_file(base + "/zn_modules.txt", &manifest))
      continue;
    for_each_manifest_line(manifest, [&](const std::string &line) {
      NativeModule m{};
      if (yukizygisk::native::parse_native_module_line(module_id, base, line,
                                                       &m)) {
        if (!g_catalog.frozen() &&
            !ksud::lsetfilecon(m.lib_path, ksud::SYSTEM_LIB_CON))
          DLOGE("native module: failed to label lib=%s", m.lib_path.c_str());
        DLOGI("native module: id=%s target=%s%s lib=%s companion=%u",
              m.module_id.c_str(),
              m.target_type == YZ_NATIVE_TARGET_PATH ? "path=" : "name=",
              m.target.c_str(), m.lib_path.c_str(), m.has_companion ? 1 : 0);
        mods.push_back(std::move(m));
      } else if (!yukizygisk::native::trim_copy(line).empty() &&
                 yukizygisk::native::trim_copy(line)[0] != '#') {
        DLOGI("native module: ignored invalid line in %s: %s",
              module_id.c_str(), yukizygisk::native::trim_copy(line).c_str());
      }
    });
  }
  closedir(d);
  return mods;
}

int native_module_elf_class(const std::string &path) {
  unsigned char ident[EI_NIDENT]{};
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return ELFCLASSNONE;
  ssize_t n = read(fd, ident, sizeof(ident));
  close(fd);
  if (n != static_cast<ssize_t>(sizeof(ident)) ||
      memcmp(ident, ELFMAG, SELFMAG) != 0 || ident[EI_DATA] != ELFDATA2LSB)
    return ELFCLASSNONE;
  return ident[EI_CLASS];
}

bool publish_native_targets() {
  yz_native_targets_cmd cmd{};
  for (const auto &m : g_native_targets) {
    if (cmd.count >= YZ_NATIVE_TARGET_MAX)
      break;
    bool duplicate = false;
    for (uint32_t i = 0; i < cmd.count; ++i) {
      if (cmd.targets[i].type == m.target_type &&
          strcmp(cmd.targets[i].value, m.target.c_str()) == 0) {
        duplicate = true;
        break;
      }
    }
    if (duplicate)
      continue;
    yz_native_target &t = cmd.targets[cmd.count++];
    t.type = m.target_type;
    (void)snprintf(t.value, sizeof(t.value), "%s", m.target.c_str());
  }
  int ret = ksud::ksuctl(KSU_IOCTL_YZ_SET_NATIVE_TARGETS, &cmd);
  if (ret == 0) {
    DLOGI("native targets: %u module(s), kernel ret=0", cmd.count);
  } else {
    DLOGI("native targets: %u module(s), kernel ret=%d errno=%d (%s)",
          cmd.count, ret, errno, strerror(errno));
  }
  return ret == 0;
}

void latch_native_mode() {
  bool configured = false;
  json::Value root;
  if (yukizygisk::settings::read(ksud::YUKIZYGISK_CONFIG_PATH, &root)) {
    configured = root.at("disable_native_modules").bool_or(false);
  } else {
    DLOGE("yzconfig: failed to read native module mode: %s", strerror(errno));
  }
  yz_native_mode_cmd mode{};
#if defined(__LP64__)
  mode.disabled = configured ? 1 : 0;
  if (ksud::ksuctl(KSU_IOCTL_YZ_SET_NATIVE_MODE, &mode) == 0) {
    g_native_modules_disabled = mode.disabled != 0;
  } else {
    g_native_modules_disabled = configured;
  }
#else
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_NATIVE_MODE, &mode) == 0 && mode.latched) {
    g_native_modules_disabled = mode.disabled != 0;
  } else {
    g_native_modules_disabled = configured;
  }
#endif
  DLOGI("native modules mode: disabled=%u",
        g_native_modules_disabled ? 1U : 0U);
}

struct DirStamp {
  dev_t dev = 0;
  ino_t ino = 0;
  nlink_t nlink = 0;
  off_t size = 0;
  timespec mtim{};
  timespec ctim{};
  bool valid = false;

  void capture(const struct stat &st) {
    dev = st.st_dev;
    ino = st.st_ino;
    nlink = st.st_nlink;
    size = st.st_size;
    mtim = st.st_mtim;
    ctim = st.st_ctim;
    valid = true;
  }

  [[nodiscard]] bool matches(const struct stat &st) const {
    return valid && dev == st.st_dev && ino == st.st_ino &&
           nlink == st.st_nlink && size == st.st_size &&
           mtim.tv_sec == st.st_mtim.tv_sec &&
           mtim.tv_nsec == st.st_mtim.tv_nsec &&
           ctim.tv_sec == st.st_ctim.tv_sec &&
           ctim.tv_nsec == st.st_ctim.tv_nsec;
  }
};

DirStamp g_modules_dir_stamp;

int open_module_path(const char *path, int flags) {
  for (unsigned attempt = 0;; ++attempt) {
    const int fd = open(path, flags);
    if (fd >= 0 || errno != ENOENT || attempt >= 3)
      return fd;
    usleep(1000);
  }
}

void sync_crash_monitor_modules() {
  std::vector<yukizygisk::crash::Module> crash_modules;
  crash_modules.reserve(g_modules.size() + g_native_modules.size());
  for (const auto &module : g_modules)
    crash_modules.push_back({module.name, module.lib_path, {}, true});
  for (const auto &module : g_native_modules)
    crash_modules.push_back({module.module_id, module.lib_path});
  g_crash_monitor.set_modules(std::move(crash_modules));
}

bool rescan_modules(bool initial = false) {
  struct stat dir_st{};
  const bool have_dir_st = stat(kModulesDir, &dir_st) == 0;
  const bool frozen = g_catalog.frozen();
  const auto modules = scan_modules();
  std::vector<NativeModule> scanned = g_native_modules_disabled
                                          ? std::vector<NativeModule>{}
                                          : scan_native_modules();
  std::vector<yukizygisk::catalog::Entry> entries;
  for (const auto &module : modules) {
    yukizygisk::catalog::Entry entry;
    entry.kind = 1;
    entry.id = module.name;
    entry.library = module.lib_path;
    entries.push_back(std::move(entry));
  }
  constexpr int kElfClass = sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32;
  for (const auto &module : scanned) {
    const int module_class = native_module_elf_class(module.lib_path);
    if (module_class != ELFCLASS32 && module_class != ELFCLASS64)
      continue;
    yukizygisk::catalog::Entry entry;
    entry.kind = module_class == kElfClass ? 2 : 3;
    entry.id = module.module_id;
    entry.target_type = module.target_type;
    entry.target = module.target;
    entry.library = module.lib_path;
    entry.manifest =
        std::string(kModulesDir) + "/" + module.module_id + "/zn_modules.txt";
    entry.has_companion = module.has_companion;
    entries.push_back(std::move(entry));
  }
  std::vector<std::string> changed_libraries;
  const bool catalog_ok =
      initial
          ? g_catalog.initialize(yukizygisk::health::kRecoveryDirectory,
                                 sizeof(void *) == 8 ? 2 : 1,
                                 yukizygisk::crash::boot_id(), g_lifetime_lock,
                                 have_live_runtime_consumers(), &entries)
          : g_catalog.replace(&entries, &changed_libraries);
  if (!catalog_ok) {
    DLOGE("module catalog unavailable: errno=%d reboot_required=%d", errno,
          g_catalog.reboot_required());
    return false;
  }
  if (!initial && frozen) {
    for (const auto &library : changed_libraries) {
      retire_companions_for_library(library);
      for (auto &mod : g_modules) {
        if (mod.lib_path == library)
          mod.cache.reset();
      }
    }
    size_t seen_zygisk = 0;
    size_t appended = 0;
    for (const auto &entry : entries) {
      if (entry.kind != 1)
        continue;
      if (seen_zygisk < g_modules.size()) {
        ++seen_zygisk;
        continue;
      }
      g_modules.push_back({entry.id, entry.library});
      ++seen_zygisk;
      ++appended;
    }
    sync_crash_monitor_modules();
    if (!changed_libraries.empty() || appended != 0) {
      bump_catalog_epoch();
      DLOGI("reloaded frozen catalog: updated_libs=%zu appended_zygisk=%zu "
            "total_zygisk=%zu",
            changed_libraries.size(), appended, g_modules.size());
    }
    if (have_dir_st)
      g_modules_dir_stamp.capture(dir_st);
    else
      g_modules_dir_stamp = {};
    return true;
  }
  g_modules.clear();
  if (!initial)
    bump_catalog_epoch();
  g_native_targets.clear();
  g_native_modules.clear();
  for (const auto &entry : entries) {
    if (entry.kind == 1) {
      g_modules.push_back({entry.id, entry.library});
      continue;
    }
    NativeModule module{entry.id, static_cast<uint8_t>(entry.target_type),
                        entry.target, entry.library, entry.has_companion};
    g_native_targets.push_back(module);
    if (entry.kind == 2)
      g_native_modules.push_back(module);
  }
#if defined(__LP64__)
  if (!publish_native_targets())
    return false;
#endif // #if defined(__LP64__)
  sync_crash_monitor_modules();
  if (have_dir_st)
    g_modules_dir_stamp.capture(dir_st);
  else
    g_modules_dir_stamp = {};
  DLOGI("found %zu zygisk module(s), %zu native module(s) for %s",
        g_modules.size(), g_native_modules.size(), kAbi);
  return true;
}

bool read_exact(int fd, void *buf, size_t n) {
  auto *p = static_cast<uint8_t *>(buf);
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r <= 0)
      return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

class ClientReader {
public:
  explicit ClientReader(int fd)
      : fd_(fd), deadline_(Clock::now() + std::chrono::seconds(2)) {}

  bool read_exact(void *buffer, size_t size) const {
    auto *data = static_cast<uint8_t *>(buffer);
    while (size > 0) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ -
                                                                Clock::now());
      if (remaining.count() <= 0)
        return false;

      pollfd pfd{fd_, POLLIN, 0};
      const int timeout =
          static_cast<int>(std::max<int64_t>(1, remaining.count()));
      const int ready = poll(&pfd, 1, timeout);
      if (ready < 0 && errno == EINTR)
        continue;
      if (ready <= 0 || (pfd.revents & POLLIN) == 0)
        return false;

      const ssize_t received = recv(fd_, data, size, MSG_DONTWAIT);
      if (received < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (received <= 0)
        return false;
      data += received;
      size -= static_cast<size_t>(received);
    }
    return true;
  }

private:
  using Clock = std::chrono::steady_clock;

  int fd_;
  Clock::time_point deadline_;
};

bool write_exact(int fd, const void *buf, size_t n) {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (n > 0) {
    ssize_t r = write(fd, p, n);
    if (r <= 0)
      return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

bool send_fd_with_flags(int sock, int fd, int flags) {
  msghdr msg{};
  iovec io{};
  char dummy = '!';
  io.iov_base = &dummy;
  io.iov_len = 1;
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;

  char cbuf[CMSG_SPACE(sizeof(int))] = {};
  if (fd >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  }
  ssize_t result;
  do {
    result = sendmsg(sock, &msg, MSG_NOSIGNAL | flags);
  } while (result < 0 && errno == EINTR);
  return result == 1;
}

/* Send one fd via SCM_RIGHTS. */
bool send_fd(int sock, int fd) { return send_fd_with_flags(sock, fd, 0); }

bool send_fds(int sock, const int *fds, size_t count) {
  size_t offset = 0;
  while (offset < count) {
    const size_t chunk =
        std::min<size_t>(count - offset, zygiskd::kBatchChunkMaxFds);
    for (size_t i = 0; i < chunk; ++i) {
      if (fds[offset + i] < 0)
        return false;
    }
    msghdr msg{};
    iovec io{};
    char dummy = '!';
    io.iov_base = &dummy;
    io.iov_len = 1;
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int) * zygiskd::kBatchChunkMaxFds)]{};
    const size_t payload_bytes = sizeof(int) * chunk;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(payload_bytes);
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(payload_bytes);
    memcpy(CMSG_DATA(cmsg), fds + offset, payload_bytes);

    ssize_t result;
    do {
      result = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (result < 0 && errno == EINTR);
    if (result != 1)
      return false;
    offset += chunk;
  }
  return true;
}

bool send_fd_nonblocking(int sock, int fd) {
  return send_fd_with_flags(sock, fd, MSG_DONTWAIT);
}

bool send_hyos_response(int session, uint8_t value) {
  ssize_t result;
  do {
    result = send(session, &value, sizeof(value), MSG_DONTWAIT | MSG_NOSIGNAL);
  } while (result < 0 && errno == EINTR);
  return result == sizeof(value);
}

bool send_module_image(int client, int fd) {
  if (fd < 0)
    return send_fd(client, -1);
  yz_runtime_query_cmd runtime{};
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_RUNTIME, &runtime) != 0) {
    DLOGE("module image: kernel capabilities unavailable");
    return send_fd(client, -1);
  }
  struct ucred peer{};
  socklen_t length = sizeof(peer);
  if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
      length != sizeof(peer) || peer.pid <= 0) {
    DLOGE("module image: peer credentials unavailable");
    return send_fd(client, -1);
  }
  yz_module_load_policy_cmd cmd{};
  cmd.pid = static_cast<uint32_t>(peer.pid);
  cmd.dirfd = fd;
  // Older kernels lack image authorization; unadvertised backports may have it.
  const int ret = ksud::ksuctl(KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY, &cmd);
  const int policy_errno = ret == 0 ? 0 : errno;
  if (ret != 0 &&
      (runtime.capabilities & YZ_RUNTIME_CAP_MODULE_IMAGE_POLICY) != 0) {
    DLOGE("module image policy: pid=%d fd=%d ret=%d errno=%d (%s)", peer.pid,
          fd, ret, policy_errno, strerror(policy_errno));
    return send_fd(client, -1);
  }
  const bool sent = send_fd(client, fd);
  if (!sent && ret == 0) {
    yz_native_load_policy_cmd restore{};
    restore.pid = cmd.pid;
    (void)ksud::ksuctl(KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY, &restore);
  }
  return sent;
}

int stage_file_to_memfd(const std::string &path, struct stat *out_stat,
                        std::string *out_sha256, bool *out_changed) {
  int src = open_module_path(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (src < 0) {
    DLOGE("module memfd: open failed path=%s err=%s", path.c_str(),
          strerror(errno));
    return -1;
  }

  struct stat before{};
  if (fstat(src, &before) != 0) {
    DLOGE("module memfd: fstat failed path=%s err=%s", path.c_str(),
          strerror(errno));
    close(src);
    return -1;
  }
  if (!S_ISREG(before.st_mode) || before.st_uid != 0 || before.st_size <= 0) {
    errno = (!S_ISREG(before.st_mode) || before.st_uid != 0) ? EACCES : EINVAL;
    DLOGE("module memfd: invalid source path=%s err=%s", path.c_str(),
          strerror(errno));
    close(src);
    return -1;
  }

  int mfd = static_cast<int>(
      syscall(__NR_memfd_create, "", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (mfd < 0) {
    DLOGE("module memfd: memfd_create failed path=%s err=%s", path.c_str(),
          strerror(errno));
    close(src);
    return -1;
  }

  if (ftruncate(mfd, before.st_size) != 0) {
    DLOGE("module memfd: ftruncate failed size=%lld err=%s",
          static_cast<long long>(before.st_size), strerror(errno));
    close(mfd);
    close(src);
    return -1;
  }

  yukizygisk::catalog::Sha256 hash;
  off_t total_read = 0;
  std::vector<uint8_t> buf(size_t{64} * 1024);
  while (true) {
    ssize_t r = read(src, buf.data(), buf.size());
    if (r == 0)
      break;
    if (r < 0) {
      if (errno == EINTR)
        continue;
      DLOGE("module memfd: read failed path=%s err=%s", path.c_str(),
            strerror(errno));
      close(mfd);
      close(src);
      return -1;
    }
    if (static_cast<uint64_t>(r) >
        static_cast<uint64_t>(before.st_size - total_read)) {
      DLOGE("module memfd: concurrent growth detected path=%s", path.c_str());
      close(mfd);
      close(src);
      errno = EAGAIN;
      return -1;
    }
    hash.update(buf.data(), static_cast<size_t>(r));
    total_read += static_cast<off_t>(r);

    const uint8_t *p = buf.data();
    size_t left = static_cast<size_t>(r);
    while (left > 0) {
      ssize_t w = write(mfd, p, left);
      if (w < 0) {
        if (errno == EINTR)
          continue;
        DLOGE("module memfd: write failed path=%s err=%s", path.c_str(),
              strerror(errno));
        close(mfd);
        close(src);
        return -1;
      }
      if (w == 0) {
        DLOGE("module memfd: short write path=%s", path.c_str());
        close(mfd);
        close(src);
        return -1;
      }
      p += w;
      left -= static_cast<size_t>(w);
    }
  }

  struct stat after{};
  const bool consistent = fstat(src, &after) == 0 &&
                          total_read == before.st_size &&
                          yukizygisk::catalog::same_file(before, after);
  if (!consistent) {
    DLOGE("module memfd: source mutated during read path=%s", path.c_str());
    close(src);
    close(mfd);
    errno = EAGAIN;
    return -1;
  }

  struct stat named{};
  const bool settled = stat(path.c_str(), &named) == 0 &&
                       yukizygisk::catalog::same_file(after, named);
  close(src);

  bool identity_changed = false;
  bool content_changed = false;
  const std::string digest = hash.finish();
  if (!g_catalog.observe_library_image(path, after, digest, settled,
                                       &identity_changed, &content_changed)) {
    DLOGE("module memfd: catalog rejected path=%s err=%s", path.c_str(),
          strerror(errno));
    close(mfd);
    return -1;
  }
  if (identity_changed || content_changed) {
    g_crash_monitor.refresh_module_identity(path);
    DLOGI("module memfd: refreshed image path=%s sha256=%s content_changed=%u",
          path.c_str(), digest.c_str(), content_changed ? 1U : 0U);
  }
  if (content_changed)
    retire_companions_for_library(path);

  if (lseek(mfd, 0, SEEK_SET) < 0) {
    DLOGE("module memfd: rewind failed err=%s", strerror(errno));
    close(mfd);
    return -1;
  }

  constexpr int kModuleSeals =
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  if (fcntl(mfd, F_ADD_SEALS, kModuleSeals) != 0) {
    DLOGE("module memfd: seal failed path=%s err=%s", path.c_str(),
          strerror(errno));
    close(mfd);
    return -1;
  }

  // memfd_create() always returns an O_RDWR file description. SCM_RIGHTS
  // checks permissions from that description when the zygote receives it,
  // so even a sealed image would unnecessarily require tmpfs:file write.
  // Reopen the sealed inode read-only and expose only that description.
  char proc_fd[64];
  (void)snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd/%d", mfd);
  int ro_fd = open(proc_fd, O_RDONLY | O_CLOEXEC);
  if (ro_fd < 0) {
    DLOGE("module memfd: reopen read-only failed path=%s err=%s", path.c_str(),
          strerror(errno));
    close(mfd);
    return -1;
  }
  close(mfd);

  if (out_stat != nullptr)
    *out_stat = after;
  if (out_sha256 != nullptr)
    *out_sha256 = digest;
  if (out_changed != nullptr)
    *out_changed = identity_changed || content_changed;

  DLOGI("module memfd: staged size=%lld fd=%d",
        static_cast<long long>(before.st_size), ro_fd);
  return ro_fd;
}

int copy_file_to_memfd(const std::string &path) {
  return stage_file_to_memfd(path, nullptr, nullptr, nullptr);
}

bool is_standard_zygisk_entry_name(const char *name) noexcept {
  static constexpr const char *kStandardEntries[] = {
      "arm64-v8a.so",
      "armeabi-v7a.so",
      "x86_64.so",
      "x86.so",
      "riscv64.so",
      "arm64-v8a.so.incompatible",
      "armeabi-v7a.so.incompatible",
      "x86_64.so.incompatible",
      "x86.so.incompatible",
      "riscv64.so.incompatible",
  };
  for (const char *entry : kStandardEntries) {
    if (strcmp(name, entry) == 0)
      return true;
  }
  return false;
}

bool capture_private_dep_state(
    const std::string &module_name, struct stat *out_dir_stat,
    bool *out_have_dir,
    std::vector<std::pair<std::string, struct stat>> *out_deps) {
  *out_dir_stat = {};
  *out_have_dir = false;
  out_deps->clear();
  const std::string zygisk_dir =
      std::string(kModulesDir) + "/" + module_name + "/zygisk";
  DIR *dir = opendir(zygisk_dir.c_str());
  if (dir == nullptr)
    return false;
  const int dfd = dirfd(dir);
  if (dfd >= 0 && fstat(dfd, out_dir_stat) == 0)
    *out_have_dir = true;
  while (dirent *ent = readdir(dir)) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    if (is_standard_zygisk_entry_name(ent->d_name))
      continue;
    struct stat dep_st{};
    if (dfd >= 0)
      (void)fstatat(dfd, ent->d_name, &dep_st, AT_SYMLINK_NOFOLLOW);
    out_deps->emplace_back(ent->d_name, dep_st);
  }
  closedir(dir);
  std::sort(out_deps->begin(), out_deps->end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  return !out_deps->empty();
}

bool cached_private_deps_match(const Module &module) {
  struct stat cur_dir_st{};
  bool have_dir = false;
  std::vector<std::pair<std::string, struct stat>> cur_deps;
  capture_private_dep_state(module.name, &cur_dir_st, &have_dir, &cur_deps);
  if (have_dir != module.cache.have_dir_stat)
    return false;
  if (have_dir &&
      !yukizygisk::catalog::same_file(module.cache.dir_stat, cur_dir_st))
    return false;
  if (cur_deps.size() != module.cache.private_dep_stats.size())
    return false;
  for (size_t i = 0; i < cur_deps.size(); ++i) {
    if (cur_deps[i].first != module.cache.private_dep_stats[i].first ||
        !yukizygisk::catalog::same_file(
            module.cache.private_dep_stats[i].second, cur_deps[i].second))
      return false;
  }
  return true;
}

int acquire_cached_module_memfd(Module &module) {
  struct stat st{};
  if (stat(module.lib_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != 0 || st.st_size <= 0) {
    if (module.cache.ro_fd >= 0) {
      module.cache.reset();
      bump_catalog_epoch();
    }
    return -1;
  }
  if (module.cache.ro_fd >= 0 &&
      yukizygisk::catalog::same_file(module.cache.source_stat, st) &&
      cached_private_deps_match(module))
    return module.cache.ro_fd;

  const bool had_cached = module.cache.ro_fd >= 0;
  struct stat staged_stat{};
  std::string digest;
  bool changed = false;
  const int ro_fd =
      stage_file_to_memfd(module.lib_path, &staged_stat, &digest, &changed);
  if (ro_fd < 0) {
    if (had_cached) {
      module.cache.reset();
      bump_catalog_epoch();
    }
    return -1;
  }
  module.cache.reset();
  module.cache.ro_fd = ro_fd;
  module.cache.source_stat = staged_stat;
  module.cache.sha256 = std::move(digest);
  module.cache.has_private_deps = capture_private_dep_state(
      module.name, &module.cache.dir_stat, &module.cache.have_dir_stat,
      &module.cache.private_dep_stats);
  module.cache.fixed_labeled = false;
  if (had_cached || changed)
    bump_catalog_epoch();
  return module.cache.ro_fd;
}

void refresh_cached_module_epochs() {
  for (auto &mod : g_modules) {
    if (mod.cache.ro_fd < 0)
      continue;
    struct stat st{};
    if (stat(mod.lib_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != 0 || st.st_size <= 0 ||
        !yukizygisk::catalog::same_file(mod.cache.source_stat, st) ||
        !cached_private_deps_match(mod)) {
      mod.cache.reset();
      bump_catalog_epoch();
    }
  }
}

/* Receive one fd via SCM_RIGHTS. */
int recv_fd(int sock) {
  char data = 0;
  char cbuf[CMSG_SPACE(sizeof(int))] = {};
  iovec io{&data, 1};
  msghdr msg{};
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);
  ssize_t result;
  do {
    result = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  } while (result < 0 && errno == EINTR);
  if (result <= 0)
    return -1;
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c))
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      int fd = -1;
      memcpy(&fd, CMSG_DATA(c), sizeof(fd));
      return fd;
    }
  return -1;
}

using companion_entry_fn = void (*)(int);

struct CompanionJob {
  companion_entry_fn fn;
  int client;
};

void *companion_thread(void *p) {
  auto *job = static_cast<CompanionJob *>(p);
  job->fn(job->client);
  close(job->client);
  delete job;
  return nullptr;
}

bool close_companion_descriptors(int ctrl, int library) {
  DIR *directory = opendir("/proc/self/fd");
  if (directory == nullptr)
    return false;
  const int directory_fd = dirfd(directory);
  bool ok = true;
  for (;;) {
    errno = 0;
    const dirent *entry = readdir(directory);
    if (entry == nullptr) {
      ok = errno == 0;
      break;
    }
    const int fd = atoi(entry->d_name);
    if (fd > 2 && fd != ctrl && fd != library && fd != directory_fd &&
        close(fd) != 0) {
      ok = false;
      break;
    }
  }
  return closedir(directory) == 0 && ok;
}

using set_16kb_appcompat_fn = void (*)(bool);

set_16kb_appcompat_fn resolve_linker_16kb_appcompat() noexcept {
  const auto base = static_cast<uintptr_t>(getauxval(AT_BASE));
  if (base == 0)
    return nullptr;
  const auto *eh = reinterpret_cast<const ElfW(Ehdr) *>(base);
  if (std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
      eh->e_ident[EI_CLASS] !=
          (sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32) ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB || eh->e_type != ET_DYN ||
      eh->e_phentsize != sizeof(ElfW(Phdr)) || eh->e_phnum == 0 ||
      eh->e_phnum > 64)
    return nullptr;
  const size_t ph_bytes = static_cast<size_t>(eh->e_phnum) * sizeof(ElfW(Phdr));
  if (eh->e_phoff < sizeof(ElfW(Ehdr)) ||
      eh->e_phoff >
          static_cast<ElfW(Off)>(std::numeric_limits<uintptr_t>::max()) ||
      static_cast<uintptr_t>(eh->e_phoff) >
          std::numeric_limits<uintptr_t>::max() - base ||
      ph_bytes > std::numeric_limits<uintptr_t>::max() -
                     (base + static_cast<uintptr_t>(eh->e_phoff)))
    return nullptr;
  const auto *ph = reinterpret_cast<const ElfW(Phdr) *>(
      base + static_cast<uintptr_t>(eh->e_phoff));
  uintptr_t load_bias = 0;
  bool have_bias = false;
  for (ElfW(Half) i = 0; i < eh->e_phnum; ++i) {
    if (ph[i].p_type == PT_LOAD && !have_bias && ph[i].p_offset == 0) {
      if (base < static_cast<uintptr_t>(ph[i].p_vaddr))
        return nullptr;
      load_bias = base - static_cast<uintptr_t>(ph[i].p_vaddr);
      have_bias = true;
    }
  }
  if (!have_bias)
    return nullptr;

  const auto add_checked = [](uintptr_t lhs, uintptr_t rhs,
                              uintptr_t &out) noexcept -> bool {
    if (rhs > std::numeric_limits<uintptr_t>::max() - lhs)
      return false;
    out = lhs + rhs;
    return true;
  };

  const auto in_segment = [&](uintptr_t addr, size_t len,
                              ElfW(Word) req_flags) noexcept -> bool {
    for (ElfW(Half) i = 0; i < eh->e_phnum; ++i) {
      if (ph[i].p_type != PT_LOAD || (ph[i].p_flags & req_flags) != req_flags ||
          ph[i].p_memsz == 0)
        continue;
      uintptr_t start = 0;
      if (!add_checked(load_bias, static_cast<uintptr_t>(ph[i].p_vaddr), start))
        continue;
      const auto memsz = static_cast<size_t>(ph[i].p_memsz);
      if (addr >= start && addr - start <= memsz &&
          len <= memsz - (addr - start))
        return true;
    }
    return false;
  };

  const ElfW(Dyn) *dyn = nullptr;
  size_t dyn_count = 0;
  for (ElfW(Half) i = 0; i < eh->e_phnum; ++i) {
    if (ph[i].p_type == PT_DYNAMIC) {
      uintptr_t dyn_addr = 0;
      if (!add_checked(load_bias, static_cast<uintptr_t>(ph[i].p_vaddr),
                       dyn_addr))
        return nullptr;
      const auto filesz = static_cast<size_t>(ph[i].p_filesz);
      if (filesz < sizeof(ElfW(Dyn)) || !in_segment(dyn_addr, filesz, PF_R))
        return nullptr;
      dyn = reinterpret_cast<const ElfW(Dyn) *>(dyn_addr);
      dyn_count = filesz / sizeof(ElfW(Dyn));
      break;
    }
  }
  if (dyn == nullptr)
    return nullptr;

  const auto resolve_ptr = [&](ElfW(Addr) val) noexcept -> uintptr_t {
    const auto raw = static_cast<uintptr_t>(val);
    if (raw == 0)
      return 0;
    uintptr_t cand = 0;
    if (add_checked(load_bias, raw, cand) && in_segment(cand, 1, PF_R))
      return cand;
    if (in_segment(raw, 1, PF_R))
      return raw;
    return 0;
  };
  uintptr_t symtab_addr = 0;
  uintptr_t strtab_addr = 0;
  uintptr_t gnu_hash_addr = 0;
  uintptr_t sysv_hash_addr = 0;
  size_t strsz = 0;
  size_t syment = sizeof(ElfW(Sym));
  for (size_t i = 0; i < dyn_count && dyn[i].d_tag != DT_NULL; ++i) {
    switch (dyn[i].d_tag) {
    case DT_SYMTAB:
      symtab_addr = resolve_ptr(dyn[i].d_un.d_ptr);
      break;
    case DT_STRTAB:
      strtab_addr = resolve_ptr(dyn[i].d_un.d_ptr);
      break;
    case DT_STRSZ:
      strsz = static_cast<size_t>(dyn[i].d_un.d_val);
      break;
    case DT_SYMENT:
      syment = static_cast<size_t>(dyn[i].d_un.d_val);
      break;
    case DT_GNU_HASH:
      gnu_hash_addr = resolve_ptr(dyn[i].d_un.d_ptr);
      break;
    case DT_HASH:
      sysv_hash_addr = resolve_ptr(dyn[i].d_un.d_ptr);
      break;
    default:
      break;
    }
  }
  if (symtab_addr == 0 || strtab_addr == 0 || strsz == 0 ||
      syment != sizeof(ElfW(Sym)) || !in_segment(strtab_addr, strsz, PF_R))
    return nullptr;

  constexpr char kTarget[] = "__loader_android_set_16kb_appcompat_mode";
  const auto *syms = reinterpret_cast<const ElfW(Sym) *>(symtab_addr);
  const auto *strs = reinterpret_cast<const char *>(strtab_addr);
  const auto check_sym = [&](uint32_t idx) noexcept -> set_16kb_appcompat_fn {
    if (static_cast<size_t>(idx) >
        std::numeric_limits<size_t>::max() / sizeof(ElfW(Sym)))
      return nullptr;
    uintptr_t sym_entry = 0;
    if (!add_checked(symtab_addr, static_cast<size_t>(idx) * sizeof(ElfW(Sym)),
                     sym_entry) ||
        !in_segment(sym_entry, sizeof(ElfW(Sym)), PF_R))
      return nullptr;
    const ElfW(Sym) &s = syms[idx];
    if (s.st_shndx == SHN_UNDEF || s.st_value == 0 || s.st_name >= strsz)
      return nullptr;
#if defined(__LP64__)
    const unsigned type = ELF64_ST_TYPE(s.st_info);
#else
    const unsigned type = ELF32_ST_TYPE(s.st_info);
#endif
    if (type != STT_FUNC)
      return nullptr;
    if (strsz - s.st_name < sizeof(kTarget) ||
        std::memcmp(strs + s.st_name, kTarget, sizeof(kTarget)) != 0)
      return nullptr;
    uintptr_t fn_addr = 0;
    if (!add_checked(load_bias, static_cast<uintptr_t>(s.st_value), fn_addr))
      return nullptr;
    const uintptr_t code_addr = fn_addr & ~uintptr_t{1};
    if (!in_segment(code_addr, sizeof(uint16_t), PF_X))
      return nullptr;
    return reinterpret_cast<set_16kb_appcompat_fn>(fn_addr);
  };

  if (gnu_hash_addr != 0 && in_segment(gnu_hash_addr, 16, PF_R)) {
    const auto *gh = reinterpret_cast<const uint32_t *>(gnu_hash_addr);
    const uint32_t nbuckets = gh[0];
    const uint32_t symoffset = gh[1];
    const uint32_t bloom_size = gh[2];
    if (nbuckets > 0 &&
        static_cast<size_t>(bloom_size) <=
            std::numeric_limits<size_t>::max() / sizeof(ElfW(Addr)) &&
        static_cast<size_t>(nbuckets) <=
            std::numeric_limits<size_t>::max() / sizeof(uint32_t)) {
      const size_t bloom_bytes =
          static_cast<size_t>(bloom_size) * sizeof(ElfW(Addr));
      const size_t bucket_bytes =
          static_cast<size_t>(nbuckets) * sizeof(uint32_t);
      uintptr_t buckets_addr = 0;
      uintptr_t chains_addr = 0;
      if (add_checked(gnu_hash_addr, 16, buckets_addr) &&
          add_checked(buckets_addr, bloom_bytes, buckets_addr) &&
          add_checked(buckets_addr, bucket_bytes, chains_addr) &&
          in_segment(buckets_addr, bucket_bytes, PF_R)) {
        uint32_t h = 5381U;
        for (size_t i = 0; i < sizeof(kTarget) - 1; ++i)
          h = ((h << 5U) + h) + static_cast<unsigned char>(kTarget[i]);
        const auto *buckets = reinterpret_cast<const uint32_t *>(buckets_addr);
        uint32_t idx = buckets[h % nbuckets];
        for (uint32_t steps = 0; idx != 0 && idx >= symoffset && steps < 4096U;
             ++steps) {
          const uint32_t rel = idx - symoffset;
          if (static_cast<size_t>(rel) >
              std::numeric_limits<size_t>::max() / sizeof(uint32_t))
            break;
          uintptr_t chain_entry = 0;
          if (!add_checked(chains_addr,
                           static_cast<size_t>(rel) * sizeof(uint32_t),
                           chain_entry) ||
              !in_segment(chain_entry, sizeof(uint32_t), PF_R))
            break;
          const uint32_t chain_val =
              *reinterpret_cast<const uint32_t *>(chain_entry);
          if ((chain_val | 1U) == (h | 1U)) {
            if (auto fn = check_sym(idx))
              return fn;
          }
          if ((chain_val & 1U) != 0 ||
              idx == std::numeric_limits<uint32_t>::max())
            break;
          ++idx;
        }
      }
    }
  }

  if (sysv_hash_addr != 0 && in_segment(sysv_hash_addr, 8, PF_R)) {
    const auto *sh = reinterpret_cast<const uint32_t *>(sysv_hash_addr);
    const uint32_t nchain = sh[1];
    for (uint32_t idx = 1; idx < nchain && idx < 4096U; ++idx) {
      if (auto fn = check_sym(idx))
        return fn;
    }
  }
  return nullptr;
}

bool fd_has_subpage_load_align(int fd, size_t page) noexcept {
  if (fd < 0 || page <= 4096U)
    return false;
  ElfW(Ehdr) eh{};
  if (TEMP_FAILURE_RETRY(pread64(fd, &eh, sizeof(eh), 0)) !=
      static_cast<ssize_t>(sizeof(eh)))
    return false;
  if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
      eh.e_ident[EI_CLASS] != (sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32) ||
      eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_type != ET_DYN ||
      eh.e_phentsize != sizeof(ElfW(Phdr)) || eh.e_phnum == 0 ||
      eh.e_phnum > 128)
    return false;
  ElfW(Phdr) phdrs[128];
  const size_t ph_bytes = static_cast<size_t>(eh.e_phnum) * sizeof(ElfW(Phdr));
  if (static_cast<uint64_t>(eh.e_phoff) >
          static_cast<uint64_t>(std::numeric_limits<off64_t>::max()) ||
      TEMP_FAILURE_RETRY(
          pread64(fd, phdrs, ph_bytes, static_cast<off64_t>(eh.e_phoff))) !=
          static_cast<ssize_t>(ph_bytes))
    return false;
  for (ElfW(Half) i = 0; i < eh.e_phnum; ++i) {
    if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_align < page)
      return true;
  }
  return false;
}

void *load_companion_library(const std::string &path, int fd) {
  android_dlextinfo extension{};
  extension.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  extension.library_fd = fd;
  const long sys_page = sysconf(_SC_PAGESIZE);
  const size_t page = sys_page > 0 ? static_cast<size_t>(sys_page) : 4096U;
  set_16kb_appcompat_fn set_appcompat = nullptr;
  if (page > 4096U && fd_has_subpage_load_align(fd, page))
    set_appcompat = resolve_linker_16kb_appcompat();
  if (set_appcompat != nullptr)
    set_appcompat(true);
  dlerror();
  void *handle = android_dlopen_ext(path.c_str(), RTLD_NOW, &extension);
  const char *err = handle == nullptr ? dlerror() : nullptr;
  if (set_appcompat != nullptr) {
    if (handle == nullptr)
      set_appcompat(false);
  } else if (handle == nullptr && page > 4096U && err != nullptr &&
             std::strstr(err, "program alignment") != nullptr) {
    if (auto retry_appcompat = resolve_linker_16kb_appcompat()) {
      (void)lseek(fd, 0, SEEK_SET);
      dlerror();
      retry_appcompat(true);
      handle = android_dlopen_ext(path.c_str(), RTLD_NOW, &extension);
      err = handle == nullptr ? dlerror() : nullptr;
      if (handle == nullptr)
        retry_appcompat(false);
    }
  }
  if (handle == nullptr)
    DLOGE("companion dlopen failed for '%s': %s", path.c_str(),
          err != nullptr ? err : "unknown");
  close(fd);
  return handle;
}

[[noreturn]] void companion_main(const std::string &lib_path, int ctrl,
                                 int library) {
  if (!close_companion_descriptors(ctrl, library))
    _exit(1);
  void *h = load_companion_library(lib_path, library);
  auto fn = h ? reinterpret_cast<companion_entry_fn>(
                    dlsym(h, "zygisk_companion_entry"))
              : nullptr;
  uint8_t ready = fn != nullptr ? 1 : 0;
  if (write(ctrl, &ready, 1) != 1)
    _exit(0);
  for (;;) {
    int client = recv_fd(ctrl);
    if (client < 0)
      _exit(0); // daemon gone
    if (fn == nullptr) {
      close(client);
      continue;
    }
    auto *job = new CompanionJob{fn, client};
    pthread_t t;
    if (pthread_create(&t, nullptr, companion_thread, job) == 0)
      pthread_detach(t);
    else {
      close(client);
      delete job;
    }
  }
}

struct Companion {
  pid_t pid = -1;
  int ctrl = -1;
  bool has_entry = false;
  bool starting = false;
  std::chrono::steady_clock::time_point ready_deadline;
};
std::vector<Companion> g_companions; // indexed like g_modules, spawned lazily
std::vector<pid_t> g_terminating_companions;
constexpr int kCompanionReadyMs = 5000; // bound on a companion's startup
bool g_hyos_catalog_frozen = false;
bool g_hyos_bridge_admitted = false;

void reset_companion(Companion &companion, bool terminate) {
  if (companion.ctrl >= 0)
    close(companion.ctrl);
  if (companion.pid > 0) {
    pid_t result;
    do {
      result = waitpid(companion.pid, nullptr, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0) {
      if (terminate)
        (void)kill(companion.pid, SIGKILL);
      g_terminating_companions.push_back(companion.pid);
    }
  }
  companion = {};
}

void retire_companions_for_library(const std::string &path) {
  const size_t limit = std::min(g_modules.size(), g_companions.size());
  for (size_t index = 0; index < limit; ++index) {
    if (g_modules[index].lib_path != path || g_companions[index].pid <= 0)
      continue;
    DLOGI("retiring stale companion for '%s' pid=%d after image update",
          g_modules[index].name.c_str(), g_companions[index].pid);
    reset_companion(g_companions[index], true);
  }
}

bool refresh_companion(uint32_t index) {
  Companion &companion = g_companions[index];
  if (companion.pid <= 0)
    return false;
  pid_t result;
  do {
    result = waitpid(companion.pid, nullptr, WNOHANG);
  } while (result < 0 && errno == EINTR);
  if (result == companion.pid || (result < 0 && errno == ECHILD)) {
    reset_companion(companion, false);
    return false;
  }
  pollfd descriptor{companion.ctrl, POLLIN, 0};
  const int ready = poll(&descriptor, 1, 0);
  if (ready == 1 && (descriptor.revents & POLLIN) != 0 && companion.starting) {
    uint8_t value = 0;
    const ssize_t received =
        recv(companion.ctrl, &value, sizeof(value), MSG_DONTWAIT);
    if (received == sizeof(value)) {
      companion.starting = false;
      companion.has_entry = value == 1;
      DLOGI("companion for '%s' pid=%d entry=%d", g_modules[index].name.c_str(),
            companion.pid, companion.has_entry);
    }
  }
  if ((ready == 1 &&
       (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) ||
      (companion.starting &&
       std::chrono::steady_clock::now() >= companion.ready_deadline)) {
    DLOGE("companion for '%s' pid=%d failed", g_modules[index].name.c_str(),
          companion.pid);
    reset_companion(companion, true);
    return false;
  }
  return companion.pid > 0 && (companion.starting || companion.has_entry);
}

bool start_companion(uint32_t index) {
  if (!g_catalog.publish())
    return false;
  const int library = copy_file_to_memfd(g_modules[index].lib_path);
  if (library < 0)
    return false;
  Companion &companion = g_companions[index];
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    close(library);
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(sockets[0]);
    close(sockets[1]);
    close(library);
    return false;
  }
  if (pid == 0) {
    close(sockets[0]);
    companion_main(g_modules[index].lib_path, sockets[1], library);
  }
  close(library);
  close(sockets[1]);
  companion.pid = pid;
  companion.ctrl = sockets[0];
  companion.has_entry = false;
  companion.starting = true;
  companion.ready_deadline = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(kCompanionReadyMs);
  return true;
}

bool ensure_companion(uint32_t idx) {
  if (idx >= g_modules.size())
    return false;
  if (g_companions.size() != g_modules.size())
    g_companions.resize(g_modules.size());
  if (refresh_companion(idx))
    return true;
  if (g_companions[idx].pid > 0)
    return false;
  return start_companion(idx);
}

void send_companion_connection(int client, uint32_t idx) {
  const bool ready = ensure_companion(idx);
  if (!ready) {
    send_fd(client, -1);
    return;
  }
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    send_fd(client, -1);
    return;
  }
  bool delivered = send_fd_nonblocking(g_companions[idx].ctrl, sockets[1]);
  if (!delivered) {
    reset_companion(g_companions[idx], true);
    delivered = start_companion(idx) &&
                send_fd_nonblocking(g_companions[idx].ctrl, sockets[1]);
  }
  if (!delivered) {
    close(sockets[0]);
    close(sockets[1]);
    send_fd(client, -1);
    return;
  }
  close(sockets[1]);
  send_fd(client, sockets[0]);
  close(sockets[0]);
}

struct ZygiskNextCompanionModule {
  int target_api_version;
  void (*onCompanionLoaded)();
  void (*onModuleConnected)(int fd);
};

struct NativeCompanionJob {
  void (*fn)(int);
  int client;
};

void *native_companion_thread(void *p) {
  auto *job = static_cast<NativeCompanionJob *>(p);
  job->fn(job->client);
  delete job;
  return nullptr;
}

[[noreturn]] void native_companion_main(const std::string &lib_path, int ctrl,
                                        int library) {
  if (!close_companion_descriptors(ctrl, library))
    _exit(1);

  void *h = load_companion_library(lib_path, library);
  auto *mod = h ? reinterpret_cast<ZygiskNextCompanionModule *>(
                      dlsym(h, "zn_companion_module"))
                : nullptr;
  bool valid = mod != nullptr && (mod->target_api_version == kZnApiVersion3 ||
                                  mod->target_api_version == kZnApiVersion4);
  if (valid && mod->onCompanionLoaded != nullptr)
    mod->onCompanionLoaded();

  uint8_t ready = valid && mod->onModuleConnected != nullptr ? 1 : 0;
  if (write(ctrl, &ready, 1) != 1)
    _exit(0);
  for (;;) {
    int client = recv_fd(ctrl);
    if (client < 0)
      _exit(0);
    if (!ready) {
      close(client);
      continue;
    }
    auto *job = new NativeCompanionJob{mod->onModuleConnected, client};
    pthread_t t;
    if (pthread_create(&t, nullptr, native_companion_thread, job) == 0)
      pthread_detach(t);
    else {
      close(client);
      delete job;
    }
  }
}

std::vector<Companion> g_native_companions;

bool native_module_targets_hyos(uint32_t index) {
  if (index >= g_native_modules.size())
    return false;
  const NativeModule &module = g_native_modules[index];
  return (module.target_type == YZ_NATIVE_TARGET_PATH &&
          module.target == "/system_ext/bin/hyos_spawner") ||
         (module.target_type == YZ_NATIVE_TARGET_NAME &&
          module.target == "hyos_spawner");
}

void reset_native_companion(Companion &companion, bool terminate) {
  if (companion.ctrl >= 0)
    close(companion.ctrl);
  if (companion.pid > 0) {
    pid_t result;
    do {
      result = waitpid(companion.pid, nullptr, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0) {
      if (terminate)
        (void)kill(companion.pid, SIGKILL);
      g_terminating_companions.push_back(companion.pid);
    }
  }
  companion = {};
}

bool start_native_companion(uint32_t index);

bool restart_native_companion_after_failure(uint32_t index) {
  if (native_module_targets_hyos(index) && !g_hyos_bridge_admitted)
    return false;
  return start_native_companion(index);
}

bool refresh_native_companion(uint32_t index) {
  Companion &companion = g_native_companions[index];
  if (companion.pid <= 0)
    return false;

  pid_t result;
  do {
    result = waitpid(companion.pid, nullptr, WNOHANG);
  } while (result < 0 && errno == EINTR);
  if (result == companion.pid || (result < 0 && errno == ECHILD)) {
    reset_native_companion(companion, false);
    return false;
  }
  pollfd descriptor{companion.ctrl, POLLIN, 0};
  const int ready = poll(&descriptor, 1, 0);
  if (!companion.starting) {
    if (ready == 1 &&
        (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      reset_native_companion(companion, true);
      return false;
    }
    return companion.has_entry;
  }

  if (ready == 1 && (descriptor.revents & POLLIN) != 0) {
    uint8_t value = 0;
    const ssize_t received =
        recv(companion.ctrl, &value, sizeof(value), MSG_DONTWAIT);
    if (received == sizeof(value)) {
      companion.starting = false;
      companion.has_entry = value == 1;
      DLOGI("native companion for '%s' pid=%d entry=%d",
            g_native_modules[index].module_id.c_str(), companion.pid,
            companion.has_entry);
    }
  }
  if ((ready == 1 &&
       (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) ||
      std::chrono::steady_clock::now() >= companion.ready_deadline) {
    DLOGE("native companion for '%s' pid=%d failed during async startup",
          g_native_modules[index].module_id.c_str(), companion.pid);
    reset_native_companion(companion, true);
  }
  return companion.pid > 0 && !companion.starting && companion.has_entry;
}

bool start_native_companion(uint32_t index) {
  if (!g_catalog.publish())
    return false;
  const int library = copy_file_to_memfd(g_native_modules[index].lib_path);
  if (library < 0)
    return false;
  Companion &companion = g_native_companions[index];
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    close(library);
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(sockets[0]);
    close(sockets[1]);
    close(library);
    return false;
  }
  if (pid == 0) {
    close(sockets[0]);
    native_companion_main(g_native_modules[index].lib_path, sockets[1],
                          library);
  }
  close(library);
  close(sockets[1]);
  companion.pid = pid;
  companion.ctrl = sockets[0];
  companion.has_entry = false;
  companion.starting = true;
  companion.ready_deadline = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(kCompanionReadyMs);
  return true;
}

bool ensure_native_companion(uint32_t idx) {
  if (idx >= g_native_modules.size() || !g_native_modules[idx].has_companion)
    return false;
  if (g_native_companions.size() != g_native_modules.size())
    g_native_companions.resize(g_native_modules.size());
  if (refresh_native_companion(idx))
    return true;
  if (g_native_companions[idx].pid > 0)
    return g_native_companions[idx].starting;
  return start_native_companion(idx);
}

void prewarm_hyos_native_companions() {
  bool found_hyos_target = false;
  for (uint32_t index = 0; index < g_native_modules.size(); ++index) {
    found_hyos_target |= native_module_targets_hyos(index);
  }
  if (!found_hyos_target)
    return;
  g_hyos_catalog_frozen = true;
  if (g_native_companions.size() != g_native_modules.size())
    g_native_companions.resize(g_native_modules.size());
  for (uint32_t index = 0; index < g_native_modules.size(); ++index) {
    if (native_module_targets_hyos(index) &&
        g_native_modules[index].has_companion)
      (void)ensure_native_companion(index);
  }
}

bool hyos_companion_prewarm_ready() {
  for (uint32_t index = 0; index < g_native_modules.size(); ++index) {
    if (!native_module_targets_hyos(index) ||
        !g_native_modules[index].has_companion)
      continue;
    if (index >= g_native_companions.size())
      return false;
    (void)refresh_native_companion(index);
    const Companion &companion = g_native_companions[index];
    if (companion.starting || companion.pid <= 0 || !companion.has_entry)
      return false;
  }
  return true;
}

bool send_native_companion_connection(int client, uint32_t idx,
                                      bool nonblocking = false) {
  const auto send_result = [client, nonblocking](int fd) {
    return nonblocking ? send_fd_nonblocking(client, fd) : send_fd(client, fd);
  };
  const bool ready = ensure_native_companion(idx);
  if (!ready) {
    return send_result(-1);
  }
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    return send_result(-1);
  }
  bool delivered =
      nonblocking
          ? send_fd_nonblocking(g_native_companions[idx].ctrl, sockets[1])
          : send_fd(g_native_companions[idx].ctrl, sockets[1]);
  if (!delivered) {
    reset_native_companion(g_native_companions[idx], true);
    delivered =
        restart_native_companion_after_failure(idx) &&
        (nonblocking
             ? send_fd_nonblocking(g_native_companions[idx].ctrl, sockets[1])
             : send_fd(g_native_companions[idx].ctrl, sockets[1]));
  }
  if (!delivered) {
    close(sockets[0]);
    close(sockets[1]);
    return send_result(-1);
  }
  close(sockets[1]);
  const bool sent = send_result(sockets[0]);
  close(sockets[0]);
  return sent;
}

uint32_t query_flags(uint32_t uid) {
  uint32_t flags = 0;
  if (ksud::uid_granted_root(uid))
    flags |= 1u << 0;
  if (ksud::uid_should_umount(uid))
    flags |= 1u << 1;
  return flags;
}

yz_config g_yz_config = yukizygisk::config::defaults;
#if defined(__LP64__)
constexpr uint8_t kRuntimeAbi = YZ_RUNTIME_ABI_64;
#else
constexpr uint8_t kRuntimeAbi = YZ_RUNTIME_ABI_32;
#endif
struct ReportedZygoteGeneration {
  uint32_t generation = 0;
  uint64_t success_mask_low64 = 0;
  uint64_t last_seq = 0;
};

bool g_debug_child_log = false;
bool g_endpoint_registered = false;
std::array<ReportedZygoteGeneration, YZ_ZYGOTE_VARIANT_MAX>
    g_reported_zygote_slots{};
uint64_t g_reported_zygote_seq = 0;
uint64_t g_reported_catalog_cookie = 0;
yz_child_snapshot_publish_cmd g_last_published_snapshot{};
bool g_snapshot_published = false;

void maybe_publish_child_snapshot(bool force = false) {
  if (!g_endpoint_registered)
    return;
  yz_child_snapshot_publish_cmd cmd{};
  cmd.abi = kRuntimeAbi;
  cmd.flags = YZ_SNAP_PUB_F_VALID;
  if (g_debug_child_log)
    cmd.flags |= YZ_SNAP_PUB_F_DEBUG_CHILD_LOG;
  memcpy(&cmd.yz_config_raw, &g_yz_config, sizeof(g_yz_config));
  const uint64_t cookie = g_catalog.frozen() ? current_catalog_cookie() : 0;
  if (cookie != g_reported_catalog_cookie) {
    g_reported_catalog_cookie = cookie;
    for (auto &slot : g_reported_zygote_slots)
      slot.success_mask_low64 = 0;
  }
  if (cookie != 0) {
    cmd.catalog_cookie = cookie;
    cmd.total_modules =
        static_cast<uint32_t>(std::min<size_t>(g_modules.size(), 1024));
    const size_t mask_limit = std::min<size_t>(g_modules.size(), 64);
    for (size_t i = 0; i < mask_limit; ++i) {
      if (g_crash_monitor.suspended(g_modules[i].name))
        cmd.suspended_mask_low64 |= (uint64_t{1} << i);
    }
  }
  size_t out_idx = 0;
  for (const auto &slot : g_reported_zygote_slots) {
    if (slot.generation == 0 || out_idx >= YZ_ZYGOTE_VARIANT_MAX)
      continue;
    cmd.reported_zygote_generations[out_idx] = slot.generation;
    cmd.reported_success_masks_low64[out_idx] = slot.success_mask_low64;
    ++out_idx;
  }
  cmd.manager_appid = YZ_SNAPSHOT_MANAGER_NONE;

  if (!force && g_snapshot_published &&
      memcmp(&cmd, &g_last_published_snapshot, sizeof(cmd)) == 0)
    return;
  if (ksud::ksuctl(KSU_IOCTL_YZ_PUBLISH_SNAPSHOT, &cmd) == 0) {
    g_last_published_snapshot = cmd;
    g_snapshot_published = true;
  }
}

ReportedZygoteGeneration &ensure_reported_zygote_slot(uint32_t generation) {
  const uint64_t cookie = g_catalog.frozen() ? current_catalog_cookie() : 0;
  if (cookie != g_reported_catalog_cookie) {
    g_reported_catalog_cookie = cookie;
    for (auto &slot : g_reported_zygote_slots)
      slot.success_mask_low64 = 0;
  }
  ReportedZygoteGeneration *empty_or_oldest = g_reported_zygote_slots.data();
  for (auto &slot : g_reported_zygote_slots) {
    if (slot.generation == generation) {
      slot.last_seq = ++g_reported_zygote_seq;
      return slot;
    }
    if (empty_or_oldest->generation != 0 &&
        (slot.generation == 0 || slot.last_seq < empty_or_oldest->last_seq))
      empty_or_oldest = &slot;
  }
  empty_or_oldest->generation = generation;
  empty_or_oldest->success_mask_low64 = 0;
  empty_or_oldest->last_seq = ++g_reported_zygote_seq;
  return *empty_or_oldest;
}

bool evict_reported_zygote_generation(uint32_t generation) {
  if (generation == 0)
    return false;
  bool evicted = false;
  for (auto &slot : g_reported_zygote_slots) {
    if (slot.generation == generation) {
      slot = {};
      evicted = true;
    }
  }
  return evicted;
}

void note_reported_zygote_module(uint32_t generation, const char *module_id,
                                 uint8_t state) {
  if (generation == 0 || module_id == nullptr ||
      state != YZ_RUNTIME_STATE_INJECTED)
    return;
  ReportedZygoteGeneration &slot = ensure_reported_zygote_slot(generation);
  const size_t limit = std::min<size_t>(g_modules.size(), 64);
  for (size_t i = 0; i < limit; ++i) {
    if (g_modules[i].name == module_id) {
      slot.success_mask_low64 |= (uint64_t{1} << i);
      break;
    }
  }
}

void read_yzconfig() {
  yz_config cfg = yukizygisk::config::defaults;
  json::Value root;
  const bool config_read =
      yukizygisk::settings::read(ksud::YUKIZYGISK_CONFIG_PATH, &root);
  if (config_read) {
    if (root.contains("yukilinker"))
      cfg.yukilinker = root.at("yukilinker").as_bool() ? 1 : 0;
    if (root.at("anonymous_memory").type == json::Type::Bool)
      cfg.memory_type = root.at("anonymous_memory").as_bool()
                            ? YZ_MEMORY_ANONYMOUS
                            : YZ_MEMORY_FILE;
    if (root.contains("denylist_mode")) {
      const auto mode = root.at("denylist_mode").as_number();
      if (mode == 0 || mode == 1 || mode == 2)
        cfg.denylist_mode = static_cast<__u8>(mode);
    }
    if (root.contains("dmesg_log"))
      cfg.dmesg_log = root.at("dmesg_log").as_bool() ? 1 : 0;
  } else {
    DLOGE("yzconfig: read failed: %s", strerror(errno));
  }
  g_yz_config = cfg;
  g_debug_child_log = config_read && root.at("debug_child_log").bool_or(false);
  g_crash_monitor.set_protection_enabled(
      config_read && root.at("crash_protection").bool_or(false));
  zygiskd::logging::set_kernel_mirror(cfg.dmesg_log != 0);
  yz_yukilinker_cmd yc{};
  yc.enabled = cfg.yukilinker;
  ksud::ksuctl(KSU_IOCTL_YZ_SET_YUKILINKER, &yc);
  DLOGI("yzconfig: yukilinker=%u anonymous_memory=%u denylist_mode=%u "
        "dmesg_log=%u",
        cfg.yukilinker, yukizygisk::config::anonymous(cfg) ? 1U : 0U,
        cfg.denylist_mode, cfg.dmesg_log);
  maybe_publish_child_snapshot();
}

int open_exit_history(yz_exit_history_fd_cmd *command) {
  return ksud::ksuctl(KSU_IOCTL_YZ_GET_EXIT_HISTORY_FD, command);
}

yukizygisk::history::Reader g_exit_history(kRuntimeAbi, g_crash_monitor,
                                           open_exit_history);

using RuntimeSnapshot = yukizygisk::history::RuntimeSnapshot;

RuntimeSnapshot query_runtime_snapshot() {
  RuntimeSnapshot snapshot;
  snapshot.records.resize(YZ_RUNTIME_RECORD_MAX);

  yz_runtime_query_cmd cmd{};
  cmd.capacity = static_cast<uint32_t>(snapshot.records.size());
  cmd.entries = static_cast<__aligned_u64>(
      reinterpret_cast<uintptr_t>(snapshot.records.data()));
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_RUNTIME, &cmd) != 0) {
    snapshot.records.clear();
    return snapshot;
  }

  if (cmd.count < snapshot.records.size())
    snapshot.records.resize(cmd.count);
  snapshot.capabilities = cmd.capabilities;
  return snapshot;
}

struct CleanMountNsEntry {
  uint32_t generation = 0;
  bool ready = false;
};

std::vector<CleanMountNsEntry> g_clean_ns_entries;

bool kernel_umount_enabled() {
  ksu_get_feature_cmd cmd{};
  cmd.feature_id = KSU_FEATURE_KERNEL_UMOUNT;
  if (ksud::ksuctl(KSU_IOCTL_GET_FEATURE, &cmd) != 0)
    return false;
  return cmd.supported != 0 && cmd.value != 0;
}

std::vector<std::string> query_try_umount_targets() {
  std::string buffer(16384, '\0');
  ksu_list_try_umount_cmd cmd{};
  cmd.arg =
      static_cast<__aligned_u64>(reinterpret_cast<uintptr_t>(buffer.data()));
  cmd.buf_size = static_cast<uint32_t>(buffer.size());
  if (ksud::ksuctl(KSU_IOCTL_LIST_TRY_UMOUNT, &cmd) != 0)
    return {};
  const size_t len = strnlen(buffer.data(), buffer.size());
  return yukizygisk::mount_ns::parse_try_umount_list(
      std::string_view(buffer.data(), len));
}

pid_t find_zygote_pid_and_prune_clean_ns(uint32_t generation) {
  if (generation == 0)
    return -1;
  const RuntimeSnapshot snapshot = query_runtime_snapshot();
  g_clean_ns_entries.erase(
      std::remove_if(
          g_clean_ns_entries.begin(), g_clean_ns_entries.end(),
          [&snapshot](const CleanMountNsEntry &entry) {
            const bool alive = std::any_of(
                snapshot.records.begin(), snapshot.records.end(),
                [&entry](const auto &record) {
                  return record.kind == YZ_RUNTIME_KIND_ZYGOTE &&
                         record.abi == kRuntimeAbi &&
                         record.module_id[0] == '\0' &&
                         record.generation == entry.generation &&
                         (record.state == YZ_RUNTIME_STATE_REDIRECTED ||
                          record.state == YZ_RUNTIME_STATE_INJECTED);
                });
            if (!alive && entry.ready) {
              yz_clean_mnt_ns_cmd cmd{};
              cmd.abi = kRuntimeAbi;
              cmd.generation = entry.generation;
              cmd.fd = -1;
              cmd.reserved = 0;
              (void)ksud::ksuctl(KSU_IOCTL_YZ_SET_CLEAN_MNT_NS, &cmd);
            }
            return !alive;
          }),
      g_clean_ns_entries.end());

  for (const auto &record : snapshot.records) {
    if (record.kind == YZ_RUNTIME_KIND_ZYGOTE && record.abi == kRuntimeAbi &&
        record.module_id[0] == '\0' && record.generation == generation &&
        record.pid > 0 && record.pid <= static_cast<uint32_t>(INT32_MAX) &&
        (record.state == YZ_RUNTIME_STATE_REDIRECTED ||
         record.state == YZ_RUNTIME_STATE_INJECTED)) {
      return static_cast<pid_t>(record.pid);
    }
  }
  return -1;
}

void drop_clean_ns_entry_local(uint32_t generation) {
  g_clean_ns_entries.erase(
      std::remove_if(g_clean_ns_entries.begin(), g_clean_ns_entries.end(),
                     [generation](const CleanMountNsEntry &entry) {
                       return entry.generation == generation;
                     }),
      g_clean_ns_entries.end());
}

bool ensure_clean_mount_ns(uint32_t generation) {
  if (generation == 0)
    return false;
  for (const auto &entry : g_clean_ns_entries) {
    if (entry.generation == generation)
      return entry.ready;
  }

  const pid_t zygote_pid = find_zygote_pid_and_prune_clean_ns(generation);
  if (zygote_pid <= 0) {
    DLOGE("clean mnt_ns: no active zygote for gen=%u", generation);
    return false;
  }

  const std::vector<std::string> extra_targets = query_try_umount_targets();
  const int ns_fd =
      yukizygisk::mount_ns::build_clean_mount_ns_fd(zygote_pid, extra_targets);
  if (ns_fd < 0) {
    const int build_errno = errno;
    DLOGE("clean mnt_ns: build failed for zygote pid=%d gen=%u: %s",
          static_cast<int>(zygote_pid), generation, strerror(build_errno));
    if (build_errno != EAGAIN)
      g_clean_ns_entries.push_back({generation, false});
    return false;
  }

  yz_clean_mnt_ns_cmd cmd{};
  cmd.abi = kRuntimeAbi;
  cmd.generation = generation;
  cmd.fd = ns_fd;
  cmd.reserved = 0;
  const int ret = ksud::ksuctl(KSU_IOCTL_YZ_SET_CLEAN_MNT_NS, &cmd);
  const int saved_errno = errno;
  close(ns_fd);
  if (ret != 0) {
    DLOGE("clean mnt_ns: kernel register failed gen=%u: %s", generation,
          strerror(saved_errno));
    if (saved_errno != EAGAIN)
      g_clean_ns_entries.push_back({generation, false});
    return false;
  }

  g_clean_ns_entries.push_back({generation, true});
  DLOGI("clean mnt_ns: cached for zygote pid=%d gen=%u",
        static_cast<int>(zygote_pid), generation);
  return true;
}

void clear_clean_mount_ns(uint32_t generation) {
  if (generation == 0)
    return;
  const bool evicted_reported = evict_reported_zygote_generation(generation);
  bool was_ready = false;
  for (const auto &entry : g_clean_ns_entries) {
    if (entry.generation == generation && entry.ready) {
      was_ready = true;
      break;
    }
  }
  drop_clean_ns_entry_local(generation);
  if (was_ready) {
    yz_clean_mnt_ns_cmd cmd{};
    cmd.abi = kRuntimeAbi;
    cmd.generation = generation;
    cmd.fd = -1;
    cmd.reserved = 0;
    (void)ksud::ksuctl(KSU_IOCTL_YZ_SET_CLEAN_MNT_NS, &cmd);
    DLOGI("clean mnt_ns: cleared on zygote exit gen=%u", generation);
  }
  if (evicted_reported)
    maybe_publish_child_snapshot();
}

bool have_live_runtime_consumers() {
  const auto snapshot = query_runtime_snapshot();
  if (snapshot.capabilities == 0)
    return true;
  return std::any_of(
      snapshot.records.begin(), snapshot.records.end(), [](const auto &record) {
        return record.abi == kRuntimeAbi && record.module_id[0] == '\0' &&
               (record.flags & YZ_RUNTIME_F_EARLY_NATIVE) == 0 &&
               (record.state == YZ_RUNTIME_STATE_REDIRECTED ||
                record.state == YZ_RUNTIME_STATE_INJECTED);
      });
}

yukizygisk::crash::NativeExitContext
native_exit_context(const yz_target_exit_event &event,
                    const RuntimeSnapshot &snapshot) {
  return yukizygisk::history::native_context(event, snapshot);
}

bool report_runtime(pid_t pid, uint8_t kind, uint32_t generation,
                    const char *module_id = nullptr,
                    uint8_t module_state = YZ_RUNTIME_STATE_INJECTED) {
  if (pid <= 0 || generation == 0)
    return false;

  yz_runtime_report_cmd cmd{};
  cmd.pid = static_cast<uint32_t>(pid);
  cmd.generation = generation;
  cmd.kind = kind;
  cmd.module_state = module_state;
  if (module_id != nullptr)
    (void)snprintf(cmd.module_id, sizeof(cmd.module_id), "%s", module_id);
  return ksud::ksuctl(KSU_IOCTL_YZ_REPORT_RUNTIME, &cmd) == 0;
}

uint32_t runtime_generation(pid_t pid, uint8_t kind) {
  if (pid <= 0 ||
      (kind != YZ_RUNTIME_KIND_ZYGOTE && kind != YZ_RUNTIME_KIND_NATIVE))
    return 0;

  const RuntimeSnapshot snapshot = query_runtime_snapshot();
  uint32_t generation = 0;
  for (const auto &record : snapshot.records) {
    if (record.pid != static_cast<uint32_t>(pid) || record.kind != kind ||
        record.abi != kRuntimeAbi || record.module_id[0] != '\0' ||
        (record.state != YZ_RUNTIME_STATE_REDIRECTED &&
         record.state != YZ_RUNTIME_STATE_INJECTED))
      continue;
    generation = std::max(generation, record.generation);
  }
  return generation;
}

std::string_view process_basename_view(std::string_view path) noexcept {
  const size_t pos = path.find_last_of('/');
  return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

bool native_record_matches_module(const yz_runtime_record &record,
                                  uint8_t target_type,
                                  std::string_view target) noexcept {
  const size_t target_len = strnlen(record.target, sizeof(record.target));
  if (record.target_type == target_type &&
      std::string_view(record.target, target_len) == target)
    return true;
  const size_t proc_len = strnlen(record.process, sizeof(record.process));
  if (proc_len == 0)
    return false;
  const std::string_view proc(record.process, proc_len);
  if (target_type == YZ_NATIVE_TARGET_PATH)
    return proc == target;
  if (target_type == YZ_NATIVE_TARGET_NAME)
    return process_basename_view(proc) == target;
  return false;
}

bool native_companion_peer_allowed(int client, uint32_t index) {
  if (index >= g_native_modules.size())
    return false;
  struct ucred credentials{};
  socklen_t credentials_length = sizeof(credentials);
  if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &credentials,
                 &credentials_length) != 0 ||
      credentials.pid <= 0)
    return false;
  const NativeModule &module = g_native_modules[index];
  const RuntimeSnapshot snapshot = query_runtime_snapshot();
  for (const auto &record : snapshot.records) {
    if (record.pid != static_cast<uint32_t>(credentials.pid) ||
        record.kind != YZ_RUNTIME_KIND_NATIVE || record.abi != kRuntimeAbi ||
        record.module_id[0] != '\0' ||
        (record.state != YZ_RUNTIME_STATE_REDIRECTED &&
         record.state != YZ_RUNTIME_STATE_INJECTED))
      continue;
    if (native_record_matches_module(record, module.target_type, module.target))
      return true;
  }
  return false;
}

bool patch_text_for_pid(pid_t pid, uint64_t address, uint32_t length,
                        const uint8_t *bytes) {
  if (pid <= 0 || bytes == nullptr || length == 0 || length > YZ_PATCH_TEXT_MAX)
    return false;
  yz_patch_text_cmd command{};
  command.pid = static_cast<uint32_t>(pid);
  command.len = length;
  command.addr = address;
  memcpy(command.bytes, bytes, length);
  const bool applied = ksud::ksuctl(KSU_IOCTL_YZ_PATCH_TEXT, &command) == 0;
  return applied;
}

uint8_t patch_text_v2_for_pid(pid_t pid, uint64_t address, uint32_t length,
                              const uint8_t *expected,
                              const uint8_t *replacement) {
  if (pid <= 0 || expected == nullptr || replacement == nullptr ||
      length == 0 || length > YZ_PATCH_TEXT_MAX)
    return YZ_PATCH_V2_REJECTED;
  yz_patch_text_v2_cmd command{};
  command.pid = static_cast<uint32_t>(pid);
  command.len = length;
  command.addr = address;
  memcpy(command.expected, expected, length);
  memcpy(command.replacement, replacement, length);
  if (ksud::ksuctl(KSU_IOCTL_YZ_PATCH_TEXT_V2, &command) != 0) {
    const int error = errno;
    DLOGE("checked text patch ioctl failed pid=%d addr=0x%llx len=%u errno=%d",
          pid, static_cast<unsigned long long>(address), length, error);
    return error == ENOTTY || error == EINVAL ? YZ_PATCH_V2_REJECTED
                                              : YZ_PATCH_V2_INDETERMINATE;
  }
  if (command.result == YZ_PATCH_V2_INDETERMINATE)
    DLOGE("checked text patch indeterminate pid=%d addr=0x%llx len=%u", pid,
          static_cast<unsigned long long>(address), length);
  return static_cast<uint8_t>(command.result);
}

ssize_t receive_hyos_session_packet(int session, uint8_t *buffer,
                                    size_t capacity,
                                    struct ucred *credentials) {
  char control[CMSG_SPACE(sizeof(struct ucred))] = {};
  iovec io{buffer, capacity};
  msghdr message{};
  message.msg_iov = &io;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  ssize_t size;
  do {
    size = recvmsg(session, &message, 0);
  } while (size < 0 && errno == EINTR);
  if (size <= 0 || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0)
    return -1;
  for (cmsghdr *header = CMSG_FIRSTHDR(&message); header != nullptr;
       header = CMSG_NXTHDR(&message, header)) {
    if (header->cmsg_level != SOL_SOCKET ||
        header->cmsg_type != SCM_CREDENTIALS ||
        header->cmsg_len < CMSG_LEN(sizeof(*credentials)))
      continue;
    memcpy(credentials, CMSG_DATA(header), sizeof(*credentials));
    return size;
  }
  return -1;
}

struct HyosControlSessionContext {
  int session;
  pid_t parent_pid;
  uint32_t parent_generation;
  pid_t child_pid = -1;
  uint64_t parent_epoch = 0;
};

std::vector<HyosControlSessionContext> g_hyos_sessions;

void cancel_unbound_hyos_sessions(const yz_target_exit_event &event,
                                  uint64_t epoch = 0) {
  for (size_t index = g_hyos_sessions.size(); index > 0; --index) {
    const auto &context = g_hyos_sessions[index - 1];
    if (context.child_pid > 0 ||
        static_cast<uint32_t>(context.parent_pid) != event.event.pid ||
        context.parent_generation != event.generation ||
        context.parent_epoch != epoch)
      continue;
    close(context.session);
    g_hyos_sessions.erase(g_hyos_sessions.begin() +
                          static_cast<ptrdiff_t>(index - 1));
    DLOGI("HyperOS unbound session cancelled: parent=%u generation=%u",
          event.event.pid, event.generation);
  }
}

pid_t process_parent_pid(pid_t pid) {
  char path[64];
  const int length =
      snprintf(path, sizeof(path), "/proc/%d/status", static_cast<int>(pid));
  if (length <= 0 || length >= static_cast<int>(sizeof(path)))
    return -1;
  FILE *file = fopen(path, "r");
  if (file == nullptr)
    return -1;
  char line[128];
  pid_t parent = -1;
  while (fgets(line, sizeof(line), file) != nullptr) {
    if (strncmp(line, "PPid:", 5) != 0)
      continue;
    char *end = nullptr;
    errno = 0;
    const long value = strtol(line + 5, &end, 10);
    if (errno == 0 && end != line + 5 && value > 0 && value <= INT_MAX)
      parent = static_cast<pid_t>(value);
    break;
  }
  (void)fclose(file);
  return parent;
}

bool bind_hyos_session_child(HyosControlSessionContext &context,
                             pid_t sender_pid) {
  if (context.child_pid > 0)
    return context.child_pid == sender_pid;
  if (runtime_generation(context.parent_pid, YZ_RUNTIME_KIND_NATIVE) !=
          context.parent_generation ||
      process_parent_pid(sender_pid) != context.parent_pid)
    return false;
  context.child_pid = sender_pid;
  return true;
}

struct QuiescePeersJob {
  pid_t peer_pid;
  int hold_fd;
  std::vector<int32_t> tids;
  zygiskd::QuiesceWorkerLease lease;
};

zygiskd::QuiesceWorkerGate g_quiesce_worker_gate{};

bool task_belongs_to_tgid(pid_t pid, int32_t tid) {
  if (pid <= 0 || tid <= 0)
    return false;
  char path[64];
  const int n = snprintf(path, sizeof(path), "/proc/%d/task/%d",
                         static_cast<int>(pid), static_cast<int>(tid));
  if (n <= 0 || n >= static_cast<int>(sizeof(path)))
    return false;
  struct stat st{};
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool read_ptraced_frame(pid_t tid, zygiskd::QuiescedPeerFrame &out) {
  out = {};
  out.tid = tid;
#if defined(__aarch64__)
  struct user_pt_regs regs{};
  struct iovec iov{&regs, sizeof(regs)};
  if (ptrace(PTRACE_GETREGSET, tid, reinterpret_cast<void *>(NT_PRSTATUS),
             &iov) != 0 ||
      iov.iov_len < sizeof(regs))
    return false;
  out.pc = regs.pc;
  out.sp = regs.sp;
  out.lr = regs.regs[30];
  out.arch_flags = regs.pstate;
  return true;
#elif defined(__arm__)
  struct pt_regs regs{};
  struct iovec iov{&regs, sizeof(regs)};
  if (ptrace(PTRACE_GETREGSET, tid, reinterpret_cast<void *>(NT_PRSTATUS),
             &iov) != 0 ||
      iov.iov_len < sizeof(regs))
    return false;
  out.pc = static_cast<uint64_t>(regs.ARM_pc & ~1UL);
  out.sp = static_cast<uint64_t>(regs.ARM_sp);
  out.lr = static_cast<uint64_t>(regs.ARM_lr & ~1UL);
  out.arch_flags = static_cast<uint64_t>(regs.ARM_cpsr);
  return true;
#else
  (void)tid;
  return false;
#endif
}

bool send_all_nosignal(int fd, const void *buf, size_t len) {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (len > 0) {
    const ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    p += static_cast<size_t>(n);
    len -= static_cast<size_t>(n);
  }
  return true;
}

void *quiesce_peers_worker(void *raw) {
  auto *job = static_cast<QuiescePeersJob *>(raw);
  const int hold_fd = job->hold_fd;
  const pid_t peer_pid = job->peer_pid;
  const timeval snd_tv{0, 500000};
  (void)setsockopt(hold_fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

  auto fail_and_exit = [&]() -> void * {
    const uint8_t ok = 0;
    (void)send_all_nosignal(hold_fd, &ok, 1);
    close(hold_fd);
    delete job;
    return nullptr;
  };

  if (peer_pid <= 0 || peer_pid == getpid() || job->tids.empty() ||
      job->tids.size() > zygiskd::kQuiescePeersMax)
    return fail_and_exit();
  for (size_t i = 0; i < job->tids.size(); ++i) {
    if (job->tids[i] <= 0)
      return fail_and_exit();
    for (size_t j = i + 1; j < job->tids.size(); ++j) {
      if (job->tids[i] == job->tids[j])
        return fail_and_exit();
    }
  }

  struct AttachedPeer {
    int32_t tid;
    int saved_sig;
  };
  std::vector<AttachedPeer> attached;
  attached.reserve(job->tids.size());
  std::vector<zygiskd::QuiescedPeerFrame> frames(job->tids.size());
  auto detach_all = [&]() {
    for (auto it = attached.rbegin(); it != attached.rend(); ++it) {
      (void)ptrace(
          PTRACE_DETACH, it->tid, nullptr,
          reinterpret_cast<void *>(static_cast<uintptr_t>(it->saved_sig)));
    }
    attached.clear();
  };

  bool ok = true;
  for (size_t i = 0; i < job->tids.size(); ++i) {
    const int32_t tid = job->tids[i];
    if (!task_belongs_to_tgid(peer_pid, tid)) {
      frames[i] = {tid, zygiskd::kQuiescedPeerFlagExited, 0, 0, 0, 0};
      continue;
    }
    if (ptrace(PTRACE_SEIZE, tid, nullptr, nullptr) != 0) {
      if (errno == ESRCH && !task_belongs_to_tgid(peer_pid, tid)) {
        frames[i] = {tid, zygiskd::kQuiescedPeerFlagExited, 0, 0, 0, 0};
        continue;
      }
      DLOGE("quiesce_peers: PTRACE_SEIZE failed pid=%d tid=%d errno=%d",
            peer_pid, tid, errno);
      ok = false;
      break;
    }
    if (!task_belongs_to_tgid(peer_pid, tid)) {
      (void)ptrace(PTRACE_DETACH, tid, nullptr, nullptr);
      frames[i] = {tid, zygiskd::kQuiescedPeerFlagExited, 0, 0, 0, 0};
      continue;
    }
    attached.push_back({tid, 0});
    if (ptrace(PTRACE_INTERRUPT, tid, nullptr, nullptr) != 0) {
      if (errno == ESRCH && !task_belongs_to_tgid(peer_pid, tid)) {
        attached.pop_back();
        frames[i] = {tid, zygiskd::kQuiescedPeerFlagExited, 0, 0, 0, 0};
        continue;
      }
      DLOGE("quiesce_peers: PTRACE_INTERRUPT failed pid=%d tid=%d errno=%d",
            peer_pid, tid, errno);
      ok = false;
      break;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    bool settled = false;
    while (!settled) {
      int status = 0;
      const pid_t r = wait4(tid, &status, __WALL | WNOHANG, nullptr);
      if (r == tid) {
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
          attached.pop_back();
          frames[i] = {tid, zygiskd::kQuiescedPeerFlagExited, 0, 0, 0, 0};
          settled = true;
          break;
        }
        if (WIFSTOPPED(status)) {
          if ((status >> 16) != PTRACE_EVENT_STOP)
            attached.back().saved_sig = WSTOPSIG(status);
          if (!read_ptraced_frame(tid, frames[i])) {
            DLOGE("quiesce_peers: GETREGSET failed pid=%d tid=%d errno=%d",
                  peer_pid, tid, errno);
            ok = false;
          }
          settled = true;
          break;
        }
      } else if (r < 0 && errno != EINTR) {
        DLOGE("quiesce_peers: wait4 failed pid=%d tid=%d errno=%d", peer_pid,
              tid, errno);
        ok = false;
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        DLOGE("quiesce_peers: wait4 timeout pid=%d tid=%d", peer_pid, tid);
        ok = false;
        break;
      }
      const timespec nap{0, 200000};
      nanosleep(&nap, nullptr);
    }
    if (!ok)
      break;
  }

  if (!ok) {
    detach_all();
    return fail_and_exit();
  }

  const uint8_t ok_byte = 1;
  if (!send_all_nosignal(hold_fd, &ok_byte, 1) ||
      !send_all_nosignal(hold_fd, frames.data(),
                         frames.size() * sizeof(zygiskd::QuiescedPeerFrame))) {
    detach_all();
    close(hold_fd);
    delete job;
    return nullptr;
  }

  const auto hold_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  for (;;) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            hold_deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0)
      break;
    pollfd pfd{hold_fd, POLLIN, 0};
    const int ready = poll(
        &pfd, 1, static_cast<int>(std::max<int64_t>(1, remaining.count())));
    if (ready < 0 && errno == EINTR)
      continue;
    if (ready > 0 && (pfd.revents & POLLIN) != 0) {
      uint8_t cmd = 0;
      (void)recv(hold_fd, &cmd, 1, MSG_DONTWAIT);
    }
    break;
  }

  detach_all();
  const uint8_t ack = 1;
  (void)send(hold_fd, &ack, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
  close(hold_fd);
  delete job;
  return nullptr;
}

void spawn_quiesce_peers_worker(pid_t peer_pid, int hold_fd,
                                std::vector<int32_t> tids,
                                zygiskd::QuiesceWorkerLease lease) {
  auto *job = new (std::nothrow)
      QuiescePeersJob{peer_pid, hold_fd, std::move(tids), std::move(lease)};
  pthread_attr_t attr;
  pthread_t thread;
  if (job == nullptr || pthread_attr_init(&attr) != 0) {
    const uint8_t ok = 0;
    (void)send_all_nosignal(hold_fd, &ok, 1);
    close(hold_fd);
    delete job;
    return;
  }
  (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  (void)pthread_attr_setstacksize(&attr, size_t{256} * size_t{1024});
  const int rc = pthread_create(&thread, &attr, quiesce_peers_worker, job);
  (void)pthread_attr_destroy(&attr);
  if (rc != 0) {
    const uint8_t ok = 0;
    (void)send_all_nosignal(hold_fd, &ok, 1);
    close(hold_fd);
    delete job;
  }
}

bool handle_hyos_control_session(HyosControlSessionContext &context) {
  const int session = context.session;
  constexpr size_t kPatchFrameCapacity = sizeof(uint8_t) + sizeof(uint64_t) +
                                         sizeof(uint32_t) +
                                         (size_t{2} * YZ_PATCH_TEXT_MAX);
  constexpr size_t kQuiesceFrameCapacity =
      sizeof(uint8_t) + sizeof(uint32_t) +
      (size_t{zygiskd::kQuiescePeersMax} * sizeof(int32_t));
  constexpr size_t kFrameCapacity = kPatchFrameCapacity > kQuiesceFrameCapacity
                                        ? kPatchFrameCapacity
                                        : kQuiesceFrameCapacity;
  uint8_t frame[kFrameCapacity];
  struct ucred credentials{};
  const ssize_t size =
      receive_hyos_session_packet(session, frame, sizeof(frame), &credentials);
  if (size <= 0 || credentials.pid <= 0 ||
      !bind_hyos_session_child(context, credentials.pid))
    return false;
  const auto request = static_cast<zygiskd::Request>(frame[0]);
  if (request == zygiskd::Request::ConnectNativeCompanion) {
    if (size != static_cast<ssize_t>(sizeof(uint8_t) + sizeof(uint32_t)))
      return false;
    uint32_t index = 0;
    memcpy(&index, frame + sizeof(uint8_t), sizeof(index));
    return native_module_targets_hyos(index)
               ? send_native_companion_connection(session, index, true)
               : send_fd_nonblocking(session, -1);
  }
  if (request == zygiskd::Request::PatchText) {
    constexpr size_t kHeaderSize =
        sizeof(uint8_t) + sizeof(uint64_t) + sizeof(uint32_t);
    if (size < static_cast<ssize_t>(kHeaderSize))
      return false;
    uint64_t address = 0;
    uint32_t length = 0;
    memcpy(&address, frame + sizeof(uint8_t), sizeof(address));
    memcpy(&length, frame + sizeof(uint8_t) + sizeof(address), sizeof(length));
    const bool valid_size = length > 0 && length <= YZ_PATCH_TEXT_MAX &&
                            size == static_cast<ssize_t>(kHeaderSize + length);
    const uint8_t ok =
        valid_size && patch_text_for_pid(credentials.pid, address, length,
                                         frame + kHeaderSize)
            ? 1
            : 0;
    return send_hyos_response(session, ok);
  }
  if (request == zygiskd::Request::PatchTextV2) {
    constexpr size_t kHeaderSize =
        sizeof(uint8_t) + sizeof(uint64_t) + sizeof(uint32_t);
    if (size < static_cast<ssize_t>(kHeaderSize))
      return false;
    uint64_t address = 0;
    uint32_t length = 0;
    memcpy(&address, frame + sizeof(uint8_t), sizeof(address));
    memcpy(&length, frame + sizeof(uint8_t) + sizeof(address), sizeof(length));
    const bool valid_size =
        length > 0 && length <= YZ_PATCH_TEXT_MAX &&
        size == static_cast<ssize_t>(kHeaderSize + (size_t{2} * length));
    const uint8_t result =
        valid_size ? patch_text_v2_for_pid(credentials.pid, address, length,
                                           frame + kHeaderSize,
                                           frame + kHeaderSize + length)
                   : YZ_PATCH_V2_REJECTED;
    return send_hyos_response(session, result);
  }
  if (request == zygiskd::Request::ReportHyosCallback) {
    if (size != static_cast<ssize_t>(sizeof(uint8_t) + sizeof(uint32_t)))
      return false;
    uint32_t index = 0;
    memcpy(&index, frame + sizeof(uint8_t), sizeof(index));
    const bool valid_module = native_module_targets_hyos(index);
    const uint8_t ok =
        valid_module &&
                report_runtime(context.parent_pid, YZ_RUNTIME_KIND_NATIVE,
                               context.parent_generation,
                               g_native_modules[index].module_id.c_str())
            ? 1
            : 0;
    DLOGI("HyperOS callback report: parent=%d child=%d module=%s ok=%u",
          context.parent_pid, context.child_pid,
          valid_module ? g_native_modules[index].module_id.c_str()
                       : "<invalid>",
          ok ? 1U : 0U);
    return send_hyos_response(session, ok);
  }
  if (request == zygiskd::Request::QuiescePeers) {
    constexpr size_t kHeaderSize = sizeof(uint8_t) + sizeof(uint32_t);
    if (size < static_cast<ssize_t>(kHeaderSize))
      return false;
    uint32_t count = 0;
    memcpy(&count, frame + sizeof(uint8_t), sizeof(count));
    if (count == 0 || count > zygiskd::kQuiescePeersMax ||
        size != static_cast<ssize_t>(kHeaderSize +
                                     (size_t{count} * sizeof(int32_t))))
      return send_fd_nonblocking(session, -1);
    if (credentials.pid == getpid())
      return send_fd_nonblocking(session, -1);
    auto lease = g_quiesce_worker_gate.try_acquire(
        static_cast<int32_t>(credentials.pid));
    if (!lease)
      return send_fd_nonblocking(session, -1);
    std::vector<int32_t> tids(count);
    memcpy(tids.data(), frame + kHeaderSize, count * sizeof(int32_t));
    int pair[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
      return send_fd_nonblocking(session, -1);
    const bool sent = send_fd_nonblocking(session, pair[1]);
    close(pair[1]);
    if (!sent) {
      close(pair[0]);
      return false;
    }
    spawn_quiesce_peers_worker(credentials.pid, pair[0], std::move(tids),
                               std::move(lease));
    return true;
  }
  return false;
}

void open_hyos_control_session(int client, pid_t parent_pid,
                               uint32_t parent_generation) {
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) {
    send_fd(client, -1);
    return;
  }
  const int enabled = 1;
  if (setsockopt(sockets[0], SOL_SOCKET, SO_PASSCRED, &enabled,
                 sizeof(enabled)) != 0) {
    close(sockets[0]);
    close(sockets[1]);
    send_fd(client, -1);
    return;
  }
  g_hyos_sessions.push_back(
      {sockets[0], parent_pid, parent_generation, -1, g_exit_history.epoch()});
  g_hyos_catalog_frozen = true;
  const bool sent = send_fd_nonblocking(client, sockets[1]);
  close(sockets[1]);
  if (!sent) {
    close(sockets[0]);
    g_hyos_sessions.pop_back();
  }
}

bool rescan_modules_for_reload() {
  if (g_catalog.frozen())
    return rescan_modules();
  for (auto &companion : g_companions)
    reset_companion(companion, true);
  for (auto &companion : g_native_companions)
    reset_native_companion(companion, true);
  g_companions.clear();
  g_native_companions.clear();
  return rescan_modules();
}

void maybe_refresh_frozen_modules() {
  if (!g_catalog.frozen() || g_catalog.reboot_required())
    return;
  struct stat dir_st{};
  if (stat(kModulesDir, &dir_st) != 0 || g_modules_dir_stamp.matches(dir_st))
    return;
  (void)rescan_modules_for_reload();
}

void reap_terminating_companions() {
  for (size_t index = g_terminating_companions.size(); index > 0; --index) {
    pid_t result;
    do {
      result = waitpid(g_terminating_companions[index - 1], nullptr, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0)
      continue;
    g_terminating_companions.erase(g_terminating_companions.begin() +
                                   static_cast<ptrdiff_t>(index - 1));
  }
}

bool valid_zygote_module_outcome(const char *module_id, size_t max_len,
                                 uint8_t state) {
  if (module_id == nullptr || module_id[0] == '\0' ||
      memchr(module_id, '\0', max_len) == nullptr ||
      (state != YZ_RUNTIME_STATE_INJECTED && state != YZ_RUNTIME_STATE_FAILED))
    return false;
  return std::any_of(
      g_modules.begin(), g_modules.end(),
      [&](const Module &module) { return module.name == module_id; });
}

bool zygote_report_sender_authorized(pid_t sender, uint32_t zygote_pid,
                                     uint32_t generation) {
  if (zygote_pid == 0 || zygote_pid > INT32_MAX || generation == 0)
    return false;
  const RuntimeSnapshot snapshot = query_runtime_snapshot();
  if ((snapshot.capabilities & YZ_RUNTIME_CAP_ZYGOTE_MODULE_REPORT) == 0)
    return false;
  const bool current_zygote = std::any_of(
      snapshot.records.begin(), snapshot.records.end(),
      [&](const auto &record) {
        return record.pid == zygote_pid && record.generation == generation &&
               record.kind == YZ_RUNTIME_KIND_ZYGOTE &&
               record.abi == kRuntimeAbi && record.module_id[0] == '\0' &&
               (record.state == YZ_RUNTIME_STATE_REDIRECTED ||
                record.state == YZ_RUNTIME_STATE_INJECTED);
      });
  if (!current_zygote)
    return false;
  // Modules load after fork; bind reports to the inherited Zygote generation.
  for (unsigned depth = 0; depth < 32 && sender > 1; ++depth) {
    if (static_cast<uint32_t>(sender) == zygote_pid)
      return true;
    const pid_t parent = process_parent_pid(sender);
    if (parent <= 1 || parent == sender)
      break;
    sender = parent;
  }
  return false;
}

bool valid_zygote_module_report(pid_t sender,
                                const zygiskd::ZygoteModuleReport &report) {
  return valid_zygote_module_outcome(report.module_id, sizeof(report.module_id),
                                     report.state) &&
         zygote_report_sender_authorized(sender, report.zygote_pid,
                                         report.generation);
}

bool hyos_control_peer_allowed(int client, pid_t *parent_pid,
                               uint32_t *parent_generation) {
  struct ucred credentials{};
  socklen_t credentials_length = sizeof(credentials);
  if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &credentials,
                 &credentials_length) != 0 ||
      credentials.pid <= 0 || credentials.uid != 0)
    return false;
  char proc_path[64];
  const int proc_length =
      snprintf(proc_path, sizeof(proc_path), "/proc/%d/exe", credentials.pid);
  if (proc_length <= 0 || proc_length >= static_cast<int>(sizeof(proc_path)))
    return false;
  char executable[512];
  const ssize_t length =
      readlink(proc_path, executable, sizeof(executable) - 1);
  if (length <= 0)
    return false;
  executable[length] = '\0';
  const uint32_t generation =
      runtime_generation(credentials.pid, YZ_RUNTIME_KIND_NATIVE);
  if (strcmp(executable, "/system_ext/bin/hyos_spawner") != 0 ||
      generation == 0)
    return false;
  *parent_pid = credentials.pid;
  *parent_generation = generation;
  return true;
}

yukizygisk::health::Snapshot daemon_health_snapshot() {
  yukizygisk::health::Snapshot snapshot;
  snapshot.abi = kRuntimeAbi;
  snapshot.pid = static_cast<uint32_t>(getpid());
  snapshot.start_ticks = g_start_ticks;
  timespec now{};
  if (clock_gettime(CLOCK_BOOTTIME, &now) == 0)
    snapshot.sampled_boottime_ns =
        static_cast<uint64_t>(now.tv_sec) * 1000000000 +
        static_cast<uint64_t>(now.tv_nsec);
  snapshot.flags = yukizygisk::health::Ready;
  g_exit_history.health_snapshot(snapshot);
  g_crash_monitor.health_snapshot(snapshot);
  if (g_catalog.frozen())
    snapshot.flags |= yukizygisk::health::CatalogFrozen;
  if (g_catalog.reboot_required())
    snapshot.flags |= yukizygisk::health::RebootRequired;
  snapshot.catalog_error = g_catalog.error();
  if (g_catalog.digest().size() == sizeof(snapshot.catalog_sha256))
    memcpy(snapshot.catalog_sha256, g_catalog.digest().data(),
           sizeof(snapshot.catalog_sha256));
  for (const auto &session : g_hyos_sessions) {
    if (session.child_pid > 0)
      ++snapshot.bound_sessions;
    else
      ++snapshot.unbound_sessions;
  }
  for (const auto *companions : {&g_companions, &g_native_companions})
    for (const auto &companion : *companions)
      if (companion.pid > 0) {
        ++snapshot.companions;
        if (companion.starting)
          ++snapshot.starting_companions;
      }
  snapshot.terminating_companions =
      static_cast<uint32_t>(g_terminating_companions.size());
  snapshot.poll_returns = g_poll_returns;
  snapshot.poll_timeouts = g_poll_timeouts;
  return snapshot;
}

void send_health(int client) {
  struct ucred credentials{};
  socklen_t size = sizeof(credentials);
  if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &credentials, &size) != 0 ||
      size != sizeof(credentials) || credentials.uid != 0)
    return;
  const auto snapshot = daemon_health_snapshot();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
  const auto *data = reinterpret_cast<const unsigned char *>(&snapshot);
  size_t sent = 0;
  while (sent < sizeof(snapshot)) {
    const ssize_t count = send(client, data + sent, sizeof(snapshot) - sent,
                               MSG_DONTWAIT | MSG_NOSIGNAL);
    if (count > 0) {
      sent += static_cast<size_t>(count);
      continue;
    }
    if (count == 0 ||
        (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
      return;
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0)
      return;
    pollfd descriptor{client, POLLOUT, 0};
    const int ready = poll(&descriptor, 1, static_cast<int>(remaining.count()));
    if (ready < 0 && errno == EINTR)
      continue;
    if (ready <= 0 || (descriptor.revents & POLLOUT) == 0)
      return;
  }
}

bool request_uses_catalog(zygiskd::Request request) {
  switch (request) {
  case zygiskd::Request::GetModuleCount:
  case zygiskd::Request::GetModuleFd:
  case zygiskd::Request::GetModuleInfo:
  case zygiskd::Request::GetModuleLoadState:
  case zygiskd::Request::ConnectCompanion:
  case zygiskd::Request::GetModuleDir:
  case zygiskd::Request::AcquireModuleBatch:
  case zygiskd::Request::GetNativeModuleCount:
  case zygiskd::Request::GetNativeModuleInfo:
  case zygiskd::Request::GetNativeModuleFd:
  case zygiskd::Request::ConnectNativeCompanion:
  case zygiskd::Request::OpenHyosControlSession:
    return true;
  default:
    return false;
  }
}

void handle_client(int client) {
  const ClientReader reader(client);
  uint8_t op = 0;
  if (!reader.read_exact(&op, sizeof(op)))
    return;
  const auto request = static_cast<zygiskd::Request>(op);
  if (request_uses_catalog(request) && !g_catalog.publish()) {
    DLOGE("module catalog publication failed: %s", strerror(errno));
    return;
  }

  switch (request) {
  case zygiskd::Request::GetHealth:
    send_health(client);
    break;
  case zygiskd::Request::GetModuleCount: {
    maybe_refresh_frozen_modules();
    uint32_t n = static_cast<uint32_t>(g_modules.size());
    write_exact(client, &n, sizeof(n));
    break;
  }
  case zygiskd::Request::GetModuleFd: {
    uint32_t idx = 0;
    if (!reader.read_exact(&idx, sizeof(idx)) || idx >= g_modules.size()) {
      send_fd(client, -1);
      break;
    }
    g_crash_monitor.drain();
    if (g_crash_monitor.suspended(g_modules[idx].name)) {
      send_fd(client, -1);
      break;
    }
    // Never expose the source module inode to zygote. Besides preserving
    // anonymous loading, this avoids an SCM_RIGHTS SELinux check against a
    // module that was installed with adb_data_file context.
    int fd = acquire_cached_module_memfd(g_modules[idx]);
    send_module_image(client, fd);
    break;
  }
  case zygiskd::Request::GetModuleInfo: {
    uint32_t idx = 0;
    zygiskd::ModuleInfo info{};
    if (reader.read_exact(&idx, sizeof(idx)) && idx < g_modules.size())
      (void)snprintf(info.module_id, sizeof(info.module_id), "%s",
                     g_modules[idx].name.c_str());
    write_exact(client, &info, sizeof(info));
    break;
  }
  case zygiskd::Request::GetModuleLoadState: {
    uint32_t idx = 0;
    uint8_t state = 2;
    if (reader.read_exact(&idx, sizeof(idx)) && idx < g_modules.size()) {
      g_crash_monitor.drain();
      state = g_crash_monitor.suspended(g_modules[idx].name) ? 1 : 0;
    }
    write_exact(client, &state, sizeof(state));
    break;
  }
  case zygiskd::Request::ConnectCompanion: {
    uint32_t idx = 0;
    if (!reader.read_exact(&idx, sizeof(idx))) {
      send_fd(client, -1);
      break;
    }
    send_companion_connection(client, idx);
    break;
  }
  case zygiskd::Request::GetModuleDir: {
    uint32_t idx = 0;
    if (!reader.read_exact(&idx, sizeof(idx)) || idx >= g_modules.size()) {
      send_fd(client, -1);
      break;
    }
    std::string dir = std::string(kModulesDir) + "/" + g_modules[idx].name;
    int fd = open_module_path(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    bool policy_armed = false;
    if (fd >= 0 &&
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0) {
      yz_module_load_policy_cmd cmd{};
      cmd.pid = static_cast<uint32_t>(cr.pid);
      cmd.dirfd = fd;
      int ret = ksud::ksuctl(KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY, &cmd);
      const int policy_errno = ret == 0 ? 0 : errno;
      policy_armed = ret == 0;
      DLOGI("module dir policy: module=%s pid=%d ret=%d errno=%d (%s)",
            g_modules[idx].name.c_str(), cr.pid, ret, policy_errno,
            strerror(policy_errno));
      if (!policy_armed) {
        yz_fixed_policy_status policy{};
        if (policy_errno == EACCES &&
            ksud::ksuctl(KSU_IOCTL_YZ_GET_FIXED_POLICY, &policy) == 0 &&
            policy.active)
          DLOGE("getModuleDir: fixed SELinux policy denied the directory for "
                "module=%s pid=%d; check module labels or select temporary "
                "mode and perform a full reboot",
                g_modules[idx].name.c_str(), cr.pid);
        close(fd);
        fd = -1;
      }
    } else if (fd >= 0) {
      close(fd);
      fd = -1;
    }
    bool sent = send_fd(client, fd);
    if (fd >= 0)
      close(fd);
    if (!sent && policy_armed) {
      yz_native_load_policy_cmd cmd{};
      cmd.pid = static_cast<uint32_t>(cr.pid);
      (void)ksud::ksuctl(KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY, &cmd);
    }
    break;
  }
  case zygiskd::Request::GetProcessFlags: {
    uint32_t uid = 0;
    if (!reader.read_exact(&uid, sizeof(uid)))
      break;
    uint32_t flags = query_flags(uid);
    write_exact(client, &flags, sizeof(flags));
    break;
  }
  case zygiskd::Request::GetConfig: {
    write_exact(client, &g_yz_config, sizeof(g_yz_config));
    break;
  }
  case zygiskd::Request::PatchText: {
    uint64_t addr = 0;
    uint32_t len = 0;
    if (!reader.read_exact(&addr, sizeof(addr)) ||
        !reader.read_exact(&len, sizeof(len)) || len == 0 ||
        len > YZ_PATCH_TEXT_MAX)
      break;
    uint8_t bytes[YZ_PATCH_TEXT_MAX];
    if (!reader.read_exact(bytes, len))
      break;
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    const uint8_t ok =
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
                patch_text_for_pid(cr.pid, addr, len, bytes)
            ? 1
            : 0;
    write_exact(client, &ok, sizeof(ok));
    break;
  }
  case zygiskd::Request::PatchTextV2: {
    uint64_t addr = 0;
    uint32_t len = 0;
    if (!reader.read_exact(&addr, sizeof(addr)) ||
        !reader.read_exact(&len, sizeof(len)) || len == 0 ||
        len > YZ_PATCH_TEXT_MAX)
      break;
    uint8_t expected[YZ_PATCH_TEXT_MAX];
    uint8_t replacement[YZ_PATCH_TEXT_MAX];
    if (!reader.read_exact(expected, len) ||
        !reader.read_exact(replacement, len))
      break;
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    const uint8_t result =
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0
            ? patch_text_v2_for_pid(cr.pid, addr, len, expected, replacement)
            : YZ_PATCH_V2_REJECTED;
    write_exact(client, &result, sizeof(result));
    break;
  }
  case zygiskd::Request::QuiescePeers: {
    uint32_t count = 0;
    if (!reader.read_exact(&count, sizeof(count)) || count == 0 ||
        count > zygiskd::kQuiescePeersMax) {
      const uint8_t ok = 0;
      write_exact(client, &ok, sizeof(ok));
      break;
    }
    std::vector<int32_t> tids(count);
    if (!reader.read_exact(tids.data(), count * sizeof(int32_t)))
      break;
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) != 0 ||
        cr.pid <= 0 || cr.pid == getpid()) {
      const uint8_t ok = 0;
      write_exact(client, &ok, sizeof(ok));
      break;
    }
    auto lease =
        g_quiesce_worker_gate.try_acquire(static_cast<int32_t>(cr.pid));
    if (!lease) {
      const uint8_t ok = 0;
      write_exact(client, &ok, sizeof(ok));
      break;
    }
    const int hold_fd = fcntl(client, F_DUPFD_CLOEXEC, 0);
    if (hold_fd < 0) {
      const uint8_t ok = 0;
      write_exact(client, &ok, sizeof(ok));
      break;
    }
    spawn_quiesce_peers_worker(cr.pid, hold_fd, std::move(tids),
                               std::move(lease));
    break;
  }
  case zygiskd::Request::Log: {
    uint16_t len = 0;
    if (!reader.read_exact(&len, sizeof(len)) || len == 0 || len > 256)
      break;
    char buf[257];
    if (!reader.read_exact(buf, len))
      break;
    buf[len] = '\0';
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0)
      zygiskd::logging::write(zygiskd::LogLevel::Info,
                              zygiskd::LogSource::Zygisk, cr.pid, cr.uid, buf);
    break;
  }
  case zygiskd::Request::WriteLog: {
    zygiskd::LogHeader header{};
    if (!reader.read_exact(&header, sizeof(header)) || header.length == 0 ||
        header.length > zygiskd::kLogMessageMax ||
        static_cast<uint8_t>(header.level) >
            static_cast<uint8_t>(zygiskd::LogLevel::Error) ||
        static_cast<uint8_t>(header.source) <
            static_cast<uint8_t>(zygiskd::LogSource::Zygisk) ||
        static_cast<uint8_t>(header.source) >
            static_cast<uint8_t>(zygiskd::LogSource::Linker))
      break;
    char buf[zygiskd::kLogMessageMax + 1];
    if (!reader.read_exact(buf, header.length))
      break;
    buf[header.length] = '\0';
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0)
      zygiskd::logging::write(header.level, header.source, cr.pid, cr.uid, buf);
    break;
  }
  case zygiskd::Request::ReportZygote: {
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    uint32_t generation = 0;
    uint8_t ok = 0;
    if (reader.read_exact(&generation, sizeof(generation)) &&
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0)
      ok = report_runtime(cr.pid, YZ_RUNTIME_KIND_ZYGOTE, generation) ? 1 : 0;
    if (ok != 0 && generation != 0) {
      (void)ensure_reported_zygote_slot(generation);
      maybe_publish_child_snapshot();
    }
    write_exact(client, &ok, sizeof(ok));
    break;
  }
  case zygiskd::Request::ReportZygoteModule: {
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    zygiskd::ZygoteModuleReport report{};
    uint8_t ok = 0;
    if (reader.read_exact(&report, sizeof(report)) &&
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0 && cr.uid == 0 && valid_zygote_module_report(cr.pid, report))
      ok = report_runtime(static_cast<pid_t>(report.zygote_pid),
                          YZ_RUNTIME_KIND_ZYGOTE, report.generation,
                          report.module_id, report.state)
               ? 1
               : 0;
    if (ok != 0) {
      note_reported_zygote_module(report.generation, report.module_id,
                                  report.state);
      maybe_publish_child_snapshot();
    }
    write_exact(client, &ok, sizeof(ok));
    break;
  }
  case zygiskd::Request::GetRuntimeGeneration: {
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    uint8_t kind = 0;
    uint32_t generation = 0;
    if (reader.read_exact(&kind, sizeof(kind)) &&
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0)
      generation = runtime_generation(cr.pid, kind);
    write_exact(client, &generation, sizeof(generation));
    break;
  }
  case zygiskd::Request::GetNativeModuleCount: {
    uint32_t n = g_native_modules_disabled
                     ? 0
                     : static_cast<uint32_t>(g_native_modules.size());
    write_exact(client, &n, sizeof(n));
    break;
  }
  case zygiskd::Request::GetNativeModuleInfo: {
    uint32_t idx = 0;
    zygiskd::NativeModuleInfo info{};
    if (reader.read_exact(&idx, sizeof(idx)) && !g_native_modules_disabled &&
        idx < g_native_modules.size()) {
      const NativeModule &m = g_native_modules[idx];
      info.target_type = m.target_type;
      info.has_companion = m.has_companion ? 1 : 0;
      (void)snprintf(info.module_id, sizeof(info.module_id), "%s",
                     m.module_id.c_str());
      (void)snprintf(info.target, sizeof(info.target), "%s", m.target.c_str());
      (void)snprintf(info.lib_path, sizeof(info.lib_path), "%s",
                     m.lib_path.c_str());
    }
    write_exact(client, &info, sizeof(info));
    break;
  }
  case zygiskd::Request::GetNativeModuleFd: {
    uint32_t idx = 0;
    if (!reader.read_exact(&idx, sizeof(idx)) || g_native_modules_disabled ||
        idx >= g_native_modules.size()) {
      send_fd(client, -1);
      break;
    }
    const std::string &path = g_native_modules[idx].lib_path;
    int fd = copy_file_to_memfd(path);
    send_module_image(client, fd);
    if (fd >= 0)
      close(fd);
    break;
  }
  case zygiskd::Request::ConnectNativeCompanion: {
    uint32_t idx = 0;
    if (!reader.read_exact(&idx, sizeof(idx)) || g_native_modules_disabled ||
        !native_companion_peer_allowed(client, idx)) {
      send_fd(client, -1);
      break;
    }
    (void)send_native_companion_connection(client, idx);
    break;
  }
  case zygiskd::Request::OpenHyosControlSession: {
    if (g_native_modules_disabled) {
      send_fd(client, -1);
      break;
    }
    pid_t parent_pid;
    uint32_t parent_generation;
    const bool peer_allowed =
        hyos_control_peer_allowed(client, &parent_pid, &parent_generation);
    if (peer_allowed && !g_hyos_catalog_frozen)
      prewarm_hyos_native_companions();
    const bool runtime_ready =
        g_hyos_bridge_admitted || hyos_companion_prewarm_ready();
    if (peer_allowed && runtime_ready) {
      const bool first_admission = !g_hyos_bridge_admitted;
      open_hyos_control_session(client, parent_pid, parent_generation);
      g_hyos_bridge_admitted = true;
      if (first_admission)
        DLOGI("HyperOS control session admitted: pid=%d generation=%u",
              parent_pid, parent_generation);
    } else {
      send_fd(client, -1);
    }
    break;
  }
  case zygiskd::Request::RestoreLoadPolicy: {
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    uint8_t ok = 0;
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0) {
      yz_native_load_policy_cmd cmd{};
      cmd.pid = static_cast<uint32_t>(cr.pid);
      int ret = ksud::ksuctl(KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY, &cmd);
      const int policy_errno = ret == 0 ? 0 : errno;
      DLOGI("load policy restore: pid=%d ret=%d errno=%d (%s)", cr.pid, ret,
            policy_errno, strerror(policy_errno));
      ok = ret == 0 ? 1 : 0;
    }
    write_exact(client, &ok, sizeof(ok));
    break;
  }
  case zygiskd::Request::ReportNativeInjection: {
    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    uint32_t idx = 0;
    uint32_t generation = 0;
    uint8_t ok = 0;
    if (reader.read_exact(&idx, sizeof(idx)) &&
        reader.read_exact(&generation, sizeof(generation)) &&
        !g_native_modules_disabled &&
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        cr.pid > 0 && idx < g_native_modules.size())
      ok = report_runtime(cr.pid, YZ_RUNTIME_KIND_NATIVE, generation,
                          g_native_modules[idx].module_id.c_str())
               ? 1
               : 0;
    write_exact(client, &ok, sizeof(ok));
    break;
  }
  case zygiskd::Request::InstallCleanMountNs: {
    zygiskd::InstallCleanMountNsRequest req{};
    uint8_t ack = zygiskd::kCleanMountNsAckFailed;
    if (reader.read_exact(&req, sizeof(req)) && req.reserved == 0 &&
        req.generation != 0 && req.user_status_ptr != 0) {
      struct ucred cr{};
      socklen_t crlen = sizeof(cr);
      if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
          cr.pid > 0 && cr.uid == 0) {
        if (!kernel_umount_enabled()) {
          ack = zygiskd::kCleanMountNsAckDisabled;
        } else if (ensure_clean_mount_ns(req.generation)) {
          yz_install_clean_mnt_ns_cmd cmd{};
          cmd.abi = kRuntimeAbi;
          cmd.pid = static_cast<uint32_t>(cr.pid);
          cmd.generation = req.generation;
          cmd.reserved = 0;
          cmd.user_status_ptr = req.user_status_ptr;
          int ret = ksud::ksuctl(KSU_IOCTL_YZ_INSTALL_CLEAN_MNT_NS, &cmd);
          int install_errno = ret == 0 ? 0 : errno;
          if (ret != 0 &&
              (install_errno == ESTALE || install_errno == ENOENT)) {
            drop_clean_ns_entry_local(req.generation);
            if (ensure_clean_mount_ns(req.generation)) {
              ret = ksud::ksuctl(KSU_IOCTL_YZ_INSTALL_CLEAN_MNT_NS, &cmd);
              install_errno = ret == 0 ? 0 : errno;
            }
          }
          if (ret == 0) {
            ack = zygiskd::kCleanMountNsAckScheduled;
          } else if (install_errno == ECANCELED) {
            ack = zygiskd::kCleanMountNsAckDisabled;
          }
        }
      }
    }
    write_exact(client, &ack, sizeof(ack));
    break;
  }
  case zygiskd::Request::AcquireModuleBatch: {
    static_assert(sizeof(yz_config) ==
                  sizeof(zygiskd::ModuleBatchHeader::config_bytes));
    zygiskd::AcquireModuleBatchRequest req{};
    if (!reader.read_exact(&req, sizeof(req)) || req.reserved != 0 ||
        req.reserved2 != 0)
      break;
    struct ucred peer{};
    socklen_t peer_len = sizeof(peer);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 ||
        peer_len != sizeof(peer) || peer.pid <= 0)
      break;

    maybe_refresh_frozen_modules();
    refresh_cached_module_epochs();
    g_crash_monitor.drain();
    maybe_publish_child_snapshot();

    yz_runtime_query_cmd runtime{};
    const bool have_runtime =
        ksud::ksuctl(KSU_IOCTL_YZ_GET_RUNTIME, &runtime) == 0;
    yz_fixed_policy_status fixed_status{};
    const bool fixed_active =
        ksud::ksuctl(KSU_IOCTL_YZ_GET_FIXED_POLICY, &fixed_status) == 0 &&
        fixed_status.active != 0;
    const bool file_backed_cfg = !yukizygisk::config::anonymous(g_yz_config);

    if (req.premap_only != 0 &&
        (g_yz_config.yukilinker == 0 || current_catalog_cookie() == 0)) {
      zygiskd::ModuleBatchHeader header{};
      memcpy(header.config_bytes, &g_yz_config, sizeof(g_yz_config));
      header.fixed_policy_active = fixed_active ? 1 : 0;
      (void)write_exact(client, &header, sizeof(header));
      break;
    }

    constexpr uint32_t kMaxBatchModules = 1024;
    const uint32_t count = static_cast<uint32_t>(
        std::min<size_t>(g_modules.size(), kMaxBatchModules));
    std::vector<zygiskd::ModuleBatchEntry> entries(count);
    std::vector<int> send_list;
    std::vector<int> owned_temp_fds;
    send_list.reserve(static_cast<size_t>(count) * 2);

    bool dir_policy_ok = false;
    bool image_policy_ok = false;
    bool temp_policy_armed = false;

    for (uint32_t i = 0; i < count; ++i) {
      auto &entry = entries[i];
      entry.id = i;
      (void)snprintf(entry.module_id, sizeof(entry.module_id), "%s",
                     g_modules[i].name.c_str());

      if (g_crash_monitor.suspended(g_modules[i].name)) {
        entry.flags |= zygiskd::kModuleBatchSuspended;
        continue;
      }
      if (req.include_mask_only != 0 &&
          (i >= 64 || ((req.requested_mask >> i) & 1ULL) == 0))
        continue;
      if (req.premap_only != 0 && file_backed_cfg && !fixed_active) {
        entry.flags |= zygiskd::kModuleBatchDeferred;
        continue;
      }

      const int ro_fd = acquire_cached_module_memfd(g_modules[i]);
      if (ro_fd < 0) {
        entry.flags |= zygiskd::kModuleBatchLoadFailed;
        continue;
      }
      if (req.premap_only != 0 && file_backed_cfg &&
          g_modules[i].cache.has_private_deps) {
        entry.flags |= zygiskd::kModuleBatchDeferred;
        continue;
      }

      if (have_runtime && !dir_policy_ok) {
        const std::string mod_dir =
            std::string(kModulesDir) + "/" + g_modules[i].name;
        const int mod_dir_fd = open_module_path(
            mod_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (mod_dir_fd >= 0) {
          yz_module_load_policy_cmd dcmd{};
          dcmd.pid = static_cast<uint32_t>(peer.pid);
          dcmd.dirfd = mod_dir_fd;
          if (ksud::ksuctl(KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY, &dcmd) == 0) {
            dir_policy_ok = true;
            if (!fixed_active)
              temp_policy_armed = true;
          }
          close(mod_dir_fd);
        }
      }
      if (!have_runtime || !dir_policy_ok) {
        entry.flags |= zygiskd::kModuleBatchLoadFailed;
        continue;
      }

      if (!image_policy_ok ||
          (fixed_active && !g_modules[i].cache.fixed_labeled)) {
        yz_module_load_policy_cmd icmd{};
        icmd.pid = static_cast<uint32_t>(peer.pid);
        icmd.dirfd = ro_fd;
        const int iret =
            ksud::ksuctl(KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY, &icmd);
        if (iret != 0 &&
            (runtime.capabilities & YZ_RUNTIME_CAP_MODULE_IMAGE_POLICY) != 0) {
          entry.flags |= zygiskd::kModuleBatchLoadFailed;
          continue;
        }
        if (iret == 0) {
          image_policy_ok = true;
          if (fixed_active)
            g_modules[i].cache.fixed_labeled = true;
          else
            temp_policy_armed = true;
        } else {
          image_policy_ok = true;
        }
      }

      entry.flags |= zygiskd::kModuleBatchHasImageFd;
      if (g_modules[i].cache.fixed_labeled)
        entry.flags |= zygiskd::kModuleBatchFixedLabel;
      send_list.push_back(ro_fd);

      if (g_modules[i].cache.has_private_deps) {
        const std::string dep_dir =
            std::string(kModulesDir) + "/" + g_modules[i].name + "/zygisk";
        const int dep_fd = open_module_path(dep_dir.c_str(),
                                            O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dep_fd >= 0) {
          yz_module_load_policy_cmd dep_cmd{};
          dep_cmd.pid = static_cast<uint32_t>(peer.pid);
          dep_cmd.dirfd = dep_fd;
          if (ksud::ksuctl(KSU_IOCTL_YZ_ALLOW_MODULE_LOAD_POLICY, &dep_cmd) ==
              0) {
            if (!fixed_active)
              temp_policy_armed = true;
            entry.flags |= zygiskd::kModuleBatchHasDepDirFd;
            send_list.push_back(dep_fd);
            owned_temp_fds.push_back(dep_fd);
          } else {
            close(dep_fd);
          }
        }
      }
    }

    zygiskd::ModuleBatchHeader header{};
    memcpy(header.config_bytes, &g_yz_config, sizeof(g_yz_config));
    header.catalog_cookie = current_catalog_cookie();
    header.total_modules = count;
    header.fixed_policy_active = fixed_active ? 1 : 0;
    header.policy_armed = temp_policy_armed ? 1 : 0;

    bool sent = write_exact(client, &header, sizeof(header));
    if (sent && count > 0)
      sent = write_exact(client, entries.data(),
                         entries.size() * sizeof(zygiskd::ModuleBatchEntry));
    if (sent && !send_list.empty())
      sent = send_fds(client, send_list.data(), send_list.size());

    for (const int fd : owned_temp_fds)
      close(fd);
    if (!sent && temp_policy_armed) {
      yz_native_load_policy_cmd restore{};
      restore.pid = static_cast<uint32_t>(peer.pid);
      (void)ksud::ksuctl(KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY, &restore);
    }
    break;
  }
  case zygiskd::Request::FinishModuleBatch: {
    zygiskd::FinishModuleBatchRequest req{};
    if (!reader.read_exact(&req, sizeof(req)) || req.report_count > 1024)
      break;
    std::vector<zygiskd::ZygoteModuleOutcome> outcomes(req.report_count);
    if (req.report_count > 0 &&
        !reader.read_exact(outcomes.data(),
                           outcomes.size() *
                               sizeof(zygiskd::ZygoteModuleOutcome)))
      break;

    struct ucred cr{};
    socklen_t crlen = sizeof(cr);
    uint8_t ack = 0;
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) == 0 &&
        crlen == sizeof(cr) && cr.pid > 0) {
      ack = zygiskd::kFinishBatchAckHandled;
      bool reports_ok = true;
      if (!outcomes.empty() && cr.uid == 0 && req.generation != 0 &&
          req.zygote_pid != 0) {
        if (zygote_report_sender_authorized(cr.pid, req.zygote_pid,
                                            req.generation)) {
          for (const auto &item : outcomes) {
            if (!valid_zygote_module_outcome(
                    item.module_id, sizeof(item.module_id), item.state))
              continue;
            if (!report_runtime(static_cast<pid_t>(req.zygote_pid),
                                YZ_RUNTIME_KIND_ZYGOTE, req.generation,
                                item.module_id, item.state))
              reports_ok = false;
            else
              note_reported_zygote_module(req.generation, item.module_id,
                                          item.state);
          }
          maybe_publish_child_snapshot();
        } else {
          reports_ok = false;
        }
      }
      if (reports_ok)
        ack |= zygiskd::kFinishBatchAckReportsAccepted;
      if (req.restore_policy == 0) {
        ack |= zygiskd::kFinishBatchAckPolicyRestored;
      } else {
        yz_native_load_policy_cmd cmd{};
        cmd.pid = static_cast<uint32_t>(cr.pid);
        if (ksud::ksuctl(KSU_IOCTL_YZ_RESTORE_NATIVE_LOAD_POLICY, &cmd) == 0)
          ack |= zygiskd::kFinishBatchAckPolicyRestored;
      }
    }
    write_exact(client, &ack, sizeof(ack));
    break;
  }
  case zygiskd::Request::QueryChildDecision: {
    static_assert(sizeof(yz_config) ==
                  sizeof(zygiskd::QueryChildDecisionResponse::config_bytes));
    zygiskd::QueryChildDecisionRequest req{};
    if (!reader.read_exact(&req, sizeof(req)))
      break;
    if (g_catalog.frozen()) {
      maybe_refresh_frozen_modules();
      refresh_cached_module_epochs();
    }
    g_crash_monitor.drain();
    maybe_publish_child_snapshot();

    const uint64_t cookie = g_catalog.frozen() ? current_catalog_cookie() : 0;
    zygiskd::QueryChildDecisionResponse resp{};
    resp.process_flags = query_flags(req.uid);
    memcpy(resp.config_bytes, &g_yz_config, sizeof(g_yz_config));
    if (cookie != 0) {
      resp.catalog_cookie = cookie;
      resp.total_modules =
          static_cast<uint32_t>(std::min<size_t>(g_modules.size(), 1024));
      const size_t mask_limit = std::min<size_t>(g_modules.size(), 64);
      for (size_t i = 0; i < mask_limit; ++i) {
        if (g_crash_monitor.suspended(g_modules[i].name))
          resp.suspended_mask_low64 |= (uint64_t{1} << i);
      }
    }
    write_exact(client, &resp, sizeof(resp));
    break;
  }
  default:
    break;
  }
}

int bind_listen() { return yukizygisk::endpoint::listen(); }

uint32_t g_event_generation;

bool event_channel_current() {
  yz_event_channel_cmd channel{};
  return ksud::ksuctl(KSU_IOCTL_YZ_GET_EVENT_CHANNEL, &channel) == 0 &&
         channel.version == 1 && channel.generation == g_event_generation;
}

int nl_listen() {
  yz_event_channel_cmd channel{};
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_EVENT_CHANNEL, &channel) != 0 ||
      channel.version != 1 || channel.generation == 0) {
    DLOGE("event channel identity unavailable; matching kernel required");
    return -1;
  }
  g_event_generation = channel.generation;
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, YZ_NETLINK_PROTO);
  if (fd < 0) {
    DLOGE("netlink socket: %s", strerror(errno));
    return -1;
  }
  sockaddr_nl addr{};
  addr.nl_family = AF_NETLINK;
  // YZ_NL_GROUP_EVENTS is the first multicast group in the UAPI.
  addr.nl_groups = 1U;
  if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    DLOGE("netlink bind: %s", strerror(errno));
    close(fd);
    return -1;
  }
  if (!event_channel_current()) {
    close(fd);
    return -1;
  }
  return fd;
}

void handle_target_exit(const yz_target_exit_event &event,
                        const RuntimeSnapshot *snapshot = nullptr) {
  DLOGI("target exited pid=%u generation=%u kind=%u status=%u", event.event.pid,
        event.generation, event.kind, event.event.appid);
  if (event.kind != YZ_RUNTIME_KIND_NATIVE || event.abi != kRuntimeAbi ||
      event.event.pid == 0 || event.event.pid > INT32_MAX ||
      event.generation == 0 || event.start_boottime == 0 ||
      event.observed_boottime < event.start_boottime)
    return;
  cancel_unbound_hyos_sessions(event);
  g_crash_monitor.on_native_exit(
      event,
      native_exit_context(event,
                          snapshot ? *snapshot : query_runtime_snapshot()),
      0, 0, snapshot != nullptr);
}

std::vector<yz_target_exit_event> g_legacy_native_exits;

void flush_legacy_native_exits() {
  if (g_legacy_native_exits.empty())
    return;
  const auto snapshot = query_runtime_snapshot();
  g_crash_monitor.begin_native_batch();
  for (const auto &event : g_legacy_native_exits)
    handle_target_exit(event, &snapshot);
  g_legacy_native_exits.clear();
  g_crash_monitor.flush_native();
}

bool nl_receive_one(int fd) {
  alignas(nlmsghdr) char buf[4096];
  sockaddr_nl sender{};
  socklen_t sender_length = sizeof(sender);
  const ssize_t got =
      recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT,
               reinterpret_cast<sockaddr *>(&sender), &sender_length);
  if (got <= 0) {
    if (got < 0 && errno == ENOBUFS) {
      DLOGI("netlink overflow; exit history remains readable");
      return true;
    }
    return got < 0 && errno == EINTR;
  }
  if (sender_length != sizeof(sender) || sender.nl_family != AF_NETLINK ||
      sender.nl_pid != 0)
    return true;

  int len = static_cast<int>(got);
  for (nlmsghdr *nlh = reinterpret_cast<nlmsghdr *>(buf); NLMSG_OK(nlh, len);
       nlh = NLMSG_NEXT(nlh, len)) {
    if (nlh->nlmsg_type != YZ_NL_MSG_EVENT ||
        nlh->nlmsg_seq != g_event_generation)
      continue;
    if (nlh->nlmsg_len < NLMSG_LENGTH(sizeof(yz_event)))
      continue;
    auto *ev = static_cast<yz_event *>(NLMSG_DATA(nlh));
    if (ev->type == YZ_EV_RELOAD) {
      read_yzconfig();
      DLOGI("reload event");
      if (!rescan_modules_for_reload())
        DLOGI("module rescan deferred until zygiskd restart");
    } else if (ev->type == YZ_EV_SAFEMODE) {
      DLOGI("safemode event pid=%u crashes=%u", ev->pid, ev->appid);
    } else if (ev->type == YZ_EV_TARGET_EXIT) {
      if (nlh->nlmsg_len >= NLMSG_LENGTH(sizeof(yz_target_exit_event))) {
        yz_target_exit_event event{};
        memcpy(&event, ev, sizeof(event));
        if (event.kind == YZ_RUNTIME_KIND_ZYGOTE && event.abi == kRuntimeAbi)
          clear_clean_mount_ns(event.generation);
        if (!g_exit_history.enabled()) {
          if (g_legacy_native_exits.size() == YZ_EXIT_HISTORY_MAX)
            flush_legacy_native_exits();
          g_legacy_native_exits.push_back(event);
        }
      }
    } else if (ev->type == YZ_EV_ZYGOTE_EXIT) {
      if (nlh->nlmsg_len >= NLMSG_LENGTH(sizeof(yz_zygote_exit_event))) {
        yz_zygote_exit_event event{};
        memcpy(&event, ev, sizeof(event));
        if (event.abi == kRuntimeAbi)
          clear_clean_mount_ns(event.generation);
        g_crash_monitor.on_exit(event);
      }
    }
  }
  return true;
}

void nl_drain(int fd) {
  while (nl_receive_one(fd)) {
  }
  flush_legacy_native_exits();
}

uint64_t resolve_linker_sym(const char *path, const char *want) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return 0;
  struct stat st{};
  if (fstat(fd, &st) < 0 || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) < sizeof(ElfW(Ehdr))) {
    close(fd);
    return 0;
  }
  void *map = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED)
    return 0;

  const auto *base = static_cast<const uint8_t *>(map);
  const auto *eh = reinterpret_cast<const ElfW(Ehdr) *>(base);
  uint64_t result = 0;
  if (memcmp(eh->e_ident, ELFMAG, SELFMAG) == 0 &&
      eh->e_ident[EI_CLASS] ==
          (sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32)) {
    const auto *sh = reinterpret_cast<const ElfW(Shdr) *>(base + eh->e_shoff);
    for (size_t i = 0; i < eh->e_shnum && !result; i++) {
      if (sh[i].sh_type != SHT_DYNSYM)
        continue;
      const auto *syms =
          reinterpret_cast<const ElfW(Sym) *>(base + sh[i].sh_offset);
      const char *strs =
          reinterpret_cast<const char *>(base + sh[sh[i].sh_link].sh_offset);
      size_t n = sh[i].sh_size / sizeof(ElfW(Sym));
      for (size_t j = 0; j < n; j++) {
        if (strcmp(strs + syms[j].st_name, want) == 0) {
          result = syms[j].st_value;
          break;
        }
      }
    }
  }
  munmap(map, st.st_size);
  return result;
}

uint64_t resolve_first(const char *const *cands, size_t n, const char **hit) {
  for (size_t i = 0; i < n; ++i) {
    uint64_t off = resolve_linker_sym(kLinkerPath, cands[i]);
    if (off) {
      if (hit)
        *hit = cands[i];
      return off;
    }
  }
  return 0;
}

bool send_dlopen_offset() {
  static const char *const kDlopen[] = {
      "__loader_android_dlopen_ext",
      "android_dlopen_ext",
  };
  static const char *const kDlsym[] = {
      "__loader_dlsym",
      "dlsym",
  };

  const char *dlopen_name = nullptr;
  const char *dlsym_name = nullptr;
  yz_dlopen_cmd cmd{};
  cmd.dlopen_offset = resolve_first(kDlopen, 2, &dlopen_name);
  cmd.dlsym_offset = resolve_first(kDlsym, 2, &dlsym_name);

  if (!cmd.dlopen_offset || !cmd.dlsym_offset) {
    zygiskd::logging::record_linker_offsets(kLinkerPath, dlopen_name,
                                            cmd.dlopen_offset, dlsym_name,
                                            cmd.dlsym_offset, -1);
    DLOGI("linker resolve incomplete: dlopen=%s dlsym=%s",
          dlopen_name ? dlopen_name : "(none)",
          dlsym_name ? dlsym_name : "(none)");
    return false;
  }

  int ret = ksud::ksuctl(kSetDlopenRequest, &cmd);
  zygiskd::logging::record_linker_offsets(kLinkerPath, dlopen_name,
                                          cmd.dlopen_offset, dlsym_name,
                                          cmd.dlsym_offset, ret);
  DLOGI("%s dlopen '%s'=0x%llx dlsym '%s'=0x%llx -> kernel ret=%d", kLinkerPath,
        dlopen_name, (unsigned long long)cmd.dlopen_offset, dlsym_name,
        (unsigned long long)cmd.dlsym_offset, ret);
  return ret == 0;
}

struct EndpointRegistration {
  uint64_t generation = 0;
  EndpointRegistration() = default;
  EndpointRegistration(const EndpointRegistration &) = delete;
  EndpointRegistration &operator=(const EndpointRegistration &) = delete;
  EndpointRegistration(EndpointRegistration &&) = delete;
  EndpointRegistration &operator=(EndpointRegistration &&) = delete;
  ~EndpointRegistration() {
    if (generation) {
      yz_endpoint_unregister_cmd command{kRuntimeAbi, 0, generation};
      (void)ksud::ksuctl(KSU_IOCTL_YZ_UNREGISTER_ENDPOINT, &command);
    }
  }
  bool publish(int listener) {
    yz_endpoint_register_cmd command{kRuntimeAbi, listener, 0};
    if (ksud::ksuctl(KSU_IOCTL_YZ_REGISTER_ENDPOINT, &command) != 0)
      return false;
    generation = command.generation;
    return true;
  }
};

int run_daemon() {
  int ready_fd = consume_ready_fd();

  (void)signal(SIGPIPE, SIG_IGN);
  g_start_ticks = yukizygisk::health::process_start_ticks(getpid());
  g_lifetime_lock = yukizygisk::health::lock_daemon(kRuntimeAbi);
  if (g_start_ticks == 0 || g_lifetime_lock < 0) {
    DLOGE("daemon lifetime lock unavailable: %s", strerror(errno));
    notify_ready(ready_fd, false);
    return 1;
  }

  yz_safemode_status_cmd kernel_status{};
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_SAFEMODE, &kernel_status) != 0) {
    DLOGE("kernel control unavailable; exiting");
    notify_ready(ready_fd, false);
    return 1;
  }

  yz_runtime_query_cmd capabilities{};
  if (ksud::ksuctl(KSU_IOCTL_YZ_GET_RUNTIME, &capabilities) != 0 ||
      !(capabilities.capabilities & YZ_RUNTIME_CAP_ENDPOINT_STATE) ||
      !(capabilities.capabilities & YZ_RUNTIME_CAP_NATIVE_LIBC_BOOTSTRAP_V1)) {
    DLOGE("kernel/userspace version mismatch: endpoint and native libc "
          "bootstrap v1 required; update LKM");
    notify_ready(ready_fd, false);
    return 1;
  }
  int srv = bind_listen();
  if (srv < 0) {
    const int bind_errno = errno;
    DLOGE("daemon socket unavailable: %s", strerror(bind_errno));
    notify_ready(ready_fd, false);
    return 1;
  }
  EndpointRegistration endpoint;
  if (!endpoint.publish(srv)) {
    DLOGE("endpoint registration failed: %s", strerror(errno));
    close(srv);
    notify_ready(ready_fd, false);
    return 1;
  }
  g_endpoint_registered = true;

  latch_native_mode();
  if (!rescan_modules(true)) {
    close(srv);
    notify_ready_code(ready_fd, g_catalog.reboot_required()
                                    ? yukizygisk::health::kRebootRequired
                                    : yukizygisk::health::kFailed);
    return 1;
  }
  read_yzconfig();
  if (!send_dlopen_offset()) {
    DLOGE("linker offsets unavailable; exiting");
    close(srv);
    notify_ready(ready_fd, false);
    return 1;
  }

  int nlfd = nl_listen();
  if (nlfd < 0) {
    DLOGE("kernel event channel unavailable; exiting");
    close(srv);
    notify_ready(ready_fd, false);
    return 1;
  }
  g_crash_monitor.start(ksud::YUKIZYGISK_CURRENT_DIAGNOSTICS_DIR, kRuntimeAbi);
  g_exit_history.start(true);
  g_exit_history.drain(query_runtime_snapshot, cancel_unbound_hyos_sessions);
  maybe_publish_child_snapshot(true);
  DLOGI("zygiskd up: endpoint registered, netlink proto=%d, modules=%s",
        YZ_NETLINK_PROTO, kModulesDir);
  notify_ready(ready_fd, true);

  for (;;) {
    reap_terminating_companions();
    g_crash_monitor.tick();
    maybe_publish_child_snapshot();
    g_exit_history.retry();
    std::vector<pollfd> poll_fds;
    std::vector<uint32_t> module_companion_indices;
    std::vector<uint32_t> native_companion_indices;
    poll_fds.reserve(2 + g_hyos_sessions.size() + g_companions.size() +
                     g_native_companions.size());
    module_companion_indices.reserve(g_companions.size());
    native_companion_indices.reserve(g_native_companions.size());
    poll_fds.push_back({srv, POLLIN, 0});
    poll_fds.push_back({nlfd, POLLIN, 0});
    const size_t tombstone_watch_index = poll_fds.size();
    poll_fds.push_back({g_crash_monitor.fd(), POLLIN, 0});
    const size_t history_index = poll_fds.size();
    poll_fds.push_back({g_exit_history.fd(), POLLIN, 0});
    const size_t hyos_session_offset = poll_fds.size();
    for (const auto &session : g_hyos_sessions)
      poll_fds.push_back({session.session, POLLIN, 0});
    int poll_timeout = g_crash_monitor.timeout_ms();
    const int history_timeout = g_exit_history.timeout_ms();
    if (history_timeout >= 0)
      poll_timeout = poll_timeout < 0 ? history_timeout
                                      : std::min(poll_timeout, history_timeout);
    const auto now = std::chrono::steady_clock::now();
    const size_t module_companion_offset = poll_fds.size();
    for (uint32_t index = 0; index < g_companions.size(); ++index) {
      const Companion &companion = g_companions[index];
      if (companion.pid <= 0 || companion.ctrl < 0)
        continue;
      module_companion_indices.push_back(index);
      poll_fds.push_back({companion.ctrl, POLLIN, 0});
      if (!companion.starting)
        continue;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              companion.ready_deadline - now)
              .count();
      const int timeout =
          remaining <= 0
              ? 0
              : static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
      poll_timeout =
          poll_timeout < 0 ? timeout : std::min(poll_timeout, timeout);
    }
    const size_t native_companion_offset = poll_fds.size();
    for (uint32_t index = 0; index < g_native_companions.size(); ++index) {
      const Companion &companion = g_native_companions[index];
      if (companion.pid <= 0 || companion.ctrl < 0)
        continue;
      native_companion_indices.push_back(index);
      poll_fds.push_back({companion.ctrl, POLLIN, 0});
      if (!companion.starting)
        continue;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              companion.ready_deadline - now)
              .count();
      const int timeout =
          remaining <= 0
              ? 0
              : static_cast<int>(std::min<int64_t>(remaining, INT_MAX));
      poll_timeout =
          poll_timeout < 0 ? timeout : std::min(poll_timeout, timeout);
    }
    if (!g_terminating_companions.empty())
      poll_timeout = poll_timeout < 0 ? 1000 : std::min(poll_timeout, 1000);

    const int poll_result =
        poll(poll_fds.data(), poll_fds.size(), poll_timeout);
    if (poll_result < 0) {
      if (errno == EINTR)
        continue;
      DLOGE("poll failed: %s; exiting", strerror(errno));
      return 1;
    }
    if (g_poll_returns != UINT64_MAX)
      ++g_poll_returns;
    if (poll_result == 0 && g_poll_timeouts != UINT64_MAX)
      ++g_poll_timeouts;
    if ((poll_fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
        (poll_fds[1].revents & (POLLHUP | POLLNVAL))) {
      DLOGE("daemon channel failed; exiting");
      return 1;
    }

    for (size_t index = g_hyos_sessions.size(); index > 0; --index) {
      const short events = poll_fds[hyos_session_offset + index - 1].revents;
      bool keep = (events & (POLLERR | POLLHUP | POLLNVAL)) == 0;
      if (keep && (events & POLLIN) != 0)
        keep = handle_hyos_control_session(g_hyos_sessions[index - 1]);
      if (keep)
        continue;
      close(g_hyos_sessions[index - 1].session);
      g_hyos_sessions.erase(g_hyos_sessions.begin() +
                            static_cast<ptrdiff_t>(index - 1));
    }

    for (size_t index = 0; index < module_companion_indices.size(); ++index) {
      const short events = poll_fds[module_companion_offset + index].revents;
      if (events != 0 || g_companions[module_companion_indices[index]].starting)
        (void)refresh_companion(module_companion_indices[index]);
    }
    for (size_t index = 0; index < native_companion_indices.size(); ++index) {
      const short events = poll_fds[native_companion_offset + index].revents;
      if (events != 0 ||
          g_native_companions[native_companion_indices[index]].starting)
        (void)refresh_native_companion(native_companion_indices[index]);
    }

    // Check ownership before consuming a protocol that another module can
    // reuse.
    if (!event_channel_current()) {
      DLOGI("event channel stopped or replaced; exiting");
      close(nlfd);
      close(srv);
      return 0;
    }
    // Apply crash decisions before serving new module image requests.
    nl_drain(nlfd);
    if (poll_fds[history_index].revents & POLLNVAL)
      g_exit_history.fail(EBADF);
    else if (poll_fds[history_index].revents & (POLLIN | POLLERR | POLLHUP))
      g_exit_history.drain(query_runtime_snapshot,
                           cancel_unbound_hyos_sessions);
    if (poll_fds[tombstone_watch_index].revents != 0)
      g_crash_monitor.drain();
    maybe_publish_child_snapshot();
    if (poll_fds[0].revents & POLLIN) {
      int client = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
      if (client >= 0) {
        handle_client(client);
        close(client);
      }
    }
  }
}

} // namespace

extern "C" int zygiskd_main() { return run_daemon(); }
