from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile


def run(*args):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode != 0:
        sys.stderr.write(f'FAILED command: {" ".join(map(str, args))}\n{result.stdout}\n')
        raise subprocess.CalledProcessError(result.returncode, args, output=result.stdout)
    return result.stdout


if os.geteuid() != 0:
    raise SystemExit('Run these filesystem tests as root in a disposable Linux container.')

root = Path(__file__).resolve().parents[3]
compiler = os.environ.get('CXX', 'g++')
flags = ['-std=c++17', '-O1', '-g', '-fsanitize=address,undefined',
         '-fno-omit-frame-pointer', '-I' + str(root), '-I' + str(root / 'kernel')]
daemon = (root / 'userspace/zygisk/daemon/zygiskd.cpp').read_text()
begin = daemon.index('bool nl_receive_one(int fd) {')
end = daemon.index('uint64_t resolve_linker_sym(', begin)
netlink = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <vector>
#include "uapi/yukizygisk.h"

struct Packet { std::vector<char> data; uint32_t sender = 0; int error = 0; };
static std::deque<Packet> packets;
static uint32_t g_event_generation = 123;
static constexpr uint8_t kRuntimeAbi = 2;
static std::vector<uint32_t> generations;
static std::vector<uint32_t> cleared_ns_generations;
static void clear_clean_mount_ns(uint32_t generation) {
    cleared_ns_generations.push_back(generation);
}
static ssize_t fake_recvfrom(int, void *buffer, size_t capacity, int flags,
                             sockaddr *address, socklen_t *length) {
    assert((flags & MSG_DONTWAIT) != 0);
    if (packets.empty()) { errno = EAGAIN; return -1; }
    const auto packet = packets.front();
    packets.pop_front();
    if (packet.error) { errno = packet.error; return -1; }
    assert(packet.data.size() <= capacity && *length >= sizeof(sockaddr_nl));
    auto *sender = reinterpret_cast<sockaddr_nl *>(address);
    sender->nl_family = AF_NETLINK;
    sender->nl_pid = packet.sender;
    *length = sizeof(*sender);
    memcpy(buffer, packet.data.data(), packet.data.size());
    return static_cast<ssize_t>(packet.data.size());
}
static void enqueue(uint32_t type, uint32_t generation, uint32_t sender = 0,
                    uint8_t abi = kRuntimeAbi) {
    Packet packet;
    packet.sender = sender;
    packet.data.resize(NLMSG_SPACE(sizeof(yz_zygote_exit_event)));
    nlmsghdr header{};
    header.nlmsg_type = YZ_NL_MSG_EVENT;
    header.nlmsg_seq = g_event_generation;
    header.nlmsg_len = NLMSG_LENGTH(sizeof(yz_zygote_exit_event));
    yz_zygote_exit_event event{};
    event.event.type = type;
    event.generation = generation;
    event.abi = abi;
    memcpy(packet.data.data(), &header, sizeof(header));
    memcpy(packet.data.data() + NLMSG_HDRLEN, &event, sizeof(event));
    packets.push_back(packet);
}
static void enqueue_target_exit(uint32_t generation, uint8_t kind,
                                uint8_t abi = kRuntimeAbi) {
    Packet packet;
    packet.sender = 0;
    packet.data.resize(NLMSG_SPACE(sizeof(yz_target_exit_event)));
    nlmsghdr header{};
    header.nlmsg_type = YZ_NL_MSG_EVENT;
    header.nlmsg_seq = g_event_generation;
    header.nlmsg_len = NLMSG_LENGTH(sizeof(yz_target_exit_event));
    yz_target_exit_event event{};
    event.event.type = YZ_EV_TARGET_EXIT;
    event.generation = generation;
    event.abi = abi;
    event.kind = kind;
    memcpy(packet.data.data(), &header, sizeof(header));
    memcpy(packet.data.data() + NLMSG_HDRLEN, &event, sizeof(event));
    packets.push_back(packet);
}
struct Monitor {
    void on_exit(const yz_zygote_exit_event &event) { generations.push_back(event.generation); }
} g_crash_monitor;
struct History { bool enabled() const { return false; } } g_exit_history;
static std::vector<yz_target_exit_event> g_legacy_native_exits;
static void flush_legacy_native_exits() { g_legacy_native_exits.clear(); }
static void read_yzconfig() {}
static bool rescan_modules_for_reload() { return true; }
namespace yzpolicy {
static bool refresh(bool) { return true; }
static void handle_refresh_request(uint32_t) {}
}
#define DLOGI(...) ((void)0)
#define recvfrom fake_recvfrom
''' + daemon[begin:end] + r'''
int main() {
    enqueue(YZ_EV_SPECIALIZE, 0);
    enqueue(YZ_EV_ZYGOTE_EXIT, 99, 1234);
    enqueue(YZ_EV_ZYGOTE_EXIT, 6);
    reinterpret_cast<nlmsghdr *>(packets.back().data.data())->nlmsg_seq = 0;
    enqueue(YZ_EV_ZYGOTE_EXIT, 7, 0, kRuntimeAbi);
    packets.push_back({{}, 0, EINTR});
    enqueue(YZ_EV_ZYGOTE_EXIT, 8, 0, 1);
    enqueue_target_exit(11, YZ_RUNTIME_KIND_ZYGOTE, kRuntimeAbi);
    enqueue_target_exit(12, YZ_RUNTIME_KIND_ZYGOTE, 1);
    enqueue_target_exit(13, YZ_RUNTIME_KIND_NATIVE, kRuntimeAbi);
    nl_drain(1);
    assert(packets.empty());
    assert((generations == std::vector<uint32_t>{7, 8}));
    assert((cleared_ns_generations == std::vector<uint32_t>{7, 11}));
    nl_drain(1);
    std::cout << "PASS: kernel event backlog, sender validation and interrupted receive\n";
}
'''
with tempfile.TemporaryDirectory(prefix='yz-host-tests-') as temporary:
    build = Path(temporary)
    workers = min(8, os.cpu_count() or 4)
    endpoint = root / 'userspace/zygisk/endpoint.cpp'
    crash_monitor_obj = build / 'crash_monitor.o'
    catalog_obj = build / 'catalog.o'
    endpoint_obj = build / 'endpoint.o'

    with ThreadPoolExecutor(max_workers=3) as precompile_pool:
        pre_futures = [
            precompile_pool.submit(
                run, compiler, *flags, '-pthread', '-c',
                str(root / 'userspace/zygisk/daemon/crash_monitor.cpp'),
                '-o', str(crash_monitor_obj)),
            precompile_pool.submit(
                run, compiler, *flags, '-pthread', '-c',
                str(root / 'userspace/zygisk/daemon/catalog.cpp'),
                '-o', str(catalog_obj)),
            precompile_pool.submit(
                run, compiler, *flags, '-pthread', '-c',
                str(endpoint), '-o', str(endpoint_obj)),
        ]
        for fut in pre_futures:
            fut.result()

    tasks = []

    def add_task(name, fn):
        tasks.append((name, fn))

    def task_fixed_policy_status():
        status = build / 'fixed-policy-status'
        out = run(compiler, *flags, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                  '-include', 'linux/types.h', '-I' + str(root / 'userspace/ksud/src'),
                  str(root / 'userspace/zygisk/tests/fixed_policy_status_test.cpp'), '-o', str(status))
        report = subprocess.check_output([status], text=True)
        assert 'error -13' in report and 'source=domain target=test_daemon class=fd missing_av=0x4' in report
        denied = subprocess.check_output([status, 'denied'], text=True)
        assert 'Fixed SELinux policy denied access' in denied
        assert 'source=netd target=yukizygisk_file class=file missing_av=0x44412' in denied
        assert 'Fixed SELinux policy' not in subprocess.check_output([status, 'legacy'], text=True)
        assert 'Native modules: disabled' in subprocess.check_output([status, 'native-disabled'], text=True)
        return out

    add_task('fixed_policy_status', task_fixed_policy_status)

    def task_crash_protection():
        replay = build / 'crash_protection_test'
        out = run(compiler, *flags, str(root / 'userspace/zygisk/tests/crash_protection_test.cpp'),
                  str(crash_monitor_obj),
                  '-Wl,--wrap=flock', '-Wl,--wrap=fsync', '-Wl,--wrap=unlinkat', '-o', str(replay))
        out += run(str(replay))
        fixture = os.environ.get('YZ_TOMBSTONE_FIXTURE')
        if fixture:
            out += run(str(replay), fixture)
        return out

    add_task('crash_protection_test', task_crash_protection)

    def task_catalog():
        catalog_binary = build / 'catalog_test'
        out = run(compiler, *flags,
                  str(root / 'userspace/zygisk/tests/catalog_test.cpp'),
                  str(catalog_obj), str(crash_monitor_obj),
                  '-o', str(catalog_binary))
        return out + run(str(catalog_binary))

    add_task('catalog_test', task_catalog)

    source = build / 'netlink_test.cpp'
    source.write_text(netlink)

    def task_netlink():
        binary = build / 'netlink_test'
        return run(compiler, *flags, str(source), '-o', str(binary)) + run(str(binary))

    add_task('netlink_test', task_netlink)

    payload_assets = os.environ.get('YZ_PAYLOAD_ASSETS')
    if payload_assets:
        def task_payload_migration():
            migration = build / 'payload_migration_test'
            out = run(compiler, *flags, '-include', 'linux/types.h',
                      str(root / 'userspace/zygisk/tests/payload_migration_test.cpp'),
                      str(root / 'userspace/ksud/src/core/assets.cpp'),
                      str(root / 'userspace/ksud/src/yukizygisk_snapshot.cpp'),
                      '-o', str(migration))
            return out + run(str(migration), payload_assets)

        add_task('payload_migration_test', task_payload_migration)

    def task_endpoint():
        binary = build / 'endpoint_test'
        out = run(compiler, *flags, '-pthread',
                  str(root / 'userspace/zygisk/tests/endpoint_test.cpp'), str(endpoint_obj),
                  '-Wl,--wrap=connect', '-o', str(binary))
        return out + run(str(binary))

    add_task('endpoint_test', task_endpoint)

    load_config = root / 'userspace/zygisk/tests/load_config_test.cpp'
    if load_config.is_file():
        def task_load_config():
            binary = build / 'load_config_test'
            out = run(compiler, *flags, '-pthread', str(load_config), str(endpoint_obj), '-o', str(binary))
            return out + run(str(binary))

        add_task('load_config_test', task_load_config)

    batch_cache = root / 'userspace/zygisk/tests/batch_cache_test.cpp'
    if batch_cache.is_file():
        types_begin = daemon.index('struct CachedModuleImage {')
        types_end = daemon.index('using NativeModule =', types_begin)
        cache_begin = daemon.index('int stage_file_to_memfd(')
        cache_end = daemon.index('/* Receive one fd via SCM_RIGHTS. */', cache_begin)
        (build / 'daemon_cache_slice.inc').write_text(
            daemon[types_begin:types_end] + '\n' + daemon[cache_begin:cache_end])

        def task_batch_cache():
            binary = build / 'batch_cache_test'
            out = run(compiler, *flags, '-pthread', '-I' + str(build), str(batch_cache),
                      str(catalog_obj), str(crash_monitor_obj),
                      '-o', str(binary))
            return out + run(str(binary))

        add_task('batch_cache_test', task_batch_cache)

    daemon_src = (root / 'userspace/zygisk/daemon/zygiskd.cpp').read_text()
    slot_start = daemon_src.index('ReportedZygoteGeneration &ensure_reported_zygote_slot(')
    note_start = daemon_src.index('void note_reported_zygote_module(', slot_start)
    note_fn = daemon_src[slot_start:daemon_src.index('\n}', note_start) + 2]
    (build / 'note_reported.inc').write_text(note_fn)
    core_src = (root / 'userspace/zygisk/core/src/core.cpp').read_text()
    record_start = core_src.index('void record_module_outcome(')
    (build / 'record_outcome.inc').write_text(
        core_src[record_start:core_src.index('\n}', record_start) + 2])

    child_fast_path_test = build / 'child_fast_path_test.cpp'
    child_fast_path_test.write_text(r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "uapi/yukizygisk.h"
#include "userspace/zygisk/core/src/checked_storage.hpp"
#include "userspace/zygisk/core/src/log.hpp"
#include "userspace/zygisk/daemon/zygiskd.hpp"
#include "userspace/zygisk/endpoint.hpp"

static int g_log_connect_attempts = 0;
namespace yukizygisk::endpoint {
int connect(Deadline, bool) {
  ++g_log_connect_attempts;
  errno = ECONNREFUSED;
  return -1;
}
} // namespace yukizygisk::endpoint

struct FakeCatalog {
  bool is_frozen = true;
  bool frozen() const { return is_frozen; }
};
struct FakeModule {
  std::string name;
};
struct ReportedZygoteGeneration {
  uint32_t generation = 0;
  uint64_t success_mask_low64 = 0;
  uint64_t last_seq = 0;
};
static FakeCatalog g_catalog;
static uint64_t g_fake_cookie = 0xabcULL;
static uint64_t current_catalog_cookie() { return g_fake_cookie; }
static std::vector<FakeModule> g_modules{{"m0"}, {"m1"}, {"m2"}};
static std::array<ReportedZygoteGeneration, YZ_ZYGOTE_VARIANT_MAX>
    g_reported_zygote_slots{};
static uint64_t g_reported_zygote_seq = 0;
static uint64_t g_reported_catalog_cookie = 0;
#include "note_reported.inc"

using Outcomes = yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome>;
static Outcomes g_pending_module_outcomes;
static uint32_t g_monitor_zygote_generation = 9;
static unsigned fallback_count = 0;
static bool fail_next_allocation = false;

extern "C" void *__real_malloc(std::size_t) noexcept;
extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  if (fail_next_allocation) {
    fail_next_allocation = false;
    return nullptr;
  }
  return __real_malloc(size);
}

static void zd_report_zygote_module(const char *module_id, uint8_t state) {
  assert(std::string_view(module_id) == "m2");
  assert(state == YZ_RUNTIME_STATE_INJECTED);
  ++fallback_count;
}
#include "record_outcome.inc"

static bool should_skip_finish_batch(
    const Outcomes &outcomes, bool restore,
    uint32_t gen, uint64_t cookie, const yz_child_snapshot &snap) {
  if (restore || gen == 0 || cookie == 0)
    return false;
  if ((snap.flags & YZ_SNAP_F_VALID) == 0 || snap.catalog_cookie != cookie)
    return false;
  uint64_t reported_mask = 0;
  bool matched = false;
  for (size_t i = 0; i < YZ_ZYGOTE_VARIANT_MAX; ++i) {
    if (snap.reported_zygote_generations[i] == gen) {
      reported_mask = snap.reported_success_masks_low64[i];
      matched = true;
      break;
    }
  }
  if (!matched)
    return false;
  return std::all_of(
      outcomes.begin(), outcomes.end(),
      [reported_mask](const zygiskd::ZygoteModuleOutcome &item) {
        return item.state == YZ_RUNTIME_STATE_INJECTED && item.id < 64 &&
               ((reported_mask >> item.id) & 1ULL) != 0;
      });
}

int main() {
  errno = EINVAL;
  yz_log_set_child_mode(false, false);
  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Info), "parent info %d", 1);
  assert(g_log_connect_attempts == 1);
  assert(errno == EINVAL);

  yz_log_set_child_mode(true, false);
  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Debug), "child dbg %d", 2);
  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Info), "child info %d", 3);
  assert(g_log_connect_attempts == 1);
  assert(errno == EINVAL);

  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Warning), "child warn %d", 4);
  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Error), "child err %d", 5);
  assert(g_log_connect_attempts == 3);

  yz_log_set_child_mode(true, true);
  yz_log(static_cast<uint8_t>(zygiskd::LogLevel::Info), "child debug on %d", 6);
  assert(g_log_connect_attempts == 4);

  yz_child_snapshot snap{};
  snap.flags = YZ_SNAP_F_VALID;
  snap.catalog_cookie = 0xabcULL;
  snap.reported_zygote_generations[0] = 9;
  snap.reported_success_masks_low64[0] = (1ULL << 0) | (1ULL << 2);
  snap.reported_zygote_generations[1] = 25;
  snap.reported_success_masks_low64[1] = (1ULL << 0) | (1ULL << 1) | (1ULL << 2);
  assert(g_pending_module_outcomes.try_reserve(1));
  record_module_outcome(0, "m0", YZ_RUNTIME_STATE_INJECTED);
  assert(g_pending_module_outcomes.size() == 1 && fallback_count == 0);
  fail_next_allocation = true;
  record_module_outcome(2, "m2", YZ_RUNTIME_STATE_INJECTED);
  assert(!fail_next_allocation && fallback_count == 1);
  assert(g_pending_module_outcomes.size() == 1);
  assert(g_pending_module_outcomes[0].id == 0);
  assert(std::string_view(g_pending_module_outcomes[0].module_id) == "m0");
  record_module_outcome(2, "m2", YZ_RUNTIME_STATE_INJECTED);
  Outcomes outcomes;
  outcomes.swap(g_pending_module_outcomes);
  assert(g_pending_module_outcomes.empty() && fallback_count == 1);
  assert(outcomes.size() == 2 && outcomes[1].id == 2);
  assert(std::string_view(outcomes[1].module_id) == "m2");
  assert(should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));
  assert(!should_skip_finish_batch(outcomes, true, 9, 0xabcULL, snap));
  assert(!should_skip_finish_batch(outcomes, false, 8, 0xabcULL, snap));
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xdefULL, snap));
  outcomes[1].state = YZ_RUNTIME_STATE_FAILED;
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));
  outcomes[1].state = YZ_RUNTIME_STATE_SAFEMODE;
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));
  outcomes[1] = {1, YZ_RUNTIME_STATE_INJECTED, {}, "m1"};
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));
  assert(should_skip_finish_batch(outcomes, false, 25, 0xabcULL, snap));
  outcomes[1] = {64, YZ_RUNTIME_STATE_INJECTED, {}, "m64"};
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));

  // Concurrent multi-generation tracking (e.g. 16K zygote + 4K P3S zygote_4k).
  g_reported_zygote_slots = {};
  g_reported_zygote_seq = 0;
  g_reported_catalog_cookie = 0xabcULL;
  note_reported_zygote_module(17, "m0", YZ_RUNTIME_STATE_INJECTED);
  note_reported_zygote_module(17, "m2", YZ_RUNTIME_STATE_INJECTED);
  note_reported_zygote_module(18, "m1", YZ_RUNTIME_STATE_INJECTED);
  assert(g_reported_zygote_slots[0].generation == 17);
  assert(g_reported_zygote_slots[0].success_mask_low64 ==
         ((1ULL << 0) | (1ULL << 2)));
  assert(g_reported_zygote_slots[1].generation == 18);
  assert(g_reported_zygote_slots[1].success_mask_low64 == (1ULL << 1));
  assert(evict_reported_zygote_generation(18));
  assert(g_reported_zygote_slots[0].generation == 17);
  assert(g_reported_zygote_slots[0].success_mask_low64 ==
         ((1ULL << 0) | (1ULL << 2)));
  assert(g_reported_zygote_slots[1].generation == 0);
  assert(g_reported_zygote_slots[1].success_mask_low64 == 0);

  puts("PASS: child log suppression and batch dedup fast path");
  return 0;
}
''')
    def task_child_fast_path():
        child_fast_path_bin = build / 'child_fast_path_test'
        out = run(compiler, *flags, '-I' + str(build),
                  '-I' + str(root / 'userspace/zygisk/core/src'),
                  '-DYUKIZYGISK_RUNTIME_LOG=1', '-DYUKIZYGISK_LOG_SOURCE=1',
                  '-fno-builtin-malloc', '-Wl,--wrap=malloc',
                  str(child_fast_path_test),
                  str(root / 'userspace/zygisk/core/src/runtime_log.cpp'),
                  '-o', str(child_fast_path_bin))
        return out + run(str(child_fast_path_bin))

    add_task('child_fast_path_test', task_child_fast_path)

    linker_src = (root / 'userspace/zygisk/core/src/linker_runtime.cpp').read_text()
    assert 'pthread_key_create' not in linker_src and 'pthread_key_delete' not in linker_src
    err_begin = linker_src.index('struct ErrorState {')
    err_end = linker_src.index('\n// The wrappers and the explicit Bionic caller anchor', err_begin)
    hook_src = (root / 'userspace/zygisk/core/src/hook.cpp').read_text()
    drop_begin = hook_src.index('void yz_mark_runtime_header_touched() noexcept')
    drop_end = hook_src.index('\n/* Install the early strdup and fork hooks. */', drop_begin)
    (build / 'p1_linker_error_slice.inc').write_text(linker_src[err_begin:err_end])
    (build / 'p1_runtime_drop_slice.inc').write_text(hook_src[drop_begin:drop_end])

    p1_test = build / 'p1_runtime_hygiene_test.cpp'
    p1_test.write_text(r'''
#include <atomic>
#include <cassert>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <link.h>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

static std::atomic<bool> g_watch_keys{false};
static std::atomic<int> g_host_key_create_calls{0};
static std::atomic<int> g_host_key_delete_calls{0};
extern "C" int __real_pthread_key_create(pthread_key_t *, void (*)(void *));
extern "C" int __real_pthread_key_delete(pthread_key_t);
extern "C" int __wrap_pthread_key_create(pthread_key_t *key,
                                         void (*destroy)(void *)) {
  if (g_watch_keys.load(std::memory_order_acquire))
    g_host_key_create_calls.fetch_add(1, std::memory_order_acq_rel);
  return __real_pthread_key_create(key, destroy);
}
extern "C" int __wrap_pthread_key_delete(pthread_key_t key) {
  if (g_watch_keys.load(std::memory_order_acquire))
    g_host_key_delete_calls.fetch_add(1, std::memory_order_acq_rel);
  return __real_pthread_key_delete(key);
}

static uintptr_t g_spy_addr = 0;
static size_t g_spy_size = 0;
static std::atomic<int> g_spy_madvise_drops{0};
extern "C" int __real_madvise(void *addr, size_t len, int advice);
extern "C" int __wrap_madvise(void *addr, size_t len, int advice) {
  if (g_spy_addr != 0 &&
      reinterpret_cast<uintptr_t>(addr) == g_spy_addr &&
      len == g_spy_size && advice == MADV_DONTNEED) {
    g_spy_madvise_drops.fetch_add(1, std::memory_order_acq_rel);
    return 0;
  }
  return __real_madvise(addr, len, advice);
}

namespace {
#include "p1_linker_error_slice.inc"

void test_init_error_table() {
  assert(pthread_mutex_lock(&error_mutex) == 0);
  for (auto &slot : error_slots)
    slot = {};
  error_clock = 0;
  error_table_ready = true;
  pthread_mutex_unlock(&error_mutex);
}

void test_shutdown_error_table() {
  assert(pthread_mutex_lock(&error_mutex) == 0);
  for (auto &slot : error_slots)
    slot = {};
  error_clock = 0;
  error_table_ready = false;
  pthread_mutex_unlock(&error_mutex);
}

void test_after_fork_child_local() {
  error_mutex = PTHREAD_MUTEX_INITIALIZER;
  for (auto &slot : error_slots)
    slot = {};
  error_clock = 0;
}

struct RuntimeHeaderRange {
  uintptr_t start = 0;
  size_t size = 0;
};
int find_runtime_header(dl_phdr_info *, size_t, void *) { return 0; }
extern "C" int yukilinker_c_core_system_iterate_phdr(
    int (*)(dl_phdr_info *, size_t, void *), void *data) {
  auto *range = static_cast<RuntimeHeaderRange *>(data);
  range->start = g_spy_addr;
  range->size = g_spy_size;
  return 1;
}
std::atomic<bool> g_child_runtime_header_touched{false};
} // namespace

#include "p1_runtime_drop_slice.inc"

int main() {
  g_watch_keys.store(true, std::memory_order_release);
  test_init_error_table();

  // 1. Read-only lookup does not allocate a slot until save_error/ScopedErrorSlot.
  assert(thread_error(false) == nullptr);
  save_error("main failure");
  ErrorState *main_err = thread_error(false);
  assert(main_err != nullptr && main_err->pending &&
         strcmp(main_err->message, "main failure") == 0);
  main_err->pending = false;

  // 2. Concurrent thread isolation & dead-thread reclaim (> kErrorSlotCount).
  for (int wave = 0; wave < 45; ++wave) {
    std::thread worker([wave]() {
      ScopedErrorSlot scoped;
      assert(scoped.state() != nullptr);
      scoped.state()->premap_resident_only = true;
      char buf[64];
      snprintf(buf, sizeof(buf), "worker-%d", wave);
      save_error(buf);
      ErrorState *mine = thread_error(false);
      assert(mine == scoped.state() && mine->pending &&
             mine->premap_resident_only && strcmp(mine->message, buf) == 0);
      mine->premap_resident_only = false;
      mine->pending = false;
    });
    worker.join();
  }
  // Allow kernel task exit RCU cleanup; verify exited-thread slots reclaim and
  // filling all 32 slots with pinned threads prevents eviction.
  test_shutdown_error_table();
  test_init_error_table();
  {
    std::mutex mu;
    std::condition_variable cv;
    size_t ready = 0;
    bool release = false;
    std::vector<std::thread> pinned_threads;
    pinned_threads.reserve(kErrorSlotCount);
    for (size_t i = 0; i < kErrorSlotCount; ++i) {
      pinned_threads.emplace_back([&]() {
        ScopedErrorSlot scoped;
        assert(scoped.state() != nullptr);
        {
          std::unique_lock<std::mutex> lock(mu);
          ++ready;
          cv.notify_all();
          cv.wait(lock, [&]() { return release; });
        }
      });
    }
    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait(lock, [&]() { return ready == kErrorSlotCount; });
    }
    // 33rd concurrent thread must NOT evict any pinned slot.
    std::thread extra([&]() {
      ScopedErrorSlot rejected;
      assert(rejected.state() == nullptr);
    });
    extra.join();
    {
      std::lock_guard<std::mutex> lock(mu);
      release = true;
      cv.notify_all();
    }
    for (auto &t : pinned_threads)
      t.join();
  }
  // After all 32 exited, live main thread can allocate via exited/LRU reuse.
  for (int i = 0; i < 40; ++i) {
    std::thread reuse([i]() {
      ScopedErrorSlot scoped;
      assert(scoped.state() != nullptr);
      char msg[32];
      snprintf(msg, sizeof(msg), "reused-%d", i);
      save_error(msg);
      assert(strcmp(thread_error(false)->message, msg) == 0);
    });
    reuse.join();
  }

  // 3. Post-fork child resets error_mutex & parent slots cleanly.
  save_error("parent-before-fork");
  {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      test_after_fork_child_local();
      assert(thread_error(false) == nullptr);
      save_error("child-only");
      assert(strcmp(thread_error(false)->message, "child-only") == 0);
      _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  test_shutdown_error_table();
  assert(g_host_key_create_calls.load(std::memory_order_acquire) == 0);
  assert(g_host_key_delete_calls.load(std::memory_order_acquire) == 0);

  // 4. P1b: yz_drop_runtime_header_pages gated on demand + cleared on fork.
  g_spy_addr = 0x7000000000ULL;
  g_spy_size = 0x10000;
  g_child_runtime_header_touched.store(false, std::memory_order_release);
  yz_drop_runtime_header_pages();
  assert(g_spy_madvise_drops.load(std::memory_order_acquire) == 0);

  yz_mark_runtime_header_touched();
  yz_drop_runtime_header_pages();
  assert(g_spy_madvise_drops.load(std::memory_order_acquire) == 1);
  yz_drop_runtime_header_pages();
  assert(g_spy_madvise_drops.load(std::memory_order_acquire) == 1);

  yz_mark_runtime_header_touched();
  {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      g_spy_madvise_drops.store(0, std::memory_order_release);
      // Matches hook.cpp child fork reset before child dispatch.
      g_child_runtime_header_touched.store(false, std::memory_order_release);
      yz_drop_runtime_header_pages();
      assert(g_spy_madvise_drops.load(std::memory_order_acquire) == 0);
      yz_mark_runtime_header_touched();
      yz_drop_runtime_header_pages();
      assert(g_spy_madvise_drops.load(std::memory_order_acquire) == 1);
      _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  puts("PASS: p1_runtime_hygiene (0 host pthread_key + pinned ErrorSlot + on-demand header drop)");
  return 0;
}
''')
    def task_p1_runtime_hygiene():
        p1_bin = build / 'p1_runtime_hygiene_test'
        out = run(compiler, *flags, '-pthread', '-I' + str(build),
                  '-Wl,--wrap=pthread_key_create', '-Wl,--wrap=pthread_key_delete',
                  '-Wl,--wrap=madvise', str(p1_test), '-o', str(p1_bin))
        return out + run(str(p1_bin))

    add_task('p1_runtime_hygiene_test', task_p1_runtime_hygiene)

    yukilinker = root / 'userspace/zygisk/third_party/yukiconnector/third_party/yukilinker'
    cfi_src = (yukilinker / 'src/bionic/cfi_shadow.cpp').read_text()
    cfi_begin = cfi_src.index('constexpr uintptr_t kCfiShadowGranularity')
    cfi_end = cfi_src.index('\n}  // namespace yukilinker::bionic::detail', cfi_begin)
    (build / 'cfi_shadow_under_test.inc').write_text(cfi_src[cfi_begin:cfi_end] + '\n')

    def task_cfi_shadow():
        cfi_bin = build / 'cfi_shadow_test'
        out = run(compiler, *flags, '-I' + str(build),
                  str(root / 'userspace/zygisk/tests/cfi_shadow_test.cpp'), '-o', str(cfi_bin))
        return out + run(str(cfi_bin))

    add_task('cfi_shadow_test', task_cfi_shadow)

    _host_machine = platform.machine().lower()
    _barrier_arch = 'arm64' if _host_machine in ('aarch64', 'arm64') else (
        'arm32' if _host_machine.startswith('arm') else 'x86')

    def task_module_exception_scope():
        scope_bin = build / 'module_exception_scope_test'
        out = run(compiler, *flags, '-pthread', '-fexceptions', '-fno-rtti',
                  '-I' + str(root), '-I' + str(yukilinker / 'include'),
                  str(yukilinker / 'src/runtime/module_exception_bridge.cpp'),
                  str(yukilinker / f'src/arch/{_barrier_arch}/call_barrier.S'),
                  str(root / 'userspace/zygisk/tests/module_exception_scope_test.cpp'),
                  '-o', str(scope_bin))
        return out + run(str(scope_bin))

    add_task('module_exception_scope_test', task_module_exception_scope)

    def task_ioac_guard():
        ioac_bin = build / 'ioac_guard_test'
        out = run(compiler, *flags,
                  str(root / 'userspace/zygisk/tests/ioac_guard_test.cpp'),
                  '-o', str(ioac_bin))
        return out + run(str(ioac_bin))

    add_task('ioac_guard_test', task_ioac_guard)

    def task_text_cow_discard():
        tcd_bin = build / 'text_cow_discard_test'
        out = run(compiler, *flags,
                  str(root / 'userspace/zygisk/tests/text_cow_discard_test.cpp'),
                  '-o', str(tcd_bin))
        return out + run(str(tcd_bin))

    add_task('text_cow_discard_test', task_text_cow_discard)

    qgate_src = build / 'quiesce_worker_gate_test.cpp'
    qgate_src.write_text(r'''
#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

#include "userspace/zygisk/daemon/zygiskd.hpp"

int main() {
    zygiskd::QuiesceWorkerGate gate;
    assert(!gate.try_acquire(0));
    assert(!gate.try_acquire(-1));

    {
        auto l1 = gate.try_acquire(1001);
        assert(static_cast<bool>(l1));
        assert(!gate.try_acquire(1001));
        auto l2 = std::move(l1);
        assert(!static_cast<bool>(l1));
        assert(static_cast<bool>(l2));
        assert(!gate.try_acquire(1001));
        l2.reset();
        assert(!static_cast<bool>(l2));
        auto l3 = gate.try_acquire(1001);
        assert(static_cast<bool>(l3));
    }
    assert(static_cast<bool>(gate.try_acquire(1001)));

    {
        std::vector<zygiskd::QuiesceWorkerLease> held;
        held.reserve(zygiskd::kQuiesceWorkersMax);
        for (size_t i = 0; i < zygiskd::kQuiesceWorkersMax; ++i) {
            auto lease = gate.try_acquire(static_cast<int32_t>(2001 + i));
            assert(static_cast<bool>(lease));
            held.push_back(std::move(lease));
        }
        assert(!gate.try_acquire(2017));
        held[0].reset();
        auto extra = gate.try_acquire(2017);
        assert(static_cast<bool>(extra));
        assert(!gate.try_acquire(2018));
    }

    constexpr size_t kPidRange = 32;
    std::array<std::atomic<int>, kPidRange> in_flight_pid{};
    std::atomic<size_t> total_in_flight{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            for (size_t iter = 0; iter < 2000; ++iter) {
                const size_t idx = (iter * 7 + t * 5) % kPidRange;
                const int32_t pid = static_cast<int32_t>(3001 + idx);
                auto lease = gate.try_acquire(pid);
                if (!lease) continue;
                const int prev_pid = in_flight_pid[idx].fetch_add(1, std::memory_order_acq_rel);
                assert(prev_pid == 0);
                const size_t prev_total = total_in_flight.fetch_add(1, std::memory_order_acq_rel);
                assert(prev_total < zygiskd::kQuiesceWorkersMax);
                total_in_flight.fetch_sub(1, std::memory_order_acq_rel);
                in_flight_pid[idx].fetch_sub(1, std::memory_order_acq_rel);
                lease.reset();
            }
        });
    }
    for (auto &th : threads) th.join();

    std::vector<zygiskd::QuiesceWorkerLease> final_held;
    for (size_t i = 0; i < zygiskd::kQuiesceWorkersMax; ++i) {
        auto lease = gate.try_acquire(static_cast<int32_t>(4001 + i));
        assert(static_cast<bool>(lease));
        final_held.push_back(std::move(lease));
    }
    puts("PASS: quiesce_worker_gate");
    return 0;
}
''')

    def task_quiesce_worker_gate():
        qgate_bin = build / 'quiesce_worker_gate_test'
        out = run(compiler, *flags, '-pthread', str(qgate_src), '-o', str(qgate_bin))
        return out + run(str(qgate_bin))

    add_task('quiesce_worker_gate', task_quiesce_worker_gate)

    with ThreadPoolExecutor(max_workers=workers) as pool:
        submitted = [(name, pool.submit(fn)) for name, fn in tasks]
        for name, fut in submitted:
            output = fut.result()
            if output:
                sys.stdout.write(output)
                sys.stdout.flush()
