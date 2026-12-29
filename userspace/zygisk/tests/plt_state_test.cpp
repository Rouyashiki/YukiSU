#include "checked_storage.hpp"
#include "plt_fixture.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <memory>
#include <pthread.h>
#include <regex.h>
#include <sys/mman.h>
#include <thread>
#include <yukilinker.hpp>
uintptr_t g_loader_base = 0;
namespace {
yukiplt::OriginalSlot<int (*)()> original;
int replacement() { return original.load()() + 100; }
int foreign() { return 999; }
int other_replacement() { return 42; }
int third_replacement() { return 77; }
pid_t failed_fork() {
  errno = EAGAIN;
  return -1;
}
} // namespace
namespace {
bool fail_maps = false;
bool fail_allocation = false;
bool fail_restore = false;
int fail_write_skip = 0;
int fail_write_count = 0;
uintptr_t race_slot_on_raise = 0;
void *race_value_on_raise = nullptr;
void *child_readonly_page = nullptr;
size_t child_page_size = 0;
bool exercise_keys = false;
pthread_key_t inherited_key;
std::atomic<bool> pause_key{false}, key_entered{false}, release_key{false};
std::atomic<bool> pause_restore{false}, restore_entered{false},
    release_restore{false};
std::atomic<bool> watch_drain{false}, drain_entered{false};
std::atomic<bool> snapshot_entered{false}, snapshot_boundary_done{false};
bool pause_snapshot = false;
std::atomic<bool> fork_entered{false};

void wait_for(const std::atomic<bool> &flag) {
  while (!flag.load(std::memory_order_acquire))
    std::this_thread::yield();
}

void probe_key() {
  pthread_key_t key;
  CHECK(pthread_key_create(&key, nullptr) == 0);
  CHECK(pthread_key_delete(key) == 0);
}

void prepare_atfork() {
  if (!exercise_keys)
    return;
  probe_key();
  CHECK(pthread_key_create(&inherited_key, nullptr) == 0);
  CHECK(pthread_setspecific(inherited_key, &inherited_key) == 0);
}

void complete_atfork() {
  if (!exercise_keys)
    return;
  CHECK(pthread_getspecific(inherited_key) == &inherited_key);
  CHECK(pthread_key_delete(inherited_key) == 0);
  probe_key();
}

void child_atfork() {
  complete_atfork();
  if (child_readonly_page != nullptr &&
      mprotect(child_readonly_page, child_page_size, PROT_READ) != 0)
    _exit(2);
}
#include "module_plt_types.inc"
struct Module {
  int id = 0;
  yukizygisk::linker::Library library;
  yukizygisk::CheckedVector<ModulePltRequest> plt_pending;
  yukizygisk::CheckedVector<ModulePltExclusion> plt_exclusions;
  bool plt_retained = false;
  bool plt_registration_failed = false;
};
yukizygisk::CheckedVector<Module> g_modules;
Module *g_cur = nullptr;
std::atomic<pid_t> g_plt_callback_tid{0};
bool zygisk_original_output_allowed(void **) { return true; }
void yz_mark_runtime_header_touched() noexcept {}
#define LOGI(...) ((void)0)
#define LOGE(...) ((void)0)
#include "module_plt_methods.inc"

template <typename F> void in_child(F body) {
  const pid_t child = yukizygisk::connector::fork_process(fork);
  CHECK(child >= 0);
  if (child == 0) {
    alarm(10);
    body();
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);
}

pid_t fork_with_pending_boundary() {
  drain_entered.store(false);
  watch_drain.store(true);
  fork_entered.store(true, std::memory_order_release);
  wait_for(drain_entered);
  return fork();
}

pid_t fork_with_snapshot_boundary() {
  const pid_t result = fork();
  if (result == 0) {
    pause_snapshot = true;
    watch_drain.store(true);
    drain_entered.store(false);
    std::thread([] {
      wait_for(snapshot_entered);
      {
        yukiconnector::stealth::ExternalScope boundary;
        CHECK(boundary);
      }
      snapshot_boundary_done.store(true, std::memory_order_release);
    }).detach();
  }
  return result;
}

pthread_key_t draining_key;
int destructor_calls = 0;
void drain_destructor(void *) {
  CHECK(pthread_key_delete(draining_key) == 0);
  if (++destructor_calls == 1) {
    CHECK(pthread_key_create(&draining_key, drain_destructor) == 0);
    CHECK(pthread_setspecific(draining_key, &draining_key) == 0);
  }
}

void check_fork_boundaries(PltFixture &fixture,
                           const yukiplt::HookRequest &request) {
  using namespace yukiconnector::stealth;
  exercise_keys = true;
  in_child([] {
    std::thread fork_thread([] {
      ExternalScope outer;
      CHECK(outer);
      in_child([] {
        ExternalScope nested;
        CHECK(nested);
        Operation operation;
        CHECK(operation);
        probe_key();
      });
    });
    fork_thread.join();
  });

  pthread_key_t worker_key;
  std::thread key_worker([&] {
    pause_key.store(true, std::memory_order_release);
    CHECK(pthread_key_create(&worker_key, nullptr) == 0);
  });
  wait_for(key_entered);
  CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
        errno == EBUSY);
  release_key.store(true, std::memory_order_release);
  key_worker.join();
  CHECK(pthread_key_delete(worker_key) == 0);
  CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
        errno == EAGAIN);
  probe_key();

  CHECK(pthread_key_create(&worker_key, nullptr) == 0);
  CHECK(yukilinker::core::prepare_fork());
  std::thread denied([&] {
    pthread_key_t output = worker_key;
    CHECK(pthread_key_create(&output, nullptr) == EAGAIN &&
          output == worker_key);
    CHECK(pthread_key_delete(worker_key) == EBUSY);
    CHECK(yukilinker::core::private_tsd_used());
  });
  denied.join();
  probe_key();
  yukilinker::core::after_fork_parent();
  CHECK(pthread_key_delete(worker_key) == 0);
  CHECK(pthread_key_create(&draining_key, drain_destructor) == 0);
  CHECK(pthread_setspecific(draining_key, &draining_key) == 0);
  CHECK(yukilinker::core::drain_current_thread_tsd() == 0 &&
        destructor_calls == 2);

  std::thread pending([] {
    wait_for(fork_entered);
    ExternalScope boundary;
    CHECK(boundary);
  });
  pid_t child = yukizygisk::connector::fork_process(fork_with_pending_boundary);
  CHECK(child >= 0);
  if (child == 0) {
    ExternalScope boundary;
    CHECK(boundary);
    Operation operation;
    CHECK(operation);
    _exit(0);
  }
  pending.join();
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);

  yukiplt::SlotReport slot;
  yukiplt::OperationDiagnostic diagnostic;
  auto installed = yukiplt::hook_batch_nonnull_diagnosed_named(
      fixture.image(), &request, 1, &slot, &diagnostic);
  CHECK(installed.ok());
  in_child([&] {
    std::atomic<bool> restored{false};
    pause_restore.store(true);
    std::thread restore([&] {
      Operation operation;
      CHECK(operation);
      CHECK(unhook(installed.handle, &slot, 1, &diagnostic).ok());
      restored.store(true, std::memory_order_release);
    });
    wait_for(restore_entered);
    drain_entered.store(false);
    watch_drain.store(true);
    std::thread boundary([&] {
      ExternalScope external;
      CHECK(external && restored.load(std::memory_order_acquire));
      ExternalScope nested;
      CHECK(nested);
      const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
      void *address = reinterpret_cast<void *>(slot.address & ~(page - 1));
      CHECK(mprotect(address, page, PROT_READ | PROT_WRITE) == 0);
      CHECK(mprotect(address, page, PROT_READ) == 0);
      Operation operation;
      CHECK(operation && capture_maps().ok());
      CHECK(fixture.call() == 17);
    });
    wait_for(drain_entered);
    {
      Operation blocked;
      CHECK(!blocked);
    }
    release_restore.store(true, std::memory_order_release);
    restore.join();
    boundary.join();
  });

  child = yukizygisk::connector::fork_process(fork_with_snapshot_boundary);
  CHECK(child >= 0);
  if (child == 0) {
    alarm(10);
    wait_for(snapshot_boundary_done);
    Operation operation;
    CHECK(operation);
    fail_maps = true;
    CHECK(!unhook(installed.handle, &slot, 1, &diagnostic).ok());
    CHECK(installed.handle.valid());
    _exit(0);
  }
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);

  in_child([&] {
    std::atomic<bool> entered{false}, release{false};
    std::thread active([&] {
      Operation operation;
      CHECK(operation);
      entered.store(true, std::memory_order_release);
      wait_for(release);
    });
    wait_for(entered);
    ExternalScope timeout(1);
    CHECK(!timeout && timeout.error() == ETIMEDOUT && !dispatch_allowed());
    release.store(true, std::memory_order_release);
    active.join();
    ModuleCallbackScope callback(g_modules[0]);
    CHECK(!callback && g_cur == nullptr && g_plt_callback_tid.load() == 0);
    Operation recovery(Access::Recover);
    CHECK(!recovery && !yukizygisk::connector::shutdown_stealth());
    CHECK(installed.handle.valid() && fixture.call() == 117);
    CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
          errno == EAGAIN);
    in_child([] { CHECK(!dispatch_allowed()); });
  });
  in_child([] {
    Operation operation;
    CHECK(operation);
    ExternalScope recursive;
    CHECK(!recursive && recursive.error() == EDEADLK && !dispatch_allowed());
  });
  in_child([] {
    std::atomic<bool> entered{false}, release{false};
    std::thread owner([&] {
      ExternalScope external;
      CHECK(external);
      entered.store(true, std::memory_order_release);
      wait_for(release);
    });
    wait_for(entered);
    ExternalScope competing;
    CHECK(!competing && competing.error() == EBUSY && !dispatch_allowed());
    release.store(true, std::memory_order_release);
    owner.join();
  });
  CHECK(yukiplt::unhook(installed.handle).ok());
  exercise_keys = false;
  puts("PASS: atfork key reentry, key admission, nested boundaries, drain "
       "ordering, "
       "snapshot invalidation and failure retention");
}
} // namespace
extern "C" void *__real_malloc(size_t) noexcept;
extern "C" void *__wrap_malloc(size_t size) noexcept {
  if (fail_allocation) {
    fail_allocation = false;
    return nullptr;
  }
  return __real_malloc(size);
}
extern "C" int __real_mprotect(void *, size_t, int);
extern "C" int __wrap_mprotect(void *address, size_t size, int protection) {
  if (pause_restore.exchange(false)) {
    restore_entered.store(true, std::memory_order_release);
    wait_for(release_restore);
  }
  if (fail_restore && protection == PROT_READ) {
    fail_restore = false;
    errno = EACCES;
    return -1;
  }
  if (fail_write_count > 0 && (protection & PROT_WRITE) != 0) {
    if (fail_write_skip > 0) {
      --fail_write_skip;
    } else {
      --fail_write_count;
      errno = EACCES;
      return -1;
    }
  }
  const int rc = __real_mprotect(address, size, protection);
  if (rc == 0 && (protection & PROT_WRITE) != 0 && race_slot_on_raise != 0) {
    __atomic_store_n(reinterpret_cast<void **>(race_slot_on_raise),
                     race_value_on_raise, __ATOMIC_RELEASE);
    race_slot_on_raise = 0;
    race_value_on_raise = nullptr;
  }
  return rc;
}
extern "C" int __real_open(const char *, int, ...);
extern "C" int __wrap_open(const char *path, int flags, ...) {
  if (pause_snapshot && strcmp(path, "/proc/self/maps") == 0) {
    pause_snapshot = false;
    snapshot_entered.store(true, std::memory_order_release);
    wait_for(drain_entered);
  }
  if (fail_maps && strcmp(path, "/proc/self/maps") == 0) {
    errno = EACCES;
    return -1;
  }
  return __real_open(path, flags, 0);
}
extern "C" int __wrap_open64(const char *path, int flags, ...) {
  return __wrap_open(path, flags);
}

extern "C" pid_t __real_getpid(void) noexcept;
extern "C" pid_t __wrap_getpid(void) noexcept {
  if (pause_key.exchange(false)) {
    key_entered.store(true, std::memory_order_release);
    wait_for(release_key);
  }
  return __real_getpid();
}

#if defined(__USE_TIME_BITS64) && defined(__TIMESIZE) && __TIMESIZE == 32
#define __real_clock_gettime __real___clock_gettime64
#define __wrap_clock_gettime __wrap___clock_gettime64
#endif
extern "C" int __real_clock_gettime(clockid_t, timespec *);
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec *now) {
  if (clock == CLOCK_MONOTONIC && watch_drain.exchange(false))
    drain_entered.store(true, std::memory_order_release);
  return __real_clock_gettime(clock, now);
}

int main(int argc, char **argv) {
  CHECK(argc == 3);
  PltFixture fixture(argv[1]);
  {
    auto custom = fixture.image();
    custom.image.instance_token = 71;
    ScopedCustomDynamicView custom_dynamic(custom.image);
    yukiplt::MapsCache cache;
    CHECK(cache.capture().ok());
    void *originals[2]{};
    yukiplt::HookRequest requests[] = {
        {"fixture_value", reinterpret_cast<void *>(other_replacement),
         &originals[0]},
        {"fixture_second", reinterpret_cast<void *>(other_replacement),
         &originals[1]}};
    auto installed = yukizygisk::linker::hook_batch(cache, custom, requests, 2,
                                                    nullptr, nullptr);
    CHECK(installed.ok() && fixture.call() == 42 && originals[0] &&
          originals[1]);
    CHECK(reinterpret_cast<int (*)()>(originals[0])() == 17);
    CHECK(reinterpret_cast<int (*)()>(originals[1])() == 23);
    CHECK(yukiplt::unhook_cached(cache, installed.handle).ok());
    const auto imported = yukiplt::find_function_import(
        custom.image,
        {{"fixture_value"}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot});
    CHECK(imported);
    const auto slot_address = imported.value().base.import.slot_address;
    write_fixture_slot(slot_address, nullptr);
    requests[0].out_original = nullptr;
    requests[1] = {"fixture_missing",
                   reinterpret_cast<void *>(other_replacement), nullptr};
    auto failed = yukizygisk::linker::hook_batch(cache, custom, requests, 2,
                                                 nullptr, nullptr);
    CHECK(failed.error.code == yukiplt::ErrorCode::kInvalidArgument &&
          !failed.handle.valid());
    write_fixture_slot(slot_address, originals[0]);
    void *unpublished = nullptr;
    requests[0].out_original = &unpublished;
    failed = yukizygisk::linker::hook_batch(cache, custom, requests, 2, nullptr,
                                            nullptr);
    CHECK(failed.error.code == yukiplt::ErrorCode::kSymbolNotFound &&
          !failed.handle.valid() && !unpublished && fixture.call() == 17);
    requests[0].out_original = nullptr;
    requests[1] = requests[0];
    failed = yukizygisk::linker::hook_batch(cache, custom, requests, 2, nullptr,
                                            nullptr);
    CHECK(failed.error.code == yukiplt::ErrorCode::kInvalidArgument &&
          !failed.handle.valid());
    CHECK(fixture.call() == 17);
    custom.image.phdr_table = nullptr;
    requests[0].symbol = "";
    failed = yukizygisk::linker::hook_batch(cache, custom, requests, 2, nullptr,
                                            nullptr);
    CHECK(failed.error.code == yukiplt::ErrorCode::kInvalidArgument &&
          !failed.handle.valid());
  }
  const yukiplt::HookRequest request{"fixture_value",
                                     reinterpret_cast<void *>(replacement),
                                     original.output_address()};
  yukiplt::OperationDiagnostic diagnostic;
  yukiplt::SlotReport slot;
  auto result = yukiplt::hook_batch_nonnull_diagnosed_named(
      fixture.image(), &request, 1, &slot, &diagnostic);
  CHECK(result.ok() && result.handle.valid() && fixture.call() == 117);
  write_fixture_slot(slot.address, reinterpret_cast<void *>(foreign));
  CHECK(!yukiplt::unhook_diagnosed(result.handle, &slot, 1, &diagnostic).ok());
  CHECK(result.handle.valid() && fixture.call() == 999);
  write_fixture_slot(slot.address, reinterpret_cast<void *>(replacement));
  CHECK(yukiplt::unhook_diagnosed(result.handle, &slot, 1, &diagnostic).ok());
  CHECK(!result.handle.valid() && diagnostic.handle_consumed &&
        fixture.call() == 17);
  {
    yukiconnector::stealth::Operation operation;
    CHECK(operation);
  }
  std::atomic<bool> ready{false}, done{false};
  std::thread worker([&] {
    ready.store(true);
    while (!done.load())
      std::this_thread::yield();
  });
  while (!ready.load())
    std::this_thread::yield();
  {
    yukiconnector::stealth::Operation operation;
    CHECK(operation && yukiconnector::stealth::capture_maps().ok());
    result = yukiplt::hook_batch_nonnull_named_cached(
        yukiconnector::stealth::maps_cache(), fixture.image(), &request, 1,
        &slot, &diagnostic);
    CHECK(result.ok());
    child_page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    child_readonly_page = reinterpret_cast<void *>(
        slot.address & ~(static_cast<uintptr_t>(child_page_size) - 1));
    CHECK(yukiconnector::stealth::maps_cache().invalidate().ok());
    CHECK(mprotect(child_readonly_page, child_page_size,
                   PROT_READ | PROT_WRITE) == 0);
    CHECK(yukiconnector::stealth::capture_maps().ok());
  }
  CHECK(pthread_atfork(prepare_atfork, complete_atfork, child_atfork) == 0);
  pid_t child = yukizygisk::connector::fork_process(fork);
  CHECK(child >= 0);
  if (child == 0) {
    alarm(10);
    fail_maps = true;
    yukiconnector::stealth::Operation operation;
    CHECK(operation);
    yukiplt::ForkStatus state{sizeof(state)};
    CHECK(yukiplt::fork_status(state).ok() &&
          state.mode == YUKIPLT_C_FORK_HOST_DISPATCHER &&
          state.phase == YUKIPLT_C_FORK_READY && state.generation == 1);
    size_t count = 0;
    CHECK(yukiplt::query_cached(yukiconnector::stealth::maps_cache(),
                                result.handle, &slot, 1, &count)
              .ok() &&
          count == 1);
    CHECK(yukiconnector::stealth::unhook(result.handle, &slot, 1, &diagnostic)
              .ok());
    CHECK(!result.handle.valid() && fixture.call() == 17);
    CHECK(yukilinker::core::private_tsd_used());
    pthread_key_t key;
    CHECK(pthread_key_create(&key, nullptr) == 0);
    CHECK(pthread_key_delete(key) == 0);
    CHECK(yukizygisk::connector::shutdown_stealth());
    CHECK(!yukilinker::core::private_tsd_used());
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);
  CHECK(result.handle.valid() && fixture.call() == 117);
  CHECK(mprotect(child_readonly_page, child_page_size, PROT_READ) == 0);
  child_readonly_page = nullptr;
  CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
        errno == EAGAIN);
  CHECK(yukiplt::unhook(result.handle).ok());
  done.store(true);
  worker.join();
  result = yukiplt::hook_batch_nonnull_diagnosed_named(
      fixture.image(), &request, 1, &slot, &diagnostic);
  CHECK(result.ok());
  child = yukizygisk::connector::fork_process(fork);
  CHECK(child >= 0);
  if (child == 0) {
    alarm(10);
    yukiconnector::stealth::Operation operation;
    CHECK(operation);
    yukiconnector::stealth::invalidate_fork_cache();
    fail_maps = true;
    CHECK(!yukiconnector::stealth::unhook(result.handle, &slot, 1, &diagnostic)
               .ok() &&
          result.handle.valid());
    fail_maps = false;
    CHECK(yukiconnector::stealth::unhook(result.handle, &slot, 1, &diagnostic)
              .ok());
    _exit(0);
  }
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);
  CHECK(yukiplt::unhook(result.handle).ok());
  child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    yukiconnector::stealth::Operation operation;
    _exit(operation ? 1 : 0);
  }
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0);
  yukiplt::OriginalSlot<int (*)()> recovery_original;
  const yukiplt::HookRequest recovery_request{
      "fixture_value", reinterpret_cast<void *>(other_replacement),
      recovery_original.output_address()};
  fail_maps = true;
  auto denied = yukiplt::hook_batch_nonnull_diagnosed_named(
      fixture.image(), &recovery_request, 1, &slot, &diagnostic);
  fail_maps = false;
  CHECK(!denied.ok() && !denied.handle.valid() &&
        recovery_original.load() == nullptr);
  fail_restore = true;
  auto partial = yukiplt::hook_batch_nonnull_diagnosed_named(
      fixture.image(), &recovery_request, 1, &slot, &diagnostic);
  CHECK(partial.error.code == yukiplt::ErrorCode::kIndeterminate &&
        partial.handle.valid());
  yukiplt::RecoveryDiagnostic recovery;
  CHECK(yukiplt::query_recovery(partial.handle, &recovery).ok() &&
        recovery.residual_page_count != 0);
  CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
        errno == EBUSY);
  CHECK(yukiplt::unhook(partial.handle).ok() && !partial.handle.valid() &&
        fixture.call() == 17);
  {
    yukiconnector::stealth::Operation operation;
    CHECK(operation);
    CHECK(yukizygisk::connector::fork_process(failed_fork) == -1 &&
          errno == EBUSY);
  }
  CHECK(g_modules.try_resize(2));
  g_modules[0].id = 0;
  g_modules[1].id = 1;
  g_cur = g_modules.data();
  g_plt_callback_tid.store(gettid());
  {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    void *header = mmap(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(header != MAP_FAILED && close(fd) == 0);
    const auto maps = yukizygisk::MapInfo::Scan();
    CHECK(std::count_if(maps.begin(), maps.end(), [&](const auto &map) {
            return map.dev == fixture.map.dev &&
                   map.inode == fixture.map.inode && map.offset == 0 &&
                   (map.perms & PROT_READ);
          }) >= 2);
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_second",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    CHECK(!g_cur->plt_registration_failed && g_cur->plt_pending.size() == 2);
    api_plt_hook_exclude("libplt_target\\.so$", "fixture_second");
    CHECK(!g_cur->plt_registration_failed && g_cur->plt_exclusions.size() == 1);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1 &&
          g_zygisk_plt[0]->symbol == "fixture_value");
    CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
    g_zygisk_plt.clear();
    g_cur->plt_retained = false;
    // Exclude registered before register_byname, plus empty-string wildcard.
    api_plt_hook_exclude("libplt_target\\.so$", "fixture_second");
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_second",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1 &&
          g_zygisk_plt[0]->symbol == "fixture_value");
    CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
    g_zygisk_plt.clear();
    g_cur->plt_retained = false;
    api_plt_hook_exclude("libplt_target\\.so$", "");
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
    // An empty dlpi_name must not match "^$" exclusions when match_path is set.
    {
      auto empty_path = fixture.image();
      empty_path.image.instance_token = 0x77;
      empty_path.path = {};
      ScopedCustomDynamicView custom_dynamic(empty_path.image);
      yukizygisk::CheckedString sym;
      yukizygisk::CheckedString match_path;
      CHECK(sym.try_assign("fixture_value") &&
            match_path.try_assign("/system/bin/app_process64"));
      api_plt_hook_exclude("^$", "");
      CHECK(g_cur->plt_pending.try_push_back(
          {std::move(empty_path),
           {},
           std::move(sym),
           reinterpret_cast<void *>(other_replacement),
           nullptr,
           std::move(match_path)}));
      CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
            g_zygisk_plt.size() == 1);
      CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
      g_zygisk_plt.clear();
      g_cur->plt_retained = false;
      CHECK(fixture.call() == 17);
    }
    for (int i = 0; i < 2; ++i)
      api_plt_hook_register_byname("libplt_target\\.so$", "fixture_value",
                                   reinterpret_cast<void *>(other_replacement),
                                   nullptr);
    CHECK(!g_cur->plt_registration_failed && g_cur->plt_pending.size() == 2);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->chain.size() == 1);
    CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
    g_zygisk_plt.clear();
    g_cur->plt_retained = false;
    CHECK(fixture.call() == 17);
    // Broad ".*" regex must skip self-image (kOwnImage), [vdso], and non-ELF
    // maps cleanly.
    api_plt_hook_register_byname(".*", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    CHECK(!g_cur->plt_registration_failed && api_plt_hook_commit() &&
          fixture.call() == 42 && g_zygisk_plt.size() == 1);
    CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
    g_zygisk_plt.clear();
    g_cur->plt_retained = false;
    CHECK(fixture.call() == 17);
    CHECK(munmap(header, page) == 0);
  }
  api_plt_hook_register(fixture.map.dev, 0, "fixture_value",
                        reinterpret_cast<void *>(other_replacement), nullptr);
  CHECK(!api_plt_hook_commit() && api_plt_hook_commit());
  api_plt_hook_register(
      fixture.map.dev, static_cast<ino_t>(fixture.map.inode + 999999),
      "fixture_value", reinterpret_cast<void *>(other_replacement), nullptr);
  CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
        module_plt_can_unload(*g_cur));
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, nullptr,
                        reinterpret_cast<void *>(other_replacement), nullptr);
  CHECK(!api_plt_hook_commit() && api_plt_hook_commit());
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_missing",
                        reinterpret_cast<void *>(other_replacement), nullptr);
  CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
        module_plt_can_unload(*g_cur));
  void *module_original = nullptr;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(other_replacement),
                        &module_original);
  g_cur = &g_modules[1];
  CHECK(api_plt_hook_commit() && fixture.call() == 17);
  g_cur = g_modules.data();
  CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
        module_original != nullptr);
  CHECK(!module_plt_can_unload(*g_cur) && module_plt_can_unload(g_modules[1]));
  g_cur = &g_modules[1];
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(replacement),
                        original.output_address());
  CHECK(api_plt_hook_commit() && fixture.call() == 142 &&
        g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->chain.size() == 2 &&
        !module_plt_can_unload(g_modules[1]));
  void *rolled_back = nullptr;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(original.load()),
                        &rolled_back);
  CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
        rolled_back == reinterpret_cast<void *>(replacement) &&
        g_zygisk_plt[0]->chain.size() == 1);
  g_cur = g_modules.data();
  yukiplt::SlotReport aliased_slot{};
  size_t aliased_count = 0;
  CHECK(
      yukiplt::query(g_zygisk_plt[0]->handle, &aliased_slot, 1, &aliased_count)
          .ok() &&
      aliased_count == 1);
  auto **live_got_slot = reinterpret_cast<void **>(aliased_slot.address);
  // Aliasing a live GOT slot as old_func must fail on idempotent and unhook
  // paths without crashing or unhooking.
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(other_replacement),
                        live_got_slot);
  CHECK(!api_plt_hook_commit() && fixture.call() == 42 &&
        g_zygisk_plt.size() == 1);
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        module_original, live_got_slot);
  CHECK(!api_plt_hook_commit() && fixture.call() == 42 &&
        g_zygisk_plt.size() == 1);
  // External drift on rebind must report kExpectedCurrent and not retain the
  // rejected module.
  write_fixture_slot(aliased_slot.address,
                     reinterpret_cast<void *>(third_replacement));
  g_cur = &g_modules[1];
  g_modules[1].plt_retained = false;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(replacement),
                        original.output_address());
  CHECK(!api_plt_hook_commit() &&
        g_zygisk_plt[0]->install.stage ==
            yukiplt::OperationStage::kExpectedCurrent &&
        module_plt_can_unload(g_modules[1]));
  // Drifted baseline unhook (foreign value neither current nor baseline) must
  // fail cleanly without wedging g_pending_recoveries.
  write_fixture_slot(aliased_slot.address,
                     reinterpret_cast<void *>(replacement));
  g_cur = g_modules.data();
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        module_original, nullptr);
  CHECK(!api_plt_hook_commit() && g_zygisk_plt.size() == 1 &&
        g_zygisk_plt[0]->restore.error.code ==
            yukiplt::ErrorCode::kSlotModifiedExternally &&
        g_zygisk_plt[0]->recovery == 0);
  {
    yukiconnector::stealth::Operation op;
    CHECK(op);
  }
  in_child([] {});
  write_fixture_slot(aliased_slot.address,
                     reinterpret_cast<void *>(other_replacement));
  void *unhooked_top = nullptr;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        module_original, &unhooked_top);
  CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
        unhooked_top == reinterpret_cast<void *>(other_replacement) &&
        g_zygisk_plt.empty() && !module_plt_can_unload(*g_cur));
  // Invalidated custom images must retire dead bindings/handles on unhook,
  // chain rebind, and idempotent top-of-chain re-call without leaving zombie
  // entries or leaked Registry slots.
  for (int mode = 0; mode < 3; ++mode) {
    auto custom = fixture.image();
    custom.image.instance_token = 0x88 + static_cast<uint64_t>(mode);
    ScopedCustomDynamicView custom_dynamic(custom.image);
    auto copy1 = yukizygisk::copy_plt_image(custom);
    auto copy2 = yukizygisk::copy_plt_image(custom);
    yukizygisk::CheckedString sym1, sym2;
    CHECK(copy1 && copy2 && sym1.try_assign("fixture_value") &&
          sym2.try_assign("fixture_value"));
    void *base_orig = nullptr;
    CHECK(g_cur->plt_pending.try_push_back(
        {std::move(copy1.value()),
         {},
         std::move(sym1),
         reinterpret_cast<void *>(other_replacement),
         &base_orig,
         {}}));
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          base_orig != nullptr && g_zygisk_plt.size() == 1);
    CHECK(yukiplt::forget_image(custom.image).ok());
    CHECK(!yukizygisk::linker::handle_owns_slot_address(g_zygisk_plt[0]->handle,
                                                        aliased_slot.address));
    void *next_fn = mode == 0   ? base_orig
                    : mode == 1 ? reinterpret_cast<void *>(replacement)
                                : reinterpret_cast<void *>(other_replacement);
    CHECK(g_cur->plt_pending.try_push_back(
        {std::move(copy2.value()), {}, std::move(sym2), next_fn, nullptr, {}}));
    CHECK(!api_plt_hook_commit() && g_zygisk_plt.empty());
    write_fixture_slot(aliased_slot.address, base_orig);
    CHECK(fixture.call() == 17);

    auto fresh = fixture.image();
    fresh.image.instance_token = 0x8b + static_cast<uint64_t>(mode);
    ScopedCustomDynamicView fresh_dynamic(fresh.image);
    auto fcopy1 = yukizygisk::copy_plt_image(fresh);
    auto fcopy2 = yukizygisk::copy_plt_image(fresh);
    yukizygisk::CheckedString fsym1, fsym2;
    CHECK(fcopy1 && fcopy2 && fsym1.try_assign("fixture_value") &&
          fsym2.try_assign("fixture_value"));
    void *fresh_orig = nullptr;
    CHECK(g_cur->plt_pending.try_push_back(
        {std::move(fcopy1.value()),
         {},
         std::move(fsym1),
         reinterpret_cast<void *>(other_replacement),
         &fresh_orig,
         {}}));
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          fresh_orig == base_orig && g_zygisk_plt.size() == 1);
    CHECK(g_cur->plt_pending.try_push_back({std::move(fcopy2.value()),
                                            {},
                                            std::move(fsym2),
                                            fresh_orig,
                                            nullptr,
                                            {}}));
    CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
          g_zygisk_plt.empty());
  }
  // Intermediate rollback failing at kRestorePages must still sync the chain.
  {
    void *rb_orig = nullptr;
    void *rb_prev = nullptr;
    ModuleCallbackScope callback(g_modules[0]);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &rb_orig);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 && rb_orig != nullptr &&
          g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->chain.size() == 1);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement), &rb_prev);
    CHECK(api_plt_hook_commit() && fixture.call() == 142 &&
          g_zygisk_plt[0]->chain.size() == 2);
    fail_restore = true;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), nullptr);
    CHECK(!api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1 &&
          g_zygisk_plt[0]->install.stage ==
              yukiplt::OperationStage::kRestorePages &&
          g_zygisk_plt[0]->chain.size() == 1 && g_zygisk_plt[0]->recovery == 1);
  }
  CHECK(g_zygisk_plt.empty() && fixture.call() == 17);
  g_cur = &g_modules[0];
  g_plt_callback_tid.store(gettid());
  // Chain push and intermediate rollback that hit CAS conflict and page-restore
  // failure (kRestorePages, !rollback_failed, raise_errno == 0) must not mutate
  // the chain.
  {
    void *rb_orig = nullptr;
    void *rb_prev = nullptr;
    {
      ModuleCallbackScope callback(g_modules[0]);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            &rb_orig);
      CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
            rb_orig != nullptr && g_zygisk_plt.size() == 1 &&
            g_zygisk_plt[0]->chain.size() == 1);
      race_slot_on_raise = aliased_slot.address;
      race_value_on_raise = reinterpret_cast<void *>(third_replacement);
      fail_restore = true;
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(replacement), &rb_prev);
      CHECK(!api_plt_hook_commit() && g_zygisk_plt.size() == 1 &&
            g_zygisk_plt[0]->install.stage ==
                yukiplt::OperationStage::kRestorePages &&
            !g_zygisk_plt[0]->install.rollback_failed &&
            g_zygisk_plt[0]->chain.size() == 1 &&
            g_zygisk_plt[0]->chain.back().handler ==
                reinterpret_cast<void *>(other_replacement) &&
            g_zygisk_plt[0]->recovery == 1);
    }
    CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->recovery == 0 &&
          g_zygisk_plt[0]->chain.size() == 1);
    write_fixture_slot(aliased_slot.address,
                       reinterpret_cast<void *>(other_replacement));
    {
      ModuleCallbackScope callback(g_modules[0]);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(replacement), &rb_prev);
      CHECK(api_plt_hook_commit() && fixture.call() == 142 &&
            g_zygisk_plt[0]->chain.size() == 2);
      race_slot_on_raise = aliased_slot.address;
      race_value_on_raise = reinterpret_cast<void *>(third_replacement);
      fail_restore = true;
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            nullptr);
      CHECK(!api_plt_hook_commit() && g_zygisk_plt.size() == 1 &&
            g_zygisk_plt[0]->install.stage ==
                yukiplt::OperationStage::kRestorePages &&
            g_zygisk_plt[0]->chain.size() == 2 &&
            g_zygisk_plt[0]->recovery == 1);
    }
    CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->recovery == 0 &&
          g_zygisk_plt[0]->chain.size() == 2);
    write_fixture_slot(aliased_slot.address,
                       reinterpret_cast<void *>(replacement));
    g_cur = &g_modules[0];
    g_plt_callback_tid.store(gettid());
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          rb_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
  }
  g_cur = &g_modules[0];
  g_plt_callback_tid.store(gettid());
  // Hook an ephemeral system DSO, dlclose it without unhooking, then ensure a
  // later commit prunes it instead of bricking capture_maps().
  {
    void *eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    auto eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    Dl_info eph_info{};
    CHECK(dladdr(reinterpret_cast<void *>(eph_call), &eph_info) != 0 &&
          eph_info.dli_fbase != nullptr);
    yukizygisk::MapInfo eph_map{};
    const auto eph_addr = reinterpret_cast<uintptr_t>(eph_call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= eph_addr && eph_addr < entry.end)
        eph_map = entry;
    }
    CHECK(eph_map.inode != 0);
    void *eph_orig = nullptr;
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &eph_orig);
    CHECK(api_plt_hook_commit() && eph_orig != nullptr && eph_call() == 42 &&
          g_zygisk_plt.size() == 1);
    const uintptr_t eph_bias = reinterpret_cast<uintptr_t>(eph_info.dli_fbase);
    CHECK(dlclose(eph) == 0);
    struct EphScan {
      uintptr_t bias;
      bool found;
    } scan{eph_bias, false};
    dl_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *data) {
          auto *s = static_cast<EphScan *>(data);
          if (static_cast<uintptr_t>(info->dlpi_addr) == s->bias)
            s->found = true;
          return 0;
        },
        &scan);
    CHECK(!scan.found);
    // Reloading at the same VMA (ABA) must retire the stale binding and allow
    // re-hooking on the freshly loaded instance; unloading between register and
    // commit must also not fail pltHookCommit().
    eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    void *aba_orig = nullptr;
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &aba_orig);
    CHECK(api_plt_hook_commit() && aba_orig != nullptr && eph_call() == 42 &&
          g_zygisk_plt.size() == 1);
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_second",
                          reinterpret_cast<void *>(other_replacement), nullptr);
    CHECK(dlclose(eph) == 0);
    void *live_orig = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &live_orig);
    CHECK(api_plt_hook_commit() && live_orig != nullptr &&
          g_zygisk_plt.size() == 1 && fixture.call() == 42);
    CHECK(yukiplt::unhook(g_zygisk_plt.back()->handle).ok());
    g_zygisk_plt.clear();
    g_cur->plt_retained = false;
    CHECK(fixture.call() == 17);
  }
  // v4 (dev, inode) registration must skip the calling module's own image and
  // match ABI-truncated 32-bit ino_t values against 64-bit overlayfs inodes.
  {
    CHECK(yukizygisk::linker::inode_matches_abi(
        UINT64_C(0x0100000000012345),
        static_cast<ino_t>(UINT64_C(0x0100000000012345))));
    CHECK(!yukizygisk::linker::inode_matches_abi(
        UINT64_C(0x0100000000012345),
        static_cast<ino_t>(UINT64_C(0x0100000000012346))));
    int self_map_err = 0;
    const auto self_maps = yukizygisk::MapInfo::Scan(&self_map_err);
    CHECK(self_map_err == 0);
    const auto self_addr = reinterpret_cast<uintptr_t>(&other_replacement);
    dev_t self_dev = 0;
    ino_t self_ino = 0;
    for (const auto &entry : self_maps) {
      if (self_addr >= entry.start && self_addr < entry.end &&
          entry.inode != 0) {
        self_dev = entry.dev;
        self_ino = static_cast<ino_t>(entry.inode);
        break;
      }
    }
    CHECK(self_ino != 0);
    void *self_orig = nullptr;
    api_plt_hook_register(self_dev, self_ino, "malloc",
                          reinterpret_cast<void *>(other_replacement),
                          &self_orig);
    CHECK(api_plt_hook_commit() && self_orig == nullptr &&
          g_zygisk_plt.empty());
  }
  {
    void *base_orig = nullptr;
    yukiplt::HookResult rebound;
    {
      yukiconnector::stealth::Operation operation;
      CHECK(operation && yukiconnector::stealth::capture_maps().ok());
      rebound = yukizygisk::linker::hook_symbol(
          yukiconnector::stealth::maps_cache(), fixture.image(),
          "fixture_value", reinterpret_cast<void *>(other_replacement),
          &base_orig, &diagnostic);
      CHECK(rebound.ok() && fixture.call() == 42);
      CHECK(yukiconnector::stealth::rebind(
                rebound.handle, reinterpret_cast<void *>(replacement),
                original.output_address(), nullptr, 0, &diagnostic)
                .ok());
      CHECK(fixture.call() == 142);
    }
    child = yukizygisk::connector::fork_process(fork);
    CHECK(child >= 0);
    if (child == 0) {
      alarm(10);
      fail_maps = true;
      yukiconnector::stealth::Operation operation;
      CHECK(operation);
      void *child_prev = nullptr;
      CHECK(yukiconnector::stealth::rebind(
                rebound.handle, reinterpret_cast<void *>(other_replacement),
                &child_prev, nullptr, 0, &diagnostic)
                .ok());
      CHECK(child_prev == reinterpret_cast<void *>(replacement) &&
            fixture.call() == 42);
      CHECK(
          yukiconnector::stealth::unhook(rebound.handle, &slot, 1, &diagnostic)
              .ok());
      CHECK(!rebound.handle.valid() && fixture.call() == 17);
      _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0);
    CHECK(fixture.call() == 142 && yukiplt::unhook(rebound.handle).ok() &&
          fixture.call() == 17);
  }
  void *batch_base = nullptr;
  void *batch_unhooked = nullptr;
  void *batch_rehooked = nullptr;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(other_replacement),
                        &batch_base);
  CHECK(api_plt_hook_commit() && fixture.call() == 42 && batch_base != nullptr);
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        batch_base, &batch_unhooked);
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(other_replacement),
                        &batch_rehooked);
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        reinterpret_cast<void *>(replacement),
                        original.output_address());
  CHECK(api_plt_hook_commit() && fixture.call() == 142 &&
        batch_unhooked == reinterpret_cast<void *>(other_replacement) &&
        batch_rehooked == batch_base && g_zygisk_plt.size() == 1 &&
        g_zygisk_plt[0]->chain.size() == 2);
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                        batch_base, nullptr);
  CHECK(api_plt_hook_commit() && fixture.call() == 17 && g_zygisk_plt.empty());
  {
    void *shared_orig = reinterpret_cast<void *>(uintptr_t{0x1234});
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &shared_orig);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_second",
                          reinterpret_cast<void *>(other_replacement),
                          &shared_orig);
    CHECK(!api_plt_hook_commit() &&
          shared_orig == reinterpret_cast<void *>(uintptr_t{0x1234}) &&
          g_zygisk_plt.empty() && fixture.call() == 17);

    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &shared_orig);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement), &shared_orig);
    CHECK(!api_plt_hook_commit() &&
          shared_orig == reinterpret_cast<void *>(uintptr_t{0x1234}) &&
          g_zygisk_plt.empty() && fixture.call() == 17);

    // Transient /proc/self/maps failure during dlpi_adds+dlpi_subs-changed ABA
    // pruning must fail closed and never abandon a live installed system PLT
    // binding; cross-commit reuse of a surviving chain node's original_slot
    // must be rejected at preflight; and partial-overlap multi-module regex /
    // batch hooks sharing one old_func across hooked + unhooked libraries must
    // succeed without torn state or infinite recursion.
    void *maps_fail_orig = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &maps_fail_orig);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1);
    void *const saved_maps_orig = maps_fail_orig;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          &maps_fail_orig);
    CHECK(!api_plt_hook_commit() && maps_fail_orig == saved_maps_orig &&
          fixture.call() == 42);
    g_zygisk_plt[0]->system_dlpi_adds ^= UINT64_C(0x10000);
    g_zygisk_plt[0]->system_dlpi_subs ^= UINT64_C(0x10000);
    fail_maps = true;
    CHECK(!yukizygisk::linker::handle_slots_aba_reloaded(
        g_zygisk_plt[0]->handle, fixture.image().image,
        reinterpret_cast<void *>(other_replacement), true));
    CHECK(!yukizygisk::linker::handle_slots_aba_reloaded(
        g_zygisk_plt[0]->handle, fixture.image().image,
        reinterpret_cast<void *>(other_replacement), false));
    prune_unloaded_system_plt_bindings();
    fail_maps = false;
    CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->handle.valid() &&
          fixture.call() == 42);

    // Partial-overlap multi-module shared old_func across already-hooked
    // fixture + freshly loaded unhooked ephemeral target.
    void *eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    auto *eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    yukizygisk::MapInfo eph_map{};
    const auto eph_addr = reinterpret_cast<uintptr_t>(eph_call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= eph_addr && eph_addr < entry.end)
        eph_map = entry;
    }
    CHECK(eph_map.inode != 0);
    g_cur = &g_modules[1];
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    CHECK(api_plt_hook_commit() && g_zygisk_plt.size() == 2 &&
          original.load() == saved_maps_orig && fixture.call() == 117 &&
          eph_call() == 117);
    CHECK(dlclose(eph) == 0);
    g_cur = &g_modules[0];
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          maps_fail_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
    g_modules[1].plt_retained = false;
  }
  // Pre-flight audit regressions:
  // 1) prune_unloaded_system_plt_bindings must not abandon a live
  //    kIndeterminate (recovery != 0) binding whose GOT slot was rolled back
  //    to baseline while page restore failed.
  {
    void *rec_orig = nullptr;
    {
      ModuleCallbackScope callback(g_modules[0]);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            &rec_orig);
      CHECK(api_plt_hook_commit() && rec_orig != nullptr &&
            fixture.call() == 42 && g_zygisk_plt.size() == 1);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            rec_orig, nullptr);
      CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
            fixture.call() == 17);
      const auto imp = yukiplt::find_function_import(
          fixture.image().image,
          {{"fixture_value"}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot});
      CHECK(imp);
      race_slot_on_raise = imp.value().base.import.slot_address;
      race_value_on_raise = reinterpret_cast<void *>(third_replacement);
      fail_restore = true;
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            &rec_orig);
      CHECK(!api_plt_hook_commit());
      CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->recovery != 0 &&
            g_zygisk_plt[0]->handle.valid());
      __atomic_store_n(
          reinterpret_cast<void **>(imp.value().base.import.slot_address),
          rec_orig, __ATOMIC_RELEASE);
      CHECK(yukizygisk::linker::handle_slots_aba_reloaded(
          g_zygisk_plt[0]->handle, fixture.image().image,
          reinterpret_cast<void *>(other_replacement), true));
      g_zygisk_plt[0]->system_dlpi_adds ^= UINT64_C(0x10000);
      g_zygisk_plt[0]->system_dlpi_subs ^= UINT64_C(0x10000);
      prune_unloaded_system_plt_bindings();
      CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->handle.valid() &&
            g_zygisk_plt[0]->recovery != 0);
    }
    CHECK(g_zygisk_plt.empty() && fixture.call() == 17);
    g_cur = &g_modules[0];
    g_plt_callback_tid.store(gettid());
  }
  // 2) Self-defined intra-DSO PLT symbol must be hookable and unhookable via
  //    both (dev, inode) and regex APIs, and retain resolved-baseline rank on
  //    BIND_NOW DSOs.
  {
    auto *call_self = reinterpret_cast<int (*)()>(
        dlsym(fixture.library, "fixture_call_self"));
    CHECK(call_self != nullptr && call_self() == 29);
    const auto fix_img = fixture.image();
    CHECK(yukizygisk::linker::image_is_bind_now(fix_img.image));
    void *self_orig = nullptr;
    api_plt_hook_register(
        fixture.map.dev, fixture.map.inode, "fixture_self_impl",
        reinterpret_cast<void *>(other_replacement), &self_orig);
    CHECK(api_plt_hook_commit() && call_self() == 42 && self_orig != nullptr &&
          g_zygisk_plt.size() == 1);
    const size_t ps = yukizygisk::linker::runtime_page_size();
    CHECK(yukizygisk::linker::image_contains_vma_address(
        fix_img.image, yukizygisk::untag_plt_address(self_orig), ps, false));
    CHECK(baseline_original_rank(fix_img.image, self_orig, ps) ==
          kBoundRankResolvedBaseline);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode,
                          "fixture_self_impl", self_orig, nullptr);
    CHECK(api_plt_hook_commit() && call_self() == 29 && g_zygisk_plt.empty());
    void *self_byname_orig = nullptr;
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_self_impl",
                                 reinterpret_cast<void *>(other_replacement),
                                 &self_byname_orig);
    CHECK(api_plt_hook_commit() && call_self() == 42 &&
          self_byname_orig == self_orig && g_zygisk_plt.size() == 1);
    api_plt_hook_register_byname("libplt_target\\.so$", "fixture_self_impl",
                                 self_byname_orig, nullptr);
    CHECK(api_plt_hook_commit() && call_self() == 29 && g_zygisk_plt.empty());
  }
  // 3) Idempotent top-of-chain re-call must record original_slot so a later
  //    chained hook cannot overwrite it and form a self-recursion loop.
  {
    void *idem_orig = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &idem_orig);
    CHECK(api_plt_hook_commit() && idem_orig != nullptr &&
          fixture.call() == 42);
    void *const saved_idem = idem_orig;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement), &idem_orig);
    CHECK(!api_plt_hook_commit() && idem_orig == saved_idem &&
          fixture.call() == 42 && g_zygisk_plt[0]->chain.size() == 1);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          idem_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
  }
  // 4) Intra-batch cycle on a freshly hooked image and preflight live-slot
  //    aliasing must reject cleanly before mutating earlier targets.
  {
    void *const sentinel = reinterpret_cast<void *>(uintptr_t{0x2468});
    void *cycle_orig = sentinel;
    void *cycle_orig2 = sentinel;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &cycle_orig);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement), &cycle_orig2);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &cycle_orig);
    CHECK(!api_plt_hook_commit() && cycle_orig == sentinel &&
          cycle_orig2 == sentinel && g_zygisk_plt.empty() &&
          fixture.call() == 17);

    void *first_orig = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &first_orig);
    CHECK(api_plt_hook_commit() && first_orig != nullptr &&
          g_zygisk_plt.size() == 1);
    yukiplt::SlotReport live_slot{};
    size_t live_count = 0;
    CHECK(yukiplt::query(g_zygisk_plt[0]->handle, &live_slot, 1, &live_count)
              .ok() &&
          live_count == 1);
    void *untouched_orig = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_second",
                          reinterpret_cast<void *>(other_replacement),
                          &untouched_orig);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          reinterpret_cast<void **>(live_slot.address));
    CHECK(!api_plt_hook_commit() && untouched_orig == nullptr &&
          g_zygisk_plt.size() == 1 && fixture.call() == 42);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          first_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
  }
  // 5) Shared old_func aliasing a second image's GOT slot in a single batch
  //    must reject cleanly before hooking the first image or corrupting the
  //    second image's GOT.
  {
    void *eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    auto *eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    auto eph_img =
        yukiplt::find_image_containing(reinterpret_cast<void *>(eph_call));
    CHECK(eph_img);
    auto eph_imp = yukiplt::find_function_import(
        eph_img.value().image,
        {{"fixture_value"}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot});
    CHECK(eph_imp);
    yukizygisk::MapInfo eph_map{};
    const auto eph_addr = reinterpret_cast<uintptr_t>(eph_call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= eph_addr && eph_addr < entry.end)
        eph_map = entry;
    }
    CHECK(eph_map.inode != 0);
    auto **eph_got =
        reinterpret_cast<void **>(eph_imp.value().base.import.slot_address);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    CHECK(!api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17 && eph_call() == 17);
    CHECK(dlclose(eph) == 0);
  }
  // 6) Unloading a system DSO between pltHookRegister(..., &old_func) and
  //    pltHookCommit() must not dereference unmapped PHDRs during in-target
  //    output scanning.
  {
    void *eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    auto *eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    yukizygisk::MapInfo eph_map{};
    const auto eph_addr = reinterpret_cast<uintptr_t>(eph_call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= eph_addr && eph_addr < entry.end)
        eph_map = entry;
    }
    CHECK(eph_map.inode != 0);
    void *unloaded_orig = nullptr;
    void *live_orig = nullptr;
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &unloaded_orig);
    CHECK(dlclose(eph) == 0);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          &live_orig);
    CHECK(api_plt_hook_commit() && unloaded_orig == nullptr &&
          live_orig != nullptr && g_zygisk_plt.size() == 1 &&
          fixture.call() == 42);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          live_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
  }
  // 7) Existing custom-image unhook and idempotent paths must use cached
  //    baseline_rank instead of dereferencing unmapped PHDRs after
  //    forget_image().
  for (int mode = 0; mode < 2; ++mode) {
    auto custom = fixture.image();
    custom.image.instance_token = 0x91 + static_cast<uint64_t>(mode);
    const size_t phdr_bytes =
        custom.image.phdr_count * sizeof(yukiplt::NativeElfPhdr);
    const size_t page_sz = yukizygisk::linker::runtime_page_size();
    const size_t map_len = (phdr_bytes + page_sz - 1U) & ~(page_sz - 1U);
    void *phdr_page = mmap(nullptr, map_len, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(phdr_page != MAP_FAILED);
    std::memcpy(phdr_page, custom.image.phdr_table, phdr_bytes);
    custom.image.phdr_table =
        reinterpret_cast<const yukiplt::NativeElfPhdr *>(phdr_page);
    ScopedCustomDynamicView custom_dynamic(custom.image);
    auto copy1 = yukizygisk::copy_plt_image(custom);
    auto copy2 = yukizygisk::copy_plt_image(custom);
    yukizygisk::CheckedString sym1, sym2;
    CHECK(copy1 && copy2 && sym1.try_assign("fixture_value") &&
          sym2.try_assign("fixture_value"));
    void *base_orig = nullptr;
    CHECK(g_cur->plt_pending.try_push_back(
        {std::move(copy1.value()),
         {},
         std::move(sym1),
         reinterpret_cast<void *>(other_replacement),
         &base_orig,
         {}}));
    CHECK(api_plt_hook_commit() && fixture.call() == 42 &&
          base_orig != nullptr && g_zygisk_plt.size() == 1 &&
          g_zygisk_plt[0]->baseline_rank == kBoundRankResolvedBaseline);
    CHECK(yukiplt::forget_image(custom.image).ok());
    CHECK(munmap(phdr_page, map_len) == 0);
    void *next_fn =
        mode == 0 ? base_orig : reinterpret_cast<void *>(other_replacement);
    CHECK(g_cur->plt_pending.try_push_back(
        {std::move(copy2.value()), {}, std::move(sym2), next_fn, nullptr, {}}));
    CHECK(!api_plt_hook_commit() && g_zygisk_plt.empty());
    write_fixture_slot(aliased_slot.address, base_orig);
    CHECK(fixture.call() == 17);
  }
  // 8) Topological hoisting must run a group owning an aliased old_func before
  //    other hoisted groups referencing it, and reject mutual cycles at
  //    preflight without corrupting either image's GOT.
  {
    auto **fixture_scratch_ptr =
        reinterpret_cast<void **>(dlsym(fixture.library, "fixture_scratch"));
    CHECK(fixture_scratch_ptr != nullptr);
    *fixture_scratch_ptr = nullptr;
    void *eph = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    CHECK(eph != nullptr);
    auto *eph_call = reinterpret_cast<int (*)()>(dlsym(eph, "fixture_call"));
    CHECK(eph_call != nullptr && eph_call() == 17);
    auto eph_img =
        yukiplt::find_image_containing(reinterpret_cast<void *>(eph_call));
    CHECK(eph_img);
    auto eph_imp = yukiplt::find_function_import(
        eph_img.value().image,
        {{"fixture_value"}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot});
    CHECK(eph_imp);
    yukizygisk::MapInfo eph_map{};
    const auto eph_addr = reinterpret_cast<uintptr_t>(eph_call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= eph_addr && eph_addr < entry.end)
        eph_map = entry;
    }
    CHECK(eph_map.inode != 0);
    auto **eph_got =
        reinterpret_cast<void **>(eph_imp.value().base.import.slot_address);
    void *const eph_got_before = __atomic_load_n(eph_got, __ATOMIC_ACQUIRE);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          fixture_scratch_ptr);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    CHECK(!api_plt_hook_commit() && eph_call() == 17 &&
          __atomic_load_n(eph_got, __ATOMIC_ACQUIRE) == eph_got_before &&
          *fixture_scratch_ptr != nullptr && fixture.call() == 42 &&
          g_zygisk_plt.size() == 1);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          *fixture_scratch_ptr, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17);
    auto **fixture_got = reinterpret_cast<void **>(aliased_slot.address);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          fixture_got);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), eph_got);
    api_plt_hook_register(eph_map.dev, eph_map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          fixture_got);
    CHECK(!api_plt_hook_commit() && g_zygisk_plt.empty() &&
          fixture.call() == 17 && eph_call() == 17 &&
          __atomic_load_n(eph_got, __ATOMIC_ACQUIRE) == eph_got_before);
    CHECK(dlclose(eph) == 0);
  }
  // 9) publish_bound_original must pick the resolved baseline independently of
  //    library enumeration order across mixed resolved/lazy chained conflicts.
  {
    void *const r_val = reinterpret_cast<void *>(uintptr_t{0x1000});
    void *const lazy1 = reinterpret_cast<void *>(uintptr_t{0x2000});
    void *const lazy2 = reinterpret_cast<void *>(uintptr_t{0x3000});
    void *const h1 = reinterpret_cast<void *>(other_replacement);
    void *const h2 = reinterpret_cast<void *>(replacement);
    void *const h3 = reinterpret_cast<void *>(third_replacement);
    struct Step {
      void *val;
      uint8_t rank;
      void *fb_val;
      uint8_t fb_rank;
    };
    const auto check_order = [&](const Step *steps, size_t count,
                                 bool expect_mid_lazy) {
      void *out = nullptr;
      const uintptr_t slot = yukizygisk::untag_plt_address(&out);
      yukizygisk::CheckedVector<BoundPltOriginal> bounds;
      CHECK(bounds.try_reserve(2));
      for (size_t i = 0; i < count; ++i) {
        BoundPltOriginal *cur = bounds.empty() ? nullptr : &bounds[0];
        publish_bound_original(&out, slot, cur, bounds, steps[i].val,
                               steps[i].rank, steps[i].fb_val,
                               steps[i].fb_rank);
        if (expect_mid_lazy && i == 1) {
          CHECK(bounds.size() == 1 && bounds[0].rank == kBoundRankConflictLazy);
        }
      }
      CHECK(bounds.size() == 1 && out == r_val &&
            bounds[0].rank == kBoundRankResolvedBaseline);
    };
    const Step order1[] = {
        {h1, kBoundRankChained, r_val, kBoundRankResolvedBaseline},
        {h2, kBoundRankChained, lazy1, kBoundRankLazyStub}};
    const Step order2[] = {
        {h2, kBoundRankChained, lazy1, kBoundRankLazyStub},
        {h1, kBoundRankChained, r_val, kBoundRankResolvedBaseline}};
    const Step order3[] = {
        {h1, kBoundRankChained, lazy1, kBoundRankLazyStub},
        {h2, kBoundRankChained, lazy2, kBoundRankLazyStub},
        {h3, kBoundRankChained, r_val, kBoundRankResolvedBaseline}};
    check_order(order1, 2, false);
    check_order(order2, 2, false);
    check_order(order3, 3, true);
  }
  // 10) extract_dlpi_counters must reject zero dlpi_adds even when full struct
  //     size is passed (Android API < 30).
  {
    dl_phdr_info zero_info{};
    uint64_t adds = 99;
    uint64_t subs = 99;
    CHECK(!yukizygisk::linker::extract_dlpi_counters(
              &zero_info, sizeof(zero_info), adds, subs) &&
          adds == 99 && subs == 99);
    dl_phdr_info valid_info{};
    valid_info.dlpi_adds = 7;
    valid_info.dlpi_subs = 2;
    CHECK(yukizygisk::linker::extract_dlpi_counters(
              &valid_info, sizeof(valid_info), adds, subs) &&
          adds == 7 && subs == 2);
  }
  // 11) When !write_direct alias-undo fails with a non-kIndeterminate error
  //     (kPermissionDenied on undo raise), recovery must remain armed and the
  //     retained binding must keep published/baseline_rank/chain intact so
  //     recover_module_plt() cleans it up without wedging fork_clean().
  {
    {
      ModuleCallbackScope callback(g_modules[0]);
      yukiconnector::stealth::Operation op;
      CHECK(op && yukiconnector::stealth::capture_maps().ok());
      auto staged_binding = yukizygisk::try_make_unique<ZygiskPltBinding>();
      CHECK(staged_binding);
      auto img_copy = yukizygisk::copy_plt_image(fixture.image());
      CHECK(img_copy && staged_binding->symbol.try_assign("fixture_value") &&
            staged_binding->chain.try_reserve(1) &&
            g_zygisk_plt.try_reserve_extra(1));
      staged_binding->image = std::move(img_copy.value());
      yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>> staged;
      CHECK(staged.try_push_back(std::move(staged_binding)));
      yukizygisk::CheckedVector<BoundPltOriginal> bounds;
      CHECK(bounds.try_push_back(
          BoundPltOriginal{aliased_slot.address, nullptr, 0, false}));
      auto req_img = yukizygisk::copy_plt_image(fixture.image());
      yukizygisk::CheckedString req_sym;
      CHECK(req_img && req_sym.try_assign("fixture_value"));
      ModulePltRequest req{std::move(req_img.value()),
                           {},
                           std::move(req_sym),
                           reinterpret_cast<void *>(other_replacement),
                           reinterpret_cast<void **>(aliased_slot.address),
                           {}};
      fail_write_skip = 1;
      fail_write_count = 2;
      bool recovery_triggered = false;
      CHECK(!apply_zygisk_plt_request(g_modules[0], req, staged, bounds,
                                      ~uint64_t{0}, recovery_triggered));
      CHECK(fail_write_skip == 0 && fail_write_count == 0 &&
            bounds[0].alias_rejected && recovery_triggered &&
            g_zygisk_plt.size() == 1 && g_zygisk_plt[0]->handle.valid() &&
            g_zygisk_plt[0]->recovery == 1 && g_zygisk_plt[0]->published &&
            g_zygisk_plt[0]->baseline_rank == kBoundRankResolvedBaseline &&
            g_zygisk_plt[0]->chain.size() == 1 &&
            !g_zygisk_plt[0]->chain[0].has_original_slot(aliased_slot.address));
    }
    CHECK(g_zygisk_plt.empty() && fixture.call() == 17);
    in_child([] {});
    g_cur = &g_modules[0];
    g_plt_callback_tid.store(gettid());
  }
  // 12) Zygisk v1-v3 pltHookRegister/pltHookExclude must evaluate POSIX ERE
  //     (supporting +, ?, |, (...)).
  {
    void *ere_orig = nullptr;
    api_plt_hook_register_byname(
        "^.+/(libplt_target|nonexistent)\\.so(\\.0)?$", "fixture_value",
        reinterpret_cast<void *>(other_replacement), &ere_orig);
    api_plt_hook_register_byname(
        ".+/(libplt_target|nonexistent)\\.so$", "fixture_second",
        reinterpret_cast<void *>(other_replacement), nullptr);
    api_plt_hook_exclude(".*(libplt_target|libother)\\.so$", "fixture_second");
    CHECK(api_plt_hook_commit() && ere_orig != nullptr &&
          fixture.call() == 42 && g_zygisk_plt.size() == 1 &&
          g_zygisk_plt[0]->symbol == "fixture_value");
    api_plt_hook_register_byname("^.+/(libplt_target|nonexistent)\\.so(\\.0)?$",
                                 "fixture_value", ere_orig, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
          g_zygisk_plt.empty());
  }
  // 13) A failed api_plt_hook_commit() while recovery is pending must clear
  //     plt_registration_failed, plt_pending, and plt_exclusions so recovery on
  //     callback exit does not poison the next callback.
  {
    void *indet_orig = nullptr;
    {
      ModuleCallbackScope callback(g_modules[0]);
      api_plt_hook_register(
          fixture.map.dev, fixture.map.inode, "fixture_second",
          reinterpret_cast<void *>(other_replacement), &indet_orig);
      fail_restore = true;
      CHECK(!api_plt_hook_commit());
      CHECK(yukiconnector::stealth::recovery_pending());
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            nullptr);
      api_plt_hook_exclude("libplt_target\\.so$", "fixture_value");
      CHECK(g_modules[0].plt_registration_failed &&
            !g_modules[0].plt_exclusions.empty());
      CHECK(!api_plt_hook_commit());
      CHECK(!g_modules[0].plt_registration_failed &&
            g_modules[0].plt_pending.empty() &&
            g_modules[0].plt_exclusions.empty());
    }
    CHECK(!yukiconnector::stealth::recovery_pending() && g_zygisk_plt.empty());
    void *next_orig = nullptr;
    {
      ModuleCallbackScope callback(g_modules[0]);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            reinterpret_cast<void *>(other_replacement),
                            &next_orig);
      CHECK(api_plt_hook_commit() && next_orig != nullptr &&
            fixture.call() == 42 && g_zygisk_plt.size() == 1);
      api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                            next_orig, nullptr);
      CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
            g_zygisk_plt.empty());
    }
    g_cur = &g_modules[0];
    g_plt_callback_tid.store(gettid());
  }
  // 14) Empty path_regex must fail consistently; broad regex / idempotent v4
  //     unhook with old_func == nullptr must tolerate kReplacementIsCurrent;
  //     and unhooking/chaining one DSO must reject overwriting an old_func slot
  //     recorded by another live binding's chain.
  {
    api_plt_hook_register_byname("", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 nullptr);
    CHECK(g_modules[0].plt_registration_failed && !api_plt_hook_commit());

    PltFixture peer(argv[2]);
    void *shared_orig = nullptr;
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 &shared_orig);
    api_plt_hook_exclude(".*ephemeral\\.so$", "fixture_value");
    CHECK(api_plt_hook_commit() && shared_orig != nullptr &&
          fixture.call() == 42 && peer.call() == 17 &&
          g_zygisk_plt.size() == 1);
    // Broad regex unhook matches both hooked fixture and unhooked peer
    // (kReplacementIsCurrent on peer must succeed when old_func == nullptr).
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 shared_orig, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 && peer.call() == 17 &&
          g_zygisk_plt.empty());
    // Idempotent v4 double-unhook with old_func == nullptr also succeeds.
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          shared_orig, nullptr);
    CHECK(api_plt_hook_commit() && g_zygisk_plt.empty());

    // Cross-binding shared old_func protection: hook both DSOs sharing
    // &shared_orig, then reject unhooking or chaining one using &shared_orig.
    shared_orig = nullptr;
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 &shared_orig);
    CHECK(api_plt_hook_commit() && shared_orig != nullptr &&
          fixture.call() == 42 && peer.call() == 42 &&
          g_zygisk_plt.size() == 2);
    void *const saved_baseline = shared_orig;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          saved_baseline, &shared_orig);
    CHECK(!api_plt_hook_commit() && shared_orig == saved_baseline &&
          fixture.call() == 42 && peer.call() == 42 &&
          g_zygisk_plt.size() == 2);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement), &shared_orig);
    CHECK(!api_plt_hook_commit() && shared_orig == saved_baseline &&
          fixture.call() == 42 && peer.call() == 42 &&
          g_zygisk_plt.size() == 2);
    // Idempotent multi-library re-call with &shared_orig remains allowed.
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 reinterpret_cast<void *>(other_replacement),
                                 &shared_orig);
    CHECK(api_plt_hook_commit() && shared_orig == saved_baseline &&
          fixture.call() == 42 && peer.call() == 42);
    // Cleanly unhook both with old_func == nullptr.
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 saved_baseline, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 && peer.call() == 17 &&
          g_zygisk_plt.empty());

    // 15) Order-independent partial-overlap & heterogeneously-chained multi-DSO
    //     batches sharing a fresh old_func must succeed in either order and
    //     remain idempotently re-callable; cross-symbol or fresh-into-chained
    //     reuse of an existing binding's old_func must be rejected at preflight
    //     without mutating targets.
    void *orig_a = nullptr;
    void *orig_b = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    CHECK(api_plt_hook_commit() && orig_a != nullptr && fixture.call() == 42 &&
          peer.call() == 17 && g_zygisk_plt.size() == 1);
    // Reverse order: unhooked peer BEFORE hooked fixture sharing fresh &orig_b.
    *original.output_address() = nullptr;
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    CHECK(api_plt_hook_commit() && g_zygisk_plt.size() == 2 &&
          original.load() == reinterpret_cast<int (*)()>(orig_a) &&
          fixture.call() == 117 && peer.call() == 117);
    // Subsequent idempotent multi-DSO re-call with the same shared slot passes.
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    CHECK(api_plt_hook_commit() &&
          original.load() == reinterpret_cast<int (*)()>(orig_a) &&
          fixture.call() == 117 && peer.call() == 117);
    // Cross-symbol fresh hook reusing active fixture_value's &orig_a is
    // rejected.
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_second",
                          reinterpret_cast<void *>(third_replacement), &orig_a);
    CHECK(!api_plt_hook_commit() &&
          orig_a == reinterpret_cast<void *>(original.load()) &&
          g_zygisk_plt.size() == 2);
    // Cleanly unhook both, then test heterogeneously-chained multi-DSO batch.
    api_plt_hook_register_byname(".*libplt_target.*\\.so$", "fixture_value",
                                 orig_a, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 && peer.call() == 17 &&
          g_zygisk_plt.empty());

    orig_a = nullptr;
    orig_b = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    CHECK(api_plt_hook_commit() && orig_a != nullptr && fixture.call() == 42);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(third_replacement), &orig_b);
    CHECK(api_plt_hook_commit() && orig_b == orig_a && peer.call() == 77);
    // Chain both heterogeneously-hooked DSOs sharing fresh original slot.
    *original.output_address() = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(replacement),
                          original.output_address());
    CHECK(api_plt_hook_commit() &&
          original.load() == reinterpret_cast<int (*)()>(orig_a) &&
          fixture.call() == 117 && peer.call() == 117);
    // Same-batch fresh + idempotent re-call reusing another binding's chained
    // slot must be rejected at preflight without mutating targets.
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          orig_a, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
          g_zygisk_plt.size() == 1);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), nullptr);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement),
                          original.output_address());
    CHECK(!api_plt_hook_commit() && fixture.call() == 17 &&
          g_zygisk_plt.size() == 1);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value", orig_a,
                          nullptr);
    CHECK(api_plt_hook_commit() && peer.call() == 17 && g_zygisk_plt.empty());

    // Duplicate same-DSO registration sharing a pre-existing live binding's
    // baseline slot must pass preflight, and an idempotent re-call on the
    // pre-existing binding in the same batch must not mask require_original
    // checks for a fresh sibling DSO whose baseline disagrees.
    orig_a = nullptr;
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    CHECK(api_plt_hook_commit() && orig_a != nullptr && fixture.call() == 42 &&
          peer.call() == 17 && g_zygisk_plt.size() == 1);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    CHECK(api_plt_hook_commit() && fixture.call() == 42 && peer.call() == 42 &&
          g_zygisk_plt.size() == 2);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value", orig_a,
                          nullptr);
    CHECK(api_plt_hook_commit() && peer.call() == 17 &&
          g_zygisk_plt.size() == 1);
    const auto peer_imp = yukiplt::find_function_import(
        peer.image().image,
        {{"fixture_value"}, yukiplt::kSourceJmprel, yukiplt::kTypeJumpSlot});
    CHECK(peer_imp);
    const uintptr_t peer_slot = peer_imp.value().base.import.slot_address;
    write_fixture_slot(peer_slot, reinterpret_cast<void *>(third_replacement));
    CHECK(peer.call() == 77);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    api_plt_hook_register(peer.map.dev, peer.map.inode, "fixture_value",
                          reinterpret_cast<void *>(other_replacement), &orig_a);
    CHECK(!api_plt_hook_commit() && fixture.call() == 42 && peer.call() == 77 &&
          g_zygisk_plt.size() == 1);
    write_fixture_slot(peer_slot, orig_a);
    CHECK(peer.call() == 17);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_value",
                          orig_a, nullptr);
    CHECK(api_plt_hook_commit() && fixture.call() == 17 &&
          g_zygisk_plt.empty());
  }
  void *oom_original = nullptr;
  api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_second",
                        reinterpret_cast<void *>(other_replacement),
                        &oom_original);
  fail_allocation = true;
  CHECK(!api_plt_hook_commit() && !fail_allocation && oom_original == nullptr);
  CHECK(g_zygisk_plt.empty() && fixture.call() == 17);
  void *failed_original = nullptr;
  {
    ModuleCallbackScope callback(g_modules[0]);
    api_plt_hook_register(fixture.map.dev, fixture.map.inode, "fixture_second",
                          reinterpret_cast<void *>(other_replacement),
                          &failed_original);
    fail_restore = true;
    CHECK(!api_plt_hook_commit());
    CHECK(g_zygisk_plt.size() == 1 && g_zygisk_plt.back()->handle.valid());
  }
  CHECK(failed_original != nullptr && g_zygisk_plt.empty());
  CHECK(g_cur == nullptr && g_plt_callback_tid.load() == 0);
  g_plt_callback_tid.store(0);
  g_cur = nullptr;
  CHECK(!api_plt_hook_commit());
  check_fork_boundaries(fixture, request);
  {
    yukiconnector::stealth::Operation operation;
    CHECK(operation && yukizygisk::connector::shutdown_stealth());
    CHECK(!yukilinker::core::private_tsd_used());
  }
  puts("PASS: module ownership, failure isolation, cached child restoration, "
       "multithreaded fork and dispatcher retirement");
  return 0;
}
