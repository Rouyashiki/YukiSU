#include "connector_runtime.hpp"
#include "hyos_runtime.hpp"
#include "linker_runtime.hpp"
#include "load_config.hpp"
#include "log.hpp"
#include "module_exceptions.hpp"
#include "native_module_binding.hpp"
#include "text_cow_discard.hpp"
#include "userspace/zygisk/endpoint.hpp"
#include "zn_image_scope.hpp"
#include "zn_symbol_table.hpp"
#include "zygiskd.hpp"
#include <yukiconnector.hpp>
#include <yukilinker.hpp>

#include "uapi/yukizygisk.h"
#include "zygisk_next_api.h"

#include "checked_storage.hpp"
#include "process_maps.hpp"

#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>

namespace {

#define LOGE(...) ZLOGE(__VA_ARGS__)
#define LOGI(...) ZLOGI(__VA_ARGS__)

constexpr int kApiVersion3 = 3;
constexpr int kApiVersion4 = ZYGISK_NEXT_API_VERSION;
constexpr int kSuccess = ZN_SUCCESS;
constexpr int kFailed = ZN_FAILED;
constexpr uint32_t kHandleMagic = 0x595a4e31u;
constexpr int kHyosSessionTimeoutMs = 2000;
constexpr int kHyosProbeTimeoutMs = 7000;
constexpr int kHyosProbeRetryMs = 50;

using ZdRequest = zygiskd::Request;

struct ModuleHandle {
  uint32_t magic = kHandleMagic;
  yukizygisk::NativeModuleBinding binding;
  yukizygisk::linker::Library library;
  uint64_t device = 0;
  uint64_t inode = 0;
  yukizygisk::FixedText<zygiskd::kNativeModuleNameMax> module_id;
  bool early = false;
  bool reported = false;
  bool hyos_registered = false;
  bool initialized = false;
};

struct InlineHookRecord {
  void *target = nullptr;
  const void *owner = nullptr;
  void *handler = nullptr;
};

yukizygisk::CheckedVector<ModuleHandle *> g_loaded_modules;
yukizygisk::CheckedVector<InlineHookRecord> g_native_inline_hooks;
yz_config g_yz_config = yukizygisk::config::defaults;
uint32_t g_runtime_generation = 0;
uintptr_t g_loader_base = 0;
uintptr_t g_self_base = 0;
size_t g_self_size = 0;
bool g_loader_unmap_safe = false;
int g_early_packet_fd = -1;
bool g_hyos_probe_complete = false;

bool read_all(int fd, void *buf, size_t n) {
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

bool write_all(int fd, const void *buf, size_t n) {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w <= 0)
      return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

int recv_fd(int sock, bool *message_received = nullptr) {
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
  if (message_received != nullptr)
    *message_received = true;
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c))
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      int fd = -1;
      memcpy(&fd, CMSG_DATA(c), sizeof(fd));
      return fd;
    }
  return -1;
}

int connect_zygiskd() { return yukizygisk::endpoint::connect(); }

using HyosClock = std::chrono::steady_clock;
using HyosDeadline = HyosClock::time_point;

HyosDeadline make_hyos_deadline(int timeout_ms = kHyosSessionTimeoutMs) {
  return HyosClock::now() + std::chrono::milliseconds(timeout_ms);
}

bool wait_socket_event_until(int fd, short event,
                             const HyosDeadline &deadline) {
  for (;;) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              HyosClock::now());
    if (remaining.count() <= 0)
      return false;
    pollfd descriptor{fd, event, 0};
    const int result =
        poll(&descriptor, 1,
             static_cast<int>(std::max<int64_t>(1, remaining.count())));
    if (result < 0 && errno == EINTR)
      continue;
    return result == 1 && (descriptor.revents & event) != 0;
  }
}

bool send_packet_until(int fd, const void *buffer, size_t size,
                       const HyosDeadline &deadline) {
  const auto *data = static_cast<const uint8_t *>(buffer);
  while (size > 0) {
    const ssize_t sent = send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent > 0) {
      data += sent;
      size -= static_cast<size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR)
      continue;
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        wait_socket_event_until(fd, POLLOUT, deadline))
      continue;
    return false;
  }
  return true;
}

bool receive_byte_until(int fd, uint8_t *value, const HyosDeadline &deadline) {
  for (;;) {
    const ssize_t received = recv(fd, value, sizeof(*value), MSG_DONTWAIT);
    if (received == sizeof(*value))
      return true;
    if (received < 0 && errno == EINTR)
      continue;
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        wait_socket_event_until(fd, POLLIN, deadline))
      continue;
    return false;
  }
}

int recv_fd_until(int sock, const HyosDeadline &deadline,
                  bool *message_received = nullptr) {
  for (;;) {
    char data = 0;
    char control[CMSG_SPACE(sizeof(int))] = {};
    iovec io{&data, sizeof(data)};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    const ssize_t result =
        recvmsg(sock, &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (result > 0) {
      if (message_received != nullptr)
        *message_received = true;
      for (cmsghdr *header = CMSG_FIRSTHDR(&message); header != nullptr;
           header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET ||
            header->cmsg_type != SCM_RIGHTS ||
            header->cmsg_len < CMSG_LEN(sizeof(int)))
          continue;
        int received_fd = -1;
        memcpy(&received_fd, CMSG_DATA(header), sizeof(received_fd));
        return received_fd;
      }
      return -1;
    }
    if (result < 0 && errno == EINTR)
      continue;
    if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        wait_socket_event_until(sock, POLLIN, deadline))
      continue;
    return -1;
  }
}

int connect_zygiskd_for_hyos(const HyosDeadline &deadline) {
  return yukizygisk::endpoint::connect(deadline, true);
}

int request_fd(ZdRequest req, uint32_t arg) {
  int sock = connect_zygiskd();
  if (sock < 0)
    return -1;
  uint8_t op = static_cast<uint8_t>(req);
  bool ok = write_all(sock, &op, 1) && write_all(sock, &arg, sizeof(arg));
  int fd = ok ? recv_fd(sock) : -1;
  close(sock);
  return fd;
}

int open_hyos_control_session_once(const HyosDeadline &outer_deadline) {
  const HyosDeadline deadline = std::min(outer_deadline, make_hyos_deadline());
  const int socket = connect_zygiskd_for_hyos(deadline);
  if (socket < 0)
    return -1;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::OpenHyosControlSession);
  const int session = send_packet_until(socket, &op, sizeof(op), deadline)
                          ? recv_fd_until(socket, deadline)
                          : -1;
  close(socket);
  return session;
}

int open_hyos_control_session() {
  if (g_hyos_probe_complete)
    return open_hyos_control_session_once(make_hyos_deadline());

  using Clock = std::chrono::steady_clock;
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(kHyosProbeTimeoutMs);
  for (;;) {
    const int session = open_hyos_control_session_once(deadline);
    if (session >= 0) {
      g_hyos_probe_complete = true;
      return session;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              Clock::now());
    if (remaining.count() <= 0)
      return -1;
    const int delay = static_cast<int>(
        std::min<int64_t>(remaining.count(), kHyosProbeRetryMs));
    int result;
    do {
      result = poll(nullptr, 0, delay);
    } while (result < 0 && errno == EINTR);
    if (result < 0)
      return -1;
  }
}

int request_fd_from_hyos_session(ZdRequest request, uint32_t argument) {
  if (!yukizygisk::hyos::in_specialized_child())
    return -1;
  uint8_t frame[sizeof(uint8_t) + sizeof(argument)];
  frame[0] = static_cast<uint8_t>(request);
  memcpy(frame + sizeof(uint8_t), &argument, sizeof(argument));
  yukizygisk::hyos::lock_child_control_session();
  const int session = yukizygisk::hyos::child_control_session();
  if (session < 0) {
    yukizygisk::hyos::unlock_child_control_session();
    return -1;
  }
  const HyosDeadline deadline = make_hyos_deadline();
  bool response_received = false;
  const bool sent = send_packet_until(session, frame, sizeof(frame), deadline);
  const int fd =
      sent ? recv_fd_until(session, deadline, &response_received) : -1;
  if (!sent || !response_received)
    yukizygisk::hyos::invalidate_child_control_session();
  yukizygisk::hyos::unlock_child_control_session();
  return fd;
}

bool report_hyos_callback(uint32_t module_index) {
  if (!yukizygisk::hyos::in_specialized_child())
    return false;
  uint8_t frame[sizeof(uint8_t) + sizeof(module_index)];
  frame[0] = static_cast<uint8_t>(ZdRequest::ReportHyosCallback);
  memcpy(frame + sizeof(uint8_t), &module_index, sizeof(module_index));
  yukizygisk::hyos::lock_child_control_session();
  const int session = yukizygisk::hyos::child_control_session();
  if (session < 0) {
    yukizygisk::hyos::unlock_child_control_session();
    return false;
  }
  const HyosDeadline deadline = make_hyos_deadline();
  uint8_t ack = 0;
  const bool sent = send_packet_until(session, frame, sizeof(frame), deadline);
  const bool received = sent && receive_byte_until(session, &ack, deadline);
  if (!sent || !received)
    yukizygisk::hyos::invalidate_child_control_session();
  yukizygisk::hyos::unlock_child_control_session();
  return received && ack != 0;
}

void load_config() {
  if (g_early_packet_fd >= 0)
    g_yz_config = yukizygisk::config::early_config(g_early_packet_fd);
  (void)yukizygisk::config::read_runtime(&g_yz_config);
}

void restore_native_load_policy() {
  int s = connect_zygiskd();
  if (s < 0) {
    LOGE("native load policy restore: zygiskd unavailable");
    return;
  }
  uint8_t op = static_cast<uint8_t>(ZdRequest::RestoreLoadPolicy);
  uint8_t ok = 0;
  bool sent = write_all(s, &op, 1) && read_all(s, &ok, sizeof(ok));
  close(s);
  if (!sent)
    LOGE("native load policy restore: request failed");
  else
    LOGI("native load policy restore: ok=%u", ok ? 1U : 0U);
}

std::string_view basename_of(std::string_view path) noexcept {
  const size_t pos = path.find_last_of('/');
  if (pos != std::string_view::npos)
    path.remove_prefix(pos + 1);
  return path;
}

std::string_view clean_map_path(std::string_view path) noexcept {
  constexpr char kDeleted[] = " (deleted)";
  if (path.size() > sizeof(kDeleted) - 1 &&
      std::char_traits<char>::compare(path.data() + path.size() -
                                          (sizeof(kDeleted) - 1),
                                      kDeleted, sizeof(kDeleted) - 1) == 0)
    path.remove_suffix(sizeof(kDeleted) - 1);
  return path;
}

bool self_exe_path(yukizygisk::CheckedString &out,
                   int *error = nullptr) noexcept {
  if (error != nullptr)
    *error = 0;
  char buf[PATH_MAX];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf));
  if (n <= 0) {
    out.clear();
    return true;
  }
  if (static_cast<size_t>(n) == sizeof(buf)) {
    if (error != nullptr)
      *error = ENAMETOOLONG;
    return false;
  }
  if (!out.try_assign(clean_map_path({buf, static_cast<size_t>(n)}))) {
    if (error != nullptr)
      *error = ENOMEM;
    return false;
  }
  return true;
}

bool target_matches(const zygiskd::NativeModuleInfo &info,
                    std::string_view exe_path, std::string_view exe_base) {
  if (info.target[0] == '\0')
    return false;
  if (info.target_type == YZ_NATIVE_TARGET_NAME)
    return exe_base == info.target;
  if (info.target_type == YZ_NATIVE_TARGET_PATH)
    return exe_path == info.target;
  return false;
}

bool request_native_info(uint32_t idx, zygiskd::NativeModuleInfo *info) {
  int sock = connect_zygiskd();
  if (sock < 0) {
    LOGE("native module info: zygiskd unavailable idx=%u", idx);
    return false;
  }
  uint8_t op = static_cast<uint8_t>(ZdRequest::GetNativeModuleInfo);
  bool ok = write_all(sock, &op, 1) && write_all(sock, &idx, sizeof(idx)) &&
            read_all(sock, info, sizeof(*info));
  close(sock);
  if (!ok)
    LOGE("native module info: request failed idx=%u", idx);
  return ok;
}

uint32_t request_runtime_generation() {
  int sock = connect_zygiskd();
  if (sock < 0)
    return 0;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::GetRuntimeGeneration);
  const uint8_t kind = YZ_RUNTIME_KIND_NATIVE;
  uint32_t generation = 0;
  if (!write_all(sock, &op, sizeof(op)) ||
      !write_all(sock, &kind, sizeof(kind)) ||
      !read_all(sock, &generation, sizeof(generation)))
    generation = 0;
  close(sock);
  return generation;
}

bool report_native_injection(uint32_t idx) {
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  if (g_runtime_generation == 0)
    g_runtime_generation = request_runtime_generation();
  if (g_runtime_generation == 0)
    return false;
  int sock = connect_zygiskd();
  if (sock < 0) {
    LOGE("native injection report: zygiskd unavailable idx=%u", idx);
    return false;
  }
  uint8_t op = static_cast<uint8_t>(ZdRequest::ReportNativeInjection);
  uint8_t ok = 0;
  bool sent =
      write_all(sock, &op, 1) && write_all(sock, &idx, sizeof(idx)) &&
      write_all(sock, &g_runtime_generation, sizeof(g_runtime_generation)) &&
      read_all(sock, &ok, sizeof(ok));
  close(sock);
  if (!sent)
    LOGE("native injection report: request failed idx=%u", idx);
  else
    LOGI("native injection report: idx=%u ok=%u", idx, ok ? 1U : 0U);
  return sent && ok != 0;
}

ModuleHandle *find_loaded_module(std::string_view module_id) {
  for (auto *h : g_loaded_modules) {
    if (h != nullptr && h->module_id == module_id)
      return h;
  }
  return nullptr;
}

bool has_pending_early_report() {
  for (auto *h : g_loaded_modules) {
    if (h != nullptr && h->initialized && h->early && !h->reported &&
        (!yukizygisk::hyos::available() || h->hyos_registered))
      return true;
  }
  return false;
}

bool map_from_base(void *base_addr, yukizygisk::MapInfo *out, int &error) {
  uintptr_t base = reinterpret_cast<uintptr_t>(base_addr);
  auto maps = yukizygisk::MapInfo::Scan(&error);
  if (error)
    return false;
  if (base == 0) {
    yukizygisk::CheckedString exe;
    if (!self_exe_path(exe, &error) || exe.empty())
      return false;
    for (const auto &m : maps) {
      if (m.inode != 0 && m.offset == 0 && clean_map_path(m.path) == exe) {
        *out = m;
        return true;
      }
    }
    return false;
  }
  auto select_header = [&](const yukizygisk::MapInfo &m) -> bool {
    if (m.offset == 0) {
      *out = m;
      return true;
    }
    const bool has_load_base = m.start >= m.offset;
    const uintptr_t load_base = has_load_base ? m.start - m.offset : 0;
    const yukizygisk::MapInfo *best_preceding = nullptr;
    for (const auto &h : maps) {
      if (h.inode == m.inode && h.dev == m.dev && h.offset == 0) {
        if (has_load_base && h.start == load_base) {
          *out = h;
          return true;
        }
        if (h.start <= m.start &&
            (best_preceding == nullptr || h.start > best_preceding->start))
          best_preceding = &h;
      }
    }
    *out = best_preceding != nullptr ? *best_preceding : m;
    return true;
  };
  for (const auto &m : maps) {
    if (base >= m.start && base < m.end) {
      if (m.inode == 0)
        return false;
      return select_header(m);
    }
  }
  for (const auto &m : maps) {
    if (m.inode != 0 && m.start >= m.offset && m.start - m.offset == base)
      return select_header(m);
  }
  return false;
}

bool path_matches_map(std::string_view want,
                      std::string_view map_path) noexcept {
  if (want.empty())
    return false;
  constexpr std::string_view kDeleted = " (deleted)";
  if (map_path.size() > kDeleted.size() &&
      std::char_traits<char>::compare(map_path.data() + map_path.size() -
                                          kDeleted.size(),
                                      kDeleted.data(), kDeleted.size()) == 0)
    map_path.remove_suffix(kDeleted.size());
  if (map_path == want)
    return true;
  const size_t slash = map_path.rfind('/');
  const std::string_view base =
      slash == std::string_view::npos
          ? map_path
          : std::string_view(map_path.data() + slash + 1,
                             map_path.size() - slash - 1);
  if (base == want)
    return true;
  if (want[0] == '/')
    return false;
  return map_path.size() > want.size() &&
         std::char_traits<char>::compare(map_path.data() + map_path.size() -
                                             want.size(),
                                         want.data(), want.size()) == 0 &&
         map_path[map_path.size() - want.size() - 1] == '/';
}
struct NativePltBinding {
  static constexpr size_t kMaxNodeOriginalSlots = 4;
  struct ChainNode {
    void *handler = nullptr;
    void *previous = nullptr;
    uintptr_t original_slots[kMaxNodeOriginalSlots]{};
    uint8_t original_slot_count = 0;

    [[nodiscard]] bool has_original_slot(uintptr_t slot) const noexcept {
      if (slot == 0)
        return false;
      for (uint8_t i = 0; i < original_slot_count; ++i) {
        if (original_slots[i] == slot)
          return true;
      }
      return false;
    }

    bool record_original_slot(uintptr_t slot) noexcept {
      if (slot == 0 || has_original_slot(slot))
        return true;
      if (original_slot_count >= kMaxNodeOriginalSlots)
        return false;
      original_slots[original_slot_count++] = slot;
      return true;
    }
  };
  static ChainNode make_chain_node(void *handler, void *previous,
                                   uintptr_t orig_slot) noexcept {
    ChainNode node{handler, previous};
    (void)node.record_original_slot(orig_slot);
    return node;
  }
  yukiplt::NamedImage image;
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedString symbol;
  void *baseline_original = nullptr;
  yukizygisk::CheckedVector<ChainNode> chain;
  yukiplt::HookHandle handle;
  yukiplt::OperationDiagnostic install;
  yukiplt::OperationDiagnostic restore;
  uint64_t system_dlpi_adds = 0;
  uint64_t system_dlpi_subs = 0;
  uint64_t system_phdr_digest = 0;
  int recovery = 0;
  bool has_system_dlpi_counters = false;
  bool has_system_phdr_digest = false;
};
yukizygisk::CheckedVector<std::unique_ptr<NativePltBinding>> g_native_plt;

bool same_native_image(const yukiplt::NamedImage &left,
                       const yukiplt::NamedImage &right) {
  return left.image.load_bias == right.image.load_bias &&
         left.image.phdr_table == right.image.phdr_table &&
         left.image.phdr_count == right.image.phdr_count &&
         left.image.instance_token == right.image.instance_token &&
         left.path == right.path;
}

bool native_original_aliases_slot(void **original,
                                  bool use_captured_maps = false) noexcept {
  if (original == nullptr)
    return false;
  const uintptr_t address = yukizygisk::linker::untag_address(original);
  for (const auto &candidate : g_native_plt) {
    if (yukizygisk::linker::handle_owns_slot_address(candidate->handle, address,
                                                     use_captured_maps))
      return true;
  }
  return false;
}

bool should_keep_native_plt_recovery(
    const yukiplt::HookHandle &handle, int prior_recovery,
    const yukiplt::Error &error,
    const yukiplt::OperationDiagnostic &diag) noexcept {
  if (!handle.valid())
    return false;
  if (error.code == yukiplt::ErrorCode::kIndeterminate)
    return true;
  if (prior_recovery == 0)
    return false;
  return error.code != yukiplt::ErrorCode::kSlotModifiedExternally ||
         diag.residual_page_count != 0 || diag.rollback_failed;
}

void retire_invalidated_native_plt_binding(size_t existing_index) noexcept {
  auto &existing = *g_native_plt[existing_index];
  if (existing.handle.valid()) {
    const int prior_recovery = existing.recovery;
    const auto retire_error = yukizygisk::linker::unhook_with_captured_maps(
        existing.handle, &existing.restore);
    yukiconnector::stealth::set_recovery(
        existing.recovery,
        should_keep_native_plt_recovery(existing.handle, prior_recovery,
                                        retire_error, existing.restore));
  }
  if (!existing.handle.valid() && existing.recovery == 0) {
    g_native_plt.erase(g_native_plt.begin() +
                       static_cast<ptrdiff_t>(existing_index));
  }
}

void capture_native_system_plt_identity(const yukiplt::NamedImage &target,
                                        uint64_t &out_adds, uint64_t &out_subs,
                                        bool &has_counters,
                                        uint64_t &out_digest,
                                        bool &has_digest) noexcept {
  struct IdentityCtx {
    const yukiplt::NamedImage *target = nullptr;
    uint64_t adds = 0;
    uint64_t subs = 0;
    uint64_t digest = 0;
    bool has_counters = false;
    bool has_digest = false;
  } ctx{&target};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t size, void *raw) -> int {
        auto &state = *static_cast<IdentityCtx *>(raw);
        if (!state.has_counters)
          state.has_counters = yukizygisk::linker::extract_dlpi_counters(
              info, size, state.adds, state.subs);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        const auto &img = *state.target;
        if (img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
            img.image.phdr_table == info->dlpi_phdr &&
            img.image.phdr_count == info->dlpi_phnum &&
            std::string_view(img.path.c_str()) == path) {
          state.digest = yukizygisk::linker::hash_phdr_table(info->dlpi_phdr,
                                                             info->dlpi_phnum);
          state.has_digest = true;
          return 1;
        }
        return 0;
      },
      &ctx);
  has_counters = ctx.has_counters;
  if (ctx.has_counters) {
    out_adds = ctx.adds;
    out_subs = ctx.subs;
  }
  has_digest = ctx.has_digest;
  if (ctx.has_digest)
    out_digest = ctx.digest;
}

bool is_native_system_plt_image_live(const yukiplt::NamedImage &target,
                                     bool has_digest,
                                     uint64_t digest) noexcept {
  struct LiveCheckCtx {
    const yukiplt::NamedImage *target = nullptr;
    uint64_t digest = 0;
    bool has_digest = false;
    bool matched = false;
    bool visited = false;
  } ctx{&target, digest, has_digest};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) -> int {
        auto &state = *static_cast<LiveCheckCtx *>(raw);
        state.visited = true;
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        const auto &img = *state.target;
        if (img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
            img.image.phdr_table == info->dlpi_phdr &&
            img.image.phdr_count == info->dlpi_phnum &&
            std::string_view(img.path.c_str()) == path &&
            (!state.has_digest ||
             yukizygisk::linker::hash_phdr_table(
                 info->dlpi_phdr, info->dlpi_phnum) == state.digest)) {
          state.matched = true;
          return 1;
        }
        return 0;
      },
      &ctx);
  return !ctx.visited || ctx.matched;
}

void prune_unloaded_system_plt_bindings() noexcept {
  constexpr uint8_t kPruneUnloaded = 0;
  constexpr uint8_t kPruneLive = 1;
  constexpr uint8_t kPruneAbaReloaded = 2;
  const size_t total = g_native_plt.size();
  bool has_system = false;
  for (size_t i = 0; i < total; ++i) {
    if (g_native_plt[i]->image.image.instance_token == 0) {
      has_system = true;
      break;
    }
  }
  if (!has_system)
    return;
  uint8_t stack_alive[64]{};
  yukizygisk::CheckedVector<uint8_t> heap_alive;
  uint8_t *alive = stack_alive;
  if (total > 64) {
    if (!heap_alive.try_resize(total))
      return;
    alive = heap_alive.data();
  }
  for (size_t i = 0; i < total; ++i) {
    if (g_native_plt[i]->image.image.instance_token != 0)
      alive[i] = kPruneLive;
  }
  struct LiveScanContext {
    uint8_t *alive = nullptr;
    size_t count = 0;
    uint64_t dlpi_adds = 0;
    uint64_t dlpi_subs = 0;
    bool has_dlpi_counters = false;
    bool visited = false;
  } ctx{alive, total};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t info_size, void *data) -> int {
        auto &state = *static_cast<LiveScanContext *>(data);
        state.visited = true;
        if (!state.has_dlpi_counters)
          state.has_dlpi_counters = yukizygisk::linker::extract_dlpi_counters(
              info, info_size, state.dlpi_adds, state.dlpi_subs);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        uint64_t digest = 0;
        bool digest_computed = false;
        for (size_t i = 0; i < state.count; ++i) {
          if (state.alive[i] != kPruneUnloaded)
            continue;
          const auto &binding = *g_native_plt[i];
          const auto &img = binding.image;
          if (img.image.instance_token == 0 &&
              img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
              img.image.phdr_table == info->dlpi_phdr &&
              img.image.phdr_count == info->dlpi_phnum &&
              std::string_view(img.path.c_str()) == path) {
            if (binding.has_system_phdr_digest) {
              if (!digest_computed) {
                digest = yukizygisk::linker::hash_phdr_table(info->dlpi_phdr,
                                                             info->dlpi_phnum);
                digest_computed = true;
              }
              if (digest != binding.system_phdr_digest)
                continue;
            }
            state.alive[i] = kPruneLive;
          }
        }
        return 0;
      },
      &ctx);
  if (!ctx.visited)
    return;
  for (size_t i = 0; i < total; ++i) {
    if (alive[i] != kPruneLive)
      continue;
    auto &binding = *g_native_plt[i];
    if (binding.image.image.instance_token != 0 || !binding.handle.valid() ||
        binding.recovery != 0)
      continue;
    const bool have_counters =
        ctx.has_dlpi_counters && binding.has_system_dlpi_counters;
    if (have_counters && (binding.system_dlpi_adds == ctx.dlpi_adds ||
                          binding.system_dlpi_subs == ctx.dlpi_subs))
      continue;
    void *const top_handler =
        binding.chain.empty() ? nullptr : binding.chain.back().handler;
    if (top_handler != nullptr && yukizygisk::linker::handle_all_slots_equal(
                                      binding.handle, top_handler)) {
      if (ctx.has_dlpi_counters) {
        binding.system_dlpi_adds = ctx.dlpi_adds;
        binding.system_dlpi_subs = ctx.dlpi_subs;
        binding.has_system_dlpi_counters = true;
      }
    } else if (yukizygisk::linker::handle_slots_aba_reloaded(
                   binding.handle, binding.image.image, top_handler,
                   have_counters)) {
      alive[i] = kPruneAbaReloaded;
    }
  }
  bool pruned = false;
  for (size_t i = total; i > 0; --i) {
    const uint8_t state = alive[i - 1];
    if (state == kPruneLive)
      continue;
    auto &binding = *g_native_plt[i - 1];
    if (binding.handle.valid()) {
      if (state == kPruneAbaReloaded) {
        (void)yukiplt::abandon(binding.handle);
        yukiconnector::stealth::set_recovery(binding.recovery,
                                             binding.handle.valid());
      } else {
        const int prior_recovery = binding.recovery;
        const auto error = yukiplt::unhook_diagnosed(binding.handle, nullptr, 0,
                                                     &binding.restore);
        yukiconnector::stealth::set_recovery(
            binding.recovery,
            should_keep_native_plt_recovery(binding.handle, prior_recovery,
                                            error, binding.restore));
      }
    }
    if (!binding.handle.valid() && binding.recovery == 0) {
      g_native_plt.erase(g_native_plt.begin() + static_cast<ptrdiff_t>(i - 1));
      pruned = true;
    }
  }
  if (pruned)
    yukiconnector::stealth::invalidate_fork_cache();
}

yukiplt::Result<yukiplt::NamedImage> system_plt_image(void *address) {
  const uintptr_t query = yukizygisk::linker::untag_address(address);
  if (address != nullptr && query == 0)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kInvalidArgument);
  if (address != nullptr) {
    auto containing =
        yukiplt::find_image_containing(reinterpret_cast<void *>(query));
    if (containing ||
        containing.error().code != yukiplt::ErrorCode::kImageNotFound)
      return containing;
  }
  auto images = yukiplt::find_images({address == nullptr
                                          ? yukiplt::ImageMatch::kMainExecutable
                                          : yukiplt::ImageMatch::kLoadBias,
                                      nullptr, query});
  if (images) {
    if (images.value().size() != 1)
      return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
    return std::move(images.value()[0]);
  }
  if (address == nullptr ||
      images.error().code != yukiplt::ErrorCode::kImageNotFound)
    return images.error();

  struct PageAlignedLookup {
    uintptr_t query = 0;
    size_t page_size = 4096;
    size_t matches = 0;
    yukiplt::NamedImage found;
    yukiplt::Error error;
  } ctx{query, yukizygisk::linker::runtime_page_size()};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) -> int {
        auto &state = *static_cast<PageAlignedLookup *>(raw);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const yukiplt::ImageView view{static_cast<uintptr_t>(info->dlpi_addr),
                                      info->dlpi_phdr, info->dlpi_phnum, 0};
        if (!yukizygisk::linker::image_contains_vma_address(
                view, state.query, state.page_size, true))
          return 0;
        ++state.matches;
        if (state.matches != 1)
          return 0;
        auto copied = yukizygisk::copy_plt_image(
            view, info->dlpi_name != nullptr ? info->dlpi_name : "");
        if (!copied) {
          state.error = copied.error();
          return 1;
        }
        state.found = std::move(copied.value());
        return 0;
      },
      &ctx);
  if (!ctx.error.ok())
    return ctx.error;
  if (ctx.matches == 0)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kImageNotFound);
  if (ctx.matches != 1)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
  return std::move(ctx.found);
}

yukiplt::Result<yukiplt::NamedImage>
native_plt_image(void *address, yukizygisk::linker::PrivateImagePtr &pin) {
  if (address != nullptr) {
    auto exact_priv = yukizygisk::linker::private_image(address, false);
    if (!exact_priv)
      return exact_priv.error();
    if (exact_priv.value()) {
      pin = std::move(exact_priv.value());
      return yukizygisk::copy_plt_image(pin->named);
    }
    const uintptr_t query = yukizygisk::linker::untag_address(address);
    if (query == 0)
      return yukiplt::Error::Make(yukiplt::ErrorCode::kInvalidArgument);
    auto exact_sys =
        yukiplt::find_image_containing(reinterpret_cast<void *>(query));
    if (exact_sys ||
        exact_sys.error().code != yukiplt::ErrorCode::kImageNotFound)
      return exact_sys;
    auto fallback_priv = yukizygisk::linker::private_image(address, true);
    if (!fallback_priv)
      return fallback_priv.error();
    if (fallback_priv.value()) {
      pin = std::move(fallback_priv.value());
      return yukizygisk::copy_plt_image(pin->named);
    }
  }
  return system_plt_image(address);
}

bool is_native_internal_loader_image(const yukiplt::ImageView &view) noexcept {
  if (g_loader_base == 0)
    return false;
  const size_t page_size = yukizygisk::linker::runtime_page_size();
  return view.instance_token != 0
             ? yukizygisk::linker::image_contains_vma_address(
                   view, g_loader_base, page_size, true)
             : yukizygisk::linker::live_system_image_contains_address(
                   view, g_loader_base, page_size, true);
}

void recover_native_plt();

int api_plt_hook(void *base_addr, const char *symbol, void *hook_handler,
                 void **original) noexcept {
  if (yukiconnector::stealth::recovery_pending())
    recover_native_plt();
  struct PostRecoveryGuard {
    PostRecoveryGuard() = default;
    PostRecoveryGuard(const PostRecoveryGuard &) = delete;
    PostRecoveryGuard &operator=(const PostRecoveryGuard &) = delete;
    PostRecoveryGuard(PostRecoveryGuard &&) = delete;
    PostRecoveryGuard &operator=(PostRecoveryGuard &&) = delete;
    ~PostRecoveryGuard() {
      if (yukiconnector::stealth::recovery_pending())
        recover_native_plt();
    }
  } post_recovery;
  yukiconnector::stealth::Operation operation;
  if (!operation || symbol == nullptr || *symbol == '\0' ||
      hook_handler == nullptr ||
      yukizygisk::untag_plt_address(hook_handler) == 0 ||
      (original != nullptr &&
       (yukizygisk::untag_plt_address(original) == 0 ||
        reinterpret_cast<uintptr_t>(original) % alignof(void *) != 0)))
    return kFailed;
  yukizygisk::linker::PrivateImagePtr pin;
  auto image = native_plt_image(base_addr, pin);
  if (!image) {
    LOGE("PLT discovery: %s errno=%d", yukiplt::error_name(image.error().code),
         image.error().sys_errno);
    return kFailed;
  }
  if (is_native_internal_loader_image(image.value().image))
    return kFailed;
  prune_unloaded_system_plt_bindings();
  const auto captured = yukiconnector::stealth::capture_maps();
  if (!captured.ok()) {
    LOGE("PLT maps: %s errno=%d", yukiplt::error_name(captured.code),
         captured.sys_errno);
    return kFailed;
  }
  const uintptr_t orig_slot =
      original != nullptr ? yukizygisk::untag_plt_address(original) : 0;
  if (original != nullptr &&
      (!yukizygisk::hyos::original_output_allowed(original) ||
       native_original_aliases_slot(original, true)))
    return kFailed;
  size_t existing_index = g_native_plt.size();
  for (size_t i = 0; i < g_native_plt.size(); ++i) {
    const auto &candidate = g_native_plt[i];
    if (original != nullptr && orig_slot == yukizygisk::untag_plt_address(
                                                &candidate->baseline_original))
      return kFailed;
    if (same_native_image(candidate->image, image.value()) &&
        candidate->symbol == symbol) {
      if (candidate->recovery || !candidate->handle.valid() ||
          candidate->chain.empty())
        return kFailed;
      existing_index = i;
    }
  }
  const auto slot_conflicts_surviving_chain =
      [&](const NativePltBinding &existing, size_t surviving_count) noexcept {
        if (orig_slot == 0)
          return false;
        for (size_t m = 0; m < surviving_count; ++m) {
          if (existing.chain[m].has_original_slot(orig_slot))
            return true;
        }
        return false;
      };
  const auto slot_conflicts_other_live_binding =
      [&](size_t self_index, void *write_value) noexcept {
        if (orig_slot == 0)
          return false;
        for (size_t idx = 0; idx < g_native_plt.size(); ++idx) {
          if (idx == self_index)
            continue;
          const auto &other = *g_native_plt[idx];
          for (const auto &node : other.chain) {
            if (node.has_original_slot(orig_slot) &&
                (other.symbol != symbol || node.previous != write_value))
              return true;
          }
        }
        return false;
      };
  if (existing_index < g_native_plt.size()) {
    auto &existing = *g_native_plt[existing_index];
    const auto &top = existing.chain.back();
    if (hook_handler == existing.baseline_original) {
      void *const prior_top = top.handler;
      if (slot_conflicts_other_live_binding(existing_index, prior_top))
        return kFailed;
      const auto error = yukizygisk::linker::unhook_with_captured_maps(
          existing.handle, &existing.restore);
      yukiconnector::stealth::set_recovery(
          existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                                 existing.handle.valid());
      LOGI("PLT unhook: path=%s symbol=%s result=%s errno=%d recovery=%d",
           existing.image.path.c_str(), symbol, yukiplt::error_name(error.code),
           error.sys_errno, existing.recovery);
      const bool ok = error.ok();
      if (ok && original != nullptr)
        __atomic_store_n(original, prior_top, __ATOMIC_RELEASE);
      if (!existing.handle.valid() && existing.recovery == 0) {
        g_native_plt.erase(g_native_plt.begin() +
                           static_cast<ptrdiff_t>(existing_index));
      }
      return ok ? kSuccess : kFailed;
    }
    if (hook_handler == top.handler) {
      if (slot_conflicts_surviving_chain(existing, existing.chain.size() - 1) ||
          slot_conflicts_other_live_binding(existing_index, top.previous))
        return kFailed;
      if (orig_slot != 0 && !top.has_original_slot(orig_slot) &&
          top.original_slot_count >= NativePltBinding::kMaxNodeOriginalSlots)
        return kFailed;
      if (!yukizygisk::linker::handle_all_slots_equal(existing.handle,
                                                      hook_handler, true)) {
        yukiplt::RecoveryDiagnostic rec{};
        const bool custom_invalidated =
            yukiplt::query_recovery(existing.handle, &rec).ok() &&
            rec.image_invalidated;
        const bool system_unloaded =
            existing.image.image.instance_token == 0 &&
            !is_native_system_plt_image_live(existing.image,
                                             existing.has_system_phdr_digest,
                                             existing.system_phdr_digest);
        if (custom_invalidated || system_unloaded) {
          retire_invalidated_native_plt_binding(existing_index);
        }
        return kFailed;
      }
      (void)existing.chain.back().record_original_slot(orig_slot);
      if (original != nullptr)
        __atomic_store_n(original, top.previous, __ATOMIC_RELEASE);
      return kSuccess;
    }
    for (size_t i = 0; i + 1 < existing.chain.size(); ++i) {
      if (existing.chain[i].handler != hook_handler)
        continue;
      if (slot_conflicts_surviving_chain(existing, i + 1) ||
          slot_conflicts_other_live_binding(existing_index, top.handler))
        return kFailed;
      void *prev_handler = nullptr;
      yukiplt::SlotReport first_slot{};
      const auto error = yukizygisk::linker::rebind_with_captured_maps(
          existing.handle, hook_handler, &prev_handler, &existing.install,
          &first_slot);
      yukiconnector::stealth::set_recovery(
          existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                                 existing.handle.valid());
      LOGI("PLT rollback: path=%s symbol=%s result=%s cause=%s errno=%d "
           "recovery=%d",
           existing.image.path.c_str(), symbol, yukiplt::error_name(error.code),
           yukiplt::error_cause_name(existing.install.cause), error.sys_errno,
           existing.recovery);
      const bool committed_all =
          error.ok() || (error.code == yukiplt::ErrorCode::kIndeterminate &&
                         first_slot.status == yukiplt::SlotStatus::kInstalled);
      if (committed_all) {
        while (existing.chain.size() > i + 1)
          existing.chain.pop_back();
        if (original != nullptr) {
          __atomic_store_n(original, yukiplt::load_original(&prev_handler),
                           __ATOMIC_RELEASE);
        }
      }
      if (!error.ok()) {
        if (error.code == yukiplt::ErrorCode::kImageInvalidated)
          retire_invalidated_native_plt_binding(existing_index);
        return kFailed;
      }
      return kSuccess;
    }
    if (slot_conflicts_surviving_chain(existing, existing.chain.size()) ||
        slot_conflicts_other_live_binding(existing_index, top.handler))
      return kFailed;
    if (!existing.chain.try_reserve_extra(1)) {
      LOGE("PLT rebind preparation: OutOfMemory");
      return kFailed;
    }
    void *prev_handler = nullptr;
    yukiplt::SlotReport first_slot{};
    const auto error = yukizygisk::linker::rebind_with_captured_maps(
        existing.handle, hook_handler,
        original != nullptr ? original : &prev_handler, &existing.install,
        &first_slot);
    yukiconnector::stealth::set_recovery(
        existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                               existing.handle.valid());
    const bool committed_all =
        error.ok() || (error.code == yukiplt::ErrorCode::kIndeterminate &&
                       first_slot.status == yukiplt::SlotStatus::kInstalled);
    if (committed_all) {
      void *const linked_prev = original != nullptr
                                    ? yukiplt::load_original(original)
                                    : yukiplt::load_original(&prev_handler);
      existing.chain.emplace_reserved(NativePltBinding::make_chain_node(
          hook_handler, linked_prev, orig_slot));
    }
    LOGI("PLT chain: path=%s symbol=%s result=%s cause=%s errno=%d recovery=%d",
         existing.image.path.c_str(), symbol, yukiplt::error_name(error.code),
         yukiplt::error_cause_name(existing.install.cause), error.sys_errno,
         existing.recovery);
    if (error.code == yukiplt::ErrorCode::kImageInvalidated)
      retire_invalidated_native_plt_binding(existing_index);
    return error.ok() ? kSuccess : kFailed;
  }

  bool has_shared_orig = false;
  void *expected_shared_orig = nullptr;
  if (orig_slot != 0) {
    for (const auto &other : g_native_plt) {
      for (size_t m = 0; m < other->chain.size(); ++m) {
        if (!other->chain[m].has_original_slot(orig_slot))
          continue;
        if (other->symbol != symbol || m != 0)
          return kFailed;
        if (has_shared_orig && other->chain[m].previous != expected_shared_orig)
          return kFailed;
        has_shared_orig = true;
        expected_shared_orig = other->chain[m].previous;
      }
    }
  }
  auto binding = yukizygisk::try_make_unique<NativePltBinding>();
  if (!binding) {
    LOGE("PLT preparation: OutOfMemory");
    return kFailed;
  }
  binding->image = std::move(image.value());
  binding->pin = std::move(pin);
  if (!binding->symbol.try_assign(symbol) || !binding->chain.try_reserve(1) ||
      !g_native_plt.try_reserve_extra(1)) {
    LOGE("PLT preparation: OutOfMemory");
    return kFailed;
  }
  if (binding->image.image.instance_token == 0) {
    capture_native_system_plt_identity(
        binding->image, binding->system_dlpi_adds, binding->system_dlpi_subs,
        binding->has_system_dlpi_counters, binding->system_phdr_digest,
        binding->has_system_phdr_digest);
  }
  const bool write_direct = original != nullptr;
  void **const hook_out = write_direct ? original : &binding->baseline_original;
  yukiplt::SymbolHookOptions hook_opts{};
  if (has_shared_orig) {
    hook_opts.require_original = true;
    hook_opts.expected_original = expected_shared_orig;
  }
  size_t slot_count = 0;
  auto result = yukizygisk::linker::hook_symbol(
      yukiconnector::stealth::maps_cache(), binding->image,
      binding->symbol.c_str(), hook_handler, hook_out, &binding->install,
      &slot_count, hook_opts);
  if (!result.ok() && !result.handle.valid() &&
      yukizygisk::linker::is_retryable_maps_cache_error(result.error,
                                                        binding->install)) {
    prune_unloaded_system_plt_bindings();
    if (binding->image.image.instance_token == 0) {
      capture_native_system_plt_identity(
          binding->image, binding->system_dlpi_adds, binding->system_dlpi_subs,
          binding->has_system_dlpi_counters, binding->system_phdr_digest,
          binding->has_system_phdr_digest);
    }
    if (yukiconnector::stealth::capture_maps().ok()) {
      result = yukizygisk::linker::hook_symbol(
          yukiconnector::stealth::maps_cache(), binding->image,
          binding->symbol.c_str(), hook_handler, hook_out, &binding->install,
          &slot_count, hook_opts);
    }
  }
  binding->handle = std::move(result.handle);
  const bool published =
      binding->install.stage >= yukiplt::OperationStage::kCommit &&
      binding->install.raise_errno == 0;
  if (published && write_direct)
    __atomic_store_n(&binding->baseline_original,
                     yukiplt::load_original(original), __ATOMIC_RELEASE);
  if (result.ok() || (binding->handle.valid() && published)) {
    binding->chain.emplace_reserved(NativePltBinding::make_chain_node(
        hook_handler, yukiplt::load_original(&binding->baseline_original),
        orig_slot));
  }
  yukiconnector::stealth::set_recovery(binding->recovery,
                                       !result.ok() && binding->handle.valid());
  LOGI("PLT hook: path=%s symbol=%s slots=%zu result=%s cause=%s errno=%d "
       "recovery=%d",
       binding->image.path.c_str(), symbol, slot_count,
       yukiplt::error_name(result.error.code),
       yukiplt::error_cause_name(binding->install.cause),
       result.error.sys_errno, binding->recovery);
  if (binding->handle.valid())
    g_native_plt.emplace_reserved(std::move(binding));
  return result.ok() ? kSuccess : kFailed;
}

void recover_native_plt() {
  {
    yukiconnector::stealth::Operation operation(
        yukiconnector::stealth::Access::Recover);
    if (!operation)
      return;
    for (size_t i = g_native_plt.size(); i > 0; --i) {
      auto &binding = g_native_plt[i - 1];
      if (!binding->recovery)
        continue;
      const auto error = yukiconnector::stealth::unhook(
          binding->handle, nullptr, 0, &binding->restore);
      const bool still_indeterminate =
          binding->handle.valid() &&
          (error.code != yukiplt::ErrorCode::kSlotModifiedExternally ||
           binding->restore.residual_page_count != 0 ||
           binding->restore.rollback_failed);
      yukiconnector::stealth::set_recovery(binding->recovery,
                                           still_indeterminate);
      LOGI("native PLT recovery: symbol=%s result=%s errno=%d consumed=%d",
           binding->symbol.c_str(), yukiplt::error_name(error.code),
           error.sys_errno, binding->restore.handle_consumed);
      if (!binding->handle.valid() && binding->recovery == 0) {
        g_native_plt.erase(g_native_plt.begin() +
                           static_cast<ptrdiff_t>(i - 1));
      }
    }
  }
  (void)yukiconnector::unwind_bridge::recover();
}

int api_inline_hook(void *target, void *addr, void **original) {
  if (target == nullptr || addr == nullptr ||
      (original != nullptr &&
       reinterpret_cast<uintptr_t>(original) % alignof(void *) != 0)) {
    LOGE("inline hook: invalid args target=%p handler=%p", target, addr);
    return kFailed;
  }
  if (yukiconnector::stealth::recovery_pending())
    recover_native_plt();
  yukiconnector::stealth::Operation operation;
  if (!operation) {
    LOGE("inline hook: install failed target=%p handler=%p "
         "reason=operation_rejected",
         target, addr);
    return kFailed;
  }
  yukizygisk::linker::PrivateImagePtr pin;
  auto image = native_plt_image(__builtin_return_address(0), pin);
  if (!image || image.value().image.load_bias == 0)
    return kFailed;
  const void *owner =
      reinterpret_cast<const void *>(image.value().image.load_bias);
  const uintptr_t handler_canon =
      reinterpret_cast<uintptr_t>(addr) & ~uintptr_t{1};
  for (const auto &entry : g_native_inline_hooks) {
    if (entry.target == target && entry.owner == owner &&
        (reinterpret_cast<uintptr_t>(entry.handler) & ~uintptr_t{1}) ==
            handler_canon) {
      LOGE("inline hook: install failed target=%p handler=%p "
           "reason=already_hooked",
           target, addr);
      return kFailed;
    }
  }
  if (!g_native_inline_hooks.try_reserve_extra(1))
    return kFailed;
  const char *reason = nullptr;
  if (!yukizygisk::connector::chain_hook(target, addr, original, true,
                                         &reason)) {
    LOGE("inline hook: install failed target=%p handler=%p reason=%s", target,
         addr, reason != nullptr ? reason : "unknown");
    return kFailed;
  }
  g_native_inline_hooks.emplace_reserved(InlineHookRecord{target, owner, addr});
  LOGI("inline hook: installed target=%p handler=%p original=%p", target, addr,
       original != nullptr ? yukiplt::load_original(original) : nullptr);
  return kSuccess;
}

int api_inline_unhook(void *target) {
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation || target == nullptr)
    return kFailed;
  yukizygisk::linker::PrivateImagePtr pin;
  auto image = native_plt_image(__builtin_return_address(0), pin);
  if (!image || image.value().image.load_bias == 0)
    return kFailed;
  const void *owner =
      reinterpret_cast<const void *>(image.value().image.load_bias);
  for (size_t i = g_native_inline_hooks.size(); i > 0; --i) {
    const auto &record = g_native_inline_hooks[i - 1];
    if (record.target != target || record.owner != owner)
      continue;
    if (!yukizygisk::connector::chain_unhook(target, record.handler))
      return kFailed;
    g_native_inline_hooks.erase(g_native_inline_hooks.begin() +
                                static_cast<ptrdiff_t>(i - 1));
    return kSuccess;
  }
  return kFailed;
}

struct ResolvedImageView {
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedString resolved_path;
  ElfW(Phdr) phdr_storage[64] {};
  yukiihook_c_image_view view{};
  uintptr_t base = 0;
};

uintptr_t image_base_from_phdrs(uintptr_t load_bias, const ElfW(Phdr) * phdrs,
                                size_t phnum) {
  if (phdrs == nullptr || phnum == 0)
    return load_bias;
  uintptr_t min_vaddr = UINTPTR_MAX;
  for (size_t i = 0; i < phnum; ++i) {
    if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_vaddr < min_vaddr)
      min_vaddr = static_cast<uintptr_t>(phdrs[i].p_vaddr);
  }
  if (min_vaddr == UINTPTR_MAX)
    return load_bias;
  const long raw_ps = sysconf(_SC_PAGESIZE);
  const uintptr_t ps = raw_ps > 0 ? static_cast<uintptr_t>(raw_ps) : 4096U;
  return load_bias + (min_vaddr & ~(ps - 1U));
}

int build_view_from_linker_map(const yukizygisk::MapInfo &m,
                               ResolvedImageView *out) {
  // AT_BASE identifies the process-lifetime interpreter. Other file mappings
  // have neither loaded segment layout nor loader-protected ownership.
  const uintptr_t linker_base = getauxval(AT_BASE);
  if (linker_base == 0 || m.start != linker_base)
    return ENOENT;
  if ((m.perms & PROT_READ) == 0 || m.end <= m.start)
    return ENOENT;
  const uintptr_t map_base = m.start - m.offset;
  if (m.offset != 0 || map_base != m.start ||
      m.end - map_base < sizeof(ElfW(Ehdr)))
    return ENOENT;
  const auto *eh = reinterpret_cast<const ElfW(Ehdr) *>(map_base);
  constexpr uint8_t kWantClass = sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32;
  if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
      eh->e_ident[EI_CLASS] != kWantClass || eh->e_phoff == 0 ||
      eh->e_phentsize != sizeof(ElfW(Phdr)) || eh->e_phnum == 0 ||
      eh->e_phnum > 64)
    return ENOENT;
  const uint64_t ph_bytes =
      static_cast<uint64_t>(eh->e_phnum) * sizeof(ElfW(Phdr));
  if (eh->e_phoff > m.end - map_base ||
      ph_bytes > (m.end - map_base) - eh->e_phoff)
    return ENOENT;
  const auto *src_phdrs =
      reinterpret_cast<const ElfW(Phdr) *>(map_base + eh->e_phoff);
  std::memcpy(out->phdr_storage, src_phdrs, static_cast<size_t>(ph_bytes));
  uintptr_t load_bias = map_base;
  for (size_t i = 0; i < eh->e_phnum; ++i) {
    if (out->phdr_storage[i].p_type == PT_LOAD &&
        out->phdr_storage[i].p_offset == 0) {
      load_bias =
          map_base - static_cast<uintptr_t>(out->phdr_storage[i].p_vaddr);
      break;
    }
  }
  if (!out->resolved_path.try_assign(clean_map_path(m.path)))
    return ENOMEM;
  out->pin = {};
  out->view = {};
  out->view.struct_size = sizeof(out->view);
  out->view.flags = YUKIIHOOK_C_IMAGE_FLAG_SYSTEM;
  out->view.load_bias = load_bias;
  out->view.program_headers = out->phdr_storage;
  out->view.program_header_count = eh->e_phnum;
  out->view.name =
      out->resolved_path.empty() ? nullptr : out->resolved_path.c_str();
  out->base = image_base_from_phdrs(load_bias, out->phdr_storage, eh->e_phnum);
  return 0;
}

int build_view_from_plt_image(const yukiplt::NamedImage &named,
                              yukizygisk::linker::PrivateImagePtr pin,
                              std::string_view fallback_path,
                              ResolvedImageView *out) {
  const auto *src_phdrs =
      reinterpret_cast<const ElfW(Phdr) *>(named.image.phdr_table);
  const size_t phnum = named.image.phdr_count;
  if (src_phdrs == nullptr || phnum == 0 || phnum > 64)
    return ENOENT;
  if (!pin)
    std::memcpy(out->phdr_storage, src_phdrs, phnum * sizeof(ElfW(Phdr)));
  const yukiplt_c_image plt_img{
      named.image.load_bias,
      pin ? static_cast<const void *>(src_phdrs)
          : static_cast<const void *>(out->phdr_storage),
      named.image.phdr_count,
      named.image.instance_token,
  };
  yukizygisk::CheckedString resolved_path;
  if (!resolved_path.try_assign(!named.path.empty() ? clean_map_path(named.path)
                                                    : fallback_path))
    return ENOMEM;
  const uint32_t img_flags =
      pin ? YUKIIHOOK_C_IMAGE_FLAG_PRIVATE : YUKIIHOOK_C_IMAGE_FLAG_SYSTEM;
  const char *view_name =
      resolved_path.empty() ? nullptr : resolved_path.c_str();
  const auto status = yukiconnector_c_view_from_plt_image(
      &plt_img, view_name, img_flags, &out->view);
  if (status != YUKICONNECTOR_C_OK)
    return status == YUKICONNECTOR_C_OUT_OF_MEMORY ? ENOMEM : ENOENT;
  out->pin = std::move(pin);
  out->resolved_path = std::move(resolved_path);
  out->base = image_base_from_phdrs(
      out->view.load_bias,
      reinterpret_cast<const ElfW(Phdr) *>(out->view.program_headers),
      out->view.program_header_count);
  return 0;
}

int image_resource_error(yukiplt::Error error) noexcept {
  if (error.code == yukiplt::ErrorCode::kOutOfMemory ||
      error.sys_errno == ENOMEM)
    return ENOMEM;
  if (error.code == yukiplt::ErrorCode::kOutOfBounds ||
      error.code == yukiplt::ErrorCode::kIntegerOverflow)
    return EOVERFLOW;
  return ENOENT;
}

int resolve_system_image_from_base_addr(void *base_addr,
                                        const char *fallback_hint,
                                        ResolvedImageView *out,
                                        bool exact_only = false) {
  yukizygisk::linker::PrivateImagePtr pin;
  yukiplt::Result<yukiplt::NamedImage> img =
      yukiplt::Error::Make(yukiplt::ErrorCode::kImageNotFound);
  if (exact_only) {
    const uintptr_t query = yukizygisk::linker::untag_address(base_addr);
    if (base_addr != nullptr && query == 0)
      return ENOENT;
    if (query != 0)
      img = yukiplt::find_image_containing(reinterpret_cast<void *>(query));
  } else {
    img = system_plt_image(base_addr);
  }
  std::string_view fallback = fallback_hint != nullptr
                                  ? clean_map_path(fallback_hint)
                                  : std::string_view{};
  yukizygisk::MapInfo info{};
  int error = 0;
  if (!img) {
    error = image_resource_error(img.error());
    if (error != ENOENT)
      return error;
  } else {
    if (img.value().path.empty() && map_from_base(base_addr, &info, error) &&
        !info.path.empty())
      fallback = clean_map_path(info.path);
    if (error)
      return error;
    error =
        build_view_from_plt_image(img.value(), std::move(pin), fallback, out);
    if (error != ENOENT)
      return error;
  }
  if (exact_only ||
      reinterpret_cast<uintptr_t>(base_addr) != getauxval(AT_BASE))
    return ENOENT;
  if (map_from_base(base_addr, &info, error))
    return build_view_from_linker_map(info, out);
  return error ? error : ENOENT;
}

bool path_ends_with_basename(std::string_view candidate,
                             std::string_view basename) noexcept {
  return candidate.size() > basename.size() &&
         candidate[candidate.size() - basename.size() - 1] == '/' &&
         std::char_traits<char>::compare(candidate.data() + candidate.size() -
                                             basename.size(),
                                         basename.data(), basename.size()) == 0;
}

int resolve_system_image_from_path(const char *path, ResolvedImageView *out) {
  const std::string_view want = path;
  struct PhdrMatchCtx {
    std::string_view want;
    ElfW(Phdr) *phdrs = nullptr;
    size_t phnum = 0;
    uintptr_t load_bias = 0;
    yukizygisk::CheckedString name;
    int error = 0;
    bool matched = false;
  } phdr_ctx{want, out->phdr_storage, 0, 0, {}, 0, false};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) noexcept -> int {
        auto *ctx = static_cast<PhdrMatchCtx *>(raw);
        if (ctx->matched || info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0 || info->dlpi_phnum > 64 ||
            info->dlpi_name == nullptr || info->dlpi_name[0] == '\0')
          return 0;
        if (!path_matches_map(ctx->want, info->dlpi_name))
          return 0;
        ctx->phnum = static_cast<size_t>(info->dlpi_phnum);
        std::memcpy(ctx->phdrs, info->dlpi_phdr,
                    ctx->phnum * sizeof(ElfW(Phdr)));
        if (!ctx->name.try_assign(clean_map_path(info->dlpi_name))) {
          ctx->error = ENOMEM;
          return 1;
        }
        ctx->load_bias = static_cast<uintptr_t>(info->dlpi_addr);
        ctx->matched = true;
        return 1;
      },
      &phdr_ctx);
  if (phdr_ctx.error)
    return phdr_ctx.error;
  if (phdr_ctx.matched) {
    out->pin = {};
    out->view = {};
    out->resolved_path = std::move(phdr_ctx.name);
    out->view.struct_size = sizeof(out->view);
    out->view.flags = YUKIIHOOK_C_IMAGE_FLAG_SYSTEM;
    out->view.load_bias = phdr_ctx.load_bias;
    out->view.program_headers = out->phdr_storage;
    out->view.program_header_count = phdr_ctx.phnum;
    out->view.name = out->resolved_path.c_str();
    out->base = image_base_from_phdrs(out->view.load_bias, out->phdr_storage,
                                      phdr_ctx.phnum);
    return 0;
  }

  constexpr std::string_view kLinkerName =
      sizeof(void *) == 8 ? "linker64" : "linker";
  constexpr std::string_view kSystemLinkerPath =
      sizeof(void *) == 8 ? "/system/bin/linker64" : "/system/bin/linker";
  void *linker_base = reinterpret_cast<void *>(getauxval(AT_BASE));
  if (linker_base != nullptr) {
    if (want == kLinkerName) {
      const int error =
          resolve_system_image_from_base_addr(linker_base, path, out);
      if (error != ENOENT)
        return error;
    } else if (path_ends_with_basename(want, kLinkerName)) {
      yukizygisk::MapInfo info{};
      int error = 0;
      if (map_from_base(linker_base, &info, error)) {
        if (path_matches_map(want, info.path) ||
            (want == kSystemLinkerPath &&
             path_matches_map(kLinkerName, info.path)))
          return build_view_from_linker_map(info, out);
        return ENOENT;
      }
      if (error)
        return error;
    }
  }
  return ENOENT;
}

ZnSymbolResolver *api_new_symbol_resolver(const char *path, void *base_addr) {
  ResolvedImageView target{};
  yukiconnector_c_error_info error{};
  std::unique_ptr<ZnSymbolResolver> resolver;
  auto reset_target = [&]() noexcept {
    target.pin = {};
    target.resolved_path.clear();
    target.view = {};
    target.base = 0;
  };
  auto collect = [&]() noexcept -> int {
    resolver = yukizygisk::zn::create_symbol_table(
        target.resolved_path, target.base, target.view,
        yukizygisk::connector::enumerate_image_symbols, error);
    if (resolver)
      return 0;
    if (error.status == YUKICONNECTOR_C_OUT_OF_MEMORY)
      return ENOMEM;
    if (error.status == YUKICONNECTOR_C_BUFFER_TOO_SMALL)
      return EOVERFLOW;
    return error.sys_errno ? error.sys_errno : EIO;
  };
  const int status = yukizygisk::zn::resolve_target(
      path, base_addr,
      [&](void *address, const char *hint) noexcept -> int {
        reset_target();
        auto exact_priv = yukizygisk::linker::private_image(address, false);
        if (!exact_priv)
          return image_resource_error(exact_priv.error());
        if (exact_priv.value()) {
          const auto &pin = exact_priv.value();
          const int result = build_view_from_plt_image(
              pin->named, pin, hint ? clean_map_path(hint) : std::string_view{},
              &target);
          if (result != ENOENT)
            return result ? result : collect();
        }
        reset_target();
        const int exact_sys = yukizygisk::zn::with_system_image_scope(
            yukilinker_c_core_system_iterate_phdr, [&]() noexcept {
              const int result = resolve_system_image_from_base_addr(
                  address, hint, &target, true);
              return result ? result : collect();
            });
        if (exact_sys != ENOENT)
          return exact_sys;
        reset_target();
        auto fallback_priv = yukizygisk::linker::private_image(address, true);
        if (!fallback_priv)
          return image_resource_error(fallback_priv.error());
        if (fallback_priv.value()) {
          const auto &pin = fallback_priv.value();
          const int result = build_view_from_plt_image(
              pin->named, pin, hint ? clean_map_path(hint) : std::string_view{},
              &target);
          if (result != ENOENT)
            return result ? result : collect();
        }
        reset_target();
        return yukizygisk::zn::with_system_image_scope(
            yukilinker_c_core_system_iterate_phdr, [&]() noexcept {
              const int result = resolve_system_image_from_base_addr(
                  address, hint, &target, false);
              return result ? result : collect();
            });
      },
      [&](const char *name) noexcept -> int {
        reset_target();
        auto snapshot = yukizygisk::linker::private_images();
        if (!snapshot)
          return image_resource_error(snapshot.error());
        for (const auto &pin : snapshot.value()) {
          if (!pin || !path_matches_map(name, pin->named.path))
            continue;
          const int result =
              build_view_from_plt_image(pin->named, pin, {}, &target);
          if (result != ENOENT)
            return result ? result : collect();
        }
        reset_target();
        return yukizygisk::zn::with_system_image_scope(
            yukilinker_c_core_system_iterate_phdr, [&]() noexcept {
              const int result = resolve_system_image_from_path(name, &target);
              return result ? result : collect();
            });
      });
  if (status) {
    LOGE("symbol resolver: path=%s base=%p errno=%d status=%d source=%u "
         "raw=%d stage=%u",
         path != nullptr ? path : "(none)", base_addr, status, error.status,
         error.source, error.raw_code, error.stage);
    errno = status;
    return nullptr;
  }
  LOGI("symbol resolver: path=%s base=0x%lx symbols=%zu",
       resolver->path.c_str(), static_cast<unsigned long>(resolver->base),
       resolver->symbol_count);
  return resolver.release();
}

using yukizygisk::zn::api_for_each_symbols;
using yukizygisk::zn::api_free_symbol_resolver;
using yukizygisk::zn::api_get_base_address;

void *api_symbol_lookup(ZnSymbolResolver *resolver, const char *name,
                        bool prefix, size_t *size) {
  if (resolver == nullptr || name == nullptr)
    return nullptr;
  size_t length = 0;
  void *addr =
      yukizygisk::zn::api_symbol_lookup(resolver, name, prefix, &length);
  if (addr) {
    if (size)
      *size = length;
    LOGI("symbol lookup: hit path=%s name=%s prefix=%u addr=%p size=%zu",
         resolver->path.c_str(), name, prefix ? 1U : 0U, addr, length);
  } else {
    LOGE("symbol lookup: miss path=%s name=%s prefix=%u symbols=%zu",
         resolver->path.c_str(), name, prefix ? 1U : 0U,
         resolver->symbol_count);
  }
  return addr;
}

int api_connect_companion(void *handle) {
  auto *h = static_cast<ModuleHandle *>(handle);
  if (h == nullptr || h->magic != kHandleMagic) {
    LOGE("connect companion: invalid handle=%p", handle);
    return -1;
  }
  const auto binding = h->binding.load();
  if (h->early && !binding.has_companion) {
    LOGE("connect companion: unavailable for early module id=%s",
         h->module_id.c_str());
    return -1;
  }
  const bool hyos_child = yukizygisk::hyos::in_specialized_child();
  int fd = hyos_child
               ? request_fd_from_hyos_session(ZdRequest::ConnectNativeCompanion,
                                              binding.index)
               : request_fd(ZdRequest::ConnectNativeCompanion, binding.index);
  if (!hyos_child)
    LOGI("connect companion: idx=%u fd=%d", binding.index, fd);
  return fd;
}

const ZygiskNextRuntime *api_get_runtime() {
  return yukizygisk::hyos::runtime();
}

const ZygiskNextAPI g_api = {
    .pltHook = api_plt_hook,
    .inlineHook = api_inline_hook,
    .inlineUnhook = api_inline_unhook,
    .newSymbolResolver = api_new_symbol_resolver,
    .freeSymbolResolver = api_free_symbol_resolver,
    .getBaseAddress = api_get_base_address,
    .symbolLookup = api_symbol_lookup,
    .forEachSymbols = api_for_each_symbols,
    .connectCompanion = api_connect_companion,
    .getRuntime = api_get_runtime,
};

bool request_native_module_count(uint32_t *count, bool quiet) {
  int sock = connect_zygiskd();
  if (sock < 0) {
    if (!quiet)
      LOGE("native core: zygiskd unavailable");
    return false;
  }
  uint8_t op = static_cast<uint8_t>(ZdRequest::GetNativeModuleCount);
  uint32_t value = 0;
  if (!write_all(sock, &op, 1) || !read_all(sock, &value, sizeof(value))) {
    close(sock);
    if (!quiet)
      LOGE("native core: module count request failed");
    return false;
  }
  close(sock);
  *count = value;
  return true;
}

auto module_id_of(const zygiskd::NativeModuleInfo &info) noexcept {
  return yukizygisk::FixedText(info.module_id);
}

bool load_native_module_from_fd(const zygiskd::NativeModuleInfo &info,
                                uint32_t idx, int lib_fd, bool early) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("native module load barrier: idx=%u errno=%d", idx, external.error());
    if (lib_fd >= 0)
      close(lib_fd);
    return false;
  }
  const auto module_id = module_id_of(info);
  const yukizygisk::FixedText lib_path(info.lib_path);
  if (module_id.empty() || lib_path.empty()) {
    if (lib_fd >= 0)
      close(lib_fd);
    LOGE("native core: invalid module info idx=%u early=%u", idx,
         early ? 1U : 0U);
    return false;
  }

  if (const auto *existing = find_loaded_module(module_id)) {
    if (lib_fd >= 0)
      close(lib_fd);
    LOGI("native core: retained id=%s initialized=%u", module_id.c_str(),
         existing->initialized);
    return existing->initialized;
  }
  if (lib_fd < 0) {
    LOGE("native core: invalid library fd id=%s idx=%u", module_id.c_str(),
         idx);
    return false;
  }

  struct stat identity{};
  if (fstat(lib_fd, &identity) != 0) {
    const int error = errno;
    LOGE("native core: library identity failed id=%s idx=%u: %s",
         module_id.c_str(), idx, strerror(error));
    close(lib_fd);
    return false;
  }
  for (const auto *loaded : g_loaded_modules) {
    if (loaded->device == identity.st_dev && loaded->inode == identity.st_ino) {
      LOGE("native core: library fd already initialized by id=%s, rejecting "
           "id=%s",
           loaded->module_id.c_str(), module_id.c_str());
      close(lib_fd);
      return false;
    }
  }

  auto pending = yukizygisk::try_make_unique<ModuleHandle>();
  if (!pending || !g_loaded_modules.try_reserve_extra(1)) {
    close(lib_fd);
    errno = ENOMEM;
    return false;
  }
  pending->binding.publish(idx, info.has_companion != 0);
  pending->device = identity.st_dev;
  pending->inode = identity.st_ino;
  pending->module_id = module_id;
  pending->early = early;
  g_loaded_modules.emplace_reserved(pending.get());
  auto *handle = pending.release();
  const bool loaded =
      handle->library.open(lib_fd, lib_path.c_str(), -1, false, true, false);
  close(lib_fd);
  const auto retire_failed = [&] {
    if (handle->library.close()) {
      g_loaded_modules.pop_back();
      delete handle;
    }
  };
  if (!loaded) {
    LOGE("native core: module load failed id=%s idx=%u", module_id.c_str(),
         idx);
    retire_failed();
    return false;
  }
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  auto *mod =
      reinterpret_cast<ZygiskNextModule *>(handle->library.symbol("zn_module"));
  if (!mod) {
    retire_failed();
    return false;
  }
  if ((mod->target_api_version != kApiVersion3 &&
       mod->target_api_version != kApiVersion4) ||
      mod->onModuleLoaded == nullptr) {
    LOGE("native core: unsupported module id=%s idx=%u api=%d entry=%p",
         module_id.c_str(), idx, mod->target_api_version, mod->onModuleLoaded);
    retire_failed();
    return false;
  }

  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  LOGI("native module onModuleLoaded: %s early=%u", module_id.c_str(),
       early ? 1U : 0U);
  const size_t registrations_before =
      yukizygisk::hyos::registered_module_count();
  yukizygisk::hyos::begin_module_registration(&handle->binding,
                                              &handle->library);
  bool callback_completed = false;
  {
    yukizygisk::linker::Execution execution(handle->library);
    if (!execution) {
      yukizygisk::hyos::end_module_registration(false);
      return false;
    }
    if (!handle->library.is_private() &&
        !yukiconnector::unwind_bridge::attach(
            reinterpret_cast<const void *>(mod->onModuleLoaded), nullptr)) {
      LOGE("native module %s system unwind bridge attach failed",
           module_id.c_str());
      if (yukiconnector::stealth::recovery_pending())
        (void)yukiconnector::unwind_bridge::recover();
    }
    callback_completed = yukizygisk::module_exceptions::on_module_loaded(
        mod->onModuleLoaded, handle, &g_api);
  }
  yukizygisk::hyos::end_module_registration(callback_completed);
  recover_native_plt();
  if (!callback_completed) {
    // Hooks and other side effects may still refer to this library and handle.
    LOGE("native module onModuleLoaded threw: id=%s idx=%u; retained, HyperOS "
         "registrations discarded, success not reported",
         module_id.c_str(), idx);
    return false;
  }
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  handle->hyos_registered =
      yukizygisk::hyos::registered_module_count() > registrations_before;
  handle->initialized = true;
  // Callback and companion registrations retain their library and Core.
  LOGI("native module handle retained: %s backend=%s", module_id.c_str(),
       handle->library.is_private() ? "PRIVATE" : "SYSTEM");
  LOGI("native module loaded: %s early=%u", module_id.c_str(), early ? 1U : 0U);
  if (!early && !yukizygisk::hyos::available())
    handle->reported = report_native_injection(idx);
  return true;
}

bool early_packet_entry_to_info(const yz_early_native_packet_entry &entry,
                                zygiskd::NativeModuleInfo *info) {
  yz_early_native_entry module = entry.module;
  module.module_id[YZ_NATIVE_MODULE_ID_MAX - 1] = '\0';
  module.target[YZ_NATIVE_TARGET_VALUE_MAX - 1] = '\0';
  module.lib_path[YZ_NATIVE_MODULE_PATH_MAX - 1] = '\0';
  if (entry.fd < 0)
    return false;
  if (module.target_type != YZ_NATIVE_TARGET_NAME &&
      module.target_type != YZ_NATIVE_TARGET_PATH)
    return false;
  if (module.module_id[0] == '\0' || module.target[0] == '\0' ||
      module.lib_path[0] == '\0')
    return false;

  *info = {};
  info->target_type = module.target_type;
  info->has_companion = 0;
  (void)snprintf(info->module_id, sizeof(info->module_id), "%s",
                 module.module_id);
  (void)snprintf(info->target, sizeof(info->target), "%s", module.target);
  (void)snprintf(info->lib_path, sizeof(info->lib_path), "%s", module.lib_path);
  return true;
}

void load_early_modules() {
  int packet_fd = g_early_packet_fd;
  if (packet_fd < 0)
    return;
  g_early_packet_fd = -1;

  yz_bootstrap_packet_header hdr{};
  if (lseek(packet_fd, 0, SEEK_SET) != 0 ||
      !read_all(packet_fd, &hdr, sizeof(hdr)) ||
      hdr.magic != YZ_BOOTSTRAP_PACKET_MAGIC ||
      hdr.version != YZ_BOOTSTRAP_PACKET_VERSION ||
      hdr.header_size != sizeof(hdr) ||
      hdr.entry_size != sizeof(yz_early_native_packet_entry) ||
      hdr.count > YZ_NATIVE_TARGET_MAX) {
    LOGE("native core: invalid early packet fd=%d", packet_fd);
    close(packet_fd);
    return;
  }

  LOGI("native core: early packet modules=%u", hdr.count);
  for (uint32_t i = 0; i < hdr.count; i++) {
    yz_early_native_packet_entry entry{};
    if (!read_all(packet_fd, &entry, sizeof(entry))) {
      LOGE("native core: early packet read failed idx=%u", i);
      break;
    }

    zygiskd::NativeModuleInfo info{};
    if (!early_packet_entry_to_info(entry, &info)) {
      if (entry.fd >= 0)
        close(entry.fd);
      LOGE("native core: early packet invalid module idx=%u", i);
      continue;
    }
    const auto module_id = module_id_of(info);
    if (find_loaded_module(module_id) != nullptr) {
      LOGI("native core: early module already loaded id=%s", module_id.c_str());
      close(entry.fd);
      continue;
    }
    (void)load_native_module_from_fd(info, 0xffffffffu, entry.fd,
                                     /*early=*/true);
  }
  close(packet_fd);
}

void load_matching_modules() {
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  yukizygisk::CheckedString exe;
  if (!self_exe_path(exe) || exe.empty())
    return;
  const std::string_view exe_base = basename_of(exe);
  LOGI("native core: exe=%s base=%.*s", exe.c_str(),
       static_cast<int>(exe_base.size()), exe_base.data());

  uint32_t count = 0;
  if (!request_native_module_count(&count, /*quiet=*/false))
    return;
  LOGI("native core: module count=%u", count);

  for (uint32_t i = 0; i < count; ++i) {
    if (!yukiconnector::stealth::dispatch_allowed())
      break;
    zygiskd::NativeModuleInfo info{};
    if (!request_native_info(i, &info))
      continue;

    bool matched = target_matches(info, exe, exe_base);
    LOGI("native core: candidate idx=%u id=%s target_type=%u target=%s "
         "companion=%u match=%u",
         i, info.module_id, info.target_type, info.target,
         info.has_companion ? 1U : 0U, matched ? 1U : 0U);
    if (!matched)
      continue;

    const auto module_id = module_id_of(info);
    if (auto *loaded = find_loaded_module(module_id)) {
      if (!loaded->initialized) {
        LOGE("native core: incomplete module retained id=%s",
             module_id.c_str());
        continue;
      }
      loaded->binding.publish(i, info.has_companion != 0);
      LOGI("native core: duplicate skipped id=%s idx=%u early=%u",
           module_id.c_str(), i, loaded->early ? 1U : 0U);
      if (loaded->early && !loaded->reported && !yukizygisk::hyos::available())
        loaded->reported = report_native_injection(i);
      continue;
    }

    int lib_fd = request_fd(ZdRequest::GetNativeModuleFd, i);
    if (lib_fd < 0) {
      LOGE("native core: module fd failed id=%s idx=%u", info.module_id, i);
      continue;
    }
    (void)load_native_module_from_fd(info, i, lib_fd, /*early=*/false);
  }
}

bool sync_early_native_reports_once() {
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  if (!has_pending_early_report())
    return true;

  uint32_t count = 0;
  if (!request_native_module_count(&count, /*quiet=*/true))
    return false;

  bool all_reported = true;
  for (auto *h : g_loaded_modules) {
    if (h == nullptr || !h->initialized || !h->early || h->reported)
      continue;
    if (yukizygisk::hyos::available() && !h->hyos_registered)
      continue;

    bool found = false;
    for (uint32_t i = 0; i < count; i++) {
      zygiskd::NativeModuleInfo info{};
      if (!request_native_info(i, &info))
        continue;
      if (module_id_of(info).view() != h->module_id.view())
        continue;
      h->binding.publish(i, info.has_companion != 0);
      h->reported = report_native_injection(i);
      found = true;
      break;
    }
    if (!found || !h->reported)
      all_reported = false;
  }
  return all_reported;
}

void *deferred_native_sync_main(void *) {
  constexpr int kAttempts = 80;
  constexpr useconds_t kSleepUs = 100000;

  for (int i = 0; i < kAttempts; i++) {
    if (!yukiconnector::stealth::dispatch_allowed()) {
      restore_native_load_policy();
      return nullptr;
    }
    if (sync_early_native_reports_once()) {
      restore_native_load_policy();
      LOGI("native core: deferred early sync complete");
      return nullptr;
    }
    usleep(kSleepUs);
  }
  LOGE("native core: deferred early sync timed out");
  return nullptr;
}

void maybe_start_deferred_native_sync() {
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  if (!has_pending_early_report())
    return;
  if (sync_early_native_reports_once())
    return;

  pthread_t tid{};
  int rc = pthread_create(&tid, nullptr, deferred_native_sync_main, nullptr);
  if (rc != 0) {
    LOGE("native core: deferred early sync thread failed rc=%d", rc);
    return;
  }
  pthread_detach(tid);
}

extern "C" {
extern void (*__init_array_start[])(void) __attribute__((visibility("hidden")));
extern void (*__init_array_end[])(void) __attribute__((visibility("hidden")));
}

volatile int g_ctors_done = 0;
__attribute__((constructor)) void mark_ctors_done() { g_ctors_done = 1; }

void run_ctors_once() {
  if (g_ctors_done)
    return;
  for (void (**p)(void) = __init_array_start; p < __init_array_end; ++p)
    if (*p != nullptr)
      (*p)();
}

void core_start() {
  run_ctors_once();
  if (!yukizygisk::linker::initialize()) {
    LOGE("native Core linker runtime initialization failed");
    yukizygisk::endpoint::close_packet(g_early_packet_fd, false);
    g_early_packet_fd = -1;
    restore_native_load_policy();
    return;
  }
  (void)yukilinker::bionic::prepare_linker();
  g_runtime_generation = request_runtime_generation();
  load_config();
  (void)yukizygisk::hyos::initialize(open_hyos_control_session,
                                     report_hyos_callback, recover_native_plt);
  load_early_modules();
  load_matching_modules();
  if (yukizygisk::hyos::available()) {
    {
      yukiconnector::stealth::Operation operation(
          yukiconnector::stealth::Access::Recover);
      if (operation)
        prune_unloaded_system_plt_bindings();
    }
    if (!yukizygisk::hyos::install_registered_hooks()) {
      LOGE("native core: HyperOS Rust Runtime bridge unavailable");
      restore_native_load_policy();
      return;
    }
    restore_native_load_policy();
    return;
  }
  restore_native_load_policy();
}

} // namespace

extern "C" bool yz_patch_text(uintptr_t addr, const void *bytes,
                              unsigned int len) {
  if (bytes == nullptr || len == 0 || len > YZ_PATCH_TEXT_MAX)
    return false;
  if (yukizygisk::hyos::in_specialized_child()) {
    uint8_t frame[sizeof(uint8_t) + sizeof(uint64_t) + sizeof(uint32_t) +
                  YZ_PATCH_TEXT_MAX];
    size_t offset = 0;
    frame[offset++] = static_cast<uint8_t>(ZdRequest::PatchText);
    const uint64_t address = addr;
    const uint32_t length = len;
    memcpy(frame + offset, &address, sizeof(address));
    offset += sizeof(address);
    memcpy(frame + offset, &length, sizeof(length));
    offset += sizeof(length);
    memcpy(frame + offset, bytes, len);
    offset += len;
    uint8_t ack = 0;
    yukizygisk::hyos::lock_child_control_session();
    const int session = yukizygisk::hyos::child_control_session();
    if (session < 0) {
      yukizygisk::hyos::unlock_child_control_session();
      return false;
    }
    const HyosDeadline deadline = make_hyos_deadline();
    const bool sent = send_packet_until(session, frame, offset, deadline);
    const bool received = sent && receive_byte_until(session, &ack, deadline);
    if (!sent || !received)
      yukizygisk::hyos::invalidate_child_control_session();
    yukizygisk::hyos::unlock_child_control_session();
    return received && ack != 0;
  }
  int s = connect_zygiskd();
  if (s < 0)
    return false;
  uint8_t op = static_cast<uint8_t>(ZdRequest::PatchText);
  uint64_t a64 = addr;
  uint32_t l32 = len;
  uint8_t ack = 0;
  bool ok = write_all(s, &op, 1) && write_all(s, &a64, sizeof(a64)) &&
            write_all(s, &l32, sizeof(l32)) && write_all(s, bytes, len);
  if (ok)
    ok = read_all(s, &ack, 1) && ack != 0;
  close(s);
  return ok;
}

extern "C" uint8_t yz_patch_text_checked(uintptr_t addr, const void *expected,
                                         const void *replacement,
                                         unsigned int len) {
  if (expected == nullptr || replacement == nullptr || len == 0 ||
      len > YZ_PATCH_TEXT_MAX)
    return 0;
  if (yukizygisk::hyos::in_specialized_child()) {
    uint8_t frame[sizeof(uint8_t) + sizeof(uint64_t) + sizeof(uint32_t) +
                  (size_t{2} * YZ_PATCH_TEXT_MAX)];
    size_t offset = 0;
    frame[offset++] = static_cast<uint8_t>(ZdRequest::PatchTextV2);
    const uint64_t address = addr;
    const uint32_t length = len;
    memcpy(frame + offset, &address, sizeof(address));
    offset += sizeof(address);
    memcpy(frame + offset, &length, sizeof(length));
    offset += sizeof(length);
    memcpy(frame + offset, expected, len);
    offset += len;
    memcpy(frame + offset, replacement, len);
    offset += len;
    uint8_t result = 2;
    // The session owner may be parked by the caller's patch guard.
    if (!yukizygisk::hyos::try_lock_child_control_session())
      return 0;
    const int session = yukizygisk::hyos::child_control_session();
    if (session < 0) {
      yukizygisk::hyos::unlock_child_control_session();
      return 0;
    }
    const HyosDeadline deadline = make_hyos_deadline();
    const bool sent = send_packet_until(session, frame, offset, deadline);
    const bool received =
        sent && receive_byte_until(session, &result, deadline);
    if (!sent || !received)
      yukizygisk::hyos::invalidate_child_control_session();
    yukizygisk::hyos::unlock_child_control_session();
    return received && result <= 2 ? result : 2;
  }
  int s = connect_zygiskd();
  if (s < 0) {
    return 0;
  }
  const uint8_t op = static_cast<uint8_t>(ZdRequest::PatchTextV2);
  const uint64_t a64 = addr;
  const uint32_t l32 = len;
  uint8_t result = 2;
  const bool sent = write_all(s, &op, 1) && write_all(s, &a64, sizeof(a64)) &&
                    write_all(s, &l32, sizeof(l32)) &&
                    write_all(s, expected, len) &&
                    write_all(s, replacement, len);
  const bool received = sent && read_all(s, &result, 1);
  close(s);
  return received && result <= 2 ? result : 2;
}

extern "C" uint8_t yz_discard_text_cow(uintptr_t addr, const void *patched,
                                       const void *saved, unsigned int len) {
#if YUKICONNECTOR_HAS_IHOOK
  return yukizygisk::discard_text_cow_page(addr, patched, saved, len,
                                           yukiihook_c_userspace_discard_cow);
#else
  return yukizygisk::discard_text_cow_page(addr, patched, saved, len);
#endif
}

#if YUKICONNECTOR_HAS_IHOOK
namespace {
bool quiesce_send_all(int fd, const void *buf, size_t len,
                      const HyosDeadline &deadline) noexcept {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (len > 0) {
    const ssize_t n = send(fd, p, len, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n > 0) {
      p += static_cast<size_t>(n);
      len -= static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        wait_socket_event_until(fd, POLLOUT, deadline))
      continue;
    return false;
  }
  return true;
}

bool quiesce_recv_all(int fd, void *buf, size_t len,
                      const HyosDeadline &deadline) noexcept {
  auto *p = static_cast<uint8_t *>(buf);
  while (len > 0) {
    const ssize_t n = recv(fd, p, len, MSG_DONTWAIT);
    if (n > 0) {
      p += static_cast<size_t>(n);
      len -= static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        wait_socket_event_until(fd, POLLIN, deadline))
      continue;
    return false;
  }
  return true;
}
} // namespace

extern "C" int yz_pause_blocked_peers(const int32_t *tids, size_t count,
                                      yukiihook_c_paused_peer_frame *out_frames,
                                      uint64_t *out_session) {
  if (out_session != nullptr)
    *out_session = 0;
  if (tids == nullptr || out_frames == nullptr || out_session == nullptr ||
      count == 0 || count > zygiskd::kQuiescePeersMax)
    return YUKIIHOOK_C_INVALID_ARGUMENT;
  const int saved_errno = errno;
  const HyosDeadline deadline = make_hyos_deadline(1000);
  int hold_fd = -1;
  if (yukizygisk::hyos::in_specialized_child()) {
    uint8_t frame[sizeof(uint8_t) + sizeof(uint32_t) +
                  (size_t{zygiskd::kQuiescePeersMax} * sizeof(int32_t))];
    const uint32_t req_count = static_cast<uint32_t>(count);
    frame[0] = static_cast<uint8_t>(ZdRequest::QuiescePeers);
    memcpy(frame + 1, &req_count, sizeof(req_count));
    memcpy(frame + 1 + sizeof(req_count), tids, count * sizeof(int32_t));
    const size_t frame_len = 1 + sizeof(req_count) + (count * sizeof(int32_t));
    if (!yukizygisk::hyos::try_lock_child_control_session()) {
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    const int session = yukizygisk::hyos::child_control_session();
    if (session < 0) {
      yukizygisk::hyos::unlock_child_control_session();
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    bool msg_received = false;
    const bool sent = send_packet_until(session, frame, frame_len, deadline);
    hold_fd = sent ? recv_fd_until(session, deadline, &msg_received) : -1;
    if (!sent || !msg_received)
      yukizygisk::hyos::invalidate_child_control_session();
    yukizygisk::hyos::unlock_child_control_session();
    if (hold_fd < 0) {
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
  } else {
    hold_fd = connect_zygiskd();
    if (hold_fd < 0) {
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    const uint8_t op = static_cast<uint8_t>(ZdRequest::QuiescePeers);
    const uint32_t req_count = static_cast<uint32_t>(count);
    if (!quiesce_send_all(hold_fd, &op, 1, deadline) ||
        !quiesce_send_all(hold_fd, &req_count, sizeof(req_count), deadline) ||
        !quiesce_send_all(hold_fd, tids, count * sizeof(int32_t), deadline)) {
      close(hold_fd);
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
  }
  uint8_t ok = 0;
  if (!quiesce_recv_all(hold_fd, &ok, 1, deadline) || ok == 0) {
    close(hold_fd);
    errno = saved_errno;
    return YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  for (size_t i = 0; i < count; ++i) {
    zygiskd::QuiescedPeerFrame wf{};
    if (!quiesce_recv_all(hold_fd, &wf, sizeof(wf), deadline)) {
      close(hold_fd);
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    out_frames[i].tid = wf.tid;
    out_frames[i].flags = (wf.flags & zygiskd::kQuiescedPeerFlagExited) != 0U
                              ? YUKIIHOOK_C_PAUSED_PEER_FLAG_EXITED
                              : YUKIIHOOK_C_PAUSED_PEER_FLAG_NONE;
    out_frames[i].pc = static_cast<uintptr_t>(wf.pc);
    out_frames[i].sp = static_cast<uintptr_t>(wf.sp);
    out_frames[i].lr = static_cast<uintptr_t>(wf.lr);
    out_frames[i].arch_flags = wf.arch_flags;
  }
  *out_session = static_cast<uint64_t>(hold_fd) + 1ULL;
  errno = saved_errno;
  return YUKIIHOOK_C_SUCCESS;
}

extern "C" void yz_resume_blocked_peers(uint64_t session) {
  if (session == 0ULL)
    return;
  const int saved_errno = errno;
  const int hold_fd = static_cast<int>(session - 1ULL);
  const HyosDeadline deadline = make_hyos_deadline(1000);
  const uint8_t cmd = 1;
  uint8_t ack = 0;
  if (quiesce_send_all(hold_fd, &cmd, 1, deadline))
    (void)quiesce_recv_all(hold_fd, &ack, 1, deadline);
  close(hold_fd);
  errno = saved_errno;
}
#endif

extern "C" [[gnu::visibility("default")]] void
zygisk_set_load_config(const yz_config *config) {
  if (config != nullptr)
    g_yz_config = *config;
}

extern "C" [[gnu::visibility("default")]] bool
zygisk_bootstrap_bind_native_v1(const yukilinker_c_native_services *services) {
  return yukizygisk::linker::bind_native(services);
}

extern "C" [[gnu::visibility("default")]] void
zygisk_core_entry(const char * /*self_path*/, void *loader_self,
                  void *core_base, void *core_size, int early_packet_fd_plus1) {
  g_loader_base = reinterpret_cast<uintptr_t>(loader_self);
  g_self_base = reinterpret_cast<uintptr_t>(core_base);
  g_self_size = reinterpret_cast<size_t>(core_size);
  g_early_packet_fd =
      early_packet_fd_plus1 > 0 ? early_packet_fd_plus1 - 1 : -1;
  if (!yukizygisk::linker::native_window_open()) {
    LOGE("native bootstrap capability mismatch: libc-loader binding v1 "
         "required");
    yukizygisk::endpoint::close_packet(g_early_packet_fd);
    g_early_packet_fd = -1;
    return;
  }
  if (!yukizygisk::endpoint::initialize(g_early_packet_fd, true)) {
    yukizygisk::endpoint::close_packet(g_early_packet_fd, false);
    g_early_packet_fd = -1;
    yukizygisk::linker::revoke_native();
    return;
  }
  core_start();
  if (!yukizygisk::linker::revoke_native()) {
    LOGE("native bootstrap service did not drain; retaining loader");
    return;
  }
  const auto result =
      g_self_base == 0
          ? yukilinker::handoff::verify_loaded(
                reinterpret_cast<uintptr_t>(core_start), g_loader_base)
          : yukilinker::handoff::verify(g_self_base, g_self_size,
                                        g_loader_base);
  if (!result.complete && !result.tls_retained)
    LOGE("native loader verification failed: %s", result.reason);
  g_loader_unmap_safe =
      result.complete &&
      yukizygisk::linker::handoff_ready(g_self_base, g_self_size) &&
      yukilinker::handoff::anonymous_image_matches(g_self_base, g_self_size) &&
      yukilinker::core::runtime_profile_ready(g_self_base, g_self_size);
  LOGI("native loader handoff: %s; slot=%p target=%p; retain=%d", result.reason,
       reinterpret_cast<void *>(result.slot),
       reinterpret_cast<void *>(result.target), !g_loader_unmap_safe);
}

extern "C" [[gnu::visibility("default")]] bool
zygisk_bootstrap_handoff_ready() {
  return yukiconnector::stealth::dispatch_allowed() && g_loader_unmap_safe;
}

extern "C" [[gnu::visibility("default")]] bool
zygisk_bootstrap_handoff_complete() {
  return yukiconnector::stealth::dispatch_allowed() && g_loader_unmap_safe &&
         yukilinker::handoff::retirement_ready();
}

namespace {
void retire_idle_native_core() {
#ifdef __aarch64__
  const uintptr_t resume = yukilinker_ret_ctx[11];
  const uintptr_t stack = yukilinker_ret_ctx[12];
#else
  const uintptr_t resume = yukilinker_ret_ctx[8];
  const uintptr_t stack = yukilinker_ret_ctx[9];
#endif
  if (!resume || !stack || !g_self_base || !g_self_size || g_loader_base ||
      (resume >= g_self_base && resume - g_self_base < g_self_size) ||
      !yukiconnector::stealth::retirement_window_ready(false))
    return;
  if (!yukilinker::core::runtime_closed()) {
    yukiconnector::stealth::Operation operation(
        yukiconnector::stealth::Access::Retire);
    if (!operation || !g_loaded_modules.empty() || !g_native_plt.empty() ||
        !g_native_inline_hooks.empty() ||
        yukiconnector::stealth::recovery_pending() ||
        yukiconnector::unwind_bridge::has_active_hooks() ||
        yukizygisk::module_exceptions::any_exception_caught())
      return;
    if (!yukizygisk::connector::drain_and_check_idle(
            yukizygisk::connector::single_threaded_process()) ||
        !yukizygisk::hyos::release_idle_storage() ||
        !yukizygisk::connector::shutdown_stealth())
      return;
    operation.seal();
    if (!yukizygisk::linker::shutdown())
      return;
    if (!yukiconnector::stealth::retirement_window_ready(
            yukilinker::core::private_tsd_used())) {
      LOGI("native core retirement deferred by remaining thread state");
      return;
    }
    yukizygisk::CheckedVector<ModuleHandle *>().swap(g_loaded_modules);
    yukizygisk::CheckedVector<InlineHookRecord>().swap(g_native_inline_hooks);
    yukizygisk::CheckedVector<std::unique_ptr<NativePltBinding>>().swap(
        g_native_plt);
    yukiconnector::unwind_bridge::trim_idle_storage();
    if (!yukizygisk::connector::trim_idle_storage())
      return;
    yukizygisk::endpoint::release();
  }
  const auto unmap = yukilinker::core::retirement_unmap();
  const int status = yukilinker::core::finish_runtime_retirement();
  if (yukilinker::core::runtime_closed())
    yukilinker_self_unmap_tail(reinterpret_cast<void *>(g_self_base),
                               g_self_size, status == 0 ? unmap : nullptr);
}
} // namespace

extern "C" [[gnu::visibility("hidden")]] void yz_finalize_native_loader(int,
                                                                        int) {
  if (g_loader_base == 0) {
    retire_idle_native_core();
    return;
  }
  {
    yukiconnector::stealth::ExternalScope external;
    if (!external) {
      LOGE("native loader retirement barrier: errno=%d", external.error());
      return;
    }
    if (!zygisk_bootstrap_handoff_complete()) {
      LOGI("loader retirement not authorized; retaining loader and "
           "dependencies");
      return;
    }

    const bool released = yukilinker::handoff::close_loader_reference();
    LOGI("native finalize_loader: bootstrap reference released=%d", released);
    if (released)
      g_loader_base = 0;
  }
  retire_idle_native_core();
  // A sync worker may enter the same admission barrier as the finalizer. Start
  // it only after stage-one ownership and loader retirement have completed.
  if (g_loader_base == 0 && !yukizygisk::hyos::available())
    maybe_start_deferred_native_sync();
}
