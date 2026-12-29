#include "linker_runtime.hpp"

#include "connector_runtime.hpp"
#include "log.hpp"
#include "uapi/yukizygisk.h"
#include <yukiconnector.hpp>

#include <android/dlext.h>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/memfd.h>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

static_assert(YUKILINKER_C_ABI_VERSION == 1);
static_assert(YUKILINKER_C_HOST_SERVICES_VERSION == 1);
static_assert(YUKILINKER_C_EARLY_PACKET_MAGIC == YZ_BOOTSTRAP_PACKET_MAGIC);
static_assert(YUKILINKER_C_EARLY_PACKET_VERSION == YZ_BOOTSTRAP_PACKET_VERSION);
static_assert(YUKILINKER_C_EARLY_PACKET_MAX_ENTRIES == YZ_NATIVE_TARGET_MAX);
static_assert(YUKILINKER_C_TANGO_BOOTSTRAP_SIZE == YZ_TANGO_BOOTSTRAP_SIZE);
static_assert(sizeof(yukilinker_c_early_packet_header) ==
              sizeof(yz_bootstrap_packet_header));
static_assert(sizeof(yukilinker_c_early_packet_entry) ==
              sizeof(yz_early_native_packet_entry));
#define CHECK_PACKET_FIELD(sdk, kernel, field)                                 \
  static_assert(offsetof(sdk, field) == offsetof(kernel, field))
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   endpoint_fd);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   magic);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   version);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   header_size);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   entry_size);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   reserved);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   load_flags);
CHECK_PACKET_FIELD(yukilinker_c_early_packet_header, yz_bootstrap_packet_header,
                   count);
static_assert(offsetof(yukilinker_c_early_packet_entry, module_id) ==
              offsetof(yz_early_native_packet_entry, module) +
                  offsetof(yz_early_native_entry, module_id));
static_assert(offsetof(yukilinker_c_early_packet_entry, lib_path) ==
              offsetof(yz_early_native_packet_entry, module) +
                  offsetof(yz_early_native_entry, lib_path));
CHECK_PACKET_FIELD(yukilinker_c_early_packet_entry,
                   yz_early_native_packet_entry, fd);
static_assert(offsetof(yukilinker_c_early_packet_entry, tail_reserved) ==
              offsetof(yz_early_native_packet_entry, reserved));
#define CHECK_MODULE_FIELD(field)                                              \
  static_assert(offsetof(yukilinker_c_early_packet_entry, field) ==            \
                offsetof(yz_early_native_packet_entry, module) +               \
                    offsetof(yz_early_native_entry, field));                   \
  static_assert(sizeof(yukilinker_c_early_packet_entry::field) ==              \
                sizeof(yz_early_native_entry::field))
CHECK_MODULE_FIELD(target_type);
CHECK_MODULE_FIELD(flags);
CHECK_MODULE_FIELD(reserved);
CHECK_MODULE_FIELD(module_id);
CHECK_MODULE_FIELD(target);
CHECK_MODULE_FIELD(lib_path);
#undef CHECK_MODULE_FIELD
#undef CHECK_PACKET_FIELD

namespace yukizygisk::linker {
struct LibraryState {
  LibraryState *next = nullptr;
  yukilinker_c_handle handle{};
  yukilinker_c_context *context = nullptr;
  yukilinker_c_image_id image{};
  uintptr_t system_anchor = 0;
  char origin[PATH_MAX]{};
  int directory = -1;
  int lazy_module_id = -1;
  int (*lazy_directory)(int) = nullptr;
  bool private_backend = false;
  bool premapped = false;
  bool closing = false;
  bool detached = false;
  bool uncertain = false;
};
struct LeaseState {
  LeaseState *next = nullptr;
  yukilinker_c_lease token{};
  yukilinker_c_snapshot snapshot{};
};

namespace {
yukilinker_c_runtime *owner = nullptr;
LibraryState *libraries = nullptr;
pthread_mutex_t directory_mutex = PTHREAD_MUTEX_INITIALIZER;
LeaseState *pending_leases = nullptr;
pthread_mutex_t lease_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t image_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
bool runtime_stopped = false;
yukilinker_c_bionic_lookup host_lookup = nullptr;
yukilinker_c_bionic_lookup_version host_lookup_version = nullptr;
const void *host_caller = nullptr;
enum class NativeWindow { Unbound, Open, Draining, Revoked };
pthread_mutex_t native_mutex = PTHREAD_MUTEX_INITIALIZER;
std::atomic<NativeWindow> native_window{NativeWindow::Unbound};
yukilinker_c_native_services native_services{};
unsigned native_calls = 0;
struct ErrorState {
  char message[512]{};
  bool pending = false;
  bool premap_resident_only = false;
  int force_fd = -1;
};

struct ErrorSlot {
  pid_t tid = 0;
  uint64_t last_used = 0;
  uint32_t pinned = 0;
  ErrorState state{};
};

constexpr size_t kErrorSlotCount = 32;
pthread_mutex_t error_mutex = PTHREAD_MUTEX_INITIALIZER;
ErrorSlot error_slots[kErrorSlotCount]{};
uint64_t error_clock = 0;
bool error_table_ready = false;

pid_t current_tid() noexcept { return static_cast<pid_t>(syscall(SYS_gettid)); }

bool thread_alive(pid_t tid) noexcept {
  if (tid <= 0)
    return false;
  if (syscall(SYS_tgkill, getpid(), tid, 0) == 0)
    return true;
  return errno != ESRCH;
}

ErrorSlot *find_error_slot(bool create, bool pin) noexcept {
  const pid_t self_tid = current_tid();
  if (self_tid <= 0 || pthread_mutex_lock(&error_mutex) != 0)
    return nullptr;
  if (!error_table_ready) {
    pthread_mutex_unlock(&error_mutex);
    return nullptr;
  }
  for (auto &slot : error_slots) {
    if (slot.tid == self_tid) {
      slot.last_used = ++error_clock;
      if (pin)
        ++slot.pinned;
      pthread_mutex_unlock(&error_mutex);
      return &slot;
    }
  }
  if (!create) {
    pthread_mutex_unlock(&error_mutex);
    return nullptr;
  }
  ErrorSlot *victim = nullptr;
  for (auto &slot : error_slots) {
    if (slot.tid == 0) {
      victim = &slot;
      break;
    }
  }
  if (!victim) {
    for (auto &slot : error_slots) {
      if (slot.pinned == 0 && !thread_alive(slot.tid)) {
        victim = &slot;
        break;
      }
    }
  }
  if (!victim) {
    for (auto &slot : error_slots) {
      if (slot.pinned != 0 || slot.state.pending ||
          slot.state.premap_resident_only || slot.state.force_fd >= 0)
        continue;
      if (!victim || slot.last_used < victim->last_used)
        victim = &slot;
    }
  }
  if (!victim) {
    pthread_mutex_unlock(&error_mutex);
    return nullptr;
  }
  *victim = {};
  victim->tid = self_tid;
  victim->last_used = ++error_clock;
  victim->pinned = pin ? 1U : 0U;
  victim->state.force_fd = -1;
  pthread_mutex_unlock(&error_mutex);
  return victim;
}

void unpin_error_slot(ErrorSlot *slot) noexcept {
  if (!slot || pthread_mutex_lock(&error_mutex) != 0)
    return;
  if (slot->pinned > 0)
    --slot->pinned;
  pthread_mutex_unlock(&error_mutex);
}

class ScopedErrorSlot {
public:
  ScopedErrorSlot() noexcept : slot_(find_error_slot(true, true)) {}
  ~ScopedErrorSlot() { unpin_error_slot(slot_); }
  ScopedErrorSlot(const ScopedErrorSlot &) = delete;
  ScopedErrorSlot &operator=(const ScopedErrorSlot &) = delete;
  ScopedErrorSlot(ScopedErrorSlot &&) = delete;
  ScopedErrorSlot &operator=(ScopedErrorSlot &&) = delete;
  ErrorState *state() noexcept { return slot_ ? &slot_->state : nullptr; }

private:
  ErrorSlot *slot_ = nullptr;
};

ErrorState *thread_error(bool create = true) noexcept {
  ErrorSlot *slot = find_error_slot(create, false);
  return slot ? &slot->state : nullptr;
}

void save_error(const char *message) noexcept {
  if (auto *state = thread_error(true)) {
    (void)snprintf(state->message, sizeof(state->message), "%s",
                   message ? message : "system linker failure");
    state->pending = true;
  }
}

// The wrappers and the explicit Bionic caller anchor belong to this Core.
#define HOST_CALL __attribute__((noinline, disable_tail_calls))
HOST_CALL void *system_open(void *,
                            const yukilinker_c_host_dlopen_request *request) {
  auto *error = thread_error(false);
  if (error && error->premap_resident_only) {
    if (!request || !request->name || !*request->name ||
        request->extension != nullptr || error->force_fd >= 0 ||
        std::strstr(request->name, "libyloader") != nullptr) {
      save_error("system dlext disallowed during zygote premap");
      return nullptr;
    }
    if ((request->flags & RTLD_NOLOAD) == 0) {
      save_error("non-resident system dependency deferred to child");
      return nullptr;
    }
    android_dlextinfo empty_ext{};
    const int flags = (request->flags & ~RTLD_LAZY) | RTLD_NOW | RTLD_NOLOAD;
    auto result = yukilinker::bionic::load(request->name, flags, empty_ext);
    if (result.handle) {
      dlerror();
      const bool is_bootstrap =
          dlsym(result.handle, "yuki_bootstrap") != nullptr;
      dlerror();
      if (is_bootstrap) {
        dlclose(result.handle);
        save_error("bootstrap loader disallowed during zygote premap");
        return nullptr;
      }
    } else {
      save_error(result.loader_error[0] == '\0'
                     ? yukilinker::bionic::error_name(result.failure.error)
                     : result.loader_error);
    }
    return result.handle;
  }
  yukiconnector::stealth::invalidate_fork_cache();
  android_dlextinfo extension{};
  if (request->extension)
    extension = *static_cast<const android_dlextinfo *>(request->extension);
  if (error && request->requester.generation == 0 &&
      (extension.flags & ANDROID_DLEXT_USE_LIBRARY_FD) &&
      extension.library_fd == error->force_fd)
    extension.flags |= ANDROID_DLEXT_FORCE_LOAD;
  if (native_window != NativeWindow::Unbound) {
    if (native_services.origin.process != static_cast<uint32_t>(getpid())) {
      save_error("native bootstrap service inherited across fork");
      return nullptr;
    }
    pthread_mutex_lock(&native_mutex);
    const bool admitted =
        native_window == NativeWindow::Open && native_services.open;
    const auto callback = admitted ? native_services.open : nullptr;
    void *context = admitted ? native_services.context : nullptr;
    if (admitted)
      ++native_calls;
    pthread_mutex_unlock(&native_mutex);
    if (!admitted) {
      save_error("native bootstrap loading window is closed");
      return nullptr;
    }
    auto borrowed = *request;
    borrowed.extension = &extension;
    char message[512]{};
    void *result = callback(context, &borrowed, message, sizeof(message));
    if (native_services.origin.process != static_cast<uint32_t>(getpid())) {
      save_error("fork interrupted native bootstrap load; retaining "
                 "uncertain reference");
      return nullptr;
    }
    pthread_mutex_lock(&native_mutex);
    --native_calls;
    pthread_mutex_unlock(&native_mutex);
    ZLOGI("native open: module=%s backend=SYSTEM policy=libc-loader pid=%u "
          "generation=%u "
          "libc=%p result=%p error=%s",
          request->name, native_services.origin.process,
          native_services.origin.generation,
          reinterpret_cast<void *>(native_services.origin.libc_base), result,
          message);
    if (!result)
      save_error(message);
    return result;
  }
  auto result =
      yukilinker::bionic::load(request->name, request->flags, extension);
  if (!result.handle) {
    ZLOGE("linker host open: %s stage=%s code=%s errno=%d %s", request->name,
          yukilinker::bionic::stage_name(result.failure.stage),
          yukilinker::bionic::error_name(result.failure.error),
          result.failure.system_error, result.loader_error);
    save_error(result.loader_error[0] == '\0'
                   ? yukilinker::bionic::error_name(result.failure.error)
                   : result.loader_error);
  }
  return result.handle;
}
HOST_CALL int system_symbol(void *, void *handle, const char *name,
                            const char *version, void **value) {
  if (auto *state = thread_error(false);
      state && state->premap_resident_only && name != nullptr &&
      std::strncmp(name, "yuki_bootstrap", 14) == 0) {
    *value = nullptr;
    save_error("bootstrap symbol disallowed during zygote premap");
    return 0;
  }
  dlerror();
  // Anonymous Core code has no Bionic caller identity. Global lookup uses the
  // same resident-libc namespace as system loads; concrete handles keep theirs.
  if (handle == RTLD_DEFAULT)
    *value = version ? host_lookup_version(handle, name, version, host_caller)
                     : host_lookup(handle, name, host_caller);
  else
    *value = version ? dlvsym(handle, name, version) : dlsym(handle, name);
  const char *error = dlerror();
  if (error)
    save_error(error);
  return error == nullptr;
}
HOST_CALL int system_close(void *, void *handle) {
  yukiconnector::stealth::invalidate_fork_cache();
  return dlclose(handle);
}
HOST_CALL int system_address(void *, const void *address, Dl_info *info) {
  return dladdr(address, info);
}
HOST_CALL char *system_error(void *) {
  auto *state = thread_error(false);
  if (state && state->pending) {
    state->pending = false;
    return state->message;
  }
  return dlerror();
}
HOST_CALL int system_iterate(void *,
                             int (*callback)(dl_phdr_info *, size_t, void *),
                             void *data) {
  return yukilinker_c_core_linker_iterate_phdr(callback, data);
}
#undef HOST_CALL
void runtime_log(void *, uint32_t, const char *message, size_t length) {
  ZLOGI("linker: %.*s", static_cast<int>(length > 1024 ? 1024 : length),
        message);
}
const yukilinker_c_host_services services{
    sizeof(services), YUKILINKER_C_HOST_SERVICES_VERSION,
    nullptr,          system_open,
    system_symbol,    system_close,
    system_address,   system_error,
    system_iterate,   runtime_log,
    nullptr,          nullptr,
    nullptr};
uint32_t
on_linker_image_event(void *,
                      const yukilinker_c_image_observer_notice *notice) {
  if (notice != nullptr && (notice->event == YUKILINKER_C_OBSERVER_PRE_INIT ||
                            notice->event == YUKILINKER_C_OBSERVER_PRE_UNMAP ||
                            notice->event == YUKILINKER_C_OBSERVER_RETIRED))
    yukiconnector::stealth::invalidate_fork_cache();
  return YUKILINKER_C_OK;
}
const yukilinker_c_image_observer_services host_observer{
    sizeof(host_observer), YUKILINKER_C_IMAGE_OBSERVER_VERSION, nullptr,
    on_linker_image_event};
struct CachedPrivateImage {
  yukilinker_c_image_id id{};
  yukiplt::detail::CheckedWeak<PrivateImage> weak;
};
CheckedVector<CachedPrivateImage> image_cache;

void log_error(const char *operation, const char *name,
               const yukilinker_c_error &error) {
  ZLOGE("linker %s: %s code=%u stage=%u execution=%u cleanup=%u errno=%d "
        "object=%s symbol=%s %s",
        operation, name, error.detail.code, error.detail.stage, error.execution,
        error.detail.cleanup_incomplete, error.detail.system_errno,
        error.detail.object, error.detail.symbol, error.system_message);
}

int dependency(void *opaque, const char *, const char *name) {
  auto &state = *static_cast<LibraryState *>(opaque);
  if (!name || !*name)
    return -1;
  auto *err_state = thread_error(false);
  const bool resident_only = err_state && err_state->premap_resident_only;
  pthread_mutex_lock(&directory_mutex);
  if (state.directory < 0 && !resident_only &&
      state.lazy_directory != nullptr && state.lazy_module_id >= 0) {
    auto *provider = state.lazy_directory;
    const int mod_id = state.lazy_module_id;
    state.lazy_directory = nullptr;
    pthread_mutex_unlock(&directory_mutex);
    const int opened = provider(mod_id);
    pthread_mutex_lock(&directory_mutex);
    if (opened >= 0) {
      if (state.directory < 0 && !state.closing)
        state.directory = opened;
      else
        close(opened);
    }
  }
  const int fd =
      state.directory >= 0
          ? openat(state.directory, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK)
          : -1;
  pthread_mutex_unlock(&directory_mutex);
  struct stat status{};
  if (fd >= 0 && (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode))) {
    close(fd);
    return -1;
  }
  return fd;
}

int materialize_local_memfd(int src_fd) noexcept {
  struct stat st{};
  if (src_fd < 0 || fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size <= 0)
    return -1;
  const size_t sz = static_cast<size_t>(st.st_size);
  void *src = mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, src_fd, 0);
  if (src == MAP_FAILED)
    return -1;
  const int mfd = static_cast<int>(syscall(__NR_memfd_create, "", MFD_CLOEXEC));
  bool ok = mfd >= 0 && ftruncate(mfd, static_cast<off_t>(sz)) == 0;
  if (ok) {
    void *dst = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (dst != MAP_FAILED) {
      std::memcpy(dst, src, sz);
      munmap(dst, sz);
    } else {
      ok = false;
    }
  }
  munmap(src, sz);
  if (!ok) {
    if (mfd >= 0)
      close(mfd);
    return -1;
  }
  (void)lseek(mfd, 0, SEEK_SET);
  return mfd;
}

void forget_state(LibraryState *state) {
  pthread_mutex_lock(&directory_mutex);
  auto **link = &libraries;
  while (*link && *link != state)
    link = &(*link)->next;
  if (*link)
    *link = state->next;
  if (state->directory >= 0)
    close(state->directory);
  pthread_mutex_unlock(&directory_mutex);
  delete state;
}

bool close_state(LibraryState *state) {
  state->closing = true;
  if (state->uncertain)
    return false;
  if (state->handle.generation) {
    auto result = yukilinker_c_close(owner, state->handle);
    yukiconnector::stealth::invalidate_fork_cache();
    ZLOGI("linker close: %s backend=%u valid=%u reference=%u retention=%u "
          "unmapped=%u code=%u",
          state->origin, result.info.backend, result.handle_valid,
          result.info.reference, result.info.retention_reasons,
          result.info.private_mapping_unmapped, result.error.detail.code);
    if (result.handle_valid) {
      // Releasing the root may leave callback-return holds in its context.
      // Only explicit retirement can clear them after the caller drains users.
      if (!state->context ||
          result.info.reference != YUKILINKER_C_REFERENCE_RELEASED ||
          !yukilinker_c_context_destroy(owner, state->context))
        return false;
      state->context = nullptr;
      result = yukilinker_c_close(owner, state->handle);
      if (result.handle_valid || result.error.detail.code != YUKILINKER_C_OK)
        return false;
    }
    if (result.error.detail.code != YUKILINKER_C_OK &&
        result.info.reference != YUKILINKER_C_REFERENCE_RELEASED)
      return false;
    state->handle = {};
  }
  if (state->context) {
    if (!yukilinker_c_context_destroy(owner, state->context))
      return false;
    state->context = nullptr;
  }
  forget_state(state);
  return true;
}

LeaseState *acquire(yukilinker_c_image_id image, uint32_t kind,
                    uint32_t *failure = nullptr) {
  auto *state = new (std::nothrow) LeaseState();
  if (!state) {
    if (failure)
      *failure = YUKILINKER_C_NO_MEMORY;
    return nullptr;
  }
  const auto result =
      yukilinker_c_image_acquire(owner, image, kind, &state->token);
  if (result != YUKILINKER_C_OK) {
    if (failure)
      *failure = result;
    delete state;
    return nullptr;
  }
  return state;
}
void release(LeaseState *state) {
  if (!state)
    return;
  if (!state->snapshot.value && !state->token.value) {
    delete state;
    return;
  }
  const auto result =
      state->snapshot.value
          ? yukilinker_c_snapshot_release(owner, &state->snapshot)
          : yukilinker_c_image_release(owner, &state->token);
  if (result != YUKILINKER_C_OK)
    ZLOGE("linker lease release: code=%u retained=%d", result,
          state->token.value != 0 || state->snapshot.value != 0);
  if (!state->token.value && !state->snapshot.value) {
    delete state;
    return;
  }
  pthread_mutex_lock(&lease_mutex);
  state->next = pending_leases;
  pending_leases = state;
  pthread_mutex_unlock(&lease_mutex);
}

constexpr auto kMemoryError = yukiplt::ErrorCode::kOutOfMemory;

yukiplt::Result<PrivateImagePtr>
pin_image(const yukilinker_c_image_record &record) {
  {
    PrivateImagePtr cached;
    pthread_mutex_lock(&image_cache_mutex);
    for (auto *it = image_cache.begin(); it != image_cache.end();) {
      if (it->weak.expired()) {
        it = image_cache.erase(it);
        continue;
      }
      if (it->id.generation == record.id.generation &&
          it->id.namespace_id == record.id.namespace_id) {
        cached = it->weak.lock();
        if (cached)
          break;
        it = image_cache.erase(it);
        continue;
      }
      ++it;
    }
    pthread_mutex_unlock(&image_cache_mutex);
    if (cached)
      return cached;
  }
  auto image = yukiplt::detail::try_make_shared<PrivateImage>();
  if (!image)
    return yukiplt::Error::Make(kMemoryError);
  image->device = record.device;
  image->inode = record.inode;
  image->id = record.id;
  uint32_t failure = YUKILINKER_C_OK;
  image->lease = acquire(record.id, YUKILINKER_C_LEASE_HOST_BRIDGE, &failure);
  if (failure == YUKILINKER_C_NO_MEMORY)
    return yukiplt::Error::Make(kMemoryError);
  if (!image->lease)
    return PrivateImagePtr{};
  yukiplt::ImageView view{};
  yukiplt_c_image plt_img{};
  if (connector::plt_image_from_id(record.id, &plt_img) &&
      plt_img.program_headers != nullptr && plt_img.program_header_count != 0) {
    view = {plt_img.load_bias,
            static_cast<const ElfW(Phdr) *>(plt_img.program_headers),
            plt_img.program_header_count, plt_img.instance_token};
  } else {
    if (record.program_header_count > decltype(image->headers)::max_size())
      return yukiplt::Error::Make(yukiplt::ErrorCode::kOutOfBounds);
    if (!image->headers.try_resize(
            static_cast<size_t>(record.program_header_count)))
      return yukiplt::Error::Make(kMemoryError);
    size_t required = 0;
    const auto result = yukilinker_c_image_program_headers(
        owner, record.id, image->headers.data(),
        image->headers.size() * sizeof(ElfW(Phdr)), &required);
    if (result == YUKILINKER_C_NO_MEMORY)
      return yukiplt::Error::Make(kMemoryError);
    if (result != YUKILINKER_C_OK ||
        required != image->headers.size() * sizeof(ElfW(Phdr)))
      return PrivateImagePtr{};
    view = {record.load_bias, image->headers.data(), image->headers.size(),
            record.id.generation};
  }
  auto named = copy_plt_image(view, record.origin);
  if (!named)
    return named.error();
  image->named = std::move(named.value());
  PrivateImagePtr existing;
  bool stored = false;
  pthread_mutex_lock(&image_cache_mutex);
  for (auto *it = image_cache.begin(); it != image_cache.end();) {
    if (it->weak.expired()) {
      it = image_cache.erase(it);
      continue;
    }
    if (it->id.generation == record.id.generation &&
        it->id.namespace_id == record.id.namespace_id) {
      existing = it->weak.lock();
      if (existing)
        break;
      it = image_cache.erase(it);
      continue;
    }
    ++it;
  }
  if (!existing)
    stored = image_cache.try_emplace_back(CachedPrivateImage{record.id, image});
  pthread_mutex_unlock(&image_cache_mutex);
  if (existing)
    return existing;
  if (!stored)
    return yukiplt::Error::Make(kMemoryError);
  return image;
}
} // namespace

bool bind_native(const yukilinker_c_native_services *incoming) noexcept {
  if (!incoming || incoming->size != sizeof(*incoming) ||
      incoming->version != YUKILINKER_C_NATIVE_BOOTSTRAP_VERSION ||
      incoming->origin.size != sizeof(incoming->origin) ||
      incoming->origin.version != YUKILINKER_C_NATIVE_BOOTSTRAP_VERSION ||
      incoming->origin.process != static_cast<uint32_t>(getpid()) ||
      !incoming->origin.generation || !incoming->open ||
      !incoming->origin.libc_base || !incoming->origin.libc_anchor)
    return false;
  pthread_mutex_lock(&native_mutex);
  const bool accepted = native_window == NativeWindow::Unbound && !owner;
  if (accepted) {
    native_services = *incoming;
    native_window = NativeWindow::Open;
  }
  pthread_mutex_unlock(&native_mutex);
  return accepted;
}

bool native_window_open() noexcept {
  return native_window == NativeWindow::Open &&
         native_services.origin.process == static_cast<uint32_t>(getpid());
}

bool revoke_native() noexcept {
  if (native_services.origin.process != static_cast<uint32_t>(getpid()))
    return false;
  pthread_mutex_lock(&native_mutex);
  if (native_window == NativeWindow::Open)
    native_window = NativeWindow::Draining;
  const bool drained = (native_window == NativeWindow::Draining ||
                        native_window == NativeWindow::Revoked) &&
                       !native_calls;
  if (drained) {
    native_services.open = nullptr;
    native_services.context = nullptr;
    native_window = NativeWindow::Revoked;
  }
  pthread_mutex_unlock(&native_mutex);
  return drained;
}

bool fallback_allowed(const yukilinker_c_error &error) noexcept {
  if (error.execution != YUKILINKER_C_EXECUTION_NOT_STARTED ||
      error.detail.execution_started || error.detail.cleanup_incomplete)
    return false;
  return error.detail.code == YUKILINKER_C_UNSUPPORTED ||
         error.detail.code == YUKILINKER_C_DEPENDENCY_MISSING ||
         error.detail.code == YUKILINKER_C_SYMBOL_MISSING ||
         error.detail.code == YUKILINKER_C_PERMISSION_DENIED;
}

bool initialize() noexcept {
  if (owner)
    return !runtime_stopped;
  if (runtime_stopped)
    return false;
  connector::configure_host_services();
  {
    yukilinker::bionic::CallerContext context;
    yukilinker::bionic::Failure failure;
    if (!yukilinker::bionic::prepare_caller(context, failure)) {
      ZLOGE("linker host caller: stage=%s code=%s errno=%d",
            yukilinker::bionic::stage_name(failure.stage),
            yukilinker::bionic::error_name(failure.error),
            failure.system_error);
      return false;
    }
    // Linker and libc remain mapped while the Core owns its bootstrap deps.
    host_lookup = context.api.lookup;
    host_lookup_version = context.api.lookup_version;
    host_caller = reinterpret_cast<const void *>(context.anchor);
    if (native_window != NativeWindow::Unbound &&
        (native_services.origin.libc_base != context.libc.base ||
         !native_window_open())) {
      ZLOGE("native runtime libc identity differs from bootstrap binding");
      return false;
    }
    ZLOGI("linker host caller: libc=%s anchor=%p", context.libc.path,
          host_caller);
  }
  if (pthread_mutex_lock(&error_mutex) != 0)
    return false;
  if (!error_table_ready) {
    for (auto &slot : error_slots)
      slot = {};
    error_clock = 0;
    error_table_ready = true;
  }
  pthread_mutex_unlock(&error_mutex);
  owner = yukilinker_c_runtime_create(&services);
  if (owner && !connector::attach_linker(owner, &host_observer)) {
    (void)yukilinker_c_runtime_destroy(owner);
    owner = nullptr;
    return false;
  }
  return owner != nullptr;
}
bool ready() noexcept { return owner && !runtime_stopped; }

bool shutdown() noexcept {
  if (owner) {
    // The caller has stopped module callbacks and joined their participating
    // threads.
    pthread_mutex_lock(&lease_mutex);
    LeaseState *retry = pending_leases;
    pending_leases = nullptr;
    pthread_mutex_unlock(&lease_mutex);
    while (retry) {
      auto *next = retry->next;
      release(retry);
      retry = next;
    }
    for (auto *state = libraries; state;) {
      auto *next = state->next;
      if (!state->detached || !close_state(state))
        return false;
      state = next;
    }
    yukilinker_c_error_detail error{};
    if (!connector::detach_linker() || !connector::shutdown())
      return false;
    if (!runtime_stopped) {
      if (!yukilinker_c_try_shutdown(owner, &error)) {
        ZLOGE("linker shutdown: code=%u cleanup=%u", error.code,
              error.cleanup_incomplete);
        return false;
      }
      runtime_stopped = true;
      if (error.cleanup_incomplete)
        ZLOGE("linker shutdown completed with retained system dependency "
              "references");
    }
    if (!yukilinker_c_runtime_destroy(owner))
      return false;
    owner = nullptr;
    pthread_mutex_lock(&image_cache_mutex);
    CheckedVector<CachedPrivateImage>().swap(image_cache);
    pthread_mutex_unlock(&image_cache_mutex);
  } else if (!connector::shutdown()) {
    return false;
  }
  if (pthread_mutex_lock(&error_mutex) != 0)
    return false;
  for (auto &slot : error_slots)
    slot = {};
  error_clock = 0;
  error_table_ready = false;
  pthread_mutex_unlock(&error_mutex);
  host_lookup = nullptr;
  host_lookup_version = nullptr;
  host_caller = nullptr;
  return true;
}
void prepare_fork_local() noexcept {
  pthread_mutex_lock(&directory_mutex);
  pthread_mutex_lock(&lease_mutex);
  pthread_mutex_lock(&image_cache_mutex);
}
void after_fork_parent_local() noexcept {
  pthread_mutex_unlock(&image_cache_mutex);
  pthread_mutex_unlock(&lease_mutex);
  pthread_mutex_unlock(&directory_mutex);
}
void after_fork_child_local() noexcept {
  // Core serializes Library mutations with fork; a provider only reads the fd.
  directory_mutex = PTHREAD_MUTEX_INITIALIZER;
  lease_mutex = PTHREAD_MUTEX_INITIALIZER;
  image_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
  error_mutex = PTHREAD_MUTEX_INITIALIZER;
  for (auto &slot : error_slots)
    slot = {};
  error_clock = 0;
  if (native_window != NativeWindow::Unbound) {
    // An interrupted bootstrap remains non-retirable in this child. Never
    // inherit a callback or a mutex owned by a vanished bootstrap thread.
    native_mutex = PTHREAD_MUTEX_INITIALIZER;
    native_services.open = nullptr;
    native_services.context = nullptr;
    native_calls = 0;
    native_window = NativeWindow::Revoked;
  }
}

void close_dependency_directories() noexcept {
  pthread_mutex_lock(&directory_mutex);
  for (auto *state = libraries; state; state = state->next) {
    if (state->directory >= 0)
      close(std::exchange(state->directory, -1));
    state->lazy_directory = nullptr;
    state->lazy_module_id = -1;
  }
  pthread_mutex_unlock(&directory_mutex);
}

bool handoff_ready(uintptr_t base, size_t size) noexcept {
  if (native_window != NativeWindow::Unbound &&
      (native_window != NativeWindow::Revoked || native_services.open ||
       native_services.context || native_calls ||
       native_services.origin.process != static_cast<uint32_t>(getpid())))
    return false;
  if (!ready() || !host_lookup || !host_lookup_version || !host_caller ||
      !base || size > UINTPTR_MAX - base)
    return false;
  const uintptr_t pointers[] = {
      reinterpret_cast<uintptr_t>(&services),
      reinterpret_cast<uintptr_t>(&host_observer),
      reinterpret_cast<uintptr_t>(system_open),
      reinterpret_cast<uintptr_t>(system_symbol),
      reinterpret_cast<uintptr_t>(system_close),
      reinterpret_cast<uintptr_t>(system_address),
      reinterpret_cast<uintptr_t>(system_error),
      reinterpret_cast<uintptr_t>(system_iterate),
      reinterpret_cast<uintptr_t>(runtime_log),
      reinterpret_cast<uintptr_t>(on_linker_image_event),
      reinterpret_cast<uintptr_t>(dependency),
      reinterpret_cast<uintptr_t>(yukilinker_c_open_fd),
      reinterpret_cast<uintptr_t>(yukilinker_c_premap_fd),
      reinterpret_cast<uintptr_t>(yukilinker_c_activate),
      reinterpret_cast<uintptr_t>(yukilinker_c_runtime_destroy),
      reinterpret_cast<uintptr_t>(yukiconnector_c_attach_linker)};
  for (const uintptr_t address : pointers)
    if (address < base || address - base >= size)
      return false;
  return true;
}

Library::Library(Library &&other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}
Library &Library::operator=(Library &&other) noexcept {
  if (this != &other) {
    if (state_) {
      state_->detached = true;
      ZLOGE("linker owner retained on move-overwrite: %s", state_->origin);
    }
    state_ = std::exchange(other.state_, nullptr);
  }
  return *this;
}
Library::~Library() {
  if (state_) {
    state_->detached = true;
    ZLOGE("linker owner retained for explicit shutdown: %s", state_->origin);
  }
}

bool Library::open(int fd, const char *name, int directory, bool use_private,
                   bool file_backed, bool force_system_load,
                   bool materialize_file_backed) noexcept {
  if (state_ || fd < 0 || !ready() || !name ||
      strnlen(name, PATH_MAX) == PATH_MAX)
    return false;
  state_ = new (std::nothrow) LibraryState();
  if (!state_)
    return false;
  auto &state = *state_;
  (void)snprintf(state.origin, sizeof(state.origin), "%s", name);
  pthread_mutex_lock(&directory_mutex);
  state.next = libraries;
  libraries = &state;
  pthread_mutex_unlock(&directory_mutex);

  int local_fd = -1;
  struct LocalFdGuard {
    int &fd;
    explicit LocalFdGuard(int &value) : fd(value) {}
    LocalFdGuard(const LocalFdGuard &) = delete;
    LocalFdGuard &operator=(const LocalFdGuard &) = delete;
    LocalFdGuard(LocalFdGuard &&) = delete;
    LocalFdGuard &operator=(LocalFdGuard &&) = delete;
    ~LocalFdGuard() {
      if (fd >= 0)
        ::close(fd);
    }
  } local_guard{local_fd};
  const bool allow_materialize =
      materialize_file_backed && native_window == NativeWindow::Unbound;

  yukilinker_c_open_options options{};
  options.size = sizeof(options);
  options.flags = RTLD_NOW | RTLD_LOCAL;
  options.origin = state.origin;
  yukilinker_c_error error{};
  if (use_private) {
    if (directory >= 0) {
      pthread_mutex_lock(&directory_mutex);
      const int duplicate = fcntl(directory, F_DUPFD_CLOEXEC, 0);
      state.directory = duplicate;
      pthread_mutex_unlock(&directory_mutex);
      if (duplicate < 0)
        return false;
    }
    state.context =
        yukilinker_c_context_create(owner, nullptr, dependency, &state);
    if (!state.context)
      return false;
    int priv_fd = fd;
    if (file_backed && allow_materialize) {
      local_fd = materialize_local_memfd(fd);
      if (local_fd < 0)
        return false;
      priv_fd = local_fd;
    }
    options.backend = YUKILINKER_C_BACKEND_PRIVATE;
    options.context = state.context;
    options.file_backed = file_backed;
    state.handle = yukilinker_c_open_fd(owner, priv_fd, &options, &error);
    yukiconnector::stealth::invalidate_fork_cache();
    if (state.handle.generation) {
      state.private_backend = true;
      yukilinker_c_image_record record{};
      if (yukilinker_c_handle_image(owner, state.handle, &record) !=
          YUKILINKER_C_OK)
        return false;
      state.image = record.id;
      ZLOGI("linker open: %s backend=PRIVATE mode=direct generation=%llu fd=%s",
            name, static_cast<unsigned long long>(record.id.generation),
            priv_fd == fd ? "borrowed" : "local_memfd");
      return true;
    }
    log_error("private open", name, error);
    state.uncertain = error.execution != YUKILINKER_C_EXECUTION_NOT_STARTED ||
                      error.detail.execution_started;
    if (!fallback_allowed(error) ||
        !yukilinker_c_context_destroy(owner, state.context))
      return false;
    state.context = nullptr;
    ZLOGI("linker fallback: %s code=%u stage=%u", name, error.detail.code,
          error.detail.stage);
  }
  int sys_fd = fd;
  if (allow_materialize) {
    if (local_fd < 0)
      local_fd = materialize_local_memfd(fd);
    else if (lseek(local_fd, 0, SEEK_SET) < 0)
      return false;
    if (local_fd < 0)
      return false;
    sys_fd = local_fd;
  }
  options.backend = YUKILINKER_C_BACKEND_SYSTEM;
  options.context = nullptr;
  options.file_backed = 0;
  ScopedErrorSlot thread_slot;
  auto *thread = thread_slot.state();
  if (!thread)
    return false;
  const int previous_force_fd = thread->force_fd;
  thread->force_fd = force_system_load ? sys_fd : -1;
  state.handle = yukilinker_c_open_fd(owner, sys_fd, &options, &error);
  thread->force_fd = previous_force_fd;
  if (!state.handle.generation) {
    log_error("system open", name, error);
    state.uncertain = error.execution != YUKILINKER_C_EXECUTION_NOT_STARTED ||
                      error.detail.cleanup_incomplete;
    return false;
  }
  const auto anchor =
      yukilinker_c_lookup(owner, state.handle, "zygisk_module_entry", nullptr);
  if (anchor.found)
    state.system_anchor = untag_address(anchor.address);
  ZLOGI("linker open: %s backend=SYSTEM mode=direct fd=%s", name,
        sys_fd == fd ? "borrowed" : "local_memfd");
  return true;
}

PremapOutcome Library::premap(int fd, const char *name, int directory,
                              bool file_backed, bool is_fixed_context,
                              int lazy_module_id,
                              int (*lazy_directory)(int)) noexcept {
  if (state_ || fd < 0 || !ready() || !name ||
      strnlen(name, PATH_MAX) == PATH_MAX)
    return PremapOutcome::Failed;
  if (file_backed && (!is_fixed_context || directory >= 0))
    return PremapOutcome::DeferredToChild;
  ScopedErrorSlot thread_slot;
  auto *thread = thread_slot.state();
  if (!thread)
    return PremapOutcome::Failed;

  state_ = new (std::nothrow) LibraryState();
  if (!state_)
    return PremapOutcome::Failed;
  auto &state = *state_;
  (void)snprintf(state.origin, sizeof(state.origin), "%s", name);
  pthread_mutex_lock(&directory_mutex);
  state.next = libraries;
  libraries = &state;
  if (directory >= 0)
    state.directory = fcntl(directory, F_DUPFD_CLOEXEC, 0);
  pthread_mutex_unlock(&directory_mutex);
  if (directory >= 0 && state.directory < 0) {
    forget_state(&state);
    state_ = nullptr;
    return PremapOutcome::Failed;
  }

  state.context =
      yukilinker_c_context_create(owner, nullptr, dependency, &state);
  if (!state.context) {
    forget_state(&state);
    state_ = nullptr;
    return PremapOutcome::Failed;
  }

  yukilinker_c_open_options options{};
  options.size = sizeof(options);
  options.backend = YUKILINKER_C_BACKEND_PRIVATE;
  options.flags = RTLD_NOW | RTLD_LOCAL;
  options.file_backed = file_backed;
  options.context = state.context;
  options.origin = state.origin;
  yukilinker_c_error error{};

  const bool prev_resident_only = thread->premap_resident_only;
  thread->premap_resident_only = true;
  state.handle = yukilinker_c_premap_fd(owner, fd, &options, &error);
  thread->premap_resident_only = prev_resident_only;
  yukiconnector::stealth::invalidate_fork_cache();

  // Never retain module directory fds in Zygote across fork.
  pthread_mutex_lock(&directory_mutex);
  if (state.directory >= 0)
    ::close(std::exchange(state.directory, -1));
  pthread_mutex_unlock(&directory_mutex);

  if (state.handle.generation) {
    yukilinker_c_image_record record{};
    if (yukilinker_c_handle_image(owner, state.handle, &record) !=
        YUKILINKER_C_OK) {
      if (!close_state(&state))
        state.uncertain = true;
      else
        state_ = nullptr;
      return PremapOutcome::Failed;
    }
    state.private_backend = true;
    state.premapped = true;
    state.image = record.id;
    state.lazy_module_id = lazy_module_id;
    state.lazy_directory = lazy_directory;
    ZLOGI("linker premap: %s backend=PRIVATE mode=preload generation=%llu "
          "file_backed=%d",
          name, static_cast<unsigned long long>(record.id.generation),
          file_backed ? 1 : 0);
    return PremapOutcome::Premapped;
  }

  // premap_fd never runs PRIVATE image code and ScopedPremapSystemGuard only
  // allows RTLD_NOLOAD resident system libraries. Full rollback is confirmed by
  // !cleanup_incomplete and context destruction.
  if (!error.detail.cleanup_incomplete &&
      yukilinker_c_context_destroy(owner, state.context)) {
    state.context = nullptr;
    forget_state(&state);
    state_ = nullptr;
    if (error.detail.code == YUKILINKER_C_UNSUPPORTED ||
        error.detail.code == YUKILINKER_C_DEPENDENCY_MISSING ||
        error.detail.code == YUKILINKER_C_SYMBOL_MISSING ||
        error.detail.code == YUKILINKER_C_PERMISSION_DENIED ||
        error.detail.code == YUKILINKER_C_NO_MEMORY) {
      ZLOGI("linker premap deferred to child: %s code=%u stage=%u symbol=%s",
            name, error.detail.code, error.detail.stage, error.detail.symbol);
      return PremapOutcome::DeferredToChild;
    }
    log_error("premap", name, error);
    return PremapOutcome::Failed;
  }

  log_error("premap uncertain", name, error);
  state.uncertain = true;
  return PremapOutcome::Failed;
}

bool Library::activate() noexcept {
  if (!state_ || !state_->handle.generation || state_->closing ||
      !state_->private_backend || !ready())
    return false;
  if (!state_->premapped)
    return true;
  yukilinker_c_error error{};
  const uint32_t rc = yukilinker_c_activate(owner, state_->handle, &error);
  yukiconnector::stealth::invalidate_fork_cache();
  state_->premapped = false;
  if (rc == YUKILINKER_C_OK) {
    ZLOGI("linker activate: %s backend=PRIVATE mode=preload generation=%llu",
          state_->origin,
          static_cast<unsigned long long>(state_->image.generation));
    return true;
  }
  log_error("activate", state_->origin, error);
  state_->uncertain = error.execution != YUKILINKER_C_EXECUTION_NOT_STARTED ||
                      error.detail.execution_started ||
                      error.detail.cleanup_incomplete;
  return false;
}

bool Library::loaded() const noexcept {
  return state_ && state_->handle.generation && !state_->closing &&
         !state_->premapped;
}
bool Library::is_private() const noexcept {
  return state_ && state_->private_backend;
}
bool Library::is_premapped() const noexcept {
  return state_ && state_->handle.generation && !state_->closing &&
         state_->premapped;
}
bool Library::owns_image(const PrivateImage *pin,
                         const yukiplt::ImageView &view) const noexcept {
  if (!state_ || (!state_->handle.generation && !state_->context))
    return false;
  if (state_->private_backend) {
    if (pin == nullptr)
      return false;
    if (state_->image.generation != 0 &&
        pin->id.generation == state_->image.generation &&
        pin->id.namespace_id == state_->image.namespace_id)
      return true;
    if (!state_->context || !ready())
      return false;
    struct MatchCtx {
      uint64_t target_gen;
      bool found;
    } ctx{pin->id.generation, false};
    const int rc = yukilinker_c_iterate_images(
        owner, state_->context, nullptr,
        [](const yukilinker_c_image_info *info, void *user) -> int {
          auto &m = *static_cast<MatchCtx *>(user);
          if (info != nullptr && info->generation == m.target_gen) {
            m.found = true;
            return 1;
          }
          return 0;
        },
        &ctx);
    return rc < 0 || ctx.found;
  }
  return pin == nullptr && state_->system_anchor != 0 &&
         image_contains_vma_address(view, state_->system_anchor,
                                    runtime_page_size(), false);
}
const char *Library::origin() const noexcept {
  return state_ ? state_->origin : "";
}
void *Library::symbol(const char *name) const noexcept {
  if (!loaded())
    return nullptr;
  const auto result = yukilinker_c_lookup(owner, state_->handle, name, nullptr);
  if (!result.found)
    log_error("symbol", state_->origin, result.error);
  return result.found ? result.address : nullptr;
}
bool Library::close() noexcept {
  if (!state_)
    return true;
  if (!close_state(state_))
    return false;
  state_ = nullptr;
  return true;
}

Execution::Execution(const Library &library, bool admitted) noexcept {
  if (!admitted || !library.loaded())
    return;
  if (!library.is_private()) {
    active_ = true;
    return;
  }
  lease_ = acquire(library.state_->image, YUKILINKER_C_LEASE_EXECUTION);
  active_ = lease_ != nullptr;
}
Execution::~Execution() { release(lease_); }
PrivateImage::~PrivateImage() { release(lease); }

yukiplt::Result<PrivateImages> private_images() {
  PrivateImages images;
  if (!ready())
    return images;
  std::unique_ptr<LeaseState, decltype(&release)> snapshot(
      new (std::nothrow) LeaseState(), release);
  if (!snapshot)
    return yukiplt::Error::Make(kMemoryError);
  size_t count = 0;
  const auto status = yukilinker_c_snapshot_acquire(
      owner, nullptr, nullptr, &snapshot->snapshot, &count);
  if (status == YUKILINKER_C_NO_MEMORY)
    return yukiplt::Error::Make(kMemoryError);
  if (status != YUKILINKER_C_OK)
    return images;
  if (count > PrivateImages::max_size())
    return yukiplt::Error::Make(yukiplt::ErrorCode::kOutOfBounds);
  if (!images.try_reserve(count))
    return yukiplt::Error::Make(kMemoryError);
  for (size_t i = 0; i < count; ++i) {
    yukilinker_c_image_record record{};
    const auto row_status =
        yukilinker_c_snapshot_image(owner, snapshot->snapshot, i, &record);
    if (row_status == YUKILINKER_C_NO_MEMORY)
      return yukiplt::Error::Make(kMemoryError);
    if (row_status != YUKILINKER_C_OK ||
        record.phase != YUKILINKER_C_IMAGE_READY)
      continue;
    auto image = pin_image(record);
    if (!image)
      return image.error();
    if (image.value())
      images.emplace_reserved(std::move(image.value()));
  }
  return images;
}
yukiplt::Result<PrivateImagePtr> private_image(const void *address,
                                               bool allow_page_aligned) {
  const uintptr_t value = untag_address(address);
  if (value == 0)
    return PrivateImagePtr{};
  auto snapshot = private_images();
  if (!snapshot)
    return snapshot.error();
  const size_t page_size = runtime_page_size();
  for (auto &image : snapshot.value()) {
    if (image_contains_vma_address(image->named.image, value, page_size, false))
      return image;
  }
  if (!allow_page_aligned)
    return PrivateImagePtr{};
  PrivateImagePtr match;
  for (auto &image : snapshot.value()) {
    if (!image_contains_vma_address(image->named.image, value, page_size, true))
      continue;
    if (match)
      return yukiplt::Error::Make(yukiplt::ErrorCode::kAmbiguousImage);
    match = image;
  }
  return match;
}
yukiplt::Result<PrivateImagePtr> private_image(dev_t device, uint64_t inode,
                                               bool *ambiguous) {
  if (ambiguous)
    *ambiguous = false;
  PrivateImagePtr match;
  auto snapshot = private_images();
  if (!snapshot)
    return snapshot.error();
  for (auto &image : snapshot.value()) {
    yukilinker_c_image_record record{};
    const auto status = yukilinker_c_image_query(owner, image->id, &record);
    if (status == YUKILINKER_C_NO_MEMORY)
      return yukiplt::Error::Make(kMemoryError);
    if (status != YUKILINKER_C_OK ||
        !device_matches_abi(record.device, device) || record.inode != inode)
      continue;
    if (match) {
      if (ambiguous)
        *ambiguous = true;
      return PrivateImagePtr{};
    }
    match = image;
  }
  return match;
}

yukiplt::HookResult hook_batch(yukiplt::MapsCache &cache,
                               const yukiplt::NamedImage &image,
                               const yukiplt::HookRequest *requests,
                               size_t count, yukiplt::SlotReport *reports,
                               yukiplt::OperationDiagnostic *diagnostic) {
  if (!image.image.instance_token)
    return yukiplt::hook_batch_nonnull_named_cached(cache, image, requests,
                                                    count, reports, diagnostic);
  yukiplt::HookResult failure;
  failure.error = yukiplt::Error::Make(yukiplt::ErrorCode::kInvalidArgument);
  if (!requests || count == 0 || count > 64)
    return failure;
  const auto selector_for = [&](size_t i) -> yukiplt::FunctionImportSelector {
    return {
        {requests[i].symbol}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot};
  };
  PltImports imports;
  yukiplt::Error selection_error{};
  // The scalar lookup validates the first name before inspecting the image.
  if (count == 1 || !requests[0].symbol || !*requests[0].symbol) {
    auto found = yukiplt::find_function_import(image.image, selector_for(0));
    if (!found) {
      failure.error = found.error();
      return failure;
    }
    if (auto error = append_plt_import(imports, std::move(found.value()))) {
      failure.error = error;
      return failure;
    }
  } else {
    CheckedVector<yukiplt::FunctionImportSelector> selectors;
    if (!selectors.try_reserve(count)) {
      failure.error = yukiplt::Error::Make(yukiplt::ErrorCode::kOutOfMemory);
      return failure;
    }
    for (size_t i = 0; i < count; ++i)
      selectors.emplace_reserved(selector_for(i));
    size_t failed_index = SIZE_MAX;
    auto batch = yukiplt::find_function_imports(image.image, selectors.data(),
                                                count, &failed_index);
    if (!batch && failed_index != SIZE_MAX && failed_index > 0) {
      // A bad GOT value in the prefix takes precedence over the later lookup
      // error.
      selection_error = batch.error();
      batch = yukiplt::find_function_imports(image.image, selectors.data(),
                                             failed_index);
    }
    if (!batch) {
      failure.error = batch.error();
      return failure;
    }
    imports = std::move(batch.value().imports);
  }

  CheckedVector<yukiplt::FunctionHookRequestEx> selected;
  if (!selected.try_reserve(imports.size())) {
    failure.error = yukiplt::Error::Make(yukiplt::ErrorCode::kOutOfMemory);
    return failure;
  }
  for (size_t i = 0; i < imports.size(); ++i) {
    const uintptr_t slot = imports[i].base.import.slot_address;
    if (slot % alignof(uintptr_t))
      return failure;
    // The custom-image lease and Core mapping barrier keep this GOT slot
    // readable.
    const uintptr_t original =
        __atomic_load_n(reinterpret_cast<uintptr_t *>(slot), __ATOMIC_ACQUIRE);
    if (!original)
      return failure;
    selected.emplace_reserved(yukiplt::FunctionHookRequestEx{
        yukiplt::exact_function_selector(imports[i]), requests[i].replacement,
        requests[i].out_original, true, original});
  }
  if (selection_error) {
    failure.error = selection_error;
    return failure;
  }
  return yukiplt::hook_function_imports_cached(cache, image.image,
                                               selected.data(), selected.size(),
                                               reports, diagnostic);
}

yukiplt::HookResult
hook_symbol(yukiplt::MapsCache &cache, const yukiplt::NamedImage &image,
            const char *symbol, void *replacement, void **out_original,
            yukiplt::OperationDiagnostic *diagnostic, size_t *out_slot_count,
            const yukiplt::SymbolHookOptions &options) {
  if (!image.image.instance_token) {
    return yukiplt::hook_symbol_named_cached(cache, image, symbol, replacement,
                                             out_original, options, nullptr, 0,
                                             out_slot_count, diagnostic);
  }
  return yukiplt::hook_symbol_cached(cache, image.image, symbol, replacement,
                                     out_original, options, nullptr, 0,
                                     out_slot_count, diagnostic);
}
} // namespace yukizygisk::linker
