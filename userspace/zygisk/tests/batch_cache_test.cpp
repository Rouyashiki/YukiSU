#include "userspace/zygisk/daemon/catalog.hpp"
#include "userspace/zygisk/daemon/crash_monitor.hpp"
#include "userspace/zygisk/daemon/zygiskd.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <linux/memfd.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

#define DLOGI(...) ((void)0)
#define DLOGE(...) ((void)0)

std::string kModulesDir;
std::vector<std::string> g_retired_companions;

int open_module_path(const char *path, int flags) { return open(path, flags); }

void retire_companions_for_library(const std::string &path) {
  g_retired_companions.push_back(path);
}

yukizygisk::catalog::Catalog g_catalog;
yukizygisk::crash::Monitor g_crash_monitor("/tmp/nonexistent-tombstones",
                                           [](const char *) {});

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

bool recv_fds(int sock, int *out_fds, size_t expected) {
  for (size_t i = 0; i < expected; ++i)
    out_fds[i] = -1;
  size_t offset = 0;
  const auto fail_close = [&]() {
    for (size_t i = 0; i < expected; ++i) {
      if (out_fds[i] >= 0) {
        close(out_fds[i]);
        out_fds[i] = -1;
      }
    }
    return false;
  };
  while (offset < expected) {
    const size_t want =
        std::min<size_t>(expected - offset, zygiskd::kBatchChunkMaxFds);
    char data = 0;
    char cbuf[CMSG_SPACE(sizeof(int) * zygiskd::kBatchChunkMaxFds)]{};
    iovec io{&data, 1};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t r;
    do {
      r = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (r < 0 && errno == EINTR);
    if (r != 1)
      return fail_close();

    size_t got = 0;
    bool bad = (msg.msg_flags & MSG_CTRUNC) != 0;
    for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr;
         c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
          c->cmsg_len < CMSG_LEN(0))
        continue;
      const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const auto *payload =
          reinterpret_cast<const unsigned char *>(CMSG_DATA(c));
      for (size_t j = 0; j < count; ++j) {
        int fd = -1;
        memcpy(&fd, payload + j * sizeof(int), sizeof(int));
        if (fd < 0) {
          bad = true;
          continue;
        }
        if (!bad && got < want)
          out_fds[offset + got] = fd;
        else
          close(fd);
        ++got;
      }
    }
    if (bad || got != want)
      return fail_close();
    offset += want;
  }
  return true;
}

void write_root_file(const fs::path &path, const std::string &bytes) {
  fs::create_directories(path.parent_path());
  const int fd =
      open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  assert(fd >= 0);
  assert(write(fd, bytes.data(), bytes.size()) ==
         static_cast<ssize_t>(bytes.size()));
  assert(fchown(fd, 0, 0) == 0);
  assert(close(fd) == 0);
}

} // namespace

// Pull stage_file_to_memfd / capture_private_dep_state /
// acquire_cached_module_memfd / refresh_cached_module_epochs via generated
// slice.
#include "daemon_cache_slice.inc"

int main() {
  char tmp_template[] = "/tmp/yz-batch-cache-XXXXXX";
  char *base_raw = mkdtemp(tmp_template);
  assert(base_raw != nullptr);
  const fs::path base(base_raw);
  const fs::path state_dir = base / "state";
  const fs::path mods_dir = base / "modules";
  fs::create_directories(state_dir);
  assert(chmod(state_dir.c_str(), 0700) == 0);
  fs::create_directories(mods_dir);
  kModulesDir = mods_dir.string();

  const fs::path mod_a_lib = mods_dir / "mod_a/zygisk/arm64-v8a.so";
  const fs::path mod_b_lib = mods_dir / "mod_b/zygisk/arm64-v8a.so";
  write_root_file(mod_a_lib, "ELF-IMAGE-A-V1");
  write_root_file(mods_dir / "mod_a/zygisk/armeabi-v7a.so", "ELF32-A");
  write_root_file(mod_b_lib, "ELF-IMAGE-B-V1");
  write_root_file(mods_dir / "mod_b/zygisk/libprivate_helper.so", "HELPER");

  const int lock_fd = open((base / "lock").c_str(),
                           O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  assert(lock_fd >= 0);
  std::vector<yukizygisk::catalog::Entry> entries = {
      {1, 0, false, "mod_a", "", mod_a_lib.string(), "", "", "", ""},
      {1, 0, false, "mod_b", "", mod_b_lib.string(), "", "", "", ""},
  };
  assert(g_catalog.initialize(state_dir.string(), 2,
                              "22222222-3333-4444-8555-666666666666", lock_fd,
                              false, &entries));
  assert(g_catalog.publish());

  g_modules.push_back({"mod_a", mod_a_lib.string()});
  g_modules.push_back({"mod_b", mod_b_lib.string()});
  const uint32_t initial_epoch = g_catalog_epoch;
  const uint64_t initial_cookie = current_catalog_cookie();
  assert((initial_cookie >> 32) != 0);
  assert((initial_cookie & 0xffffffffULL) == initial_epoch);

  // First acquire populates sealed O_RDONLY memfd and detects private deps.
  const int fd_a1 = acquire_cached_module_memfd(g_modules[0]);
  const int fd_b1 = acquire_cached_module_memfd(g_modules[1]);
  assert(fd_a1 >= 0 && fd_b1 >= 0 && fd_a1 != fd_b1);
  assert(!g_modules[0].cache.has_private_deps);
  assert(g_modules[1].cache.has_private_deps);

  constexpr int kRequiredSeals =
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  assert((fcntl(fd_a1, F_GETFL) & O_ACCMODE) == O_RDONLY);
  assert((fcntl(fd_a1, F_GET_SEALS) & kRequiredSeals) == kRequiredSeals);

  struct stat st_a1{};
  assert(fstat(fd_a1, &st_a1) == 0);
  const uint32_t epoch_after_populate = g_catalog_epoch;
  assert(epoch_after_populate == initial_epoch);

  // Second acquire hits cache without staging a new memfd or bumping epoch.
  const int fd_a2 = acquire_cached_module_memfd(g_modules[0]);
  struct stat st_a2{};
  assert(fd_a2 == fd_a1 && fstat(fd_a2, &st_a2) == 0 &&
         st_a2.st_ino == st_a1.st_ino);
  assert(g_catalog_epoch == epoch_after_populate);

  // In-place replacement of mod_a invalidates cache and bumps g_catalog_epoch.
  const fs::path replacement = mods_dir / "mod_a/zygisk/arm64-v8a.so.new";
  write_root_file(replacement, "ELF-IMAGE-A-V2-UPDATED-PAYLOAD");
  fs::rename(replacement, mod_a_lib);

  refresh_cached_module_epochs();
  assert(g_modules[0].cache.ro_fd == -1);
  assert(g_catalog_epoch == epoch_after_populate + 1);
  const uint32_t epoch_after_refresh = g_catalog_epoch;

  const int fd_a3 = acquire_cached_module_memfd(g_modules[0]);
  struct stat st_a3{};
  assert(fd_a3 >= 0 && fstat(fd_a3, &st_a3) == 0 &&
         st_a3.st_ino != st_a1.st_ino);
  assert(!g_retired_companions.empty() &&
         g_retired_companions.back() == mod_a_lib.string());
  assert(g_catalog_epoch >= epoch_after_refresh);

  // Modifying a private sub-dependency .so without touching mod_b's root .so
  // must also invalidate mod_b's cache and advance the catalog cookie.
  const uint64_t cookie_before_helper = current_catalog_cookie();
  write_root_file(mods_dir / "mod_b/zygisk/libprivate_helper.so",
                  "HELPER-UPDATED-PAYLOAD-V2");
  refresh_cached_module_epochs();
  assert(g_modules[1].cache.ro_fd == -1);
  assert(current_catalog_cookie() != cookie_before_helper);
  assert((current_catalog_cookie() >> 32) == (cookie_before_helper >> 32));
  const int fd_b2 = acquire_cached_module_memfd(g_modules[1]);
  assert(fd_b2 >= 0 && g_modules[1].cache.has_private_deps);

  // Adding a private dependency under a preserved reproducible directory mtime
  // must still invalidate mod_a's cache and flip has_private_deps to true.
  const uint64_t cookie_before_repro = current_catalog_cookie();
  const struct stat saved_dir_st = g_modules[0].cache.dir_stat;
  write_root_file(mods_dir / "mod_a/zygisk/libnew_dep.so", "NEW-DEP-V1");
  const timespec preserved[2] = {saved_dir_st.st_atim, saved_dir_st.st_mtim};
  assert(utimensat(AT_FDCWD, (mods_dir / "mod_a/zygisk").c_str(), preserved,
                   0) == 0);
  refresh_cached_module_epochs();
  assert(g_modules[0].cache.ro_fd == -1);
  assert(current_catalog_cookie() != cookie_before_repro);
  const int fd_a4 = acquire_cached_module_memfd(g_modules[0]);
  assert(fd_a4 >= 0 && g_modules[0].cache.has_private_deps);

  // A reboot-required catalog must advertise cookie 0 to disable premap reuse.
  for (const auto &entry : fs::directory_iterator(state_dir))
    fs::remove(entry.path());
  std::vector<yukizygisk::catalog::Entry> restart_entries = entries;
  assert(!g_catalog.initialize(state_dir.string(), 2,
                               "22222222-3333-4444-8555-666666666666", lock_fd,
                               true, &restart_entries));
  assert(g_catalog.reboot_required());
  assert(current_catalog_cookie() == 0);

  // Multi-chunk SCM_RIGHTS send_fds/recv_fds across kBatchChunkMaxFds (21 fds).
  int pair[2]{-1, -1};
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
  constexpr size_t kTotalFds = 21;
  std::vector<int> src_fds(kTotalFds, -1);
  std::vector<ino_t> src_inos(kTotalFds, 0);
  for (size_t i = 0; i < kTotalFds; ++i) {
    src_fds[i] =
        static_cast<int>(syscall(__NR_memfd_create, "chunk", MFD_CLOEXEC));
    assert(src_fds[i] >= 0);
    struct stat st{};
    assert(fstat(src_fds[i], &st) == 0);
    src_inos[i] = st.st_ino;
  }

  std::thread sender([&]() {
    const uint32_t marker = 0x595a4241U;
    assert(write(pair[0], &marker, sizeof(marker)) == sizeof(marker));
    assert(send_fds(pair[0], src_fds.data(), src_fds.size()));
    const uint32_t tail = 0x5441494cU;
    assert(write(pair[0], &tail, sizeof(tail)) == sizeof(tail));
  });

  uint32_t marker = 0;
  assert(read(pair[1], &marker, sizeof(marker)) == sizeof(marker) &&
         marker == 0x595a4241U);
  std::vector<int> dst_fds(kTotalFds, -1);
  assert(recv_fds(pair[1], dst_fds.data(), dst_fds.size()));
  uint32_t tail = 0;
  assert(read(pair[1], &tail, sizeof(tail)) == sizeof(tail) &&
         tail == 0x5441494cU);
  sender.join();

  for (size_t i = 0; i < kTotalFds; ++i) {
    struct stat st{};
    assert(dst_fds[i] >= 0 && fstat(dst_fds[i], &st) == 0 &&
           st.st_ino == src_inos[i]);
    close(dst_fds[i]);
    close(src_fds[i]);
  }
  close(pair[0]);
  close(pair[1]);
  g_modules.clear();
  close(lock_fd);
  fs::remove_all(base);

  std::puts("PASS: daemon sealed memfd cache, private-dep probe, epoch "
            "invalidation and multi-chunk SCM_RIGHTS batch transport");
  return 0;
}
