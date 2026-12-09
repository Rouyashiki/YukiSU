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
