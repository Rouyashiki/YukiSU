#include "process_maps.hpp"
#include "userspace/zygisk/endpoint.hpp"
#include <yukiconnector.hpp>

#include "batch_storage.hpp"
#include "connector_runtime.hpp"
#include "hook.hpp"
#include "ioac_guard.hpp"
#include "linker_runtime.hpp"
#include "load_config.hpp"
#include "log.hpp"
#include "module_exceptions.hpp"
#include "text_cow_discard.hpp"
#include "userspace/zygisk/daemon/zygiskd.hpp"
#include "zygisk.hpp"
#include <yukilinker.hpp>

#include "uapi/fixed_policy.h"
#include "uapi/supercall.h"
#include "uapi/yukizygisk.h"

#include <android/dlext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <regex.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

using zygisk::Option;
using zygisk::internal::api_table;
using zygisk::internal::module_abi;

namespace {

#define LOGE(...) ZLOGE(__VA_ARGS__)
#define LOGI(...) ZLOGI(__VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif // #ifndef MFD_CLOEXEC

/* Module-facing API table. */
struct CoreApiTable {
  void *impl;
  bool (*registerModule)(CoreApiTable *, module_abi *);
  void *slot[8];
};

struct ModulePltRequest {
  yukiplt::NamedImage image;
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedString symbol;
  void *replacement = nullptr;
  void **original = nullptr;
};
struct ModulePltGroup {
  yukiplt::NamedImage image;
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedVector<ModulePltRequest> requests;
  yukizygisk::CheckedVector<yukiplt::HookRequest> native;
  yukizygisk::CheckedVector<yukiplt::SlotReport> slots;
  yukiplt::HookHandle handle;
  yukiplt::OperationDiagnostic install;
  yukiplt::OperationDiagnostic restore;
  int recovery = 0;
  bool published = false;
};

struct Module {
  module_abi *abi = nullptr;
  int id = -1; // zygiskd module index
  long version = 0;
  yukizygisk::linker::Library library;
  yukiconnector::unwind_bridge::Binding system_unwind{};
  yukizygisk::CheckedVector<ModulePltRequest> plt_pending;
  yukizygisk::CheckedVector<std::unique_ptr<ModulePltGroup>> plt_groups;
  bool plt_registration_failed = false;
  bool callback_failed = false;
  uint32_t option = 0; // zygisk::Option bits set via setOption
  CoreApiTable api{};  // per-module, filled by RegisterModuleImpl
};

// Reserved to the zygiskd module count before the first emplace_back, so
// g_cur/g_loading stay valid for the whole load and the per-specialize walks
// below get contiguous storage. Never push past that reserve.
yukizygisk::CheckedVector<Module> g_modules;
std::atomic<pid_t> g_plt_callback_tid{0};
Module *g_cur = nullptr;     // module currently in onLoad/pre/post
Module *g_loading = nullptr; // module currently being registered
int g_loading_id = -1;       // zygiskd index of the module being loaded

// zygiskd-backed helpers.
int zd_module_dir(int id);
int zd_connect_companion(int id);
bool zd_get_module_info(int id, char *module_id, size_t module_id_size);
void zd_report_zygote_module(const char *module_id, uint8_t state);
std::atomic<uint64_t> g_process_flags{0};
bool g_module_policy_armed = false;
uint32_t g_monitor_zygote_pid = 0;
uint32_t g_monitor_zygote_generation = 0;

void api_hook_jni_native_methods(JNIEnv *env, const char *cls,
                                 JNINativeMethod *methods, int n) {
  if (g_cur != nullptr)
    zygisk_hook_jni_methods(env, cls, methods, n, g_cur->id);
}

bool same_module_image(const yukiplt::NamedImage &left,
                       const yukiplt::NamedImage &right) {
  return left.image.load_bias == right.image.load_bias &&
         left.image.phdr_table == right.image.phdr_table &&
         left.image.phdr_count == right.image.phdr_count &&
         left.image.instance_token == right.image.instance_token &&
         left.path == right.path;
}

bool is_android_runtime_path(std::string_view path) noexcept {
  constexpr char kRuntimeSuffix[] = "/libandroid_runtime.so";
  constexpr size_t kSuffixLen = sizeof(kRuntimeSuffix) - 1;
  return path.size() >= kSuffixLen &&
         std::memcmp(path.data() + (path.size() - kSuffixLen), kRuntimeSuffix,
                     kSuffixLen) == 0;
}

Module *plt_module() {
  return g_plt_callback_tid.load(std::memory_order_acquire) == gettid()
             ? g_cur
             : nullptr;
}

yukiplt::Result<yukiplt::NamedImage> module_plt_image(
    dev_t dev, uint64_t inode, yukizygisk::linker::PrivateImagePtr &pin,
    const yukizygisk::MapList *snapshot = nullptr,
    const yukizygisk::linker::PrivateImages *private_snapshot = nullptr) {
  bool ambiguous = false;
  if (private_snapshot) {
    for (const auto &image : *private_snapshot) {
      if (image->device != static_cast<uint64_t>(dev) || image->inode != inode)
        continue;
      if (pin) {
        ambiguous = true;
        break;
      }
      pin = image;
    }
  } else {
    auto result = yukizygisk::linker::private_image(dev, inode, &ambiguous);
    if (!result)
      return result.error();
    pin = std::move(result.value());
  }
  if (ambiguous)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
  if (pin)
    return yukizygisk::copy_plt_image(pin->named);
  yukizygisk::MapList captured;
  if (snapshot == nullptr) {
    int map_error = 0;
    captured = yukizygisk::MapInfo::Scan(&map_error);
    if (map_error != 0)
      return yukiplt::Error::Sys(yukiplt::ErrorCode::kVmaUnavailable,
                                 map_error);
    snapshot = &captured;
  }
  std::optional<yukiplt::NamedImage> found;
  for (const auto &map : *snapshot) {
    if (map.dev != dev || map.inode != inode)
      continue;
    auto image =
        yukiplt::find_image_containing(reinterpret_cast<void *>(map.start));
    if (!image) {
      if (image.error().code == yukiplt::ErrorCode::kImageNotFound)
        continue;
      return image.error();
    }
    if (found && !same_module_image(*found, image.value()))
      return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
    if (!found)
      found.emplace(std::move(image.value()));
  }
  if (!found)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kImageNotFound);
  return std::move(*found);
}

void api_plt_hook_register(dev_t dev, ino_t inode, const char *symbol,
                           void *new_func, void **old_func) noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return;
  yukiconnector::stealth::Operation operation;
  if (!operation || inode == 0 || symbol == nullptr || *symbol == '\0' ||
      new_func == nullptr ||
      (old_func != nullptr &&
       reinterpret_cast<uintptr_t>(old_func) % alignof(void *) != 0)) {
    module->plt_registration_failed = true;
    return;
  }
  yukizygisk::linker::PrivateImagePtr pin;
  auto image = module_plt_image(dev, inode, pin);
  if (!image) {
    module->plt_registration_failed = true;
    LOGE("module %d PLT image: %s errno=%d", module->id,
         yukiplt::error_name(image.error().code), image.error().sys_errno);
    return;
  }
  yukizygisk::CheckedString name;
  if (!name.try_assign(symbol) || !module->plt_pending.try_push_back(
                                      {std::move(image.value()), std::move(pin),
                                       std::move(name), new_func, old_func})) {
    module->plt_registration_failed = true;
    LOGE("module %d PLT registration failed", module->id);
  }
}

void api_plt_hook_register_byname(const char *path_regex, const char *symbol,
                                  void *new_func, void **old_func) noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return;
  regex_t expression;
  if (path_regex == nullptr || symbol == nullptr || *symbol == '\0' ||
      new_func == nullptr ||
      (old_func != nullptr &&
       reinterpret_cast<uintptr_t>(old_func) % alignof(void *) != 0) ||
      regcomp(&expression, path_regex, REG_NOSUB) != 0) {
    module->plt_registration_failed = true;
    return;
  }
  const size_t first_request = module->plt_pending.size();
  yukiconnector::stealth::Operation operation;
  if (!operation) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  yukizygisk::CheckedString name;
  if (!name.try_assign(symbol)) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  const auto snapshot = yukizygisk::linker::private_images();
  if (!snapshot) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  const auto &private_images = snapshot.value();
  auto resolve_maps = [&]() noexcept {
    struct Resolved {
      dev_t dev;
      uint64_t inode;
    };
    yukizygisk::CheckedVector<Resolved> resolved;
    int error = 0;
    const auto maps = yukizygisk::MapInfo::Scan(&error);
    if (error != 0)
      module->plt_registration_failed = true;
    for (const auto &map : maps) {
      if (map.offset != 0 || !(map.perms & PROT_READ) || map.inode == 0 ||
          regexec(&expression, map.path.c_str(), 0, nullptr, 0) != 0)
        continue;
      const auto *found = std::find_if(
          resolved.begin(), resolved.end(), [&](const auto &entry) {
            return entry.dev == map.dev && entry.inode == map.inode;
          });
      if (found == resolved.end()) {
        yukizygisk::linker::PrivateImagePtr pin;
        auto image =
            module_plt_image(map.dev, map.inode, pin, &maps, &private_images);
        if (!image) {
          module->plt_registration_failed = true;
          LOGE("module %d PLT image: %s errno=%d", module->id,
               yukiplt::error_name(image.error().code),
               image.error().sys_errno);
          continue;
        }
        if (!resolved.try_push_back({map.dev, map.inode}) ||
            !module->plt_pending.try_push_back({std::move(image.value()),
                                                std::move(pin), name, new_func,
                                                old_func})) {
          module->plt_registration_failed = true;
          return;
        }
      }
    }
  };
  struct Context {
    decltype(resolve_maps) *resolve = nullptr;
    bool visited = false;
  } context{&resolve_maps};
  // Keep maps sampling and address resolution in one system-loader window.
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *, size_t, void *data) {
        auto &state = *static_cast<Context *>(data);
        state.visited = true;
        (*state.resolve)();
        return 1;
      },
      &context);
  if (!context.visited)
    module->plt_registration_failed = true;
  for (const auto &pin : private_images) {
    const bool already_selected =
        first_request != module->plt_pending.size() &&
        std::any_of(module->plt_pending.begin() + first_request,
                    module->plt_pending.end(), [&](const auto &request) {
                      return same_module_image(request.image, pin->named);
                    });
    if (!already_selected &&
        regexec(&expression, pin->named.path.c_str(), 0, nullptr, 0) == 0) {
      auto image = yukizygisk::copy_plt_image(pin->named);
      if (!image ||
          !module->plt_pending.try_push_back(
              {std::move(image.value()), pin, name, new_func, old_func})) {
        module->plt_registration_failed = true;
        break;
      }
    }
  }
  regfree(&expression);
  if (module->plt_registration_failed) {
    while (module->plt_pending.size() > first_request)
      module->plt_pending.pop_back();
  }
}

void api_plt_hook_exclude(const char *, const char *) {}

bool api_plt_hook_commit() noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return false;
  yukiconnector::stealth::Operation operation;
  if (!operation)
    return false;
  if (module->plt_registration_failed) {
    module->plt_registration_failed = false;
    module->plt_pending.clear();
    return false;
  }
  auto pending = std::move(module->plt_pending);
  if (pending.empty())
    return true;
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto &request = pending[i];
    if (!zygisk_original_output_allowed(request.original))
      return false;
    for (size_t j = 0; j < i; ++j)
      if ((request.original != nullptr &&
           request.original == pending[j].original) ||
          (same_module_image(request.image, pending[j].image) &&
           request.symbol == pending[j].symbol))
        return false;
    if (request.original != nullptr)
      for (const auto &owner : g_modules)
        for (const auto &group : owner.plt_groups)
          if (group->published)
            for (const auto &previous : group->requests)
              if (request.original == previous.original)
                return false;
  }
  yukizygisk::CheckedVector<std::unique_ptr<ModulePltGroup>> groups;
  for (auto &request : pending) {
    ModulePltGroup *group = nullptr;
    for (auto &candidate : groups)
      if (same_module_image(candidate->image, request.image)) {
        group = candidate.get();
        break;
      }
    if (group == nullptr) {
      auto prepared = yukizygisk::try_make_unique<ModulePltGroup>();
      if (!prepared)
        return false;
      auto image = yukizygisk::copy_plt_image(request.image);
      if (!image)
        return false;
      prepared->image = std::move(image.value());
      prepared->pin = request.pin;
      group = prepared.get();
      if (!groups.try_push_back(std::move(prepared)))
        return false;
    }
    if (group->requests.size() >= 64 ||
        !group->requests.try_push_back(std::move(request)))
      return false;
  }
  for (auto &group : groups) {
    if (!group->native.try_reserve(group->requests.size()) ||
        !group->slots.try_resize(group->requests.size()))
      return false;
    for (const auto &request : group->requests)
      group->native.emplace_reserved(yukiplt::HookRequest{
          request.symbol.c_str(), request.replacement, request.original});
  }
  if (!module->plt_groups.try_reserve_extra(groups.size()))
    return false;
  const auto captured = yukiconnector::stealth::capture_maps();
  if (!captured.ok()) {
    LOGE("module %d PLT maps: %s errno=%d", module->id,
         yukiplt::error_name(captured.code), captured.sys_errno);
    return false;
  }
  const size_t first = module->plt_groups.size();
  for (auto &group : groups)
    module->plt_groups.emplace_reserved(std::move(group));
  bool success = true;
  for (size_t i = first; i < module->plt_groups.size(); ++i) {
    auto &group = *module->plt_groups[i];
    if (is_android_runtime_path(group.image.path))
      yz_mark_runtime_header_touched();
    auto result = yukizygisk::linker::hook_batch(
        yukiconnector::stealth::maps_cache(), group.image, group.native.data(),
        group.native.size(), group.slots.data(), &group.install);
    group.handle = std::move(result.handle);
    group.published = group.install.stage >= yukiplt::OperationStage::kCommit;
    yukiconnector::stealth::set_recovery(group.recovery,
                                         !result.ok() && group.handle.valid());
    success &= result.ok();
    LOGI("module %d PLT: path=%s result=%s cause=%s errno=%d recovery=%d",
         module->id, group.image.path.c_str(),
         yukiplt::error_name(result.error.code),
         yukiplt::error_cause_name(group.install.cause), result.error.sys_errno,
         group.recovery);
    if (group.recovery)
      break;
  }
  return success;
}

void recover_module_plt(Module &module) noexcept {
  {
    yukiconnector::stealth::Operation operation(
        yukiconnector::stealth::Access::Recover);
    if (!operation)
      return;
    for (auto &group : module.plt_groups) {
      if (!group->recovery)
        continue;
      if (is_android_runtime_path(group->image.path))
        yz_mark_runtime_header_touched();
      const auto error =
          yukiconnector::stealth::unhook(group->handle, group->slots.data(),
                                         group->slots.size(), &group->restore);
      yukiconnector::stealth::set_recovery(group->recovery,
                                           group->handle.valid());
      LOGI("module %d PLT recovery: %s errno=%d consumed=%d", module.id,
           yukiplt::error_name(error.code), error.sys_errno,
           group->restore.handle_consumed);
    }
  }
  (void)yukiconnector::unwind_bridge::recover();
}

bool module_plt_can_unload(Module &module) {
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation)
    return false;
  module.plt_pending.clear();
  const bool unused =
      std::none_of(module.plt_groups.begin(), module.plt_groups.end(),
                   [](const auto &group) {
                     return group->handle.valid() || group->published;
                   });
  if (unused)
    module.plt_groups.clear();
  return unused;
}

class ModuleCallbackScope {
public:
  explicit ModuleCallbackScope(Module &module)
      : module_(module),
        execution_(module.library, static_cast<bool>(external_)) {
    if (!external_ || !execution_) {
      LOGE("module %d callback barrier: errno=%d", module.id,
           external_.error());
      return;
    }
    g_cur = &module;
    g_plt_callback_tid.store(gettid(), std::memory_order_release);
  }
  ~ModuleCallbackScope() {
    if (!external_ || !execution_)
      return;
    g_plt_callback_tid.store(0, std::memory_order_release);
    g_cur = nullptr;
    recover_module_plt(module_);
  }
  ModuleCallbackScope(const ModuleCallbackScope &) = delete;
  ModuleCallbackScope &operator=(const ModuleCallbackScope &) = delete;
  ModuleCallbackScope(ModuleCallbackScope &&) = delete;
  ModuleCallbackScope &operator=(ModuleCallbackScope &&) = delete;
  explicit operator bool() const noexcept {
    return static_cast<bool>(external_) && static_cast<bool>(execution_);
  }

private:
  Module &module_;
  yukiconnector::stealth::ExternalScope external_;
  yukizygisk::linker::Execution execution_;
};

void quarantine_module(Module &module, const char *phase) {
  module.callback_failed = true;
  module.abi = nullptr;
  LOGE("module %d threw in %s; disabling callbacks and retaining library",
       module.id, phase);
}

bool api_exempt_fd(int fd) { return zygisk_exempt_fd(fd); }

int api_connect_companion(void * /*impl*/) {
  return g_cur != nullptr ? zd_connect_companion(g_cur->id) : -1;
}

void api_set_option(void * /*impl*/, Option opt) {
  if (g_cur != nullptr)
    g_cur->option |= (1u << static_cast<int>(opt));
}

int api_get_module_dir(void * /*impl*/) {
  // Fresh fd; fork sanitization closes it unless exempted.
  int fd = g_cur != nullptr ? zd_module_dir(g_cur->id) : -1;
  if (fd >= 0)
    g_module_policy_armed = true;
  return fd;
}

uint32_t api_get_flags(void * /*impl*/) {
  const uint64_t snapshot = g_process_flags.load(std::memory_order_acquire);
  return (snapshot >> 32) == static_cast<uint32_t>(getpid())
             ? static_cast<uint32_t>(snapshot)
             : 0;
}

bool RegisterModuleImpl(CoreApiTable *tbl, module_abi *abi) {
  long v = abi == nullptr ? 0 : abi->api_version;
  if (v < 1 || v > ZYGISK_API_VERSION) {
    LOGE("module api_version %ld unsupported (need 1..%d), rejecting", v,
         ZYGISK_API_VERSION);
    return false;
  }
  if (g_loading == nullptr)
    return false;
  g_loading->abi = abi;
  g_loading->version = v;
  g_cur = g_loading;
  g_plt_callback_tid.store(
      gettid(),
      std::memory_order_release); // current module for onLoad's api calls

  tbl->slot[0] = reinterpret_cast<void *>(api_hook_jni_native_methods);
  tbl->slot[3] = reinterpret_cast<void *>(api_plt_hook_commit);
  tbl->slot[4] = reinterpret_cast<void *>(api_connect_companion);
  tbl->slot[5] = reinterpret_cast<void *>(api_set_option);
  if (v >= 4) {
    tbl->slot[1] = reinterpret_cast<void *>(api_plt_hook_register); // dev/inode
    tbl->slot[2] = reinterpret_cast<void *>(api_exempt_fd);
  } else {
    tbl->slot[1] = reinterpret_cast<void *>(api_plt_hook_register_byname);
    tbl->slot[2] = reinterpret_cast<void *>(api_plt_hook_exclude);
  }
  if (v >= 2) {
    tbl->slot[6] = reinterpret_cast<void *>(api_get_module_dir);
    tbl->slot[7] = reinterpret_cast<void *>(api_get_flags);
  }
  LOGI("registered module %d (api v%ld)", g_loading_id, v);
  return true;
}

/* Constructors may not run at AT_ENTRY. */
volatile int g_ctors_done = 0;
__attribute__((constructor)) void mark_ctors_done() { g_ctors_done = 1; }

using ZdRequest = zygiskd::Request;

bool read_all(int fd, void *buf, size_t n) {
  auto *p = static_cast<uint8_t *>(buf);
  while (n > 0) {
    ssize_t r = recv(fd, p, n, 0);
    if (r < 0 && errno == ENOTSOCK)
      r = read(fd, p, n);
    if (r < 0 && errno == EINTR)
      continue;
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
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == ENOTSOCK)
      w = write(fd, p, n);
    if (w < 0 && errno == EINTR)
      continue;
    if (w <= 0)
      return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

int recv_fd(int sock) {
  char data = 0;
  char cbuf[CMSG_SPACE(sizeof(int))] = {};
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
  if (r <= 0 || (msg.msg_flags & MSG_CTRUNC) != 0)
    return -1;
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c))
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int fd = -1;
      memcpy(&fd, CMSG_DATA(c), sizeof(fd));
      return fd;
    }
  return -1;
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
        memcpy(&fd, payload + (j * sizeof(int)), sizeof(int));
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

int connect_zygiskd() {
  const int fd = yukizygisk::endpoint::connect();
  if (fd < 0)
    return -1;
  timeval timeout{5, 0};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
    const int err = errno;
    close(fd);
    errno = err;
    return -1;
  }
  return fd;
}

/* One-shot fd request to zygiskd. */
int zd_request_fd(ZdRequest req, uint32_t arg) {
  int sock = connect_zygiskd();
  if (sock < 0)
    return -1;
  uint8_t packet[1 + sizeof(arg)];
  packet[0] = static_cast<uint8_t>(req);
  memcpy(packet + 1, &arg, sizeof(arg));
  if (!write_all(sock, packet, sizeof(packet))) {
    close(sock);
    return -1;
  }
  int fd = recv_fd(sock);
  close(sock);
  return fd;
}

int zd_module_dir(int id) {
  return zd_request_fd(ZdRequest::GetModuleDir, static_cast<uint32_t>(id));
}

int zd_connect_companion(int id) {
  return zd_request_fd(ZdRequest::ConnectCompanion, static_cast<uint32_t>(id));
}

bool zd_get_flags_legacy(int uid, uint32_t *flags) {
  int sock = connect_zygiskd();
  if (sock < 0)
    return false;
  auto r = static_cast<uint8_t>(ZdRequest::GetProcessFlags);
  auto u = static_cast<uint32_t>(uid);
  const bool ok = write_all(sock, &r, sizeof(r)) &&
                  write_all(sock, &u, sizeof(u)) &&
                  read_all(sock, flags, sizeof(*flags));
  close(sock);
  return ok;
}

using module_entry_fn = void (*)(api_table *, JNIEnv *);
constexpr char kSystemModuleName[] = "libzygiskmodule.so";

constexpr const char *abi_so_name() noexcept {
#if defined(__aarch64__)
  return "arm64-v8a";
#elif defined(__arm__)
  return "armeabi-v7a";
#elif defined(__x86_64__)
  return "x86_64";
#elif defined(__i386__)
  return "x86";
#elif defined(__riscv) && __riscv_xlen == 64
  return "riscv64";
#else
  return sizeof(void *) == 8 ? "arm64-v8a" : "armeabi-v7a";
#endif
}

bool verify_sealed_ro_image(int src_fd, bool *is_fixed_context) {
  if (is_fixed_context != nullptr)
    *is_fixed_context = false;
  struct stat st{};
  if (src_fd < 0 || fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size <= 0)
    return false;
  const int flags = fcntl(src_fd, F_GETFL);
  const int seals = fcntl(src_fd, F_GET_SEALS);
  if (flags < 0 || seals < 0)
    return false;
  constexpr int kRequiredSeals =
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  if ((flags & O_ACCMODE) != O_RDONLY ||
      (seals & kRequiredSeals) != kRequiredSeals) {
    errno = EPERM;
    return false;
  }
  const ssize_t length =
      TEMP_FAILURE_RETRY(fgetxattr(src_fd, "security.selinux", nullptr, 0));
  if (length < 0)
    return errno == EOPNOTSUPP || errno == ENODATA;
  constexpr ssize_t label_length = sizeof(YZ_FIXED_FILE_CONTEXT) - 1;
  if (length == label_length || length == label_length + 1) {
    char context[sizeof(YZ_FIXED_FILE_CONTEXT)]{};
    const ssize_t actual = TEMP_FAILURE_RETRY(
        fgetxattr(src_fd, "security.selinux", context, sizeof(context)));
    if (actual < 0)
      return false;
    if (actual != length) {
      errno = EAGAIN;
      return false;
    }
    if ((length == label_length || context[label_length] == '\0') &&
        memcmp(context, YZ_FIXED_FILE_CONTEXT, label_length) == 0 &&
        is_fixed_context != nullptr) {
      *is_fixed_context = true;
    }
  }
  return true;
}

/* Runtime config from zygiskd. */
yz_config g_yz_config = yukizygisk::config::defaults;

void zd_load_config() { (void)yukizygisk::config::read_runtime(&g_yz_config); }

uint32_t zd_get_runtime_generation(uint8_t kind) {
  int s = connect_zygiskd();
  if (s < 0)
    return 0;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::GetRuntimeGeneration);
  uint32_t generation = 0;
  if (!write_all(s, &req, sizeof(req)) || !write_all(s, &kind, sizeof(kind)) ||
      !read_all(s, &generation, sizeof(generation)))
    generation = 0;
  close(s);
  return generation;
}

void zd_report_zygote(uint32_t generation) {
  if (generation == 0)
    return;
  int s = connect_zygiskd();
  if (s < 0)
    return;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::ReportZygote);
  uint8_t ack = 0;
  if (write_all(s, &req, sizeof(req)) &&
      write_all(s, &generation, sizeof(generation)))
    (void)read_all(s, &ack, sizeof(ack));
  close(s);
}

bool zd_get_module_info(int id, char *module_id, size_t module_id_size) {
  if (module_id == nullptr || module_id_size == 0)
    return false;
  int s = connect_zygiskd();
  if (s < 0)
    return false;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::GetModuleInfo);
  uint32_t index = static_cast<uint32_t>(id);
  zygiskd::ModuleInfo info{};
  const bool ok = write_all(s, &req, sizeof(req)) &&
                  write_all(s, &index, sizeof(index)) &&
                  read_all(s, &info, sizeof(info));
  close(s);
  info.module_id[sizeof(info.module_id) - 1] = '\0';
  if (!ok || info.module_id[0] == '\0')
    return false;
  (void)std::snprintf(module_id, module_id_size, "%s", info.module_id);
  return true;
}

bool zd_module_suspended(uint32_t index) {
  const int socket = connect_zygiskd();
  if (socket < 0)
    return false;
  const uint8_t request = static_cast<uint8_t>(ZdRequest::GetModuleLoadState);
  uint8_t state = 0;
  uint8_t packet[sizeof(request) + sizeof(index)]{request};
  memcpy(packet + sizeof(request), &index, sizeof(index));
  const bool ok = send(socket, packet, sizeof(packet), MSG_NOSIGNAL) ==
                      static_cast<ssize_t>(sizeof(packet)) &&
                  read_all(socket, &state, sizeof(state));
  close(socket);
  return ok && state == 1;
}

void zd_report_zygote_module(const char *module_id, uint8_t state) {
  if (g_monitor_zygote_generation == 0 || module_id == nullptr ||
      module_id[0] == '\0')
    return;
  int s = connect_zygiskd();
  if (s < 0)
    return;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::ReportZygoteModule);
  zygiskd::ZygoteModuleReport report{};
  report.zygote_pid = g_monitor_zygote_pid;
  report.generation = g_monitor_zygote_generation;
  report.state = state;
  (void)std::snprintf(report.module_id, sizeof(report.module_id), "%s",
                      module_id);
  uint8_t ack = 0;
  if (write_all(s, &req, sizeof(req)) && write_all(s, &report, sizeof(report)))
    (void)read_all(s, &ack, sizeof(ack));
  close(s);
}

void zd_restore_load_policy() {
  int s = connect_zygiskd();
  if (s < 0)
    return;
  uint8_t req = static_cast<uint8_t>(ZdRequest::RestoreLoadPolicy);
  uint8_t ack = 0;
  if (write_all(s, &req, 1) && read_all(s, &ack, sizeof(ack))) {
    LOGI("zygote load policy restore: ok=%u", ack ? 1U : 0U);
    if (ack != 0)
      g_module_policy_armed = false;
  } else {
    LOGE("zygote load policy restore request failed");
  }
  close(s);
}

void zd_restore_module_load_policy() {
  if (!g_module_policy_armed)
    return;
  zd_restore_load_policy();
}

bool arm_module_load_policy(int id) {
  if (g_module_policy_armed)
    return true;
  int dir_fd = zd_module_dir(id);
  if (dir_fd < 0) {
    LOGE("module %d load policy unavailable", id);
    return false;
  }
  close(dir_fd);
  g_module_policy_armed = true;
  return true;
}

using yukizygisk::AcquiredModuleBatch;

bool zd_acquire_module_batch(bool premap_only, bool include_mask_only,
                             uint64_t requested_mask, AcquiredModuleBatch *out,
                             bool *out_legacy_fallback = nullptr,
                             bool *out_policy_armed = nullptr) {
  if (out_legacy_fallback != nullptr)
    *out_legacy_fallback = false;
  if (out_policy_armed != nullptr)
    *out_policy_armed = false;
  if (out == nullptr)
    return false;
  zygiskd::ModuleBatchHeader header{};

  const int sock = connect_zygiskd();
  if (sock < 0)
    return false;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::AcquireModuleBatch);
  zygiskd::AcquireModuleBatchRequest req{};
  req.requested_mask = requested_mask;
  req.premap_only = premap_only ? 1 : 0;
  req.include_mask_only = include_mask_only ? 1 : 0;
  if (!write_all(sock, &op, sizeof(op)) ||
      !write_all(sock, &req, sizeof(req)) ||
      !read_all(sock, &header, sizeof(header))) {
    close(sock);
    if (out_legacy_fallback != nullptr)
      *out_legacy_fallback = true;
    return false;
  }
  if (header.policy_armed && out_policy_armed != nullptr)
    *out_policy_armed = true;
  const int error = out->assign(
      header,
      [sock](zygiskd::ModuleBatchEntry *entries, size_t count) noexcept {
        return read_all(sock, entries, count * sizeof(*entries));
      },
      [sock](int *fds, size_t count) noexcept {
        return recv_fds(sock, fds, count);
      });
  close(sock);
  if (error)
    errno = error;
  return error == 0;
}

uint8_t zd_finish_module_batch(
    const yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome> &outcomes,
    bool restore_policy, bool *out_connected = nullptr) {
  if (out_connected != nullptr)
    *out_connected = false;
  const bool need_report =
      g_monitor_zygote_generation != 0 && !outcomes.empty();
  if (!need_report && !restore_policy)
    return zygiskd::kFinishBatchAckHandled |
           zygiskd::kFinishBatchAckPolicyRestored |
           zygiskd::kFinishBatchAckReportsAccepted;
  const int sock = connect_zygiskd();
  if (sock < 0)
    return 0;
  if (out_connected != nullptr)
    *out_connected = true;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::FinishModuleBatch);
  zygiskd::FinishModuleBatchRequest req{};
  req.zygote_pid = need_report ? g_monitor_zygote_pid : 0;
  req.generation = need_report ? g_monitor_zygote_generation : 0;
  req.report_count = need_report ? static_cast<uint32_t>(outcomes.size()) : 0;
  req.restore_policy = restore_policy ? 1 : 0;
  uint8_t ack = 0;
  bool ok =
      write_all(sock, &op, sizeof(op)) && write_all(sock, &req, sizeof(req));
  if (ok && req.report_count > 0)
    ok = write_all(sock, outcomes.data(),
                   outcomes.size() * sizeof(zygiskd::ZygoteModuleOutcome));
  if (ok)
    ok = read_all(sock, &ack, sizeof(ack));
  close(sock);
  return ok ? ack : 0;
}

struct ChildDecisionSnapshot {
  pid_t pid = 0;
  int uid = -1;
  bool valid = false;
  uint32_t process_flags = 0;
  uint64_t catalog_cookie = 0;
  uint32_t total_modules = 0;
  uint64_t suspended_mask_low64 = 0;
};

ChildDecisionSnapshot g_child_decision;
yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome>
    g_pending_module_outcomes;

bool zd_get_flags(int uid, uint32_t *out_flags);

bool try_prctl_query_uid_flags(const yz_child_snapshot &snap, int uid,
                               uint32_t *out_flags) {
  if (out_flags == nullptr || snap.prctl_option == 0 ||
      snap.prctl_cookie == 0 || uid < 0)
    return false;
  const long ret = prctl(
      static_cast<int>(snap.prctl_option),
      static_cast<unsigned long>(static_cast<uint32_t>(snap.prctl_cookie)),
      static_cast<unsigned long>(
          static_cast<uint32_t>(snap.prctl_cookie >> 32)),
      static_cast<unsigned long>((YZ_PRCTL_SUBOP_QUERY_UID_FLAGS << 16) |
                                 yukizygisk::endpoint::kAbi),
      static_cast<unsigned long>(static_cast<uint32_t>(uid)));
  if (ret >= 0 && (static_cast<uint32_t>(ret) & YZ_PRCTL_UID_FLAGS_TAG) != 0) {
    *out_flags = static_cast<uint32_t>(ret) & 0x3U;
    return true;
  }
  return false;
}

bool zd_get_flags(int uid, uint32_t *out_flags) {
  static_assert(sizeof(yz_config) ==
                sizeof(zygiskd::QueryChildDecisionResponse::config_bytes));
  yz_child_snapshot snap{};
  if (yukizygisk::endpoint::read_snapshot(snap) &&
      (snap.flags & YZ_SNAP_F_VALID) != 0) {
    yz_log_set_child_mode(true, (snap.flags & YZ_SNAP_F_DEBUG_CHILD_LOG) != 0);
    uint32_t flags = 0;
    bool resolved = false;
    if (uid == 0) {
      resolved = out_flags == nullptr;
    } else if (uid > 0) {
      resolved = yukizygisk::endpoint::lookup_uid_flags(
          snap, static_cast<uint32_t>(uid), &flags);
      if (resolved && snap.manager_appid != YZ_SNAPSHOT_MANAGER_NONE) {
        const uint32_t appid = static_cast<uint32_t>(uid) % 100000U;
        if (appid >= 10000U && appid <= 19999U && appid == snap.manager_appid)
          flags = (flags | YZ_UID_POLICY_F_GRANTED_ROOT) &
                  ~YZ_UID_POLICY_F_SHOULD_UMOUNT;
      }
      if (!resolved)
        resolved = try_prctl_query_uid_flags(snap, uid, &flags);
    }
    if (resolved) {
      memcpy(&g_yz_config, &snap.yz_config_raw, sizeof(g_yz_config));
      g_child_decision.pid = getpid();
      g_child_decision.uid = uid;
      g_child_decision.valid = true;
      g_child_decision.process_flags = flags;
      g_child_decision.catalog_cookie = snap.catalog_cookie;
      g_child_decision.total_modules = snap.total_modules;
      g_child_decision.suspended_mask_low64 = snap.suspended_mask_low64;
      if (out_flags != nullptr)
        *out_flags = flags;
      return true;
    }
  }
  const int sock = connect_zygiskd();
  if (sock < 0) {
    g_child_decision = {};
    g_child_decision.pid = getpid();
    g_child_decision.uid = uid;
    if (out_flags != nullptr)
      *out_flags = 0;
    return false;
  }
  const uint8_t op = static_cast<uint8_t>(ZdRequest::QueryChildDecision);
  zygiskd::QueryChildDecisionRequest req{static_cast<uint32_t>(uid)};
  zygiskd::QueryChildDecisionResponse resp{};
  const bool decision_ok = write_all(sock, &op, sizeof(op)) &&
                           write_all(sock, &req, sizeof(req)) &&
                           read_all(sock, &resp, sizeof(resp));
  close(sock);
  if (decision_ok) {
    memcpy(&g_yz_config, resp.config_bytes, sizeof(g_yz_config));
    g_child_decision.pid = getpid();
    g_child_decision.uid = uid;
    g_child_decision.valid = true;
    g_child_decision.process_flags = resp.process_flags;
    g_child_decision.catalog_cookie = resp.catalog_cookie;
    g_child_decision.total_modules = resp.total_modules;
    g_child_decision.suspended_mask_low64 = resp.suspended_mask_low64;
    if (out_flags != nullptr)
      *out_flags = resp.process_flags;
    return true;
  }
  zd_load_config();
  uint32_t flags = 0;
  const bool ok = zd_get_flags_legacy(uid, &flags);
  g_child_decision = {};
  g_child_decision.pid = getpid();
  g_child_decision.uid = uid;
  g_child_decision.valid = false;
  g_child_decision.process_flags = ok ? flags : 0;
  if (out_flags != nullptr)
    *out_flags = ok ? flags : 0;
  return ok;
}

enum class PremapSlotKind : uint8_t {
  Premapped,
  DeferredToChild,
  FailedAtBoot,
};

struct PremapSlot {
  uint32_t id = 0;
  PremapSlotKind kind = PremapSlotKind::DeferredToChild;
  bool has_private_deps = false;
  char module_id[zygiskd::kNativeModuleNameMax]{};
  yukizygisk::linker::Library library;
};

bool g_premap_initialized = false;
uint64_t g_premap_catalog_cookie = 0;
bool g_premap_file_backed = false;
yukizygisk::CheckedVector<PremapSlot> g_premap_slots;

void flush_module_load_session() {
  yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome> outcomes;
  outcomes.swap(g_pending_module_outcomes);
  const bool restore = g_module_policy_armed;
  if (outcomes.empty() && !restore)
    return;
  if (!restore && g_monitor_zygote_generation != 0 &&
      g_premap_catalog_cookie != 0) {
    yz_child_snapshot snap{};
    if (yukizygisk::endpoint::read_snapshot(snap) &&
        (snap.flags & YZ_SNAP_F_VALID) != 0 &&
        snap.catalog_cookie == g_premap_catalog_cookie) {
      uint64_t reported_mask = 0;
      bool matched_gen = false;
      for (size_t i = 0; i < YZ_ZYGOTE_VARIANT_MAX; ++i) {
        if (snap.reported_zygote_generations[i] ==
            g_monitor_zygote_generation) {
          reported_mask = snap.reported_success_masks_low64[i];
          matched_gen = true;
          break;
        }
      }
      if (matched_gen) {
        const bool all_reported = std::all_of(
            outcomes.begin(), outcomes.end(),
            [reported_mask](const zygiskd::ZygoteModuleOutcome &item) {
              return item.state == YZ_RUNTIME_STATE_INJECTED && item.id < 64 &&
                     ((reported_mask >> item.id) & 1ULL) != 0;
            });
        if (all_reported)
          return;
      }
    }
  }
  bool connected = false;
  const uint8_t ack = zd_finish_module_batch(outcomes, restore, &connected);
  if ((ack & zygiskd::kFinishBatchAckHandled) != 0) {
    if ((ack & zygiskd::kFinishBatchAckPolicyRestored) != 0)
      g_module_policy_armed = false;
    else if (restore)
      zd_restore_module_load_policy();
    return;
  }
  if (!connected)
    return;
  for (const auto &item : outcomes)
    zd_report_zygote_module(item.module_id, item.state);
  if (restore)
    zd_restore_module_load_policy();
}

int open_lazy_zygisk_subdir(int module_id) {
  const int dir_fd = zd_module_dir(module_id);
  if (dir_fd < 0)
    return -1;
  g_module_policy_armed = true;
  const int sub_fd =
      openat(dir_fd, "zygisk", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  close(dir_fd);
  return sub_fd;
}

void format_module_origin(char *origin, size_t size, const char *module_id,
                          uint32_t index) {
  if (module_id != nullptr && module_id[0] != '\0')
    (void)snprintf(origin, size, "/data/adb/modules/%s/zygisk/%s.so", module_id,
                   abi_so_name());
  else
    (void)snprintf(origin, size, "libzygiskmodule-%u.so", index);
}

void premap_zygote_modules() {
  static_assert(sizeof(yz_config) ==
                sizeof(zygiskd::ModuleBatchHeader::config_bytes));
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("zygote premap barrier: errno=%d", external.error());
    return;
  }
  zygisk_discard_preloaded_modules();

  AcquiredModuleBatch batch;
  if (!zd_acquire_module_batch(/*premap_only=*/true,
                               /*include_mask_only=*/false, 0, &batch))
    return;
  memcpy(&g_yz_config, batch.header.config_bytes, sizeof(g_yz_config));
  if (g_yz_config.yukilinker == 0 || batch.header.catalog_cookie == 0 ||
      batch.items.empty())
    return;

  const bool file_backed = !yukizygisk::config::anonymous(g_yz_config);
  if (!g_premap_slots.try_reserve_extra(batch.items.size())) {
    LOGE("zygote premap slot allocation failed");
    return;
  }

  size_t premapped_count = 0;
  size_t deferred_count = 0;
  size_t failed_count = 0;
  for (auto &item : batch.items) {
    PremapSlot &slot = g_premap_slots.emplace_reserved();
    slot.id = item.entry.id;
    slot.has_private_deps =
        (item.entry.flags & zygiskd::kModuleBatchHasDepDirFd) != 0;
    memcpy(slot.module_id, item.entry.module_id, sizeof(slot.module_id));
    slot.module_id[sizeof(slot.module_id) - 1] = '\0';

    if (item.entry.flags &
        (zygiskd::kModuleBatchSuspended | zygiskd::kModuleBatchDeferred)) {
      slot.kind = PremapSlotKind::DeferredToChild;
      ++deferred_count;
      item.close_fds();
      continue;
    }
    if ((item.entry.flags & zygiskd::kModuleBatchLoadFailed) ||
        item.image_fd < 0) {
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      item.close_fds();
      continue;
    }

    bool verified_fixed = false;
    if (!verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      item.close_fds();
      continue;
    }

    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), slot.module_id, slot.id);
    const auto outcome = slot.library.premap(
        item.image_fd, origin, item.dep_dir_fd, file_backed, verified_fixed,
        static_cast<int>(slot.id),
        slot.has_private_deps ? open_lazy_zygisk_subdir : nullptr);
    item.close_fds();

    switch (outcome) {
    case yukizygisk::linker::PremapOutcome::Premapped:
      slot.kind = PremapSlotKind::Premapped;
      ++premapped_count;
      break;
    case yukizygisk::linker::PremapOutcome::DeferredToChild:
      slot.kind = PremapSlotKind::DeferredToChild;
      ++deferred_count;
      break;
    case yukizygisk::linker::PremapOutcome::Failed:
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      break;
    }
  }

  g_premap_catalog_cookie = batch.header.catalog_cookie;
  g_premap_file_backed = file_backed;
  g_premap_initialized = g_premap_catalog_cookie != 0;
  LOGI("zygote premap: total=%zu premapped=%zu deferred=%zu failed=%zu "
       "cookie=%llx",
       g_premap_slots.size(), premapped_count, deferred_count, failed_count,
       static_cast<unsigned long long>(g_premap_catalog_cookie));
}

void record_module_outcome(uint32_t id, const char *module_id, uint8_t state) {
  if (g_monitor_zygote_generation == 0 || module_id == nullptr ||
      module_id[0] == '\0')
    return;
  zygiskd::ZygoteModuleOutcome item{};
  item.id = id;
  item.state = state;
  (void)snprintf(item.module_id, sizeof(item.module_id), "%s", module_id);
  if (!g_pending_module_outcomes.try_push_back(item))
    zd_report_zygote_module(module_id, state);
}

bool register_loaded_module(Module &m, uint32_t index, const char *module_id,
                            JNIEnv *env) {
  module_entry_fn entry = nullptr;
  if (yukiconnector::stealth::dispatch_allowed())
    entry = reinterpret_cast<module_entry_fn>(
        m.library.symbol("zygisk_module_entry"));
  if (entry == nullptr) {
    LOGE("module %u entry lookup failed", index);
    m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
    if (m.library.close())
      g_modules.pop_back();
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  if (!m.library.is_private() && yukizygisk::config::anonymous(g_yz_config))
    (void)yukilinker::bionic::spoof_loaded_object_maps(
        reinterpret_cast<uintptr_t>(entry), true);
  if (!m.library.is_private() &&
      !yukiconnector::unwind_bridge::attach(
          reinterpret_cast<const void *>(entry), &m.system_unwind)) {
    LOGE("module %u system unwind bridge attach failed", index);
    if (yukiconnector::stealth::recovery_pending())
      (void)yukiconnector::unwind_bridge::recover();
  }
  m.api.impl = nullptr;
  m.api.registerModule = RegisterModuleImpl;
  g_loading = &m;
  g_loading_id = static_cast<int>(index);
  {
    ModuleCallbackScope callback(m);
    if (callback && !yukizygisk::module_exceptions::entry(
                        entry, reinterpret_cast<api_table *>(&m.api), env))
      quarantine_module(m, "zygisk_module_entry");
  }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  g_loading = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed()) {
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return false;
  }
  if (m.callback_failed) {
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  if (m.version == 0) {
    m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
    if (yukiconnector::unwind_bridge::detach(m.system_unwind) &&
        m.library.close())
      g_modules.pop_back();
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  record_module_outcome(index, module_id, YZ_RUNTIME_STATE_INJECTED);
  return true;
}

void load_modules_legacy(JNIEnv *env) {
  zd_load_config();
  int sock = connect_zygiskd();
  if (sock < 0) {
    LOGE("cannot connect zygiskd");
    return;
  }
  auto req = static_cast<uint8_t>(ZdRequest::GetModuleCount);
  uint32_t count = 0;
  if (!write_all(sock, &req, 1) || !read_all(sock, &count, sizeof(count))) {
    close(sock);
    return;
  }
  close(sock);
  count = std::min(count, AcquiredModuleBatch::kMaxModules);
  if (!g_modules.try_reserve_extra(count)) {
    return;
  }
  if (count > 0)
    (void)arm_module_load_policy(0);

  for (uint32_t i = 0; i < count; ++i) {
    if (!yukiconnector::stealth::dispatch_allowed())
      break;
    if (zd_module_suspended(i))
      continue;
    char module_id[YZ_NATIVE_MODULE_ID_MAX]{};
    (void)zd_get_module_info(static_cast<int>(i), module_id, sizeof(module_id));
    int s = connect_zygiskd();
    if (s < 0) {
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    req = static_cast<uint8_t>(ZdRequest::GetModuleFd);
    if (!write_all(s, &req, 1) || !write_all(s, &i, sizeof(i))) {
      close(s);
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    int lib_fd = recv_fd(s);
    close(s);
    bool verified_fixed = false;
    if (lib_fd < 0 || !verify_sealed_ro_image(lib_fd, &verified_fixed)) {
      if (lib_fd >= 0)
        close(lib_fd);
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!verified_fixed)
      g_module_policy_armed = true;
    Module &m = g_modules.emplace_reserved();
    m.id = static_cast<int>(i);
    int directory = zd_module_dir(m.id);
    int libraries = directory >= 0 ? openat(directory, "zygisk",
                                            O_RDONLY | O_DIRECTORY | O_CLOEXEC)
                                   : -1;
    if (directory >= 0)
      close(directory);
    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), module_id, i);
    const bool loaded = m.library.open(
        lib_fd, origin, libraries, g_yz_config.yukilinker != 0,
        !yukizygisk::config::anonymous(g_yz_config), true, !verified_fixed);
    close(lib_fd);
    if (libraries >= 0)
      close(libraries);
    if (!loaded) {
      m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
      if (m.library.close())
        g_modules.pop_back();
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!register_loaded_module(m, i, module_id, env))
      return;
  }
}

/* libzygisk mapping range from yukilinker. */
uintptr_t g_self_base = 0;
size_t g_self_size = 0;

void load_modules_impl(JNIEnv *env) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("module load barrier: errno=%d", external.error());
    return;
  }
  if (!g_modules.empty())
    return;

  if (g_child_decision.pid != getpid())
    (void)zd_get_flags(static_cast<int>(getuid()), nullptr);

  if (g_premap_initialized) {
    const bool file_backed_now = !yukizygisk::config::anonymous(g_yz_config);
    const bool premap_valid =
        g_yz_config.yukilinker != 0 &&
        file_backed_now == g_premap_file_backed && g_child_decision.valid &&
        g_premap_catalog_cookie != 0 &&
        g_child_decision.catalog_cookie == g_premap_catalog_cookie &&
        g_child_decision.total_modules == g_premap_slots.size();
    if (!premap_valid) {
      LOGI("premap invalidated (yukilinker=%u file_backed=%d/%d valid=%d "
           "cookie=%llx/%llx); falling back to full batch load",
           g_yz_config.yukilinker, file_backed_now ? 1 : 0,
           g_premap_file_backed ? 1 : 0, g_child_decision.valid ? 1 : 0,
           static_cast<unsigned long long>(g_child_decision.catalog_cookie),
           static_cast<unsigned long long>(g_premap_catalog_cookie));
      zygisk_discard_preloaded_modules();
    } else {
      const size_t count = g_premap_slots.size();
      uint64_t deferred_mask = 0;
      bool need_deferred_fetch = false;
      bool need_full_deferred_batch = false;
      if (count > AcquiredModuleBatch::kMaxModules)
        return;
      std::bitset<AcquiredModuleBatch::kMaxModules> active_slot;

      for (size_t i = 0; i < count; ++i) {
        auto &slot = g_premap_slots[i];
        const bool suspended_now =
            i < 64 ? ((g_child_decision.suspended_mask_low64 >> i) & 1ULL) != 0
                   : zd_module_suspended(static_cast<uint32_t>(i));
        if (suspended_now) {
          if (slot.library.retained() && !slot.library.close())
            LOGE("failed to discard suspended premapped module %u", slot.id);
          continue;
        }
        active_slot[i] = true;
        if (slot.kind == PremapSlotKind::DeferredToChild) {
          need_deferred_fetch = true;
          if (i < 64)
            deferred_mask |= (uint64_t{1} << i);
          else
            need_full_deferred_batch = true;
        }
      }

      AcquiredModuleBatch deferred_batch;
      bool deferred_batch_ok = false;
      bool deferred_policy_armed = false;
      bool fallback_to_full_batch = false;
      if (need_deferred_fetch) {
        deferred_batch_ok = zd_acquire_module_batch(
            /*premap_only=*/false,
            /*include_mask_only=*/!need_full_deferred_batch, deferred_mask,
            &deferred_batch, nullptr, &deferred_policy_armed);
        if (deferred_policy_armed)
          g_module_policy_armed = true;
        if (deferred_batch_ok &&
            (deferred_batch.header.catalog_cookie != g_premap_catalog_cookie ||
             deferred_batch.header.total_modules != count)) {
          LOGI("premap catalog cookie drifted before deferred fetch "
               "(%llx -> %llx); falling back to full batch load",
               static_cast<unsigned long long>(g_premap_catalog_cookie),
               static_cast<unsigned long long>(
                   deferred_batch.header.catalog_cookie));
          zygisk_discard_preloaded_modules();
          fallback_to_full_batch = true;
        }
      }

      if (!fallback_to_full_batch) {
        if (!g_modules.try_reserve_extra(count)) {
          LOGE("module ownership allocation failed: count=%zu", count);
          zygisk_discard_preloaded_modules();
          return;
        }

        for (size_t i = 0; i < count; ++i) {
          if (!yukiconnector::stealth::dispatch_allowed())
            break;
          if (!active_slot[i])
            continue;
          auto &slot = g_premap_slots[i];
          const uint32_t idx = static_cast<uint32_t>(i);
          if (slot.kind == PremapSlotKind::FailedAtBoot) {
            record_module_outcome(idx, slot.module_id, YZ_RUNTIME_STATE_FAILED);
            continue;
          }

          Module &m = g_modules.emplace_reserved();
          m.id = static_cast<int>(idx);
          bool loaded = false;
          if (slot.kind == PremapSlotKind::Premapped) {
            m.library = std::move(slot.library);
            loaded = m.library.activate();
          } else if (slot.kind == PremapSlotKind::DeferredToChild &&
                     deferred_batch_ok && i < deferred_batch.items.size()) {
            auto &item = deferred_batch.items[i];
            bool verified_fixed = false;
            if ((item.entry.flags & zygiskd::kModuleBatchHasImageFd) &&
                !(item.entry.flags & zygiskd::kModuleBatchLoadFailed) &&
                verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
              char origin[PATH_MAX]{};
              format_module_origin(origin, sizeof(origin), slot.module_id, idx);
              loaded = m.library.open(item.image_fd, origin, item.dep_dir_fd,
                                      g_yz_config.yukilinker != 0,
                                      file_backed_now, true, !verified_fixed);
            }
            item.close_fds();
          }

          if (!loaded) {
            LOGE("module %u (%s) load or activation failed", idx,
                 slot.module_id);
            m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
            if (m.library.close())
              g_modules.pop_back();
            record_module_outcome(idx, slot.module_id, YZ_RUNTIME_STATE_FAILED);
            continue;
          }
          if (!register_loaded_module(m, idx, slot.module_id, env)) {
            zygisk_discard_preloaded_modules();
            return;
          }
        }

        zygisk_discard_preloaded_modules();
        g_loading = nullptr;
        g_plt_callback_tid.store(0, std::memory_order_release);
        g_cur = nullptr;
        LOGI("loaded %zu module(s) via zygote premap path", g_modules.size());
        return;
      }
    }
  }

  AcquiredModuleBatch batch;
  bool legacy_fallback = false;
  bool batch_policy_armed = false;
  if (!zd_acquire_module_batch(/*premap_only=*/false,
                               /*include_mask_only=*/false, 0, &batch,
                               &legacy_fallback, &batch_policy_armed)) {
    if (batch_policy_armed)
      g_module_policy_armed = true;
    if (legacy_fallback)
      load_modules_legacy(env);
    g_loading = nullptr;
    g_plt_callback_tid.store(0, std::memory_order_release);
    g_cur = nullptr;
    if (legacy_fallback)
      LOGI("loaded %zu module(s) via legacy path", g_modules.size());
    return;
  }

  memcpy(&g_yz_config, batch.header.config_bytes, sizeof(g_yz_config));
  if (batch_policy_armed || batch.header.policy_armed)
    g_module_policy_armed = true;

  const size_t count = batch.items.size();
  LOGI("zygiskd batch reports %zu module(s)", count);
  if (!g_modules.try_reserve_extra(count)) {
    LOGE("module ownership allocation failed: count=%zu", count);
    return;
  }

  const bool file_backed = !yukizygisk::config::anonymous(g_yz_config);
  for (size_t i = 0; i < count; ++i) {
    if (!yukiconnector::stealth::dispatch_allowed())
      break;
    auto &item = batch.items[i];
    const uint32_t idx = item.entry.id;
    if (item.entry.flags & zygiskd::kModuleBatchSuspended) {
      LOGI("module %u injection suspended for this boot", idx);
      item.close_fds();
      continue;
    }
    bool verified_fixed = false;
    if ((item.entry.flags & zygiskd::kModuleBatchLoadFailed) ||
        !(item.entry.flags & zygiskd::kModuleBatchHasImageFd) ||
        !verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
      LOGE("no valid image fd for module %u", idx);
      item.close_fds();
      record_module_outcome(idx, item.entry.module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }

    Module &m = g_modules.emplace_reserved();
    m.id = static_cast<int>(idx);
    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), item.entry.module_id, idx);
    const bool loaded = m.library.open(item.image_fd, origin, item.dep_dir_fd,
                                       g_yz_config.yukilinker != 0, file_backed,
                                       true, !verified_fixed);
    item.close_fds();
    if (!loaded) {
      LOGE("module %u load failed", idx);
      m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
      if (m.library.close())
        g_modules.pop_back();
      record_module_outcome(idx, item.entry.module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!register_loaded_module(m, idx, item.entry.module_id, env))
      return;
  }

  g_loading = nullptr;
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  LOGI("loaded %zu module(s)", g_modules.size());
}

/* zygisk API v1/v2 AppSpecializeArgs layout. */
struct AppSpecializeArgs_v1 {
  jint &uid;
  jint &gid;
  jintArray &gids;
  jint &runtime_flags;
  jint &mount_external;
  jstring &se_info;
  jstring &nice_name;
  jstring &instruction_set;
  jstring &app_data_dir;
  jboolean *const is_child_zygote;
  jboolean *const is_top_app;
  jobjectArray *const pkg_data_info_list;
  jobjectArray *const whitelisted_data_info_list;
  jboolean *const mount_data_dirs;
  jboolean *const mount_storage_dirs;

  explicit AppSpecializeArgs_v1(zygisk::AppSpecializeArgs *a)
      : uid(a->uid), gid(a->gid), gids(a->gids),
        runtime_flags(a->runtime_flags), mount_external(a->mount_external),
        se_info(a->se_info), nice_name(a->nice_name),
        instruction_set(a->instruction_set), app_data_dir(a->app_data_dir),
        is_child_zygote(a->is_child_zygote), is_top_app(a->is_top_app),
        pkg_data_info_list(a->pkg_data_info_list),
        whitelisted_data_info_list(a->whitelisted_data_info_list),
        mount_data_dirs(a->mount_data_dirs),
        mount_storage_dirs(a->mount_storage_dirs) {}
};

// Module ABI layout bridge.
void *app_args_for(const Module &m, zygisk::AppSpecializeArgs *v5,
                   AppSpecializeArgs_v1 *v1) {
  return m.version <= 2 ? static_cast<void *>(v1) : static_cast<void *>(v5);
}

// Resident modules retain their linker registration for TLS and live callbacks.
void unload_requested_modules(JNIEnv *env) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("module unload barrier: errno=%d", external.error());
    return;
  }
  size_t unloaded = 0;
  for (size_t remaining = g_modules.size(); remaining != 0; --remaining) {
    if (!yukiconnector::stealth::dispatch_allowed())
      return;
    auto &m = g_modules[remaining - 1];
    // A failed callback may already have published hooks or module pointers.
    if (m.callback_failed || !m.library.retained() ||
        !(m.option & (1u << zygisk::DLCLOSE_MODULE_LIBRARY)))
      continue;
    if (!module_plt_can_unload(m) || !zygisk_restore_module_hooks(env, m.id)) {
      LOGE("module %d unload blocked by active hooks", m.id);
      continue;
    }
    if (!yukiconnector::unwind_bridge::detach(m.system_unwind)) {
      LOGE("module %d unload blocked by active system unwind hooks", m.id);
      continue;
    }
    m.abi = nullptr;
    if (!m.library.close()) {
      LOGI("module %d retirement deferred", m.id);
      continue;
    }
    ++unloaded;
    LOGI("module %d DLCLOSE'd after post-specialize", m.id);
  }
  if (unloaded && yukiconnector::stealth::dispatch_allowed()) {
    const auto result = yukilinker::bionic::compact_exit_handlers();
    const char *status = "registration-failed";
    if (result.status == YUKILINKER_C_BIONIC_EXIT_COMPLETE)
      status = "completed";
    else if (result.status == YUKILINKER_C_BIONIC_EXIT_UNAVAILABLE)
      status = "skipped";
    LOGI("exit cleanup: modules=%zu registered=%zu/%zu status=%s errno=%d "
         "duration_us=%llu",
         unloaded, result.registered, result.requested, status, result.error,
         static_cast<unsigned long long>(result.elapsed_us));
  }
}

struct PreSpecializeCleanup {
  PreSpecializeCleanup() = default;
  PreSpecializeCleanup(const PreSpecializeCleanup &) = delete;
  PreSpecializeCleanup &operator=(const PreSpecializeCleanup &) = delete;
  PreSpecializeCleanup(PreSpecializeCleanup &&) = delete;
  PreSpecializeCleanup &operator=(PreSpecializeCleanup &&) = delete;
  ~PreSpecializeCleanup() {
    yukizygisk::linker::close_dependency_directories();
    flush_module_load_session();
  }
};

void run_app_pre_impl(zygisk::AppSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  const PreSpecializeCleanup cleanup;
  if (!external) {
    LOGE("app pre-specialize barrier: errno=%d", external.error());
    return;
  }
  if ((g_process_flags.load(std::memory_order_acquire) >> 32) !=
      static_cast<uint32_t>(getpid()))
    zygisk_snapshot_process_flags(args->uid);
  AppSpecializeArgs_v1 v1args(args);
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->preAppSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::pre_app(
              m.abi->preAppSpecialize, m.abi->impl,
              reinterpret_cast<zygisk::AppSpecializeArgs *>(
                  app_args_for(m, args, &v1args))))
        quarantine_module(m, "preAppSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
}

void run_app_post_impl(JNIEnv *env, const zygisk::AppSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("app post-specialize barrier: errno=%d", external.error());
    return;
  }
  auto *mut = const_cast<zygisk::AppSpecializeArgs *>(args);
  AppSpecializeArgs_v1 v1args(mut);
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->postAppSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::post_app(
              m.abi->postAppSpecialize, m.abi->impl,
              reinterpret_cast<const zygisk::AppSpecializeArgs *>(
                  app_args_for(m, mut, &v1args))))
        quarantine_module(m, "postAppSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  unload_requested_modules(env);
  if (yukiconnector::stealth::dispatch_allowed())
    yz_drop_runtime_header_pages();
}

void run_server_pre_impl(zygisk::ServerSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  const PreSpecializeCleanup cleanup;
  if (!external) {
    LOGE("server pre-specialize barrier: errno=%d", external.error());
    return;
  }
  if ((g_process_flags.load(std::memory_order_acquire) >> 32) !=
      static_cast<uint32_t>(getpid()))
    zygisk_snapshot_process_flags(args->uid);
  LOGI("run_server_pre: uid=%d, %zu module(s)", args->uid, g_modules.size());
  for (auto &m : g_modules) {
    LOGI("  module %d: preServer=%p postServer=%p", m.id,
         m.abi ? reinterpret_cast<void *>(m.abi->preServerSpecialize) : nullptr,
         m.abi ? reinterpret_cast<void *>(m.abi->postServerSpecialize)
               : nullptr);
    if (m.abi != nullptr && m.abi->preServerSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::pre_server(m.abi->preServerSpecialize,
                                                     m.abi->impl, args))
        quarantine_module(m, "preServerSpecialize");
    }
  }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
}

void run_server_post_impl(JNIEnv *env,
                          const zygisk::ServerSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("server post-specialize barrier: errno=%d", external.error());
    return;
  }
  LOGI("run_server_post: %zu module(s)", g_modules.size());
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->postServerSpecialize != nullptr) {
      LOGI("  module %d postServerSpecialize", m.id);
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::post_server(
              m.abi->postServerSpecialize, m.abi->impl, args))
        quarantine_module(m, "postServerSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  unload_requested_modules(env);
}

} // namespace

/* Patch our own text through zygiskd/kernel. */
extern "C" bool yz_patch_text(uintptr_t addr, const void *bytes,
                              unsigned int len) {
  if (bytes == nullptr || len == 0 || len > 64)
    return false;
  int s = connect_zygiskd();
  if (s < 0)
    return false;
  uint8_t req = static_cast<uint8_t>(ZdRequest::PatchText);
  uint64_t a64 = addr;
  uint32_t l32 = len;
  uint8_t ack = 0;
  uint8_t frame[1 + sizeof(a64) + sizeof(l32) + 64];
  frame[0] = req;
  memcpy(frame + 1, &a64, sizeof(a64));
  memcpy(frame + 1 + sizeof(a64), &l32, sizeof(l32));
  memcpy(frame + 1 + sizeof(a64) + sizeof(l32), bytes, len);
  bool ok = write_all(s, frame, 1 + sizeof(a64) + sizeof(l32) + len);
  if (ok)
    ok = read_all(s, &ack, 1) && ack != 0;
  close(s);
  return ok;
}

extern "C" uint8_t yz_patch_text_checked(uintptr_t addr, const void *expected,
                                         const void *replacement,
                                         unsigned int len) {
  if (expected == nullptr || replacement == nullptr || len == 0 || len > 64)
    return 0;
  int s = connect_zygiskd();
  if (s < 0) {
    return 0;
  }
  const uint8_t req = static_cast<uint8_t>(ZdRequest::PatchTextV2);
  const uint64_t a64 = addr;
  const uint32_t l32 = len;
  uint8_t result = 2;
  const bool sent = write_all(s, &req, 1) && write_all(s, &a64, sizeof(a64)) &&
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
using QuiesceClock = std::chrono::steady_clock;
using QuiesceDeadline = QuiesceClock::time_point;

bool quiesce_wait_event(int fd, short event,
                        const QuiesceDeadline &deadline) noexcept {
  for (;;) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - QuiesceClock::now());
    if (remaining.count() <= 0)
      return false;
    pollfd pfd{fd, event, 0};
    const int ready = poll(
        &pfd, 1, static_cast<int>(std::max<int64_t>(1, remaining.count())));
    if (ready < 0 && errno == EINTR)
      continue;
    return ready == 1 && (pfd.revents & event) != 0;
  }
}

bool quiesce_send_all(int fd, const void *buf, size_t len,
                      const QuiesceDeadline &deadline) noexcept {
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
        quiesce_wait_event(fd, POLLOUT, deadline))
      continue;
    return false;
  }
  return true;
}

bool quiesce_recv_all(int fd, void *buf, size_t len,
                      const QuiesceDeadline &deadline) noexcept {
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
        quiesce_wait_event(fd, POLLIN, deadline))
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
  const QuiesceDeadline deadline =
      QuiesceClock::now() + std::chrono::milliseconds(1000);
  const int hold_fd = connect_zygiskd();
  if (hold_fd < 0) {
    errno = saved_errno;
    return YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  const uint8_t op = static_cast<uint8_t>(ZdRequest::QuiescePeers);
  const uint32_t req_count = static_cast<uint32_t>(count);
  uint8_t ok = 0;
  if (!quiesce_send_all(hold_fd, &op, 1, deadline) ||
      !quiesce_send_all(hold_fd, &req_count, sizeof(req_count), deadline) ||
      !quiesce_send_all(hold_fd, tids, count * sizeof(int32_t), deadline) ||
      !quiesce_recv_all(hold_fd, &ok, 1, deadline) || ok == 0) {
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
  const QuiesceDeadline deadline =
      QuiesceClock::now() + std::chrono::milliseconds(1000);
  const uint8_t cmd = 1;
  uint8_t ack = 0;
  if (quiesce_send_all(hold_fd, &cmd, 1, deadline))
    (void)quiesce_recv_all(hold_fd, &ack, 1, deadline);
  close(hold_fd);
  errno = saved_errno;
}
#endif

extern "C" {
extern void (*__init_array_start[])(void) __attribute__((visibility("hidden")));
extern void (*__init_array_end[])(void) __attribute__((visibility("hidden")));
}

/* Shared core startup. */
static void core_start(const char *self_path) {
  if (!g_ctors_done) {
    for (void (**p)(void) = __init_array_start; p < __init_array_end; ++p)
      if (*p)
        (*p)();
  }
  if (!yukizygisk::linker::initialize()) {
    LOGE("Core linker runtime initialization failed");
    zd_restore_load_policy();
    return;
  }
  (void)yukilinker::bionic::prepare_linker();
  zd_load_config();
  const uint32_t runtime_generation =
      zd_get_runtime_generation(YZ_RUNTIME_KIND_ZYGOTE);
  g_monitor_zygote_pid = static_cast<uint32_t>(getpid());
  g_monitor_zygote_generation = runtime_generation;
  LOGI("core start, self=%s", self_path ? self_path : "(null)");
  if (zygisk_hook_bootstrap(self_path)) {
    zd_report_zygote(runtime_generation);
    if (g_yz_config.yukilinker != 0)
      premap_zygote_modules();
  }
  zd_restore_load_policy();
}

/* Address inside the first-stage loader mapping. */
uintptr_t g_loader_base = 0;

extern "C" void __cxa_finalize(void *);

static bool first_stage_handoff_complete() {
  if (!yukilinker::handoff::anonymous_image_matches(g_self_base, g_self_size) ||
      !yukilinker::core::runtime_profile_ready(g_self_base, g_self_size))
    return false;
  if (!yukizygisk::linker::handoff_ready(g_self_base, g_self_size))
    return false;
  const auto result =
      g_self_base == 0
          ? yukilinker::handoff::verify_loaded(
                reinterpret_cast<uintptr_t>(core_start), g_loader_base)
          : yukilinker::handoff::verify(g_self_base, g_self_size,
                                        g_loader_base);
  LOGI("loader handoff: %s; slot=%p target=%p", result.reason,
       reinterpret_cast<void *>(result.slot),
       reinterpret_cast<void *>(result.target));
  if (!result.complete && !result.tls_retained)
    LOGE("loader verification failed: %s", result.reason);
  return result.complete;
}

bool g_loader_unmap_safe = false;

extern "C" [[gnu::visibility("default")]] void
zygisk_set_load_config(const yz_config *config) {
  if (config != nullptr)
    g_yz_config = *config;
}

extern "C" [[gnu::visibility("default")]] void
zygisk_core_entry(const char *self_path, void *loader_self, void *core_base,
                  void *core_size, int early_packet_fd_plus1) {
  const int packet_fd =
      early_packet_fd_plus1 > 0 ? early_packet_fd_plus1 - 1 : -1;
  g_yz_config = yukizygisk::config::early_config(packet_fd);
  const bool endpoint_ready = yukizygisk::endpoint::initialize(packet_fd, true);
  yukizygisk::endpoint::close_packet(packet_fd, false);
  if (!endpoint_ready)
    return;
  g_loader_base = reinterpret_cast<uintptr_t>(loader_self);
  g_self_base = reinterpret_cast<uintptr_t>(core_base);
  g_self_size = reinterpret_cast<size_t>(core_size);
  core_start(self_path);
  // Never turn the first stage into an unmapped trampoline. A partial handoff
  // is safe only while its mapping remains pinned.
  const bool all_pointers_handed_off = first_stage_handoff_complete();
  g_loader_unmap_safe = all_pointers_handed_off;
  if (!g_loader_unmap_safe)
    LOGI("loader handoff is incomplete; retaining first-stage mapping");
  else
    LOGI("loader handoff is complete; first-stage mapping may be unmapped");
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
uintptr_t g_tango_stub = 0;
uint32_t g_tango_stub_size = 0;
} // namespace

extern "C" [[gnu::visibility("default")]] bool
zygisk_set_tango_stub(uint32_t stub, uint32_t size) {
  if (g_tango_stub != 0 || stub == 0 || size != YZ_TANGO_BOOTSTRAP_SIZE ||
      stub > UINT32_MAX - size)
    return false;
  g_tango_stub = stub;
  g_tango_stub_size = size;
  return true;
}

void zygisk_cleanup_tango_stub() {
  if (g_tango_stub == 0)
    return;
  const uint8_t zeros[64]{};
  while (g_tango_stub_size != 0) {
    const auto size = g_tango_stub_size < sizeof(zeros)
                          ? g_tango_stub_size
                          : static_cast<uint32_t>(sizeof(zeros));
    if (!yz_patch_text(g_tango_stub, zeros, size)) {
      LOGE("Tango trampoline cleanup failed");
      return;
    }
    __builtin___clear_cache(reinterpret_cast<char *>(g_tango_stub),
                            reinterpret_cast<char *>(g_tango_stub + size));
    g_tango_stub += size;
    g_tango_stub_size -= size;
  }
  g_tango_stub = 0;
}

/* Retire the first stage only after both references and ownership moved. */
extern "C" [[gnu::visibility("default")]] void zygisk_finalize_loader(int,
                                                                      int) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("loader retirement barrier: errno=%d", external.error());
    return;
  }
  if (!zygisk_bootstrap_handoff_complete()) {
    LOGI("loader retirement not authorized; retaining loader and dependencies");
    return;
  }

  zd_load_config();
  LOGI("finalize_loader: finalizing loader at base=%p munmap=%d",
       reinterpret_cast<void *>(g_loader_base), g_loader_unmap_safe);
  const bool released = yukilinker::handoff::close_loader_reference();
  LOGI("finalize_loader: bootstrap reference released=%d", released);
  if (released)
    g_loader_base = 0;
}

extern "C" [[gnu::visibility("default")]] void
zygisk_finalize_loader_tango(uint32_t /*got*/, uint32_t /*original*/,
                             uint32_t /*stub*/, int /*core_fd*/,
                             int /*packet_fd*/) {
  zygisk_finalize_loader(0, 0);
}

uint32_t zygisk_snapshot_process_flags(int uid) {
  uint32_t flags = 0;
  if (!zd_get_flags(uid, &flags)) {
    g_process_flags.store(0, std::memory_order_release);
    return 0;
  }
  const uint64_t owner = static_cast<uint32_t>(getpid());
  g_process_flags.store((owner << 32) | flags, std::memory_order_release);
  return flags;
}

/* 0=inject, 1=inject+umount, 2=skip+umount. */
int zygisk_inject_decision(int uid) {
  const uint32_t flags = zygisk_snapshot_process_flags(uid);
  int dec = 0;
  if (flags & zygisk::PROCESS_ON_DENYLIST) {
    if (g_yz_config.denylist_mode == 1)
      dec = 2;
    else if (g_yz_config.denylist_mode == 2)
      dec = 1;
  }
  LOGI("inject_decision: uid=%d flags=0x%x mode=%d -> decision=%d", uid, flags,
       g_yz_config.denylist_mode, dec);
  return dec;
}

bool zygisk_process_on_denylist() {
  const uint64_t snapshot = g_process_flags.load(std::memory_order_acquire);
  const uint64_t owner = static_cast<uint32_t>(getpid());
  if ((snapshot >> 32) != owner)
    return false;
  return (static_cast<uint32_t>(snapshot) & zygisk::PROCESS_ON_DENYLIST) != 0;
}

bool zygisk_modules_force_denylist_unmount() {
  constexpr uint32_t kBit = 1u
                            << static_cast<int>(zygisk::FORCE_DENYLIST_UNMOUNT);
  for (const auto &m : g_modules) {
    if ((m.option & kBit) != 0)
      return true;
  }
  return false;
}

bool zygisk_enter_clean_mount_ns() {
  if (g_monitor_zygote_generation == 0)
    return false;
  yz_child_snapshot snap{};
  if (yukizygisk::endpoint::read_snapshot(snap) &&
      (snap.flags & YZ_SNAP_F_VALID) != 0) {
    if ((snap.flags & YZ_SNAP_F_KERNEL_UMOUNT_ENABLED) == 0 ||
        (snap.flags & YZ_SNAP_F_MODULE_MOUNTED) == 0)
      return false;
    bool clean_ns_cached = false;
    for (uint32_t gen : snap.clean_mnt_ns_generations) {
      if (gen == g_monitor_zygote_generation) {
        clean_ns_cached = true;
        break;
      }
    }
    if (snap.prctl_option != 0 && snap.prctl_cookie != 0 && clean_ns_cached) {
      errno = 0;
      const long ret = prctl(
          static_cast<int>(snap.prctl_option),
          static_cast<unsigned long>(static_cast<uint32_t>(snap.prctl_cookie)),
          static_cast<unsigned long>(
              static_cast<uint32_t>(snap.prctl_cookie >> 32)),
          static_cast<unsigned long>(
              (YZ_PRCTL_SUBOP_INSTALL_CLEAN_MNT_NS << 16) |
              yukizygisk::endpoint::kAbi),
          static_cast<unsigned long>(g_monitor_zygote_generation));
      if (ret == 0) {
        LOGI("clean-mnt-ns: switched to clean mount namespace (gen=%u)",
             g_monitor_zygote_generation);
        return true;
      }
      if (errno == ECANCELED)
        return false;
    }
  }
  int s = connect_zygiskd();
  if (s < 0) {
    LOGE("clean-mnt-ns: cannot request daemon switch: %s", strerror(errno));
    return false;
  }
  volatile int32_t kernel_status = -EAGAIN;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::InstallCleanMountNs);
  zygiskd::InstallCleanMountNsRequest payload{};
  payload.generation = g_monitor_zygote_generation;
  payload.reserved = 0;
  payload.user_status_ptr =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&kernel_status));
  uint8_t ack = zygiskd::kCleanMountNsAckFailed;
  const bool ok = write_all(s, &req, sizeof(req)) &&
                  write_all(s, &payload, sizeof(payload)) &&
                  read_all(s, &ack, sizeof(ack));
  close(s);

  if (!ok || ack == zygiskd::kCleanMountNsAckDisabled)
    return false;
  const int32_t status = kernel_status;
  if (ack != zygiskd::kCleanMountNsAckScheduled || status != 0) {
    if (ack == zygiskd::kCleanMountNsAckScheduled && status != 0 &&
        status != -ECANCELED) {
      LOGE("clean-mnt-ns: kernel switch failed: %s (%d)",
           strerror(status < 0 ? -status : status), status);
    }
    return false;
  }

  LOGI("clean-mnt-ns: switched to clean mount namespace (gen=%u)",
       g_monitor_zygote_generation);
  return true;
}

namespace {
bool g_core_retiring = false;
yukizygisk::ioac::Controller g_ioac_controller;
} // namespace

void zygisk_ioac_after_fork_child() noexcept {
  g_ioac_controller.after_fork_child();
}

bool zygisk_ioac_save() noexcept { return g_ioac_controller.save(); }

void zygisk_ioac_restore() noexcept { g_ioac_controller.restore(); }

void zygisk_ioac_restore_all() noexcept { g_ioac_controller.restore_all(); }

void zygisk_discard_preloaded_modules() {
  const bool any_retained = std::any_of(
      g_premap_slots.begin(), g_premap_slots.end(),
      [](const PremapSlot &slot) { return slot.library.retained(); });
  if (!any_retained) {
    yukizygisk::CheckedVector<PremapSlot>().swap(g_premap_slots);
    g_premap_initialized = false;
    g_premap_catalog_cookie = 0;
    return;
  }
  yukiconnector::stealth::ExternalScope external;
  if (!external)
    return;
  size_t remaining = 0;
  for (auto &slot : g_premap_slots) {
    if (!slot.library.retained())
      continue;
    if (!slot.library.close()) {
      LOGE("failed to discard premapped module %u (%s)", slot.id,
           slot.module_id);
      ++remaining;
    }
  }
  if (remaining == 0) {
    yukizygisk::CheckedVector<PremapSlot>().swap(g_premap_slots);
    g_premap_initialized = false;
    g_premap_catalog_cookie = 0;
  }
}

void zygisk_self_destruct(JNIEnv *env, bool /*isolated*/) {
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  zygisk_discard_preloaded_modules();
  if (yukilinker::core::runtime_closed()) {
    if (gettid() != getpid() || !yz_capture_ready() ||
        !yz_capture_outside(g_self_base, g_self_size))
      return;
    const int status = yukilinker::core::finish_runtime_retirement();
    yukilinker_self_unmap_tail(
        reinterpret_cast<void *>(g_self_base), g_self_size,
        status == 0 ? yukilinker::core::retirement_unmap() : nullptr);
  }
  if (!g_core_retiring) {
    const auto result = zygisk_self_unhook(env);
    yz_drop_runtime_header_pages();
    if (!result.jni_restored || result.plt_pending || !result.plt_quiescent) {
      LOGE("core retirement incomplete: jni=%d pending=%d quiescent=%d",
           result.jni_restored, result.plt_pending, result.plt_quiescent);
      return;
    }
    if (!zygisk_app_core_unload_safe() ||
        !yukilinker::handoff::anonymous_image_matches(g_self_base,
                                                      g_self_size) ||
        !yukilinker::core::runtime_profile_ready(g_self_base, g_self_size))
      return;
  }
  if (!yukiconnector::stealth::retirement_window_ready(false) ||
      g_loader_base != 0 || !yz_capture_ready() ||
      !yz_capture_outside(g_self_base, g_self_size) || gettid() != getpid())
    return;
  const auto unmap = yukilinker::core::retirement_unmap();
  if (unmap == nullptr)
    return;
  if (!yukilinker::core::runtime_closed()) {
    {
      yukiconnector::stealth::Operation operation(
          yukiconnector::stealth::Access::Retire);
      if (!operation || yukiconnector::stealth::recovery_pending() ||
          !zygisk_inline_hooks_idle() ||
          !yukizygisk::connector::shutdown_stealth())
        return;
      operation.seal();
      g_core_retiring = true;
      // SDK shutdown drains its participants and removes its keys. Only keys
      // remaining afterwards require the conservative Core thread check.
      if (!yukizygisk::linker::shutdown())
        return;
      if (!yukiconnector::stealth::retirement_window_ready(
              yukilinker::core::private_tsd_used())) {
        LOGI("core retirement deferred by remaining thread state");
        return;
      }
      if (!zygisk_release_hook_storage())
        return;
      yukizygisk::CheckedVector<Module>().swap(g_modules);
      yukiconnector::unwind_bridge::trim_idle_storage();
      if (!yukizygisk::connector::trim_idle_storage())
        return;
    }
    g_cur = nullptr;
    g_loading = nullptr;
    g_plt_callback_tid.store(0, std::memory_order_release);
    LOGI("core retirement prepared; leaving private runtime");
    // Restore task_io_accounting while the endpoint VMA is still mapped.
    zygisk_ioac_restore_all();
    yukizygisk::endpoint::release();
  }
  // No owning C++ locals or runtime-using calls may follow this boundary.
  const int status = yukilinker::core::finish_runtime_retirement();
  if (!yukilinker::core::runtime_closed())
    return;
  yukilinker_self_unmap_tail(reinterpret_cast<void *>(g_self_base), g_self_size,
                             status == 0 ? unmap : nullptr);
}

bool zygisk_app_core_unload_safe() {
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  if (yukiconnector::unwind_bridge::has_active_hooks() ||
      yukizygisk::module_exceptions::any_exception_caught()) {
    LOGI("core unload deferred by active unwind hooks or caught exception");
    return false;
  }
  size_t retained = 0;
  for (const auto &m : g_modules)
    if (m.library.retained() ||
        std::any_of(m.plt_groups.begin(), m.plt_groups.end(),
                    [](const auto &group) {
                      return group->handle.valid() || group->published;
                    }))
      retained++;
  for (const auto &slot : g_premap_slots)
    if (slot.library.retained())
      retained++;
  if (retained != 0)
    LOGI("core unload deferred: %zu module(s) remain resident", retained);
  return retained == 0;
}

void zygisk_load_modules(JNIEnv *env) { load_modules_impl(env); }
void zygisk_run_app_pre(zygisk::AppSpecializeArgs *args) {
  run_app_pre_impl(args);
}
void zygisk_run_app_post(JNIEnv *env, const zygisk::AppSpecializeArgs *args) {
  run_app_post_impl(env, args);
}
void zygisk_run_server_pre(zygisk::ServerSpecializeArgs *args) {
  run_server_pre_impl(args);
}
void zygisk_run_server_post(JNIEnv *env,
                            const zygisk::ServerSpecializeArgs *args) {
  run_server_post_impl(env, args);
}
