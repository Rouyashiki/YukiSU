import os
from pathlib import Path
import subprocess
import tempfile


def run(*args):
    subprocess.run(args, check=True)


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
    nl_drain(1);
    assert(packets.empty());
    assert((generations == std::vector<uint32_t>{7, 8}));
    assert((cleared_ns_generations == std::vector<uint32_t>{7}));
    nl_drain(1);
    std::cout << "PASS: kernel event backlog, sender validation and interrupted receive\n";
}
'''
with tempfile.TemporaryDirectory(prefix='yz-host-tests-') as temporary:
    build = Path(temporary)
    status = build / 'fixed-policy-status'
    run(compiler, *flags, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
        '-include', 'linux/types.h', '-I' + str(root / 'userspace/ksud/src'),
        str(root / 'userspace/zygisk/tests/fixed_policy_status_test.cpp'), '-o', str(status))
    report = subprocess.check_output([status], text=True)
    assert 'error -13' in report and 'source=domain target=test_daemon class=fd missing_av=0x4' in report
    denied = subprocess.check_output([status, 'denied'], text=True)
    assert 'Fixed SELinux policy denied access' in denied
    assert 'source=netd target=yukizygisk_file class=file missing_av=0x44412' in denied
    assert 'Fixed SELinux policy' not in subprocess.check_output([status, 'legacy'], text=True)
    assert 'Native modules: disabled' in subprocess.check_output([status, 'native-disabled'], text=True)
    replay = build / 'crash_protection_test'
    run(compiler, *flags, str(root / 'userspace/zygisk/tests/crash_protection_test.cpp'),
        str(root / 'userspace/zygisk/daemon/crash_monitor.cpp'),
        '-Wl,--wrap=flock', '-Wl,--wrap=fsync', '-Wl,--wrap=unlinkat', '-o', str(replay))
    run(str(replay))
    catalog_binary = build / 'catalog_test'
    run(compiler, *flags,
        str(root / 'userspace/zygisk/tests/catalog_test.cpp'),
        str(root / 'userspace/zygisk/daemon/catalog.cpp'),
        str(root / 'userspace/zygisk/daemon/crash_monitor.cpp'),
        '-o', str(catalog_binary))
    run(str(catalog_binary))
    fixture = os.environ.get('YZ_TOMBSTONE_FIXTURE')
    if fixture:
        run(str(replay), fixture)
    source = build / 'netlink_test.cpp'
    source.write_text(netlink)
    binary = build / 'netlink_test'
    run(compiler, *flags, str(source), '-o', str(binary))
    run(str(binary))
    payload_assets = os.environ.get('YZ_PAYLOAD_ASSETS')
    if payload_assets:
        migration = build / 'payload_migration_test'
        run(compiler, *flags, '-include', 'linux/types.h',
            str(root / 'userspace/zygisk/tests/payload_migration_test.cpp'),
            str(root / 'userspace/ksud/src/core/assets.cpp'),
            str(root / 'userspace/ksud/src/yukizygisk_snapshot.cpp'),
            '-o', str(migration))
        run(str(migration), payload_assets)
    endpoint = root / 'userspace/zygisk/endpoint.cpp'
    binary = build / 'endpoint_test'
    run(compiler, *flags, '-pthread',
        str(root / 'userspace/zygisk/tests/endpoint_test.cpp'), str(endpoint),
        '-Wl,--wrap=connect', '-o', str(binary))
    run(str(binary))
    load_config = root / 'userspace/zygisk/tests/load_config_test.cpp'
    if load_config.is_file():
        binary = build / 'load_config_test'
        run(compiler, *flags, '-pthread', str(load_config), str(endpoint), '-o', str(binary))
        run(str(binary))
    batch_cache = root / 'userspace/zygisk/tests/batch_cache_test.cpp'
    if batch_cache.is_file():
        types_begin = daemon.index('struct CachedModuleImage {')
        types_end = daemon.index('using NativeModule =', types_begin)
        cache_begin = daemon.index('int stage_file_to_memfd(')
        cache_end = daemon.index('/* Receive one fd via SCM_RIGHTS. */', cache_begin)
        (build / 'daemon_cache_slice.inc').write_text(
            daemon[types_begin:types_end] + '\n' + daemon[cache_begin:cache_end])
        binary = build / 'batch_cache_test'
        run(compiler, *flags, '-pthread', '-I' + str(build), str(batch_cache),
            str(root / 'userspace/zygisk/daemon/catalog.cpp'),
            str(root / 'userspace/zygisk/daemon/crash_monitor.cpp'),
            '-o', str(binary))
        run(str(binary))
    daemon_src = (root / 'userspace/zygisk/daemon/zygiskd.cpp').read_text()
    note_start = daemon_src.index('void note_reported_zygote_module(')
    note_fn = daemon_src[note_start:daemon_src.index('\n}', note_start) + 2]
    (build / 'note_reported.inc').write_text(note_fn)

    child_fast_path_test = build / 'child_fast_path_test.cpp'
    child_fast_path_test.write_text(r'''
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <string>
#include <vector>
#include "uapi/yukizygisk.h"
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
static FakeCatalog g_catalog;
static uint64_t g_fake_cookie = 0xabcULL;
static uint64_t current_catalog_cookie() { return g_fake_cookie; }
static std::vector<FakeModule> g_modules{{"m0"}, {"m1"}, {"m2"}};
static uint32_t g_reported_zygote_generation = 0;
static uint64_t g_reported_success_mask_low64 = 0;
static uint64_t g_reported_catalog_cookie = 0;
#include "note_reported.inc"

static bool should_skip_finish_batch(
    const std::vector<zygiskd::ZygoteModuleOutcome> &outcomes, bool restore,
    uint32_t gen, uint64_t cookie, const yz_child_snapshot &snap) {
  if (restore || gen == 0 || cookie == 0)
    return false;
  if ((snap.flags & YZ_SNAP_F_VALID) == 0 || snap.catalog_cookie != cookie ||
      snap.reported_zygote_generation != gen)
    return false;
  return std::all_of(
      outcomes.begin(), outcomes.end(),
      [&snap](const zygiskd::ZygoteModuleOutcome &item) {
        return item.state == YZ_RUNTIME_STATE_INJECTED && item.id < 64 &&
               ((snap.reported_success_mask_low64 >> item.id) & 1ULL) != 0;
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
  snap.reported_zygote_generation = 9;
  snap.reported_success_mask_low64 = (1ULL << 0) | (1ULL << 2);
  std::vector<zygiskd::ZygoteModuleOutcome> outcomes{
      {0, YZ_RUNTIME_STATE_INJECTED, {}, "m0"},
      {2, YZ_RUNTIME_STATE_INJECTED, {}, "m2"},
  };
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
  outcomes[1] = {64, YZ_RUNTIME_STATE_INJECTED, {}, "m64"};
  assert(!should_skip_finish_batch(outcomes, false, 9, 0xabcULL, snap));

  // Daemon hot-restart while Zygote stays alive (g_reported_zygote_generation == 0).
  g_reported_zygote_generation = 0;
  g_reported_success_mask_low64 = 0;
  g_reported_catalog_cookie = 0xabcULL;
  note_reported_zygote_module(17, "m0", YZ_RUNTIME_STATE_INJECTED);
  note_reported_zygote_module(17, "m2", YZ_RUNTIME_STATE_INJECTED);
  assert(g_reported_zygote_generation == 17);
  assert(g_reported_success_mask_low64 == ((1ULL << 0) | (1ULL << 2)));
  // Subsequent Zygote restart resets old mask and adopts new generation.
  note_reported_zygote_module(18, "m1", YZ_RUNTIME_STATE_INJECTED);
  assert(g_reported_zygote_generation == 18);
  assert(g_reported_success_mask_low64 == (1ULL << 1));

  puts("PASS: child log suppression and batch dedup fast path");
  return 0;
}
''')
    child_fast_path_bin = build / 'child_fast_path_test'
    run(compiler, *flags, '-I' + str(build),
        '-I' + str(root / 'userspace/zygisk/core/src'),
        '-DYUKIZYGISK_RUNTIME_LOG=1', '-DYUKIZYGISK_LOG_SOURCE=1',
        str(child_fast_path_test),
        str(root / 'userspace/zygisk/core/src/runtime_log.cpp'),
        '-o', str(child_fast_path_bin))
    run(str(child_fast_path_bin))
