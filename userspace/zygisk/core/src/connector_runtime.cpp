#include "connector_runtime.hpp"

#include "log.hpp"

#if YUKICONNECTOR_HAS_LINKER || defined(YUKIZYGISK_HAS_CORE_BINDINGS)
#include "linker_runtime.hpp"
#include <yukilinker.h>
#endif

#include <atomic>
#include <cerrno>
#include <climits>
#include <sched.h>
#include <unistd.h>

#if YUKICONNECTOR_HAS_IHOOK
#include "uapi/yukizygisk.h"
#include <dirent.h>

extern "C" uint8_t yz_patch_text_checked(uintptr_t addr, const void *expected,
                                         const void *replacement,
                                         unsigned int len);
extern "C" uint8_t yz_discard_text_cow(uintptr_t addr, const void *patched,
                                       const void *saved, unsigned int len);
extern "C" int yz_pause_blocked_peers(const int32_t *tids, size_t count,
                                      yukiihook_c_paused_peer_frame *out_frames,
                                      uint64_t *out_session);
extern "C" void yz_resume_blocked_peers(uint64_t session);
#endif

namespace yukizygisk::connector {
namespace {

std::atomic<yukiconnector_c_runtime *> g_runtime{nullptr};
std::atomic<uint32_t> g_init_lock{0};

uint32_t current_pid_token() noexcept {
  const auto pid = static_cast<uint32_t>(getpid());
  return pid != 0U ? pid : 1U;
}

struct ScopedInitLock {
  ScopedInitLock() noexcept {
    const uint32_t pid = current_pid_token();
    for (;;) {
      uint32_t cur = g_init_lock.load(std::memory_order_relaxed);
      if (cur != pid &&
          g_init_lock.compare_exchange_weak(cur, pid, std::memory_order_acquire,
                                            std::memory_order_relaxed))
        return;
      sched_yield();
    }
  }
  ~ScopedInitLock() { g_init_lock.store(0U, std::memory_order_release); }
  ScopedInitLock(const ScopedInitLock &) = delete;
  ScopedInitLock &operator=(const ScopedInitLock &) = delete;
  ScopedInitLock(ScopedInitLock &&) = delete;
  ScopedInitLock &operator=(ScopedInitLock &&) = delete;
};

#if YUKICONNECTOR_HAS_IHOOK
uint8_t patch_text_checked_adapter(uintptr_t addr, const void *expected,
                                   const void *replacement, size_t len,
                                   uint32_t /*flags*/,
                                   void * /*user_data*/) noexcept {
  if (expected == nullptr || replacement == nullptr || len == 0 ||
      len > YZ_PATCH_TEXT_MAX)
    return YUKIIHOOK_C_PATCH_RESULT_REJECTED;
  const uint8_t result = yz_patch_text_checked(addr, expected, replacement,
                                               static_cast<unsigned int>(len));
  return result <= YUKIIHOOK_C_PATCH_RESULT_INDETERMINATE
             ? result
             : static_cast<uint8_t>(YUKIIHOOK_C_PATCH_RESULT_INDETERMINATE);
}

uint8_t discard_cow_adapter(uintptr_t addr, const void *patched,
                            const void *saved, size_t len,
                            void * /*user_data*/) noexcept {
  if (patched == nullptr || saved == nullptr || len == 0 ||
      len > YZ_PATCH_TEXT_MAX)
    return YUKIIHOOK_C_PATCH_RESULT_REJECTED;
  const uint8_t result =
      yz_discard_text_cow(addr, patched, saved, static_cast<unsigned int>(len));
  return result <= YUKIIHOOK_C_PATCH_RESULT_INDETERMINATE
             ? result
             : static_cast<uint8_t>(YUKIIHOOK_C_PATCH_RESULT_INDETERMINATE);
}

int pause_blocked_peers_adapter(const int32_t *tids, size_t count,
                                yukiihook_c_paused_peer_frame *out_frames,
                                uint64_t *out_session,
                                void * /*user_data*/) noexcept {
  return yz_pause_blocked_peers(tids, count, out_frames, out_session);
}

void resume_blocked_peers_adapter(uint64_t session,
                                  void * /*user_data*/) noexcept {
  yz_resume_blocked_peers(session);
}
#endif

#if YUKICONNECTOR_HAS_LINKER
std::atomic<bool> g_host_services_configured{false};

void log_bionic_adapter(void *, uint32_t level, const char *message,
                        size_t length) noexcept {
  if (message == nullptr || length == 0)
    return;
  const int capped = length > 512U ? 512 : static_cast<int>(length);
  if (level >= 6U) {
    ZLOGE("%.*s", capped, message);
  } else {
    ZLOGI("%.*s", capped, message);
  }
}

#if YUKICONNECTOR_HAS_PLT
void log_unwind_adapter(void *, int level, const char *message) noexcept {
  if (message == nullptr)
    return;
  if (level >= 3) {
    ZLOGE("%s", message);
  } else {
    ZLOGI("%s", message);
  }
}
#endif
#endif

yukiconnector_c_runtime *
ensure_runtime(yukiconnector_c_error_info *error = nullptr) noexcept {
  configure_host_services();
  if (auto *rt = g_runtime.load(std::memory_order_acquire))
    return rt;
  ScopedInitLock guard;
  if (auto *rt = g_runtime.load(std::memory_order_acquire))
    return rt;

  yukiconnector_c_config cfg{};
  yukiconnector_c_config_init(&cfg);
  cfg.flags = YUKICONNECTOR_C_MANAGE_LINKER_OBSERVER |
              YUKICONNECTOR_C_MANAGE_IMAGE_PROVIDER |
              YUKICONNECTOR_C_MANAGE_PATCH_BACKEND |
              YUKICONNECTOR_C_NO_OWNED_LINKER;
#if YUKICONNECTOR_HAS_IHOOK
  yukiihook_c_patch_backend backend{};
  backend.struct_size = sizeof(backend);
  backend.kind = YUKIIHOOK_C_BACKEND_KERNEL;
  backend.patch_checked = patch_text_checked_adapter;
  backend.discard_cow = discard_cow_adapter;
  backend.user_data = nullptr;
  backend.capabilities = YUKIIHOOK_C_BACKEND_CAP_NONE;
  backend.reserved = 0;
  backend.pause_blocked_peers = pause_blocked_peers_adapter;
  backend.resume_blocked_peers = resume_blocked_peers_adapter;
  cfg.patch_backend = &backend;
#endif

  yukiconnector_c_runtime *created = nullptr;
  if (yukiconnector_c_create(&cfg, &created, error) != YUKICONNECTOR_C_OK ||
      created == nullptr)
    return nullptr;
  g_runtime.store(created, std::memory_order_release);
  return created;
}

} // namespace

void configure_host_services() noexcept {
#if YUKICONNECTOR_HAS_LINKER
  if (g_host_services_configured.load(std::memory_order_acquire))
    return;
  ScopedInitLock guard;
  if (g_host_services_configured.load(std::memory_order_relaxed))
    return;
  yukilinker_c_bionic_config bionic_cfg{};
  bionic_cfg.size = sizeof(bionic_cfg);
  bionic_cfg.version = 1U;
  bionic_cfg.user = nullptr;
  bionic_cfg.system_iterate_phdr = yukilinker_c_core_system_iterate_phdr;
  bionic_cfg.log = log_bionic_adapter;
  (void)yukilinker_c_bionic_configure(&bionic_cfg);
#if YUKICONNECTOR_HAS_PLT
  yukiconnector_c_unwind_bridge_config unwind_cfg{};
  unwind_cfg.struct_size = sizeof(unwind_cfg);
  unwind_cfg.iterate_phdr_replacement =
      reinterpret_cast<void *>(yukilinker_c_core_system_unwind_iterate_phdr);
#if defined(__arm__)
  unwind_cfg.find_exidx_replacement =
      reinterpret_cast<void *>(yukilinker_c_core_system_unwind_find_exidx);
#endif
  unwind_cfg.log = log_unwind_adapter;
  unwind_cfg.log_user = nullptr;
  (void)yukiconnector_c_unwind_bridge_configure(&unwind_cfg);
#endif
  g_host_services_configured.store(true, std::memory_order_release);
#endif
}

bool ensure_initialized() noexcept { return ensure_runtime() != nullptr; }

#if YUKICONNECTOR_HAS_LINKER
bool attach_linker(
    yukilinker_c_runtime *linker,
    const yukilinker_c_image_observer_services *host_observer) noexcept {
  if (linker == nullptr)
    return false;
  auto *rt = ensure_runtime();
  return rt != nullptr &&
         yukiconnector_c_attach_linker(rt, linker, host_observer, nullptr) ==
             YUKICONNECTOR_C_OK;
}

bool detach_linker() noexcept {
  auto *rt = g_runtime.load(std::memory_order_acquire);
  if (rt == nullptr)
    return true;
  return yukiconnector_c_detach_linker(rt, nullptr) == YUKICONNECTOR_C_OK;
}

bool has_linker() noexcept {
  auto *rt = g_runtime.load(std::memory_order_acquire);
  return rt != nullptr && yukiconnector_c_borrow_linker(rt) != nullptr;
}

#if YUKICONNECTOR_HAS_PLT
bool plt_image_from_id(yukilinker_c_image_id id,
                       yukiplt_c_image *out_image) noexcept {
  auto *rt = g_runtime.load(std::memory_order_acquire);
  return rt != nullptr && yukiconnector_c_plt_image_from_id(
                              rt, id, out_image, nullptr) == YUKICONNECTOR_C_OK;
}
#endif
#endif

bool enable_atfork(const yukiconnector_c_fork_dispatcher *dispatcher,
                   int *out_errno) noexcept {
  auto *rt = ensure_runtime();
  if (rt == nullptr) {
    if (out_errno != nullptr)
      *out_errno = EBUSY;
    return false;
  }
  yukiconnector_c_error_info err{};
  yukiconnector_c_error_info_init(&err);
  if (yukiconnector_c_enable_atfork(rt, dispatcher, &err) !=
      YUKICONNECTOR_C_OK) {
    if (out_errno != nullptr)
      *out_errno = err.sys_errno != 0 ? err.sys_errno : EBUSY;
    return false;
  }
  return true;
}

bool disable_atfork() noexcept {
  auto *rt = g_runtime.load(std::memory_order_acquire);
  if (rt == nullptr)
    return true;
  return yukiconnector_c_disable_atfork(rt, nullptr) == YUKICONNECTOR_C_OK;
}

bool fork_ready() noexcept {
  auto *rt = g_runtime.load(std::memory_order_acquire);
  return rt != nullptr &&
         yukiconnector_c_fork_ready(rt, nullptr) == YUKICONNECTOR_C_OK;
}

bool shutdown() noexcept {
  ScopedInitLock guard;
  auto *rt = g_runtime.load(std::memory_order_acquire);
  if (rt == nullptr)
    return true;
  if (yukiconnector_c_destroy(rt, nullptr) != YUKICONNECTOR_C_OK)
    return false;
  g_runtime.store(nullptr, std::memory_order_release);
  return true;
}

bool trim_idle_storage() noexcept {
  return yukiconnector_c_trim_idle_storage(nullptr) == YUKICONNECTOR_C_OK;
}

#if YUKICONNECTOR_HAS_PLT
namespace {
struct ForkHookContext {
  void (*after_child_before_maps)(void *user) noexcept = nullptr;
  void *user = nullptr;
};

#if YUKICONNECTOR_HAS_LINKER || defined(YUKIZYGISK_HAS_CORE_BINDINGS)
int fork_hook_prepare(void *) noexcept {
  if (!yukilinker_c_core_prepare_fork())
    return 0;
  yukizygisk::linker::prepare_fork_local();
  return 1;
}
void fork_hook_after_parent(void *) noexcept {
  yukizygisk::linker::after_fork_parent_local();
  yukilinker_c_core_after_fork_parent();
}
void fork_hook_after_child(void *) noexcept {
  yukilinker_c_core_after_fork_child();
}
#endif

void fork_hook_post_child_callbacks(void *raw) noexcept {
#if YUKICONNECTOR_HAS_LINKER || defined(YUKIZYGISK_HAS_CORE_BINDINGS)
  yukizygisk::linker::after_fork_child_local();
#endif
  auto *const ctx = static_cast<ForkHookContext *>(raw);
  if (ctx != nullptr && ctx->after_child_before_maps != nullptr)
    ctx->after_child_before_maps(ctx->user);
}
} // namespace

bool shutdown_stealth() noexcept {
  ScopedInitLock guard;
  auto *const rt = g_runtime.load(std::memory_order_acquire);
  const bool destroy_runtime = rt != nullptr
#if YUKICONNECTOR_HAS_LINKER
                               && yukiconnector_c_borrow_linker(rt) == nullptr
#endif
      ;
  if (!yukiconnector::stealth::shutdown(rt, destroy_runtime))
    return false;
  if (destroy_runtime)
    g_runtime.store(nullptr, std::memory_order_release);
  return true;
}

pid_t fork_process(pid_t (*original)(),
                   void (*after_child_before_maps)(void *user) noexcept,
                   void *user) noexcept {
  auto *const rt = ensure_runtime();
  ForkHookContext ctx{after_child_before_maps, user};
#if YUKICONNECTOR_HAS_LINKER || defined(YUKIZYGISK_HAS_CORE_BINDINGS)
  const yukiconnector_c_stealth_fork_hooks hooks{
      sizeof(hooks),         &ctx,
      fork_hook_prepare,     fork_hook_after_parent,
      fork_hook_after_child, fork_hook_post_child_callbacks};
  return yukiconnector::stealth::fork_process(rt, original, &hooks);
#else
  if (after_child_before_maps == nullptr)
    return yukiconnector::stealth::fork_process(rt, original, nullptr);
  const yukiconnector_c_stealth_fork_hooks hooks{
      sizeof(hooks), &ctx,    nullptr,
      nullptr,       nullptr, fork_hook_post_child_callbacks};
  return yukiconnector::stealth::fork_process(rt, original, &hooks);
#endif
}
#endif

#if YUKICONNECTOR_HAS_IHOOK
void *install_direct(void *target, void *replacement,
                     yukiihook_c_hook **out_hook,
                     bool prefer_relative) noexcept {
  if (out_hook == nullptr)
    return nullptr;
  *out_hook = nullptr;
  if (!ensure_initialized())
    return nullptr;
  yukiihook_c_install_options options{};
  yukiihook_c_install_options_init(&options);
  options.flags = prefer_relative ? YUKIIHOOK_C_INSTALL_PREFER_RELATIVE : 0U;
  void *original = nullptr;
  if (yukiconnector_c_inline_install(target, replacement, &options, &original,
                                     out_hook, nullptr) != YUKICONNECTOR_C_OK) {
    *out_hook = nullptr;
    return nullptr;
  }
  return original;
}

bool uninstall_direct(yukiihook_c_hook **hook_slot,
                      uint32_t unhook_mode) noexcept {
  if (hook_slot == nullptr)
    return false;
  if (*hook_slot == nullptr)
    return true;
  if (!ensure_initialized())
    return false;
  if (yukiconnector_c_inline_uninstall(*hook_slot, unhook_mode, nullptr) !=
      YUKICONNECTOR_C_OK)
    return false;
  *hook_slot = nullptr;
  return true;
}

bool chain_hook(void *target, void *handler, void **out_original,
                bool prefer_relative, const char **out_reason) noexcept {
  if (out_reason != nullptr)
    *out_reason = nullptr;
  if (!ensure_initialized()) {
    if (out_reason != nullptr)
      *out_reason = "runtime_unavailable";
    return false;
  }
  yukiihook_c_install_options options{};
  yukiihook_c_install_options_init(&options);
  options.flags = prefer_relative ? YUKIIHOOK_C_INSTALL_PREFER_RELATIVE : 0U;
  yukiconnector_c_error_info err{};
  yukiconnector_c_error_info_init(&err);
  if (yukiconnector_c_inline_chain_hook(target, handler, &options, out_original,
                                        &err) != YUKICONNECTOR_C_OK) {
    if (out_reason != nullptr) {
      *out_reason = err.source == YUKICONNECTOR_C_SOURCE_IHOOK
                        ? yukiihook_c_error_name(err.raw_code)
                        : yukiconnector_c_status_name(err.status);
    }
    return false;
  }
  return true;
}

bool chain_unhook(void *target, void *handler, uint32_t unhook_mode) noexcept {
  if (target == nullptr || handler == nullptr || !ensure_initialized())
    return false;
  return yukiconnector_c_inline_chain_unhook(target, handler, unhook_mode,
                                             nullptr) == YUKICONNECTOR_C_OK;
}

bool single_threaded_process() noexcept {
  DIR *tasks = opendir("/proc/self/task");
  if (tasks == nullptr)
    return false;
  unsigned int count = 0;
  errno = 0;
  while (const dirent *entry = readdir(tasks)) {
    if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9' && ++count > 1)
      break;
  }
  const int read_error = errno;
  const int closed = closedir(tasks);
  return read_error == 0 && closed == 0 && count == 1;
}

bool drain_and_check_idle(bool single_threaded) noexcept {
  return yukiconnector_c_inline_drain_and_check_idle(single_threaded ? 1 : 0) !=
         0;
}

int32_t enumerate_image_symbols(const yukiihook_c_image_view &view,
                                uint32_t resolve_flags,
                                yukiihook_c_symbol_visit_fn visitor,
                                void *user_data,
                                yukiconnector_c_error_info &error) noexcept {
  yukiconnector_c_error_info_init(&error);
  if (!visitor) {
    error.status = YUKICONNECTOR_C_NULL_POINTER;
    return error.status;
  }
  if (!ensure_runtime(&error)) {
    if (error.status == YUKICONNECTOR_C_OK)
      error.status = YUKICONNECTOR_C_NOT_ACTIVE;
    return error.status;
  }
  return yukiconnector_c_enumerate_image_symbols(&view, resolve_flags, visitor,
                                                 user_data, &error);
}
#endif

#if YUKICONNECTOR_HAS_PLT && YUKICONNECTOR_HAS_IHOOK
void *resolve_image_dynsym(const yukiplt_c_image &image, const char *path,
                           const char *sym_name) noexcept {
  if (sym_name == nullptr || sym_name[0] == '\0' || !ensure_initialized())
    return nullptr;
  yukiihook_c_image_view view{};
  if (yukiconnector_c_view_from_plt_image(&image, path,
                                          YUKIIHOOK_C_IMAGE_FLAG_SYSTEM,
                                          &view) != YUKICONNECTOR_C_OK)
    return nullptr;
  yukiihook_c_symbol_info info{};
  info.struct_size = sizeof(info);
  if (yukiconnector_c_resolve_image_symbol(&view, sym_name, nullptr,
                                           YUKIIHOOK_C_RESOLVE_DYNSYM, &info,
                                           nullptr) != YUKICONNECTOR_C_OK)
    return nullptr;
  return info.address;
}
#endif

} // namespace yukizygisk::connector

#if YUKICONNECTOR_HAS_LINKER
YUKILINKER_DEFINE_ANONYMOUS_CORE_EXPORTS()
#endif

#if YUKICONNECTOR_HAS_PLT
extern "C" pid_t __real_fork();
// Refused admission returns EBUSY before entering Bionic or cloning locks.
extern "C" __attribute__((visibility("hidden"))) pid_t __wrap_fork() {
  auto *fn = yukiconnector::stealth::underlying_fork();
  return yukizygisk::connector::fork_process(fn != nullptr ? fn : __real_fork);
}
#endif
