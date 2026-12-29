#include "checked_bitmap.hpp"
#include "process_maps.hpp"
#include <yukiconnector.hpp>
#include <yukilinker.hpp>

#include <jni.h>

#include <algorithm>
#include <android/fdsan.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <malloc.h>
#include <sched.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "art_method.hpp"
#include "connector_runtime.hpp"
#include "hook.hpp"
#include "linker_runtime.hpp"
#include "log.hpp"
#include "userspace/zygisk/endpoint.hpp"

namespace {

constexpr char kZygoteInit[] = "com.android.internal.os.ZygoteInit";
constexpr char kZygote[] = "com/android/internal/os/Zygote";
constexpr char kZygoteInitClass[] = "com/android/internal/os/ZygoteInit";
constexpr char kAndroidRuntime[] = "/libandroid_runtime.so";
constexpr char kArtPostForkChild[] = "_ZN3art3jit3Jit19PostForkChildActionEbb";

bool ends_with(std::string_view value, std::string_view suffix) {
  return value.size() >= suffix.size() &&
         std::equal(suffix.begin(), suffix.end(),
                    value.end() - static_cast<ptrdiff_t>(suffix.size()));
}

#if defined(__aarch64__) || defined(__arm__)
extern "C" {
void yz_jni_entry_0();
void yz_jni_entry_1();
void yz_jni_entry_2();
void yz_jni_entry_3();
void yz_jni_entry_4();
void yz_jni_entry_5();
void yz_jni_entry_6();
void yz_jni_entry_7();
void yz_jni_entry_8();
void yz_jni_entry_9();
void yz_jni_entry_10();
void yz_jni_entry_11();
void yz_jni_entry_12();
void yz_jni_entry_13();
void yz_jni_entry_14();

/* Target slots read by the entry stubs in jni_entry.S. */
__attribute__((visibility("hidden"))) void *g_yz_jni_targets[15] = {};
}
#endif

std::atomic<unsigned> g_strdup_callbacks{0};
std::atomic<unsigned> g_fork_callbacks{0};
std::atomic<unsigned> g_art_callbacks{0};
struct ScopedCallbackCounter {
  std::atomic<unsigned> &counter;
  explicit ScopedCallbackCounter(std::atomic<unsigned> &c) : counter(c) {
    counter.fetch_add(1, std::memory_order_acq_rel);
  }
  ~ScopedCallbackCounter() { counter.fetch_sub(1, std::memory_order_acq_rel); }
  ScopedCallbackCounter(const ScopedCallbackCounter &) = delete;
  ScopedCallbackCounter &operator=(const ScopedCallbackCounter &) = delete;
  ScopedCallbackCounter(ScopedCallbackCounter &&) = delete;
  ScopedCallbackCounter &operator=(ScopedCallbackCounter &&) = delete;
};
bool g_strdup_quiet = false;
bool g_fork_quiet = false;
bool g_art_quiet = false;
std::atomic<pid_t> g_art_prepared_pid{0};
std::atomic<pid_t> g_art_completed_pid{0};
bool g_art_requires_callback = false;
std::atomic<bool> g_child_runtime_header_touched{false};
void retire_child_hooks(bool include_art, bool allow_foreign_bypass);

using ForkFn = pid_t (*)();
using ArtPostForkChildFn = void (*)(void *, bool, bool);

yukiplt::OriginalSlot<char *(*)(const char *)> g_strdup;
yukiplt::HookHandle g_strdup_handle;
yukiplt::OperationDiagnostic g_strdup_diagnostic;
int g_strdup_recovery = 0;

yukiihook_c_hook *g_fork_inline_hook = nullptr;
ForkFn g_fork_target_fn = nullptr;
ForkFn g_fork_trampoline_fn = nullptr;
std::atomic<bool> g_fork_armed{false};

yukiihook_c_hook *g_art_inline_hook = nullptr;
ArtPostForkChildFn g_art_target_fn = nullptr;
ArtPostForkChildFn g_art_trampoline_fn = nullptr;

bool g_jni_hooked = false;
enum class ArtHookState {
  NotAttempted,
  Deferred,
  Installed,
  Failed,
  NeedsCleanup,
  Retired
};
ArtHookState g_art_state = ArtHookState::NotAttempted;
pid_t g_zygote_pid = 0;

void hook_zygote_jni();
int new_fork();
void new_art_post_fork_child(void *jit, bool is_system_server, bool is_zygote);
void retire_parent_bootstrap_plt();
void ensure_art_hook_installed();
void prepare_parent_pre_fork();

struct RuntimeHeaderRange {
  uintptr_t start = 0;
  size_t size = 0;
};

yukiplt::NamedImage g_runtime_image{};
yukiplt::NamedImage g_art_image{};
bool g_runtime_ready = false;

yukiplt::Result<yukiplt::NamedImage> find_unique_image(const char *name) {
  auto images = yukiplt::find_images({yukiplt::ImageMatch::kBasename, name, 0});
  if (!images)
    return images.error();
  if (images.value().size() != 1)
    return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
  return std::move(images.value()[0]);
}

void *resolve_import_target_readonly(const yukiplt::NamedImage &image,
                                     const char *symbol) {
  yukiplt::ImportSelector selector{};
  selector.symbol = symbol;
  const auto found = yukiplt::find_import_named(image, selector);
  if (!found || found.value().import.slot_address == 0)
    return nullptr;
  void *target = nullptr;
  std::memcpy(&target,
              reinterpret_cast<const void *>(found.value().import.slot_address),
              sizeof(target));
  return target;
}

int find_runtime_header(dl_phdr_info *info, size_t, void *data) {
  if (info == nullptr || info->dlpi_name == nullptr ||
      !ends_with(info->dlpi_name, kAndroidRuntime))
    return 0;

  auto *range = static_cast<RuntimeHeaderRange *>(data);
  const uintptr_t page_size = static_cast<uintptr_t>(getpagesize());
  if (page_size == 0 || (page_size & (page_size - 1)) != 0)
    return 0;
  for (size_t i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD || ph.p_offset != 0 || ph.p_flags != PF_R ||
        ph.p_filesz == 0)
      continue;
    uintptr_t segment = static_cast<uintptr_t>(info->dlpi_addr) +
                        static_cast<uintptr_t>(ph.p_vaddr);
    if (ph.p_filesz > UINTPTR_MAX - segment ||
        segment + ph.p_filesz > UINTPTR_MAX - (page_size - 1))
      continue;
    uintptr_t start = segment & ~(page_size - 1);
    uintptr_t end = (segment + ph.p_filesz + page_size - 1) & ~(page_size - 1);
    if (end > start) {
      *range = {start, end - start};
      return 1;
    }
  }
  return 0;
}

/* ZygoteInit means JNI is ready. */
char *new_strdup(const char *str) {
  ScopedCallbackCounter callback(g_strdup_callbacks);
  if (!g_jni_hooked && str != nullptr && std::strcmp(str, kZygoteInit) == 0) {
    g_jni_hooked = true;
    ZLOGI("reached ZygoteInit -- VM is up, JNI is now safe");
    hook_zygote_jni();
  }
  const auto original = g_strdup.load();
  return original ? original(str) : nullptr;
}

bool reset_art_method_fd(void *jit, size_t jit_size, int fd) {
  const uint64_t tag = android_fdsan_get_owner_tag(fd);
  if (tag >> 56 != ANDROID_FDSAN_OWNER_TYPE_UNIQUE_FD)
    return false;
  constexpr uint64_t kAddressMask = (uint64_t{1} << 56) - 1;
  const auto base = reinterpret_cast<uintptr_t>(jit);
  const uint64_t address = tag & kAddressMask;
  const uint64_t untagged_base = base & kAddressMask;
  if (jit_size < sizeof(int) || address < untagged_base ||
      address - untagged_base > jit_size - sizeof(int) ||
      address % alignof(int) != 0)
    return false;

  // fdsan identifies the owning unique_fd, avoiding a versioned Jit offset.
  auto *slot = static_cast<unsigned char *>(jit) + (address - untagged_base);
  int owned_fd;
  memcpy(&owned_fd, slot, sizeof(owned_fd));
  if (owned_fd != fd)
    return false;
  const int invalid_fd = -1;
  memcpy(slot, &invalid_fd, sizeof(invalid_fd));
  android_fdsan_close_with_tag(fd, tag);
  return true;
}

void hide_art_method_fds(void *jit) {
  if (jit == nullptr || android_fdsan_close_with_tag == nullptr)
    return;
  DIR *dir = opendir("/proc/self/fd");
  if (dir == nullptr)
    return;
  const size_t jit_size = malloc_usable_size(jit);
  const int dir_fd = dirfd(dir);
  while (dirent *entry = readdir(dir)) {
    if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
      continue;
    char *end = nullptr;
    const long value = strtol(entry->d_name, &end, 10);
    if (end == nullptr || *end != '\0' || value < 0 || value > INT_MAX ||
        value == dir_fd)
      continue;
    const int fd = static_cast<int>(value);
    char target[128];
    const ssize_t length =
        readlinkat(dir_fd, entry->d_name, target, sizeof(target));
    if (length <= 0 || static_cast<size_t>(length) == sizeof(target))
      continue;
    const std::string_view path(target, static_cast<size_t>(length));
    if (path != "/memfd:/boot-image-methods.art" &&
        path != "/memfd:/boot-image-methods.art (deleted)")
      continue;
    if (reset_art_method_fd(jit, jit_size, fd))
      ZLOGI("closed inherited ART methods fd before child JIT setup");
    else
      ZLOGE("ART methods fd owner is unverified; leaving it intact");
  }
  closedir(dir);
}

void enter_child_log_mode() {
  const int saved_errno = errno;
  yz_child_snapshot snap{};
  const bool ok = yukizygisk::endpoint::read_snapshot(snap) &&
                  (snap.flags & YZ_SNAP_F_VALID) != 0;
  yz_log_set_child_mode(true,
                        ok && (snap.flags & YZ_SNAP_F_DEBUG_CHILD_LOG) != 0);
  errno = saved_errno;
}

class ScopedIoacGuard {
public:
  explicit ScopedIoacGuard(bool enabled) noexcept
      : armed_(enabled && zygisk_ioac_save()) {}
  ~ScopedIoacGuard() noexcept { restore(); }
  ScopedIoacGuard(const ScopedIoacGuard &) = delete;
  ScopedIoacGuard &operator=(const ScopedIoacGuard &) = delete;
  ScopedIoacGuard(ScopedIoacGuard &&) = delete;
  ScopedIoacGuard &operator=(ScopedIoacGuard &&) = delete;

  void restore() noexcept {
    if (!armed_)
      return;
    armed_ = false;
    zygisk_ioac_restore();
  }

private:
  bool armed_;
};

pid_t fork_process_guarded(ForkFn fork_fn) noexcept {
  bool ioac_saved = false;
  const pid_t result = yukizygisk::connector::fork_process(
      fork_fn,
      +[](void *user) noexcept {
        zygisk_ioac_after_fork_child();
        *static_cast<bool *>(user) = zygisk_ioac_save();
      },
      &ioac_saved);
  if (result == 0) {
    if (ioac_saved)
      zygisk_ioac_restore();
    else
      zygisk_ioac_after_fork_child();
  }
  return result;
}

void new_art_post_fork_child(void *jit, bool is_system_server, bool is_zygote) {
  ScopedCallbackCounter callback(g_art_callbacks);
  if (g_zygote_pid != 0 && getpid() != g_zygote_pid) {
    enter_child_log_mode();
    const int saved_errno = errno;
    {
      ScopedIoacGuard art_guard(true);
      // Clear ART's owner before it can queue MapBootImageMethodsTask. The
      // child keeps its existing image pages; the parent's shared fd is intact.
      hide_art_method_fds(jit);
      g_art_prepared_pid.store(getpid(), std::memory_order_release);
      if (!is_zygote)
        retire_child_hooks(true, false);
    }
    errno = saved_errno;
  }
  auto *const call_target =
      g_art_inline_hook == nullptr ? g_art_target_fn : g_art_trampoline_fn;
  if (call_target != nullptr)
    call_target(jit, is_system_server, is_zygote);
  if (g_zygote_pid != 0 && getpid() != g_zygote_pid)
    g_art_completed_pid.store(getpid(), std::memory_order_release);
}

int current_thread_count() {
  DIR *dir = opendir("/proc/self/task");
  if (dir == nullptr)
    return -1;
  int count = 0;
  errno = 0;
  while (dirent *entry = readdir(dir)) {
    if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9')
      ++count;
  }
  const int error = errno;
  const int closed = closedir(dir);
  return error == 0 && closed == 0 ? count : -1;
}

void retire_parent_bootstrap_plt() {
  if (!g_jni_hooked || g_zygote_pid == 0 || getpid() != g_zygote_pid ||
      !g_strdup_handle.valid())
    return;
  if (g_strdup_callbacks.load(std::memory_order_acquire) != 0 ||
      current_thread_count() != 1)
    return;
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation)
    return;
  yukiplt::SlotReport slot;
  const auto error = yukiconnector::stealth::unhook(g_strdup_handle, &slot, 1,
                                                    &g_strdup_diagnostic);
  yukiconnector::stealth::set_recovery(g_strdup_recovery,
                                       g_strdup_handle.valid());
  if (!g_strdup_handle.valid()) {
    g_strdup_quiet = true;
    ZLOGI("parent bootstrap PLT retired before fork");
  } else {
    ZLOGE("parent bootstrap PLT retirement: %s errno=%d consumed=%d",
          yukiplt::error_name(error.code), error.sys_errno,
          g_strdup_diagnostic.handle_consumed);
  }
}

void ensure_art_hook_installed() {
  if (g_zygote_pid == 0 || getpid() != g_zygote_pid)
    return;
  if (g_art_state != ArtHookState::NotAttempted &&
      g_art_state != ArtHookState::Deferred)
    return;
  const int threads = current_thread_count();
  if (threads != 1) {
    g_art_state = ArtHookState::Deferred;
    return;
  }
  yukiconnector::stealth::Operation operation;
  if (!operation)
    return;
  auto art = find_unique_image("libart.so");
  if (!art && art.error().code == yukiplt::ErrorCode::kImageNotFound)
    art = find_unique_image("libartd.so");
  if (!art) {
    g_art_state = ArtHookState::Failed;
    ZLOGE("ART discovery: %s", yukiplt::error_name(art.error().code));
    return;
  }
  g_art_image = std::move(art.value());
  void *target = resolve_import_target_readonly(g_art_image, kArtPostForkChild);
  if (target == nullptr) {
    const yukiplt_c_image art_image{
        g_art_image.image.load_bias,
        g_art_image.image.phdr_table,
        g_art_image.image.phdr_count,
        g_art_image.image.instance_token,
    };
    target = yukizygisk::connector::resolve_image_dynsym(
        art_image, g_art_image.path.c_str(), kArtPostForkChild);
  }
  if (target == nullptr)
    target = dlsym(RTLD_DEFAULT, kArtPostForkChild);
  if (target == nullptr) {
    void *dl = dlopen(g_art_image.path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (dl != nullptr) {
      target = dlsym(dl, kArtPostForkChild);
      dlclose(dl);
    }
  }
  if (target == nullptr) {
    g_art_state = ArtHookState::Failed;
    ZLOGE("ART symbol %s not found", kArtPostForkChild);
    return;
  }
  void *tramp = yukizygisk::connector::install_direct(
      target, reinterpret_cast<void *>(new_art_post_fork_child),
      &g_art_inline_hook, true);
  if (tramp != nullptr && g_art_inline_hook != nullptr) {
    g_art_target_fn = reinterpret_cast<ArtPostForkChildFn>(target);
    g_art_trampoline_fn = reinterpret_cast<ArtPostForkChildFn>(tramp);
    g_art_requires_callback = true;
    g_art_quiet = false;
    g_art_state = ArtHookState::Installed;
    ZLOGI("ART inline hook installed: threads=%d target=%p tramp=%p", threads,
          target, tramp);
  } else {
    g_art_state = ArtHookState::Failed;
    ZLOGE("ART inline hook failed: threads=%d target=%p", threads, target);
  }
}

void prepare_parent_pre_fork() {
  if (g_zygote_pid == 0 || getpid() != g_zygote_pid)
    return;
  retire_parent_bootstrap_plt();
  ensure_art_hook_installed();
}

struct ZygiskContext {
  JNIEnv *env = nullptr;
  pid_t pid = -1;
  bool fork_attempted = false;
  bool intercept_runtime_fork = false;
  int fork_errno = 0;
  jboolean *child_zygote = nullptr;
  jintArray *fds_to_ignore = nullptr; // app fork only -- the exempt channel
  bool skip_fd_sanitize = false;
  android_fdsan_error_level saved_fdsan_level =
      ANDROID_FDSAN_ERROR_LEVEL_DISABLED;
  bool has_saved_fdsan_level = false;
  yukizygisk::CheckedBitmap allowed_fds;
  yukizygisk::CheckedVector<int> ignored_fds;
  yukizygisk::CheckedVector<int> exempted_fds;
};

ZygiskContext *g_ctx = nullptr;

void retire_child_hooks(bool include_art, bool allow_foreign_bypass) {
  if (g_zygote_pid == 0 || getpid() == g_zygote_pid)
    return;
  const int threads = current_thread_count();
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation)
    return;
  auto retire_inline = [&](yukiihook_c_hook **slot, const char *name) -> bool {
    if (*slot == nullptr)
      return true;
    if (yukizygisk::connector::uninstall_direct(
            slot, YUKIIHOOK_C_UNHOOK_DISCARD_COW_PAGES))
      return true;
    if (allow_foreign_bypass &&
        yukizygisk::connector::uninstall_direct(
            slot, YUKIIHOOK_C_UNHOOK_BYPASS_ON_FOREIGN_OVERWRITE))
      return true;
    ZLOGE("child %s inline hook retirement failed (threads=%d bypass=%d)", name,
          threads, allow_foreign_bypass ? 1 : 0);
    return false;
  };
  if (g_fork_inline_hook != nullptr) {
    yukiconnector::stealth::set_underlying_fork(nullptr);
    if (!retire_inline(&g_fork_inline_hook, "fork"))
      yukiconnector::stealth::set_underlying_fork(g_fork_trampoline_fn);
  }
  if (g_fork_inline_hook == nullptr && threads == 1)
    g_fork_quiet = true;
  if (g_strdup_handle.valid()) {
    yz_mark_runtime_header_touched();
    yukiplt::SlotReport slot;
    const auto error = yukiconnector::stealth::unhook(g_strdup_handle, &slot, 1,
                                                      &g_strdup_diagnostic);
    yukiconnector::stealth::set_recovery(g_strdup_recovery,
                                         g_strdup_handle.valid());
    if (!error.ok())
      ZLOGE("child bootstrap PLT retirement: %s errno=%d consumed=%d",
            yukiplt::error_name(error.code), error.sys_errno,
            g_strdup_diagnostic.handle_consumed);
  }
  if (!g_strdup_handle.valid() && threads == 1)
    g_strdup_quiet = true;
  if (include_art) {
    if (g_art_inline_hook != nullptr &&
        g_art_prepared_pid.load(std::memory_order_acquire) == getpid()) {
      (void)retire_inline(&g_art_inline_hook, "art");
    }
    if (g_art_inline_hook == nullptr &&
        (threads == 1 || !g_art_requires_callback))
      g_art_quiet = true;
    if (g_art_inline_hook == nullptr && g_art_state == ArtHookState::Installed)
      g_art_state = ArtHookState::Retired;
  }
  ZLOGI("child hook retirement: threads=%d fork=%d bootstrap=%d art=%d",
        threads, g_fork_quiet, g_strdup_quiet, g_art_quiet);
}

bool is_isolated(int uid) {
  int app_id = uid % 100000;
  return app_id >= 90000 && app_id <= 99999;
}

int forked_decision(bool is_child, int uid) {
  if (!is_child)
    return 0;
  if (is_isolated(uid))
    return 2;
  return zygisk_inject_decision(uid);
}

/* App zygotes are named after the owning package (com.example_zygote) and run
 * as that package's uid; they only fork isolated processes, which never load
 * modules, so the core is disposable once preload is done. Bare names such as
 * webview_zygote or vendor stub_zygote fork ordinary processes that still need
 * module injection, so they keep it. */
bool yz_app_zygote_can_unmap(JNIEnv *env, jstring nice_name, jint uid) {
  if (nice_name == nullptr)
    return false;
  const char *name = env->GetStringUTFChars(nice_name, nullptr);
  if (name == nullptr) {
    env->ExceptionClear();
    return false;
  }
  const std::string_view view(name);
  size_t suffix_len = 0;
  if (ends_with(view, "_zygote_4k"))
    suffix_len = sizeof("_zygote_4k") - 1;
  else if (ends_with(view, "_zygote"))
    suffix_len = sizeof("_zygote") - 1;
  const bool named_app_zygote =
      suffix_len != 0 && view.size() > suffix_len + 1 &&
      view.substr(0, view.size() - suffix_len).find('.') !=
          std::string_view::npos;
  const int app_id = static_cast<int>(uid % 100000);
  const bool app_uid = app_id >= 10000 && app_id <= 19999;
  if (named_app_zygote)
    ZLOGI("app zygote %s (uid=%d, app_id=%d): %s", name, static_cast<int>(uid),
          app_id, app_uid ? "retiring child hooks" : "keeping zygote hooks");
  env->ReleaseStringUTFChars(nice_name, name);
  return named_app_zygote && app_uid;
}

bool is_app_uid(int uid) {
  if (uid < 0)
    return false;
  const int app_id = uid % 100000;
  return app_id >= 10000 && app_id <= 19999;
}

bool prepare_app_child_mount_clean(int uid) {
  /* webview_zygote (UID 1053) and non-app system UIDs stay on upstream
   * kernel_umount governed by the superuser allowlist/umount profile. */
  const bool isolated = is_isolated(uid);
  if (!isolated && !is_app_uid(uid))
    return false;
  if (!isolated && !zygisk_process_on_denylist() &&
      !zygisk_modules_force_denylist_unmount())
    return false;
  if (current_thread_count() != 1) {
    ZLOGI("clean-mnt-ns: deferring to kernel_umount (threads!=1)");
    return false;
  }
  return zygisk_enter_clean_mount_ns();
}

void clear_current_ctx() {
  if (g_ctx != nullptr) {
    yukizygisk::CheckedBitmap().swap(g_ctx->allowed_fds);
    yukizygisk::CheckedVector<int>().swap(g_ctx->exempted_fds);
    yukizygisk::CheckedVector<int>().swap(g_ctx->ignored_fds);
    g_ctx = nullptr;
  }
}

void finish_app_child(JNIEnv *env, bool can_unmap, bool isolated) {
  // Retire child-only state; zygotes that inject descendants keep their hooks.
  clear_current_ctx();
  if (!can_unmap)
    return;
  zygisk_discard_preloaded_modules();
  zygisk_self_destruct(env, isolated);
}

/* The native specialize fork becomes a no-op after ctx_fork_pre. */
int new_fork() {
  ScopedCallbackCounter callback(g_fork_callbacks);
  if (g_fork_armed.load(std::memory_order_acquire) && g_ctx != nullptr &&
      g_ctx->intercept_runtime_fork &&
      (g_ctx->fork_attempted || g_ctx->pid >= 0)) {
    g_ctx->intercept_runtime_fork = false;
    if (g_ctx->pid < 0)
      errno = g_ctx->fork_errno;
    if (g_ctx->pid == 0 &&
        (g_ctx->child_zygote == nullptr || *g_ctx->child_zygote == JNI_FALSE)) {
      const int saved_errno = errno;
      {
        ScopedIoacGuard retire_guard(true);
        retire_child_hooks(false, false);
      }
      errno = saved_errno;
    }
    if (g_ctx->pid == 0 && g_ctx->has_saved_fdsan_level &&
        &android_fdsan_set_error_level != nullptr) {
      android_fdsan_set_error_level(ANDROID_FDSAN_ERROR_LEVEL_DISABLED);
    }
    return g_ctx->pid;
  }
  if (g_fork_armed.load(std::memory_order_acquire) && g_zygote_pid != 0 &&
      getpid() == g_zygote_pid)
    prepare_parent_pre_fork();
  auto *const fork_fn =
      g_fork_inline_hook != nullptr ? g_fork_trampoline_fn : g_fork_target_fn;
  const int result = fork_process_guarded(fork_fn);
  if (result == 0) {
    g_strdup_callbacks.store(0, std::memory_order_release);
    g_fork_callbacks.store(1, std::memory_order_release);
    g_art_callbacks.store(0, std::memory_order_release);
    g_child_runtime_header_touched.store(false, std::memory_order_release);
    enter_child_log_mode();
  }
  return result;
}

size_t fd_table_size() {
  long n = sysconf(_SC_OPEN_MAX);
  return n > 0 ? static_cast<size_t>(n) : 1024;
}

bool ensure_allowed_fd_capacity(ZygiskContext *ctx, int fd) {
  if (ctx == nullptr || fd < 0)
    return false;
  const size_t need = static_cast<size_t>(fd) + 1U;
  if (need <= ctx->allowed_fds.size())
    return true;
  if (fd >= 1048576)
    return false;
  size_t next = !ctx->allowed_fds.empty() ? ctx->allowed_fds.size() : 1024U;
  while (next < need) {
    if (next > SIZE_MAX / 2U) {
      next = need;
      break;
    }
    next *= 2U;
  }
  yukizygisk::CheckedBitmap grown;
  if (!grown.try_reset(next))
    return false;
  const size_t old_size = ctx->allowed_fds.size();
  for (size_t i = 0; i < old_size; ++i) {
    if (ctx->allowed_fds[i])
      grown.set(i, true);
  }
  ctx->allowed_fds.swap(grown);
  return true;
}

bool mark_allowed(ZygiskContext *ctx, int fd) {
  if (ctx == nullptr || fd < 0)
    return true;
  if (!ensure_allowed_fd_capacity(ctx, fd))
    return false;
  ctx->allowed_fds.set(fd, true);
  return true;
}

bool set_fifo_ui_scheduler(int policy, int priority) {
  sched_param param{};
  param.sched_priority = priority;
  if (sched_setscheduler(0, policy, &param) != 0) {
    ZLOGE("sched_setscheduler(%#x) failed: %s", policy, strerror(errno));
    return false;
  }
  return true;
}

[[noreturn]] void abort_fifo_ui_scheduler(JNIEnv *env) {
  env->FatalError("failed to apply FIFO UI scheduler state");
  _exit(127);
}

bool parse_proc_fd_name(const char *name, int dfd, int &out_fd) {
  if (name == nullptr || name[0] < '0' || name[0] > '9')
    return false;
  char *end = nullptr;
  const long val = strtol(name, &end, 10);
  if (end == nullptr || *end != '\0' || val < 0 || val > INT_MAX || val == dfd)
    return false;
  out_fd = static_cast<int>(val);
  return true;
}

/* Real fork; child snapshots native fds. */
void ctx_fork_pre(ZygiskContext *ctx, bool fifo_ui = false) {
  // An empty bitmap cannot represent a failed snapshot. Reserve it while
  // allocation failure can still use the regular fork error path.
  if (!ctx->allowed_fds.try_reset(fd_table_size())) {
    ctx->fork_attempted = true;
    ctx->pid = -1;
    ctx->fork_errno = ENOMEM;
    errno = ENOMEM;
    return;
  }
  prepare_parent_pre_fork();
  if (&android_fdsan_get_error_level != nullptr &&
      &android_fdsan_set_error_level != nullptr) {
    ctx->saved_fdsan_level = android_fdsan_get_error_level();
    ctx->has_saved_fdsan_level = true;
  }
  if (fifo_ui)
    set_fifo_ui_scheduler(SCHED_FIFO, 1);
  ctx->fork_attempted = true;
  auto *const fork_fn =
      g_fork_inline_hook != nullptr ? g_fork_trampoline_fn : g_fork_target_fn;
  ctx->pid = fork_process_guarded(fork_fn);
  if (ctx->pid == 0) {
    g_strdup_callbacks.store(0, std::memory_order_release);
    g_fork_callbacks.store(0, std::memory_order_release);
    g_art_callbacks.store(0, std::memory_order_release);
    g_child_runtime_header_touched.store(false, std::memory_order_release);
    enter_child_log_mode();
  }
  ctx->fork_errno = ctx->pid < 0 ? errno : 0;
  if (fifo_ui) {
    if (ctx->pid == 0) {
      if (!set_fifo_ui_scheduler(SCHED_FIFO | SCHED_RESET_ON_FORK, 1))
        abort_fifo_ui_scheduler(ctx->env);
    } else {
      if (!set_fifo_ui_scheduler(SCHED_OTHER, 0))
        abort_fifo_ui_scheduler(ctx->env);
    }
  }
  if (ctx->pid != 0)
    return; // zygote
  if (DIR *d = opendir("/proc/self/fd")) {
    int dfd = dirfd(d);
    while (dirent *e = readdir(d)) {
      int fd = -1;
      if (parse_proc_fd_name(e->d_name, dfd, fd) && !mark_allowed(ctx, fd)) {
        closedir(d);
        ZLOGE("failed to record inherited file descriptor %d", fd);
        _exit(127);
      }
    }
    closedir(d);
  }
}

void reconcile_fifo_ui_scheduler(ZygiskContext *ctx, bool armed, bool enabled) {
  if (ctx->pid == 0 && armed && !enabled &&
      !set_fifo_ui_scheduler(SCHED_OTHER, 0))
    abort_fifo_ui_scheduler(ctx->env);
}

bool is_fd_exempted(const ZygiskContext *ctx, int fd) {
  if (ctx == nullptr)
    return false;
  return std::find(ctx->exempted_fds.begin(), ctx->exempted_fds.end(), fd) !=
             ctx->exempted_fds.end() ||
         std::find(ctx->ignored_fds.begin(), ctx->ignored_fds.end(), fd) !=
             ctx->ignored_fds.end();
}

bool ingest_fds_to_ignore(ZygiskContext *ctx) {
  if (ctx == nullptr || ctx->pid != 0 || ctx->fds_to_ignore == nullptr ||
      *ctx->fds_to_ignore == nullptr)
    return true;
  JNIEnv *env = ctx->env;
  if (env == nullptr || env->ExceptionCheck())
    return false;
  jintArray old = *ctx->fds_to_ignore;
  const jsize old_len = env->GetArrayLength(old);
  if (env->ExceptionCheck() || old_len < 0)
    return false;
  ctx->ignored_fds.clear();
  constexpr jsize kChunkSize = 64;
  jint values[kChunkSize];
  for (jsize offset = 0; offset < old_len;) {
    const jsize count = std::min(kChunkSize, old_len - offset);
    env->GetIntArrayRegion(old, offset, count, values);
    if (env->ExceptionCheck())
      return false;
    for (jsize i = 0; i < count; ++i) {
      const int fd = values[i];
      if (fd < 0)
        continue;
      if (std::find(ctx->ignored_fds.begin(), ctx->ignored_fds.end(), fd) ==
              ctx->ignored_fds.end() &&
          !ctx->ignored_fds.try_push_back(fd))
        return false;
      if (!mark_allowed(ctx, fd))
        return false;
    }
    offset += count;
  }
  return true;
}

bool redirect_fd_inplace(int src_fd, int dst_fd) {
  if (src_fd < 0 || dst_fd < 0)
    return false;
  if (src_fd == dst_fd)
    return true;
  const int fd_flags = fcntl(dst_fd, F_GETFD);
  const int dup_flags =
      (fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0) ? O_CLOEXEC : 0;
  return dup3(src_fd, dst_fd, dup_flags) == dst_fd;
}

bool neutralize_child_fd(ZygiskContext *ctx, int fd, bool keep_slot = false) {
  if (fd < 0 || is_fd_exempted(ctx, fd))
    return false;
  const uint64_t tag =
#if defined(__ANDROID__)
      android_fdsan_get_owner_tag(fd);
#else
      0;
#endif
  if (!keep_slot && tag == 0) {
    if (close(fd) == 0 || errno == EBADF) {
      if (ctx != nullptr && static_cast<size_t>(fd) < ctx->allowed_fds.size())
        ctx->allowed_fds.set(fd, false);
      return true;
    }
  }
  int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (null_fd < 0)
    null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (null_fd < 0)
    return false;
  const bool ok = redirect_fd_inplace(null_fd, fd);
  if (null_fd != fd)
    close(null_fd);
  if (!ok)
    return false;
  if (ctx != nullptr) {
    if (!mark_allowed(ctx, fd))
      return false;
    if (ctx->fds_to_ignore != nullptr && !is_fd_exempted(ctx, fd))
      (void)ctx->exempted_fds.try_push_back(fd);
  }
  return true;
}

bool is_system_partition_path(std::string_view path) {
  if (ends_with(path, " (deleted)"))
    return false;
  constexpr std::string_view kPrefixes[] = {
      "/system/", "/vendor/", "/product/", "/system_ext/",
      "/odm/",    "/apex/",   "/oem/"};
  for (const auto prefix : kPrefixes) {
    if (path.size() > prefix.size() && path.substr(0, prefix.size()) == prefix)
      return true;
  }
  return false;
}

/* Drop inherited module fds without tripping fdsan owners. */
int close_inherited_module_fds(ZygiskContext *ctx) {
  DIR *d = opendir("/proc/self/fd");
  if (d == nullptr)
    return 0;
  const int dfd = dirfd(d);
  int closed = 0;
  char target[PATH_MAX];
  for (dirent *e; (e = readdir(d)) != nullptr;) {
    int fd = -1;
    if (!parse_proc_fd_name(e->d_name, dfd, fd))
      continue;
    const ssize_t n = readlinkat(dfd, e->d_name, target, sizeof(target) - 1);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(target) - 1)
      continue;
    target[n] = '\0';
    if (strstr(target, "/data/adb/modules") != nullptr &&
        neutralize_child_fd(ctx, fd, true))
      ++closed;
  }
  closedir(d);
  return closed;
}

/* Rebind overlaid system files or neutralize missing overlay files after
 * entering the clean mount namespace. */
void reconcile_clean_mount_ns_fds(ZygiskContext *ctx) {
  DIR *d = opendir("/proc/self/fd");
  if (d == nullptr)
    return;
  const int dfd = dirfd(d);
  char target[PATH_MAX];
  for (dirent *e; (e = readdir(d)) != nullptr;) {
    int fd = -1;
    if (!parse_proc_fd_name(e->d_name, dfd, fd))
      continue;
    if (is_fd_exempted(ctx, fd))
      continue;
    const ssize_t n = readlinkat(dfd, e->d_name, target, sizeof(target) - 1);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(target) - 1)
      continue;
    target[n] = '\0';
    const std::string_view path(target, static_cast<size_t>(n));
    if (path.find("/data/adb/modules") != std::string_view::npos) {
      (void)neutralize_child_fd(ctx, fd, true);
      continue;
    }
    if (!is_system_partition_path(path))
      continue;
    const int fl = fcntl(fd, F_GETFL);
    if (fl < 0)
      continue;
    const bool is_path_fd = (fl & O_PATH) != 0;
    if (!is_path_fd && (fl & O_ACCMODE) != O_RDONLY)
      continue;
    struct stat fd_st{};
    if (fstat(fd, &fd_st) != 0)
      continue;
    if (!is_path_fd && !S_ISREG(fd_st.st_mode))
      continue;
    struct stat clean_st{};
    if (stat(target, &clean_st) == 0) {
      if (clean_st.st_dev == fd_st.st_dev && clean_st.st_ino == fd_st.st_ino)
        continue;
      bool rebound = false;
      if (is_path_fd) {
        if ((clean_st.st_mode & S_IFMT) == (fd_st.st_mode & S_IFMT)) {
          const int clean_fd = open(target, O_PATH | O_CLOEXEC);
          if (clean_fd >= 0) {
            struct stat reopened_st{};
            if (fstat(clean_fd, &reopened_st) == 0 &&
                (reopened_st.st_mode & S_IFMT) == (fd_st.st_mode & S_IFMT)) {
              rebound = redirect_fd_inplace(clean_fd, fd);
            }
            if (clean_fd != fd)
              close(clean_fd);
          }
        }
        if (rebound && ctx != nullptr && ctx->fds_to_ignore != nullptr &&
            !is_fd_exempted(ctx, fd)) {
          (void)mark_allowed(ctx, fd);
          (void)ctx->exempted_fds.try_push_back(fd);
        }
      } else if (S_ISREG(clean_st.st_mode)) {
        const off64_t off = lseek64(fd, 0, SEEK_CUR);
        const int clean_fd =
            open(target, O_RDONLY | O_CLOEXEC | (fl & O_NONBLOCK));
        if (clean_fd >= 0) {
          struct stat reopened_st{};
          const bool ok_type = fstat(clean_fd, &reopened_st) == 0 &&
                               S_ISREG(reopened_st.st_mode);
          const bool ok_off =
              off >= 0 && (off == 0 || lseek64(clean_fd, off, SEEK_SET) == off);
          if (ok_type && ok_off)
            rebound = redirect_fd_inplace(clean_fd, fd);
          if (clean_fd != fd)
            close(clean_fd);
        }
      }
      if (!rebound)
        (void)neutralize_child_fd(ctx, fd, true);
    } else if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP) {
      (void)neutralize_child_fd(ctx, fd, true);
    }
  }
  closedir(d);
}

bool append_exempted_fds_delta(ZygiskContext *ctx, size_t start_index) {
  if (ctx->pid != 0)
    return true;
  JNIEnv *env = ctx->env;
  if (env == nullptr || env->ExceptionCheck())
    return false;
  if (ctx->fds_to_ignore == nullptr)
    return true;

  const size_t total_exempt = ctx->exempted_fds.size();
  const size_t delta =
      start_index < total_exempt ? total_exempt - start_index : 0U;
  jintArray old = *ctx->fds_to_ignore;
  const jsize old_len = old != nullptr ? env->GetArrayLength(old) : 0;
  if (old != nullptr && env->ExceptionCheck())
    return false;
  if (old_len < 0 || delta > static_cast<size_t>(INT_MAX - old_len)) {
    ZLOGE("JNI descriptor array is too large");
    return false;
  }
  jintArray merged = nullptr;
  if (delta > 0U) {
    merged = env->NewIntArray(static_cast<jsize>(old_len + delta));
    if (merged == nullptr || env->ExceptionCheck()) {
      if (merged != nullptr)
        env->DeleteLocalRef(merged);
      return false;
    }
  }
  const auto failed = [&]() {
    if (merged != nullptr)
      env->DeleteLocalRef(merged);
    return false;
  };
  constexpr jsize kChunkSize = 64;
  jint values[kChunkSize];
  for (jsize offset = 0; offset < old_len;) {
    const jsize count = std::min(kChunkSize, old_len - offset);
    env->GetIntArrayRegion(old, offset, count, values);
    if (env->ExceptionCheck())
      return failed();
    if (merged != nullptr) {
      env->SetIntArrayRegion(merged, offset, count, values);
      if (env->ExceptionCheck())
        return failed();
    }
    for (jsize i = 0; i < count; ++i) {
      if (!mark_allowed(ctx, values[i]))
        return failed();
    }
    offset += count;
  }
  if (merged != nullptr) {
    env->SetIntArrayRegion(merged, old_len, static_cast<jsize>(delta),
                           ctx->exempted_fds.data() + start_index);
    if (env->ExceptionCheck())
      return failed();
    for (size_t i = start_index; i < total_exempt; ++i) {
      if (!mark_allowed(ctx, ctx->exempted_fds[i]))
        return failed();
    }
    *ctx->fds_to_ignore = merged;
  }
  return true;
}

bool merge_exempted_fds(ZygiskContext *ctx) {
  return append_exempted_fds_delta(ctx, 0U);
}

/* Apply exemptFd and neutralize non-native fds in the child. */
bool ctx_sanitize_fds(ZygiskContext *ctx) {
  if (ctx->pid != 0)
    return true;
  const size_t merged_exempt_count = ctx->exempted_fds.size();
  if (!merge_exempted_fds(ctx))
    return false;

  if (DIR *d = opendir("/proc/self/fd")) {
    int dfd = dirfd(d);
    while (dirent *e = readdir(d)) {
      int fd = -1;
      if (!parse_proc_fd_name(e->d_name, dfd, fd))
        continue;
      if (static_cast<size_t>(fd) >= ctx->allowed_fds.size() ||
          !ctx->allowed_fds[fd])
        (void)neutralize_child_fd(ctx, fd);
    }
    closedir(d);
  }
  if (ctx->exempted_fds.size() > merged_exempt_count &&
      !append_exempted_fds_delta(ctx, merged_exempt_count))
    return false;
  return true;
}

void ctx_sanitize_fds_or_exit(ZygiskContext *ctx) {
  if (!ctx_sanitize_fds(ctx)) {
    // The real fork already succeeded. Returning to Java here would make the
    // child follow the parent's fork-failure path without specialization.
    ZLOGE("failed to prepare child file descriptors");
    _exit(127);
  }
}

void merge_exempted_fds_or_exit(ZygiskContext *ctx) {
  if (!ctx->exempted_fds.empty() && !merge_exempted_fds(ctx)) {
    ZLOGE("failed to update ignored child file descriptors");
    _exit(127);
  }
}

void prepare_forked_app_child(JNIEnv *env, ZygiskContext &ctx,
                              zygisk::AppSpecializeArgs &args, jint &uid,
                              jint orig_uid, jint *cgroup_uid,
                              jstring nice_name, jboolean is_child_zygote,
                              bool &can_unmap, bool &run_modules) {
  can_unmap = ctx.pid == 0 && (!is_child_zygote ||
                               yz_app_zygote_can_unmap(env, nice_name, uid));
  run_modules = ctx.pid == 0 && !is_isolated(uid) && !is_child_zygote;
  const int decision = forked_decision(ctx.pid == 0, uid);
  if (decision == 2)
    run_modules = false;
  if (run_modules) {
    if (!ingest_fds_to_ignore(&ctx)) {
      ZLOGE("failed to ingest ignored file descriptors");
      _exit(127);
    }
    zygisk_load_modules(env);
    zygisk_run_app_pre(&args);
    if (cgroup_uid != nullptr && uid != orig_uid && *cgroup_uid == orig_uid)
      *cgroup_uid = uid;
    if (!ingest_fds_to_ignore(&ctx)) {
      ZLOGE("failed to refresh ignored file descriptors");
      _exit(127);
    }
    ctx_sanitize_fds_or_exit(&ctx);
  } else if (ctx.pid == 0) {
    if (!ingest_fds_to_ignore(&ctx)) {
      ZLOGE("failed to ingest ignored file descriptors");
      _exit(127);
    }
    if (can_unmap)
      zygisk_discard_preloaded_modules();
    close_inherited_module_fds(&ctx);
  }
  if (ctx.pid == 0 && prepare_app_child_mount_clean(uid)) {
    const size_t exempted_before_reconcile = ctx.exempted_fds.size();
    reconcile_clean_mount_ns_fds(&ctx);
    if (run_modules && ctx.exempted_fds.size() > exempted_before_reconcile &&
        !append_exempted_fds_delta(&ctx, exempted_before_reconcile)) {
      ZLOGE("failed to update reconciled child file descriptors");
      _exit(127);
    }
  }
  if (!run_modules && ctx.pid == 0)
    merge_exempted_fds_or_exit(&ctx);
}

void prepare_specialized_app_child(JNIEnv *env, ZygiskContext &ctx,
                                   zygisk::AppSpecializeArgs &args, jint &uid,
                                   jint orig_uid, jint *cgroup_uid,
                                   jstring nice_name, jboolean is_child_zygote,
                                   bool &can_unmap, bool &run_modules) {
  run_modules = !is_isolated(uid) && !is_child_zygote;
  can_unmap = !is_child_zygote || yz_app_zygote_can_unmap(env, nice_name, uid);
  const int decision = forked_decision(true, uid);
  if (decision == 2)
    run_modules = false;
  if (run_modules) {
    zygisk_load_modules(env);
    zygisk_run_app_pre(&args);
    if (cgroup_uid != nullptr && uid != orig_uid && *cgroup_uid == orig_uid)
      *cgroup_uid = uid;
    if (env == nullptr || env->ExceptionCheck()) {
      ZLOGE("aborting child after USAP pre-specialize JNI failure");
      _exit(127);
    }
  } else {
    if (can_unmap)
      zygisk_discard_preloaded_modules();
    close_inherited_module_fds(&ctx);
  }
  if (prepare_app_child_mount_clean(uid))
    reconcile_clean_mount_ns_fds(&ctx);
}

/* Replacement zygote natives. */
enum ZygoteMethodIndex : size_t {
  kForkLegacy,
  kForkFifo,
  kForkSysprop,
  kForkCgroup,
  kForkGrapheneFifo,
  kForkGrapheneCgroup,
  kSpecializeLegacy,
  kSpecializeSysprop,
  kSpecializeGrapheneSysprop,
  kSpecializeCgroup,
  kSpecializeGrapheneCgroup,
  kForkSystemServer,
  kInitNativeState,
  kInitNativeStateGraphene,
  kNativeZygoteInit,
  kZygoteMethodCount,
};

bool g_app_specialize_hooks_complete = false;
bool g_zygote_uses_fallback = false;
bool g_zygote_primary = false;

#if defined(__aarch64__) || defined(__arm__)
static_assert(kZygoteMethodCount == 15, "jni_entry.S provides fifteen stubs");
/* Installed through RegisterNatives so the caller context is captured. */
void *const kYzJniEntryTable[kZygoteMethodCount] = {
    reinterpret_cast<void *>(yz_jni_entry_0),
    reinterpret_cast<void *>(yz_jni_entry_1),
    reinterpret_cast<void *>(yz_jni_entry_2),
    reinterpret_cast<void *>(yz_jni_entry_3),
    reinterpret_cast<void *>(yz_jni_entry_4),
    reinterpret_cast<void *>(yz_jni_entry_5),
    reinterpret_cast<void *>(yz_jni_entry_6),
    reinterpret_cast<void *>(yz_jni_entry_7),
    reinterpret_cast<void *>(yz_jni_entry_8),
    reinterpret_cast<void *>(yz_jni_entry_9),
    reinterpret_cast<void *>(yz_jni_entry_10),
    reinterpret_cast<void *>(yz_jni_entry_11),
    reinterpret_cast<void *>(yz_jni_entry_12),
    reinterpret_cast<void *>(yz_jni_entry_13),
    reinterpret_cast<void *>(yz_jni_entry_14),
};
#endif

// Lambda bodies are not executed while initializing this function table.
// NOLINTNEXTLINE(cert-err58-cpp)
std::array<JNINativeMethod, kZygoteMethodCount> g_zygote_methods = {{
    {"nativeForkAndSpecialize",
     "(II[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint gid, jintArray gids,
             jint runtime_flags, jobjectArray rlimits, jint mount_external,
             jstring se_info, jstring nice_name, jintArray fds_to_close,
             jintArray fds_to_ignore, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           ctx_fork_pre(&ctx);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jint, jint, jintArray, jint, jobjectArray,
               jint, jstring, jstring, jintArray, jintArray, jboolean, jstring,
               jstring, jboolean, jobjectArray, jobjectArray, jboolean,
               jboolean)>(g_zygote_methods[kForkLegacy].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid =
               orig(env, clazz, uid, gid, gids, runtime_flags, rlimits,
                    mount_external, se_info, nice_name, fds_to_close,
                    fds_to_ignore, is_child_zygote, instruction_set,
                    app_data_dir, is_top_app, pkg_data_info_list,
                    allowlisted_data_info, mount_data_dirs, mount_storage_dirs);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    {"nativeForkAndSpecialize",
     "(II[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;ZZ[Ljava/lang/String;[Ljava/lang/String;ZZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint gid, jintArray gids,
             jint runtime_flags, jobjectArray rlimits, jint mount_external,
             jstring se_info, jstring nice_name, jintArray fds_to_close,
             jintArray fds_to_ignore, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jboolean use_fifo_ui, jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           const bool fifo_ui =
               is_top_app == JNI_TRUE && use_fifo_ui == JNI_TRUE;
           ctx_fork_pre(&ctx, fifo_ui);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           reconcile_fifo_ui_scheduler(&ctx, fifo_ui,
                                       is_top_app == JNI_TRUE &&
                                           use_fifo_ui == JNI_TRUE);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jint, jint, jintArray, jint, jobjectArray,
               jint, jstring, jstring, jintArray, jintArray, jboolean, jstring,
               jstring, jboolean, jboolean, jobjectArray, jobjectArray,
               jboolean, jboolean, jboolean)>(
               g_zygote_methods[kForkFifo].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid = orig(
               env, clazz, uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, fds_to_close, fds_to_ignore,
               is_child_zygote, instruction_set, app_data_dir, is_top_app,
               use_fifo_ui, pkg_data_info_list, allowlisted_data_info,
               mount_data_dirs, mount_storage_dirs, mount_sysprop_overrides);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    {"nativeForkAndSpecialize",
     "(II[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint gid, jintArray gids,
             jint runtime_flags, jobjectArray rlimits, jint mount_external,
             jstring se_info, jstring nice_name, jintArray fds_to_close,
             jintArray fds_to_ignore, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           ctx_fork_pre(&ctx);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jint, jint, jintArray, jint, jobjectArray,
               jint, jstring, jstring, jintArray, jintArray, jboolean, jstring,
               jstring, jboolean, jobjectArray, jobjectArray, jboolean,
               jboolean, jboolean)>(g_zygote_methods[kForkSysprop].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid = orig(env, clazz, uid, gid, gids, runtime_flags, rlimits,
                           mount_external, se_info, nice_name, fds_to_close,
                           fds_to_ignore, is_child_zygote, instruction_set,
                           app_data_dir, is_top_app, pkg_data_info_list,
                           allowlisted_data_info, mount_data_dirs,
                           mount_storage_dirs, mount_sysprop_overrides);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    {"nativeForkAndSpecialize",
     "(III[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;ZZ[Ljava/lang/String;[Ljava/lang/String;ZZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint cgroup_uid, jint gid,
             jintArray gids, jint runtime_flags, jobjectArray rlimits,
             jint mount_external, jstring se_info, jstring nice_name,
             jintArray fds_to_close, jintArray fds_to_ignore,
             jboolean is_child_zygote, jstring instruction_set,
             jstring app_data_dir, jboolean is_top_app, jboolean use_fifo_ui,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           const bool fifo_ui =
               is_top_app == JNI_TRUE && use_fifo_ui == JNI_TRUE;
           ctx_fork_pre(&ctx, fifo_ui);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, &cgroup_uid,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           reconcile_fifo_ui_scheduler(&ctx, fifo_ui,
                                       is_top_app == JNI_TRUE &&
                                           use_fifo_ui == JNI_TRUE);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jint, jint, jint, jintArray, jint,
               jobjectArray, jint, jstring, jstring, jintArray, jintArray,
               jboolean, jstring, jstring, jboolean, jboolean, jobjectArray,
               jobjectArray, jboolean, jboolean, jboolean)>(
               g_zygote_methods[kForkCgroup].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid = orig(
               env, clazz, uid, cgroup_uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, fds_to_close, fds_to_ignore,
               is_child_zygote, instruction_set, app_data_dir, is_top_app,
               use_fifo_ui, pkg_data_info_list, allowlisted_data_info,
               mount_data_dirs, mount_storage_dirs, mount_sysprop_overrides);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    {"nativeForkAndSpecialize",
     "([JII[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;ZZ[Ljava/lang/String;[Ljava/lang/String;ZZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jlongArray extra_args, jint uid,
             jint gid, jintArray gids, jint runtime_flags, jobjectArray rlimits,
             jint mount_external, jstring se_info, jstring nice_name,
             jintArray fds_to_close, jintArray fds_to_ignore,
             jboolean is_child_zygote, jstring instruction_set,
             jstring app_data_dir, jboolean is_top_app, jboolean use_fifo_ui,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           const bool fifo_ui =
               is_top_app == JNI_TRUE && use_fifo_ui == JNI_TRUE;
           ctx_fork_pre(&ctx, fifo_ui);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           reconcile_fifo_ui_scheduler(&ctx, fifo_ui,
                                       is_top_app == JNI_TRUE &&
                                           use_fifo_ui == JNI_TRUE);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jlongArray, jint, jint, jintArray, jint,
               jobjectArray, jint, jstring, jstring, jintArray, jintArray,
               jboolean, jstring, jstring, jboolean, jboolean, jobjectArray,
               jobjectArray, jboolean, jboolean, jboolean)>(
               g_zygote_methods[kForkGrapheneFifo].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid = orig(
               env, clazz, extra_args, uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, fds_to_close, fds_to_ignore,
               is_child_zygote, instruction_set, app_data_dir, is_top_app,
               use_fifo_ui, pkg_data_info_list, allowlisted_data_info,
               mount_data_dirs, mount_storage_dirs, mount_sysprop_overrides);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    {"nativeForkAndSpecialize",
     "([JIII[II[[IILjava/lang/String;Ljava/lang/String;[I[IZLjava/lang/String;"
     "Ljava/lang/String;ZZ[Ljava/lang/String;[Ljava/lang/String;ZZZ)I",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jlongArray extra_args, jint uid,
             jint cgroup_uid, jint gid, jintArray gids, jint runtime_flags,
             jobjectArray rlimits, jint mount_external, jstring se_info,
             jstring nice_name, jintArray fds_to_close, jintArray fds_to_ignore,
             jboolean is_child_zygote, jstring instruction_set,
             jstring app_data_dir, jboolean is_top_app, jboolean use_fifo_ui,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> jint {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.fds_to_ignore = &fds_to_ignore;
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.fds_to_ignore = &fds_to_ignore;
           ctx.child_zygote = &is_child_zygote;
           g_ctx = &ctx;
           const bool fifo_ui =
               is_top_app == JNI_TRUE && use_fifo_ui == JNI_TRUE;
           ctx_fork_pre(&ctx, fifo_ui);
           ScopedIoacGuard pre_guard(ctx.pid == 0);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_forked_app_child(env, ctx, args, uid, orig_uid, &cgroup_uid,
                                    nice_name, is_child_zygote, can_unmap,
                                    run_modules);
           reconcile_fifo_ui_scheduler(&ctx, fifo_ui,
                                       is_top_app == JNI_TRUE &&
                                           use_fifo_ui == JNI_TRUE);
           auto orig = reinterpret_cast<jint (*)(
               JNIEnv *, jclass, jlongArray, jint, jint, jint, jintArray, jint,
               jobjectArray, jint, jstring, jstring, jintArray, jintArray,
               jboolean, jstring, jstring, jboolean, jboolean, jobjectArray,
               jobjectArray, jboolean, jboolean, jboolean)>(
               g_zygote_methods[kForkGrapheneCgroup].fnPtr);
           pre_guard.restore();
           if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
               &android_fdsan_set_error_level != nullptr) {
             android_fdsan_set_error_level(ctx.saved_fdsan_level);
           }
           ctx.intercept_runtime_fork = true;
           jint pid =
               orig(env, clazz, extra_args, uid, cgroup_uid, gid, gids,
                    runtime_flags, rlimits, mount_external, se_info, nice_name,
                    fds_to_close, fds_to_ignore, is_child_zygote,
                    instruction_set, app_data_dir, is_top_app, use_fifo_ui,
                    pkg_data_info_list, allowlisted_data_info, mount_data_dirs,
                    mount_storage_dirs, mount_sysprop_overrides);
           ctx.intercept_runtime_fork = false;
           ScopedIoacGuard post_guard(ctx.pid == 0);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           if (ctx.pid == 0)
             finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
           return pid;
         })},
    /* Specialize an existing child (USAP or batched app fork). */
    {"nativeSpecializeAppProcess",
     "(II[II[[IILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZ)V",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint gid, jintArray gids,
             jint runtime_flags, jobjectArray rlimits, jint mount_external,
             jstring se_info, jstring nice_name, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs) -> void {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.child_zygote = &is_child_zygote;
           ctx.skip_fd_sanitize = true;
           g_ctx = &ctx;
           enter_child_log_mode();
           ScopedIoacGuard pre_guard(true);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_specialized_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                         nice_name, is_child_zygote, can_unmap,
                                         run_modules);
           pre_guard.restore();
           reinterpret_cast<void (*)(
               JNIEnv *, jclass, jint, jint, jintArray, jint, jobjectArray,
               jint, jstring, jstring, jboolean, jstring, jstring, jboolean,
               jobjectArray, jobjectArray, jboolean, jboolean)>(
               g_zygote_methods[kSpecializeLegacy].fnPtr)(
               env, clazz, uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, is_child_zygote,
               instruction_set, app_data_dir, is_top_app, pkg_data_info_list,
               allowlisted_data_info, mount_data_dirs, mount_storage_dirs);
           ScopedIoacGuard post_guard(true);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
         })},
    {"nativeSpecializeAppProcess",
     "(II[II[[IILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZZ)V",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jint uid, jint gid, jintArray gids,
             jint runtime_flags, jobjectArray rlimits, jint mount_external,
             jstring se_info, jstring nice_name, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> void {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.child_zygote = &is_child_zygote;
           ctx.skip_fd_sanitize = true;
           g_ctx = &ctx;
           enter_child_log_mode();
           ScopedIoacGuard pre_guard(true);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_specialized_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                         nice_name, is_child_zygote, can_unmap,
                                         run_modules);
           pre_guard.restore();
           reinterpret_cast<void (*)(
               JNIEnv *, jclass, jint, jint, jintArray, jint, jobjectArray,
               jint, jstring, jstring, jboolean, jstring, jstring, jboolean,
               jobjectArray, jobjectArray, jboolean, jboolean, jboolean)>(
               g_zygote_methods[kSpecializeSysprop].fnPtr)(
               env, clazz, uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, is_child_zygote,
               instruction_set, app_data_dir, is_top_app, pkg_data_info_list,
               allowlisted_data_info, mount_data_dirs, mount_storage_dirs,
               mount_sysprop_overrides);
           ScopedIoacGuard post_guard(true);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
         })},
    {"nativeSpecializeAppProcess",
     "([JII[II[[IILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZZ)V",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jlongArray extra_args, jint uid,
             jint gid, jintArray gids, jint runtime_flags, jobjectArray rlimits,
             jint mount_external, jstring se_info, jstring nice_name,
             jboolean is_child_zygote, jstring instruction_set,
             jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> void {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.child_zygote = &is_child_zygote;
           ctx.skip_fd_sanitize = true;
           g_ctx = &ctx;
           enter_child_log_mode();
           ScopedIoacGuard pre_guard(true);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_specialized_app_child(env, ctx, args, uid, orig_uid, nullptr,
                                         nice_name, is_child_zygote, can_unmap,
                                         run_modules);
           pre_guard.restore();
           reinterpret_cast<void (*)(
               JNIEnv *, jclass, jlongArray, jint, jint, jintArray, jint,
               jobjectArray, jint, jstring, jstring, jboolean, jstring, jstring,
               jboolean, jobjectArray, jobjectArray, jboolean, jboolean,
               jboolean)>(g_zygote_methods[kSpecializeGrapheneSysprop].fnPtr)(
               env, clazz, extra_args, uid, gid, gids, runtime_flags, rlimits,
               mount_external, se_info, nice_name, is_child_zygote,
               instruction_set, app_data_dir, is_top_app, pkg_data_info_list,
               allowlisted_data_info, mount_data_dirs, mount_storage_dirs,
               mount_sysprop_overrides);
           ScopedIoacGuard post_guard(true);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
         })},
    {"nativeSpecializeAppProcess",
     "(III[II[[IILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZZ)V",
     reinterpret_cast<
         void *>(+[](JNIEnv *env, jclass clazz, jint uid, jint cgroup_uid,
                     jint gid, jintArray gids, jint runtime_flags,
                     jobjectArray rlimits, jint mount_external, jstring se_info,
                     jstring nice_name, jboolean is_child_zygote,
                     jstring instruction_set, jstring app_data_dir,
                     jboolean is_top_app, jobjectArray pkg_data_info_list,
                     jobjectArray allowlisted_data_info,
                     jboolean mount_data_dirs, jboolean mount_storage_dirs,
                     jboolean mount_sysprop_overrides) -> void {
       const jint orig_uid = uid;
       zygisk::AppSpecializeArgs args(uid, gid, gids, runtime_flags, rlimits,
                                      mount_external, se_info, nice_name,
                                      instruction_set, app_data_dir);
       args.is_child_zygote = &is_child_zygote;
       args.is_top_app = &is_top_app;
       args.pkg_data_info_list = &pkg_data_info_list;
       args.whitelisted_data_info_list = &allowlisted_data_info;
       args.mount_data_dirs = &mount_data_dirs;
       args.mount_storage_dirs = &mount_storage_dirs;
       args.mount_sysprop_overrides = &mount_sysprop_overrides;
       ZygiskContext ctx;
       ctx.env = env;
       ctx.child_zygote = &is_child_zygote;
       ctx.skip_fd_sanitize = true;
       g_ctx = &ctx;
       enter_child_log_mode();
       ScopedIoacGuard pre_guard(true);
       bool can_unmap = false;
       bool run_modules = false;
       prepare_specialized_app_child(env, ctx, args, uid, orig_uid, &cgroup_uid,
                                     nice_name, is_child_zygote, can_unmap,
                                     run_modules);
       pre_guard.restore();
       reinterpret_cast<void (*)(
           JNIEnv *, jclass, jint, jint, jint, jintArray, jint, jobjectArray,
           jint, jstring, jstring, jboolean, jstring, jstring, jboolean,
           jobjectArray, jobjectArray, jboolean, jboolean, jboolean)>(
           g_zygote_methods[kSpecializeCgroup].fnPtr)(
           env, clazz, uid, cgroup_uid, gid, gids, runtime_flags, rlimits,
           mount_external, se_info, nice_name, is_child_zygote, instruction_set,
           app_data_dir, is_top_app, pkg_data_info_list, allowlisted_data_info,
           mount_data_dirs, mount_storage_dirs, mount_sysprop_overrides);
       ScopedIoacGuard post_guard(true);
       if (run_modules)
         zygisk_run_app_post(env, &args);
       finish_app_child(env, can_unmap, is_isolated(uid));
       g_ctx = nullptr;
     })},
    {"nativeSpecializeAppProcess",
     "([JIII[II[[IILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;Z[Ljava/lang/String;[Ljava/lang/String;ZZZ)V",
     reinterpret_cast<void *>(
         +[](JNIEnv *env, jclass clazz, jlongArray extra_args, jint uid,
             jint cgroup_uid, jint gid, jintArray gids, jint runtime_flags,
             jobjectArray rlimits, jint mount_external, jstring se_info,
             jstring nice_name, jboolean is_child_zygote,
             jstring instruction_set, jstring app_data_dir, jboolean is_top_app,
             jobjectArray pkg_data_info_list,
             jobjectArray allowlisted_data_info, jboolean mount_data_dirs,
             jboolean mount_storage_dirs,
             jboolean mount_sysprop_overrides) -> void {
           const jint orig_uid = uid;
           zygisk::AppSpecializeArgs args(
               uid, gid, gids, runtime_flags, rlimits, mount_external, se_info,
               nice_name, instruction_set, app_data_dir);
           args.is_child_zygote = &is_child_zygote;
           args.is_top_app = &is_top_app;
           args.pkg_data_info_list = &pkg_data_info_list;
           args.whitelisted_data_info_list = &allowlisted_data_info;
           args.mount_data_dirs = &mount_data_dirs;
           args.mount_storage_dirs = &mount_storage_dirs;
           args.mount_sysprop_overrides = &mount_sysprop_overrides;
           ZygiskContext ctx;
           ctx.env = env;
           ctx.child_zygote = &is_child_zygote;
           ctx.skip_fd_sanitize = true;
           g_ctx = &ctx;
           enter_child_log_mode();
           ScopedIoacGuard pre_guard(true);
           bool can_unmap = false;
           bool run_modules = false;
           prepare_specialized_app_child(
               env, ctx, args, uid, orig_uid, &cgroup_uid, nice_name,
               is_child_zygote, can_unmap, run_modules);
           pre_guard.restore();
           reinterpret_cast<void (*)(
               JNIEnv *, jclass, jlongArray, jint, jint, jint, jintArray, jint,
               jobjectArray, jint, jstring, jstring, jboolean, jstring, jstring,
               jboolean, jobjectArray, jobjectArray, jboolean, jboolean,
               jboolean)>(g_zygote_methods[kSpecializeGrapheneCgroup].fnPtr)(
               env, clazz, extra_args, uid, cgroup_uid, gid, gids,
               runtime_flags, rlimits, mount_external, se_info, nice_name,
               is_child_zygote, instruction_set, app_data_dir, is_top_app,
               pkg_data_info_list, allowlisted_data_info, mount_data_dirs,
               mount_storage_dirs, mount_sysprop_overrides);
           ScopedIoacGuard post_guard(true);
           if (run_modules)
             zygisk_run_app_post(env, &args);
           finish_app_child(env, can_unmap, is_isolated(uid));
           g_ctx = nullptr;
         })},
    /* system_server fork. */
    {"nativeForkSystemServer", "(II[II[[IJJ)I",
     reinterpret_cast<void *>(+[](JNIEnv *env, jclass clazz, jint uid, jint gid,
                                  jintArray gids, jint runtime_flags,
                                  jobjectArray rlimits,
                                  jlong permitted_capabilities,
                                  jlong effective_capabilities) -> jint {
       zygisk::ServerSpecializeArgs args(uid, gid, gids, runtime_flags,
                                         permitted_capabilities,
                                         effective_capabilities);
       ZygiskContext ctx;
       ctx.env = env;
       ctx.fds_to_ignore = nullptr; // server fork has no exempt channel
       g_ctx = &ctx;
       ctx_fork_pre(&ctx);
       if (ctx.pid == 0) { // child (system_server)
         zygisk_snapshot_process_flags(uid);
         zygisk_load_modules(env); // dlopen + onLoad here, in the child
         zygisk_run_server_pre(&args);
         ctx_sanitize_fds_or_exit(&ctx);
       }
       auto orig =
           reinterpret_cast<jint (*)(JNIEnv *, jclass, jint, jint, jintArray,
                                     jint, jobjectArray, jlong, jlong)>(
               g_zygote_methods[kForkSystemServer].fnPtr);
       if (ctx.pid == 0 && ctx.has_saved_fdsan_level &&
           &android_fdsan_set_error_level != nullptr) {
         android_fdsan_set_error_level(ctx.saved_fdsan_level);
       }
       ctx.intercept_runtime_fork = true;
       jint pid = orig(env, clazz, uid, gid, gids, runtime_flags, rlimits,
                       permitted_capabilities, effective_capabilities);
       ctx.intercept_runtime_fork = false;
       if (ctx.pid == 0)
         zygisk_run_server_post(env, &args);
       g_ctx = nullptr;
       return pid;
     })},
    /* Native state init runs once per zygote after the VM is up. */
    {"nativeInitNativeState", "(Z)V",
     reinterpret_cast<void *>(+[](JNIEnv *env, jclass clazz,
                                  jboolean is_primary) -> void {
       reinterpret_cast<void (*)(JNIEnv *, jclass, jboolean)>(
           g_zygote_methods[kInitNativeState].fnPtr)(env, clazz, is_primary);
       g_zygote_primary = is_primary == JNI_TRUE;
       ZLOGI("zygote native state: %s",
             g_zygote_primary ? "primary" : "secondary");
       retire_parent_bootstrap_plt();
     })},
    {"nativeInitNativeState", "(ZLjava/lang/String;Ljava/lang/String;)V",
     reinterpret_cast<void *>(+[](JNIEnv *env, jclass clazz,
                                  jboolean is_exec_spawning,
                                  jstring j_socket_name,
                                  jstring j_usap_pool_socket_name) -> void {
       bool primary = false;
       if (j_socket_name != nullptr) {
         const char *name = env->GetStringUTFChars(j_socket_name, nullptr);
         if (name != nullptr) {
           primary = std::strcmp(name, "zygote") == 0 ||
                     std::strcmp(name, "zygote64") == 0;
           env->ReleaseStringUTFChars(j_socket_name, name);
         } else {
           env->ExceptionClear();
         }
       }
       reinterpret_cast<void (*)(JNIEnv *, jclass, jboolean, jstring, jstring)>(
           g_zygote_methods[kInitNativeStateGraphene].fnPtr)(
           env, clazz, is_exec_spawning, j_socket_name,
           j_usap_pool_socket_name);
       g_zygote_primary = primary;
       ZLOGI("zygote native state: %s",
             g_zygote_primary ? "primary" : "secondary");
       retire_parent_bootstrap_plt();
     })},
    // ZygoteInit calls this before applicationInit; childZygoteInit skips it.
    {"nativeZygoteInit", "()V",
     reinterpret_cast<void *>(+[](JNIEnv *env, jclass clazz) -> void {
       reinterpret_cast<void (*)(JNIEnv *, jclass)>(
           g_zygote_methods[kNativeZygoteInit].fnPtr)(env, clazz);
       if (g_app_specialize_hooks_complete && g_zygote_pid != 0 &&
           getpid() != g_zygote_pid) {
         ScopedIoacGuard post_guard(true);
         finish_app_child(env, true, is_isolated(getuid()));
       }
     })},
}};

struct JniHookRecord {
  int owner = -1;
  void *method = nullptr;
  yukiihook_c_hook *hook = nullptr;
  uint32_t mode = YUKIIHOOK_C_UNHOOK_RESTORE_BYTES;
  jclass clazz = nullptr;
  yukizygisk::CheckedString name;
  yukizygisk::CheckedString signature;
  void *original = nullptr;
  void *replacement = nullptr;
};
yukizygisk::CheckedVector<JniHookRecord> g_jni_hooks;

bool reflected_is_native(JNIEnv *env, jobject method) {
  if (method == nullptr || env->ExceptionCheck()) {
    env->ExceptionClear();
    return false;
  }
  jclass type = env->GetObjectClass(method);
  if (type == nullptr || env->ExceptionCheck()) {
    env->ExceptionClear();
    if (type != nullptr)
      env->DeleteLocalRef(type);
    return false;
  }
  auto *const get_modifiers = env->GetMethodID(type, "getModifiers", "()I");
  env->DeleteLocalRef(type);
  if (get_modifiers == nullptr || env->ExceptionCheck()) {
    env->ExceptionClear();
    return false;
  }
  const jint modifiers = env->CallIntMethod(method, get_modifiers);
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    return false;
  }
  constexpr jint native_modifier = 0x0100;
  return (modifiers & native_modifier) != 0;
}

void hook_jni_methods(JNIEnv *env, const char *clz, JNINativeMethod *methods,
                      int count, uint32_t mode, int owner,
                      size_t first_entry = 0) {
  if (count <= 0 || methods == nullptr)
    return;
  yukiconnector::stealth::Operation operation;
  if (!operation || env == nullptr || clz == nullptr || env->ExceptionCheck()) {
    for (int i = 0; i < count; ++i)
      methods[i].fnPtr = nullptr;
    return;
  }
  jclass clazz = env->FindClass(clz);
  if (clazz == nullptr || env->ExceptionCheck()) {
    env->ExceptionClear();
    if (clazz != nullptr)
      env->DeleteLocalRef(clazz);
    ZLOGE("FindClass(%s) failed", clz);
    for (int i = 0; i < count; ++i)
      methods[i].fnPtr = nullptr;
    return;
  }

  if (!g_jni_hooks.try_reserve_extra(static_cast<size_t>(count))) {
    env->DeleteLocalRef(clazz);
    for (int i = 0; i < count; ++i)
      methods[i].fnPtr = nullptr;
    ZLOGE("JNI record allocation failed");
    return;
  }

  for (int i = 0; i < count; ++i) {
    JNINativeMethod &m = methods[i];
    if (m.fnPtr == nullptr)
      continue;
    if (m.name == nullptr || m.signature == nullptr) {
      m.fnPtr = nullptr;
      continue;
    }
    bool is_static = true;
    jmethodID mid = env->GetStaticMethodID(clazz, m.name, m.signature);
    if (mid == nullptr) {
      env->ExceptionClear();
      mid = env->GetMethodID(clazz, m.name, m.signature);
      is_static = false;
    }
    if (mid == nullptr) {
      env->ExceptionClear();
      m.fnPtr = nullptr;
      continue;
    }
    jobject reflected = env->ToReflectedMethod(clazz, mid, is_static);
    if (!reflected_is_native(env, reflected)) {
      if (reflected != nullptr)
        env->DeleteLocalRef(reflected);
      m.fnPtr = nullptr;
      continue;
    }
    void *art = yuki::art::art_method_of(env, reflected);
    const bool art_exc = env->ExceptionCheck() != JNI_FALSE;
    if (reflected != nullptr)
      env->DeleteLocalRef(reflected);
    void *orig =
        (!art_exc && art != nullptr) ? yuki::art::native_entry(art) : nullptr;
    if (art_exc || orig == nullptr) {
      env->ExceptionClear();
      ZLOGE("no original entry for %s", m.name);
      m.fnPtr = nullptr;
      continue;
    }

    // Zygote lifecycle hooks register through ART's native table instead of
    // patching libandroid_runtime text: an inline patch COWs the text page in
    // zygote, and every forked child then inherits it as shared-dirty
    // executable memory. Tango additionally translates the guest ARM32 native
    // entry and may not execute an inline-patched ArtMethod body, so the
    // specialization wrapper must stay reachable through the native table.
    const bool prefer_register = owner == -1;
    // Registering bypasses the inline capture trampoline, so route the zygote
    // table through an entry stub that records the caller context first.
    void *entry = m.fnPtr;
#if defined(__aarch64__) || defined(__arm__)
    if (prefer_register && first_entry < kZygoteMethodCount &&
        methods == g_zygote_methods.data() + first_entry &&
        static_cast<size_t>(i) < kZygoteMethodCount - first_entry) {
      const size_t index = first_entry + static_cast<size_t>(i);
      g_yz_jni_targets[index] = m.fnPtr;
      entry = kYzJniEntryTable[index];
    }
#endif

    JniHookRecord record;
    record.owner = owner;
    record.method = art;
    record.mode = mode;
    record.original = orig;
    record.replacement = entry;
    void *tramp = prefer_register ? nullptr
                                  : yukizygisk::connector::install_direct(
                                        orig, m.fnPtr, &record.hook);
    if (tramp != nullptr) {
      g_jni_hooks.emplace_reserved(std::move(record));
      m.fnPtr = tramp;
      ZLOGI("inline-hooked %s @orig=%p tramp=%p", m.name, orig, tramp);
      continue;
    }

    if (!record.name.try_assign(m.name) ||
        !record.signature.try_assign(m.signature)) {
      m.fnPtr = nullptr;
      ZLOGE("JNI name allocation failed");
      continue;
    }
    record.clazz = reinterpret_cast<jclass>(env->NewGlobalRef(clazz));
    if (record.clazz == nullptr || env->ExceptionCheck() != JNI_FALSE) {
      if (record.clazz != nullptr)
        env->DeleteGlobalRef(record.clazz);
      env->ExceptionClear();
      m.fnPtr = nullptr;
      continue;
    }
    g_jni_hooks.emplace_reserved(std::move(record));
    m.fnPtr = entry;
    const jint registered = env->RegisterNatives(clazz, &m, 1);
    if (registered != JNI_OK || env->ExceptionCheck()) {
      env->ExceptionClear();
      env->DeleteGlobalRef(g_jni_hooks.back().clazz);
      g_jni_hooks.pop_back();
      ZLOGE("RegisterNatives failed for %s", m.name);
      m.fnPtr = nullptr;
    } else {
      if (owner == -1)
        g_zygote_uses_fallback = true;
      m.fnPtr = orig;
      ZLOGI("registered %s through ART", m.name);
    }
  }
  env->DeleteLocalRef(clazz);
}

bool restore_jni_hooks(JNIEnv *env, int owner) {
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation)
    return false;
  jthrowable pending_exception = nullptr;
  bool exception_stashed = false;
  bool exception_unrecoverable = false;
  bool restored = true;
  for (size_t i = g_jni_hooks.size(); i > 0; --i) {
    auto &record = g_jni_hooks[i - 1];
    if (record.owner != owner)
      continue;
    const bool chained =
        std::any_of(g_jni_hooks.begin() + static_cast<ptrdiff_t>(i),
                    g_jni_hooks.end(), [&](const JniHookRecord &later) {
                      return later.method == record.method ||
                             later.original == record.original;
                    });
    if (chained) {
      ZLOGE("JNI restore blocked by a later hook: module=%d", owner);
      restored = false;
      continue;
    }
    bool ok;
    if (record.clazz == nullptr) {
      ok = yukizygisk::connector::uninstall_direct(&record.hook, record.mode);
    } else {
      void *current = yuki::art::native_entry(record.method);
      ok = env != nullptr &&
           (current == record.replacement || current == record.original);
      if (ok && current != record.original) {
        if (!exception_stashed && !exception_unrecoverable &&
            env->ExceptionCheck() != JNI_FALSE) {
          pending_exception = env->ExceptionOccurred();
          if (pending_exception != nullptr) {
            env->ExceptionClear();
            exception_stashed = true;
          } else {
            exception_unrecoverable = true;
          }
        }
        if (exception_unrecoverable) {
          ok = false;
        } else {
          JNINativeMethod method{const_cast<char *>(record.name.c_str()),
                                 const_cast<char *>(record.signature.c_str()),
                                 record.original};
          ok = env->RegisterNatives(record.clazz, &method, 1) == JNI_OK;
          if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
            ok = false;
          }
          ok = ok && yuki::art::native_entry(record.method) == record.original;
        }
      }
      if (ok) {
        env->DeleteGlobalRef(record.clazz);
      }
    }
    if (!ok) {
      ZLOGE("JNI hook restore failed: module=%d", owner);
      restored = false;
      continue;
    }
    g_jni_hooks.erase(g_jni_hooks.begin() + static_cast<ptrdiff_t>(i - 1));
  }
  if (pending_exception != nullptr) {
    if (env->ExceptionCheck())
      env->ExceptionClear();
    (void)env->Throw(pending_exception);
    env->DeleteLocalRef(pending_exception);
  }
  return restored;
}

/* Drop the spent AT_ENTRY stub (4K through 64K kernel page sizes). */
void yz_unmap_injection_stub() {
  zygisk_cleanup_tango_stub();
  for (auto &m : yukizygisk::MapInfo::Scan()) {
    const uintptr_t len = m.end > m.start ? (m.end - m.start) : 0;
    if ((m.perms & (PROT_READ | PROT_WRITE | PROT_EXEC)) !=
            (PROT_READ | PROT_WRITE | PROT_EXEC) ||
        !m.is_private || m.inode != 0 || !m.path.empty() || len < 0x1000)
      continue;
    for (uintptr_t p = m.start; p <= m.end - 0x1000; p += 0x1000) {
      if (*reinterpret_cast<volatile uint32_t *>(p + 0x800) != 0x52414e21u)
        continue;
      const uint32_t stub_size =
          *reinterpret_cast<volatile uint32_t *>(p + 0x804);
      if (stub_size < 0x1000u || stub_size > 0x10000u ||
          (stub_size & (stub_size - 1u)) != 0 || (p & (stub_size - 1u)) != 0 ||
          stub_size > m.end - p)
        continue;
      const auto *entry = reinterpret_cast<const char *>(p + 0xd00);
      constexpr char kEntryBootstrap[] = "yuki_bootstrap";
      constexpr char kEntryDirect[] = "zygisk_core_entry_direct";
      if (std::memcmp(entry, kEntryBootstrap, sizeof(kEntryBootstrap)) != 0 &&
          std::memcmp(entry, kEntryDirect, sizeof(kEntryDirect)) != 0)
        continue;
      munmap(reinterpret_cast<void *>(p), stub_size);
      ZLOGI("unmapped kernel injection stub @%p (len=0x%x)",
            reinterpret_cast<void *>(p), stub_size);
      return;
    }
  }
}

void hook_zygote_jni() {
  auto get_vms = reinterpret_cast<jint (*)(JavaVM **, jsize, jsize *)>(
      dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
  if (get_vms == nullptr) {
    ZLOGE("JNI_GetCreatedJavaVMs not found");
    return;
  }
  JavaVM *vm = nullptr;
  jsize n = 0;
  if (get_vms(&vm, 1, &n) != JNI_OK || vm == nullptr) {
    ZLOGE("no created JavaVM");
    return;
  }
  JNIEnv *env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK ||
      env == nullptr) {
    ZLOGE("GetEnv failed");
    return;
  }
  if (!yuki::art::probe(env)) {
    ZLOGE("ArtMethod layout probe failed; not hooking natives");
    return;
  }
  // Fork early; specialize then runs in our child.
  if (g_fork_inline_hook == nullptr || g_fork_trampoline_fn == nullptr) {
    ZLOGE("fork inline hook unavailable -- not hooking zygote natives");
    yz_unmap_injection_stub();
    return;
  }
  g_fork_armed.store(true, std::memory_order_release);
  ZLOGI("fork inline hook armed (target=%p tramp=%p)",
        reinterpret_cast<void *>(g_fork_target_fn),
        reinterpret_cast<void *>(g_fork_trampoline_fn));
  hook_jni_methods(env, kZygote, g_zygote_methods.data(),
                   static_cast<int>(kNativeZygoteInit),
                   YUKIIHOOK_C_UNHOOK_DISCARD_COW_PAGES, -1);
  hook_jni_methods(env, kZygoteInitClass,
                   g_zygote_methods.data() + kNativeZygoteInit, 1,
                   YUKIIHOOK_C_UNHOOK_DISCARD_COW_PAGES, -1, kNativeZygoteInit);
  const bool fork_hooked =
      g_zygote_methods[kForkLegacy].fnPtr != nullptr ||
      g_zygote_methods[kForkSysprop].fnPtr != nullptr ||
      g_zygote_methods[kForkFifo].fnPtr != nullptr ||
      g_zygote_methods[kForkCgroup].fnPtr != nullptr ||
      g_zygote_methods[kForkGrapheneFifo].fnPtr != nullptr ||
      g_zygote_methods[kForkGrapheneCgroup].fnPtr != nullptr;
  const bool specialize_hooked =
      g_zygote_methods[kSpecializeLegacy].fnPtr != nullptr ||
      g_zygote_methods[kSpecializeSysprop].fnPtr != nullptr ||
      g_zygote_methods[kSpecializeGrapheneSysprop].fnPtr != nullptr ||
      g_zygote_methods[kSpecializeCgroup].fnPtr != nullptr ||
      g_zygote_methods[kSpecializeGrapheneCgroup].fnPtr != nullptr;
  const bool system_server_hooked =
      g_zygote_methods[kForkSystemServer].fnPtr != nullptr;
  g_app_specialize_hooks_complete = fork_hooked && specialize_hooked;
  g_zygote_pid = getpid();
  yz_unmap_injection_stub();
  if (g_app_specialize_hooks_complete && system_server_hooked) {
    ZLOGI("zygote JNI takeover done");
  } else {
    ZLOGE("zygote JNI takeover incomplete: fork=%d specialize=%d server=%d",
          fork_hooked, specialize_hooked, system_server_hooked);
  }
}

} // namespace

/* Whether an entry stub has recorded a usable caller continuation. */
bool yz_capture_ready() {
#if defined(__aarch64__)
  // yukilinker_ret_ctx: x19-x28, x29, x30, sp, then d8-d15.
  return yukilinker_ret_ctx[11] != 0 && yukilinker_ret_ctx[12] != 0;
#elif defined(__arm__)
  // yukilinker_ret_ctx: r4-r11, lr, sp, then d8-d15.
  return yukilinker_ret_ctx[8] != 0 && yukilinker_ret_ctx[9] != 0;
#else
  return false;
#endif
}

/* The captured return address must land outside the core image. */
bool yz_capture_outside(uintptr_t base, size_t span) {
#if defined(__aarch64__)
  const uintptr_t resume = yukilinker_ret_ctx[11];
#elif defined(__arm__)
  const uintptr_t resume = yukilinker_ret_ctx[8];
#else
  (void)base;
  (void)span;
  return false;
#endif
  return resume < base || resume - base >= span;
}

void yz_mark_runtime_header_touched() noexcept {
  g_child_runtime_header_touched.store(true, std::memory_order_release);
}

/* Drop libandroid_runtime header pages faulted by symbol scans. */
void yz_drop_runtime_header_pages() {
  if (!g_child_runtime_header_touched.exchange(false,
                                               std::memory_order_acq_rel))
    return;
  RuntimeHeaderRange range;
  if (yukilinker_c_core_system_iterate_phdr(find_runtime_header, &range) != 0 &&
      range.size != 0)
    madvise(reinterpret_cast<void *>(range.start), range.size, MADV_DONTNEED);
}

/* Install the early strdup and fork hooks. */
bool zygisk_hook_bootstrap(const char *self_path) {
  ZLOGI("hook bootstrap, self=%s", self_path ? self_path : "(null)");
  g_zygote_pid = getpid();
  auto rollback_fork_hook = [&]() {
    yukiconnector::stealth::set_underlying_fork(nullptr);
    if (g_fork_inline_hook != nullptr) {
      (void)yukizygisk::connector::uninstall_direct(
          &g_fork_inline_hook, YUKIIHOOK_C_UNHOOK_DISCARD_COW_PAGES);
    }
    g_fork_target_fn = nullptr;
    g_fork_trampoline_fn = nullptr;
  };
  {
    yukiconnector::stealth::Operation operation;
    if (!operation || g_strdup_handle.valid() ||
        g_fork_inline_hook != nullptr ||
        g_strdup_diagnostic.stage >= yukiplt::OperationStage::kCommit)
      return false;
    auto image = find_unique_image("libandroid_runtime.so");
    if (!image) {
      ZLOGE("bootstrap image: %s", yukiplt::error_name(image.error().code));
      return false;
    }
    g_runtime_image = std::move(image.value());
    g_runtime_ready = true;
    void *fork_target = resolve_import_target_readonly(g_runtime_image, "fork");
    if (fork_target == nullptr)
      fork_target = dlsym(RTLD_DEFAULT, "fork");
    if (fork_target == nullptr) {
      ZLOGE("bootstrap fork target not found");
      return false;
    }
    void *fork_tramp = yukizygisk::connector::install_direct(
        fork_target, reinterpret_cast<void *>(new_fork), &g_fork_inline_hook,
        true);
    if (fork_tramp == nullptr || g_fork_inline_hook == nullptr) {
      ZLOGE("bootstrap fork inline hook failed: target=%p", fork_target);
      return false;
    }
    g_fork_target_fn = reinterpret_cast<ForkFn>(fork_target);
    g_fork_trampoline_fn = reinterpret_cast<ForkFn>(fork_tramp);
    yukiconnector::stealth::set_underlying_fork(g_fork_trampoline_fn);

    const auto captured = yukiconnector::stealth::capture_maps();
    if (!captured.ok()) {
      ZLOGE("bootstrap maps: %s errno=%d", yukiplt::error_name(captured.code),
            captured.sys_errno);
      rollback_fork_hook();
      return false;
    }
    const yukiplt::HookRequest request{"strdup",
                                       reinterpret_cast<void *>(new_strdup),
                                       g_strdup.output_address()};
    yukiplt::SlotReport slot;
    auto result = yukiplt::hook_batch_nonnull_named_cached(
        yukiconnector::stealth::maps_cache(), g_runtime_image, &request, 1,
        &slot, &g_strdup_diagnostic);
    g_strdup_handle = std::move(result.handle);
    yukiconnector::stealth::set_recovery(
        g_strdup_recovery, !result.ok() && g_strdup_handle.valid());
    if (!result.ok()) {
      ZLOGE("bootstrap hook: %s cause=%s errno=%d",
            yukiplt::error_name(result.error.code),
            yukiplt::error_cause_name(g_strdup_diagnostic.cause),
            result.error.sys_errno);
      rollback_fork_hook();
      return false;
    }
  }
  ZLOGI("lifecycle bootstrap armed on %s (fork_target=%p fork_tramp=%p)",
        g_runtime_image.path.c_str(),
        reinterpret_cast<void *>(g_fork_target_fn),
        reinterpret_cast<void *>(g_fork_trampoline_fn));
  return true;
}

void zygisk_hook_jni_methods(JNIEnv *env, const char *cls,
                             JNINativeMethod *methods, int n, int owner) {
  hook_jni_methods(env, cls, methods, n, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                   owner);
}

bool zygisk_exempt_fd(int fd) {
  if (g_ctx == nullptr || fd < 0)
    return false;
  if (is_fd_exempted(g_ctx, fd))
    return true;
  // USAP skips the fork fd sweep, but reconcile_clean_mount_ns_fds still
  // consults exempted_fds to avoid neutralizing module-exempted descriptors.
  if (g_ctx->skip_fd_sanitize)
    return g_ctx->exempted_fds.try_push_back(fd);
  if (g_ctx->fds_to_ignore == nullptr)
    return false;
  return g_ctx->exempted_fds.try_push_back(fd);
}

bool zygisk_specialize_fully_inline_hooked() {
  return g_app_specialize_hooks_complete && !g_zygote_uses_fallback;
}

bool zygisk_original_output_allowed(void **output) {
  if (output == nullptr)
    return true;
  const uintptr_t addr = yukizygisk::untag_plt_address(output);
  if (addr == 0 ||
      addr == yukizygisk::untag_plt_address(g_strdup.output_address()) ||
      addr == yukizygisk::untag_plt_address(&g_fork_target_fn) ||
      addr == yukizygisk::untag_plt_address(&g_fork_trampoline_fn) ||
      addr == yukizygisk::untag_plt_address(&g_art_target_fn) ||
      addr == yukizygisk::untag_plt_address(&g_art_trampoline_fn))
    return false;
  if (g_strdup_handle.valid() &&
      yukizygisk::linker::handle_owns_slot_address(g_strdup_handle, addr))
    return false;
  return true;
}

bool zygisk_restore_module_hooks(JNIEnv *env, int owner) {
  return owner >= 0 && restore_jni_hooks(env, owner);
}

/* Restore this core's hooks without touching module-owned hooks. */
CoreCleanupResult zygisk_self_unhook(JNIEnv *env) {
  CoreCleanupResult result;
  retire_child_hooks(true, !zygisk_app_core_unload_safe());
  result.jni_restored = restore_jni_hooks(env, -1);
  result.plt_pending = g_art_inline_hook != nullptr ||
                       g_fork_inline_hook != nullptr || g_strdup_handle.valid();
  result.plt_quiescent =
      g_fork_quiet && g_strdup_quiet && g_art_quiet &&
      g_strdup_callbacks.load(std::memory_order_acquire) == 0 &&
      g_fork_callbacks.load(std::memory_order_acquire) == 0 &&
      g_art_callbacks.load(std::memory_order_acquire) == 0 &&
      (!g_art_requires_callback ||
       g_art_completed_pid.load(std::memory_order_acquire) == getpid());
  // Post-specialize descriptors may belong to resident modules or Java.
  // A module-directory pathname does not transfer their ownership to Core.
  ZLOGI("core cleanup: jni=%d plt_pending=%d quiescent=%d", result.jni_restored,
        result.plt_pending, result.plt_quiescent);
  return result;
}

bool zygisk_inline_hooks_idle() {
  return g_jni_hooks.empty() && g_fork_inline_hook == nullptr &&
         g_art_inline_hook == nullptr &&
         yukizygisk::connector::drain_and_check_idle(
             yukizygisk::connector::single_threaded_process());
}

bool zygisk_release_hook_storage() {
  if (!zygisk_inline_hooks_idle() || g_strdup_handle.valid() ||
      g_strdup_callbacks.load(std::memory_order_acquire) != 0 ||
      g_fork_callbacks.load(std::memory_order_acquire) != 0 ||
      g_art_callbacks.load(std::memory_order_acquire) != 0)
    return false;
  yukizygisk::CheckedVector<JniHookRecord>().swap(g_jni_hooks);
  g_runtime_image.path = decltype(g_runtime_image.path){};
  g_art_image.path = decltype(g_art_image.path){};
  clear_current_ctx();
  return true;
}
