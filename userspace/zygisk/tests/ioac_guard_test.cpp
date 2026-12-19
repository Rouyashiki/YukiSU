#include "userspace/zygisk/core/src/ioac_guard.hpp"

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static_assert(sizeof(yz_prctl_ioac_cmd) == 16);
static_assert(offsetof(yz_prctl_ioac_cmd, endpoint_addr) == 0);
static_assert(offsetof(yz_prctl_ioac_cmd, action) == 8);
static_assert(offsetof(yz_prctl_ioac_cmd, reserved) == 12);

namespace {

struct PrctlCall {
  int option = 0;
  uintptr_t arg2 = 0;
  uintptr_t arg3 = 0;
  uintptr_t arg4 = 0;
  yz_prctl_ioac_cmd cmd{};
};

std::vector<PrctlCall> g_calls;
long g_next_prctl_ret = 0;
bool g_snap_ok = true;
yz_child_snapshot g_snap{};
uintptr_t g_endpoint_addr = 0x70001000ULL;

bool fake_read_snapshot(yz_child_snapshot &out, uintptr_t *out_addr) {
  errno = EPROTO;
  if (!g_snap_ok)
    return false;
  out = g_snap;
  if (out_addr != nullptr)
    *out_addr = g_endpoint_addr;
  return true;
}

long fake_prctl(int option, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4,
                uintptr_t arg5) noexcept {
  PrctlCall call{};
  call.option = option;
  call.arg2 = arg2;
  call.arg3 = arg3;
  call.arg4 = arg4;
  if (arg5 != 0)
    std::memcpy(&call.cmd, reinterpret_cast<const void *>(arg5),
                sizeof(call.cmd));
  g_calls.push_back(call);
  errno = ENOTTY;
  return g_next_prctl_ret;
}

void reset_fakes() {
  g_calls.clear();
  g_next_prctl_ret = 0;
  g_snap_ok = true;
  g_snap = {};
  g_snap.flags = YZ_SNAP_F_VALID;
  g_snap.prctl_option = 0x20801234U;
  g_snap.prctl_cookie = 0x1122334455667788ULL;
  g_endpoint_addr = 0x70001000ULL;
}

void test_controller_state_machine() {
  reset_fakes();
  yukizygisk::ioac::Controller ctrl;
  assert(!ctrl.active());

  errno = EAGAIN;
  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(errno == EAGAIN);
  assert(ctrl.active());
  assert(g_calls.size() == 1);
  assert(g_calls[0].option == static_cast<int>(g_snap.prctl_option));
  assert(g_calls[0].arg2 == 0x55667788ULL);
  assert(g_calls[0].arg3 == 0x11223344ULL);
  assert(g_calls[0].arg4 ==
         static_cast<uintptr_t>((YZ_PRCTL_SUBOP_IOAC_GUARD << 16) |
                                yukizygisk::endpoint::kAbi));
  assert(g_calls[0].cmd.endpoint_addr == g_endpoint_addr);
  assert(g_calls[0].cmd.action == YZ_IOAC_GUARD_SAVE);
  assert(g_calls[0].cmd.reserved == 0);

  errno = EBUSY;
  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(errno == EBUSY);
  assert(!ctrl.active());
  assert(g_calls.size() == 2);
  assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_RESTORE);

  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(g_calls.size() == 2);

  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(ctrl.active());
  ctrl.discard(fake_prctl, fake_read_snapshot);
  assert(!ctrl.active());
  assert(g_calls.size() == 4);
  assert(g_calls[3].cmd.action == YZ_IOAC_GUARD_DISCARD);
  ctrl.discard(fake_prctl, fake_read_snapshot);
  assert(g_calls.size() == 4);

  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(ctrl.active());
  ctrl.after_fork_child();
  assert(!ctrl.active());
  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(g_calls.size() == 5);
}

void test_failures_and_scoped_guard() {
  reset_fakes();
  yukizygisk::ioac::Controller ctrl;

  g_snap_ok = false;
  errno = ESRCH;
  assert(!ctrl.save(fake_prctl, fake_read_snapshot));
  assert(errno == ESRCH);
  assert(!ctrl.active());
  assert(g_calls.empty());

  reset_fakes();
  g_snap.prctl_option = 0;
  assert(!ctrl.save(fake_prctl, fake_read_snapshot));
  assert(!ctrl.active());
  assert(g_calls.empty());

  reset_fakes();
  g_snap.prctl_cookie = 0;
  assert(!ctrl.save(fake_prctl, fake_read_snapshot));
  assert(!ctrl.active());
  assert(g_calls.empty());

  reset_fakes();
  g_endpoint_addr = 0;
  assert(!ctrl.save(fake_prctl, fake_read_snapshot));
  assert(!ctrl.active());
  assert(g_calls.empty());

  reset_fakes();
  g_next_prctl_ret = -EINVAL;
  errno = EPERM;
  assert(!ctrl.save(fake_prctl, fake_read_snapshot));
  assert(errno == EPERM);
  assert(!ctrl.active());
  assert(g_calls.size() == 1);

  reset_fakes();
  {
    yukizygisk::ioac::ScopedGuard disabled(ctrl, false, fake_prctl,
                                           fake_read_snapshot);
    assert(!ctrl.active());
    assert(g_calls.empty());
  }
  assert(g_calls.empty());

  {
    yukizygisk::ioac::ScopedGuard guard(ctrl, true, fake_prctl,
                                        fake_read_snapshot);
    assert(ctrl.active());
    assert(g_calls.size() == 1);
    assert(g_calls[0].cmd.action == YZ_IOAC_GUARD_SAVE);
    ctrl.restore(fake_prctl, fake_read_snapshot);
    assert(!ctrl.active());
    assert(g_calls.size() == 2);
    assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_RESTORE);
  }
  assert(g_calls.size() == 2);

  reset_fakes();
  {
    yukizygisk::ioac::ScopedGuard guard(ctrl, true, fake_prctl,
                                        fake_read_snapshot);
    assert(g_calls.size() == 1);
  }
  assert(!ctrl.active());
  assert(g_calls.size() == 2);
  assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_RESTORE);
}

void test_nested_guards_and_restore_all() {
  reset_fakes();
  yukizygisk::ioac::Controller ctrl;
  assert(ctrl.depth() == 0);

  {
    errno = EAGAIN;
    yukizygisk::ioac::ScopedGuard g1(ctrl, true, fake_prctl,
                                     fake_read_snapshot);
    assert(errno == EAGAIN);
    assert(ctrl.active() && ctrl.depth() == 1);
    assert(g_calls.size() == 1);
    assert(g_calls[0].cmd.action == YZ_IOAC_GUARD_SAVE);

    {
      errno = EBUSY;
      yukizygisk::ioac::ScopedGuard g2(ctrl, true, fake_prctl,
                                       fake_read_snapshot);
      assert(errno == EBUSY);
      assert(ctrl.depth() == 2);
      assert(g_calls.size() == 1);

      {
        errno = ENOMEM;
        yukizygisk::ioac::ScopedGuard g3(ctrl, true, fake_prctl,
                                         fake_read_snapshot);
        assert(errno == ENOMEM);
        assert(ctrl.depth() == 3);
        assert(g_calls.size() == 1);
      }
      assert(errno == ENOMEM);
      assert(ctrl.depth() == 2);
      assert(g_calls.size() == 1);
    }
    assert(errno == ENOMEM);
    assert(ctrl.depth() == 1);
    assert(g_calls.size() == 1);
    errno = EACCES;
  }
  assert(errno == EACCES);
  assert(!ctrl.active() && ctrl.depth() == 0);
  assert(g_calls.size() == 2);
  assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_RESTORE);

  reset_fakes();
  {
    yukizygisk::ioac::ScopedGuard outer(ctrl, true, fake_prctl,
                                        fake_read_snapshot);
    yukizygisk::ioac::ScopedGuard inner(ctrl, true, fake_prctl,
                                        fake_read_snapshot);
    assert(ctrl.depth() == 2);
    assert(g_calls.size() == 1);
    errno = EIO;
    ctrl.restore_all(fake_prctl, fake_read_snapshot);
    assert(errno == EIO);
    assert(!ctrl.active() && ctrl.depth() == 0);
    assert(g_calls.size() == 2);
    assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_RESTORE);
    ctrl.restore_all(fake_prctl, fake_read_snapshot);
    assert(g_calls.size() == 2);
  }
  assert(g_calls.size() == 2);

  reset_fakes();
  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(ctrl.depth() == 2);
  assert(g_calls.size() == 1);
  ctrl.after_fork_child();
  assert(!ctrl.active() && ctrl.depth() == 0);
  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(g_calls.size() == 1);
  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  assert(ctrl.depth() == 1);
  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(ctrl.depth() == 0);
  assert(g_calls.size() == 3);
  assert(g_calls[1].cmd.action == YZ_IOAC_GUARD_SAVE);
  assert(g_calls[2].cmd.action == YZ_IOAC_GUARD_RESTORE);
}

void test_child_lifecycle_guard_sequence() {
  reset_fakes();
  yukizygisk::ioac::Controller ctrl;

  // fork_process_guarded: child resets inherited depth, saves before maps
  // capture, and restores immediately after fork_process returns 0.
  ctrl.after_fork_child();
  assert(ctrl.save(fake_prctl, fake_read_snapshot));
  ctrl.restore(fake_prctl, fake_read_snapshot);
  assert(ctrl.depth() == 0);

  // pre_guard
  {
    yukizygisk::ioac::ScopedGuard pre_guard(ctrl, true, fake_prctl,
                                            fake_read_snapshot);
    assert(ctrl.depth() == 1);
  }

  // new_fork intercepted retire_child_hooks
  {
    yukizygisk::ioac::ScopedGuard retire_guard(ctrl, true, fake_prctl,
                                               fake_read_snapshot);
    assert(ctrl.depth() == 1);
  }

  // new_art_post_fork_child hide_art_method_fds + retire_child_hooks
  {
    yukizygisk::ioac::ScopedGuard art_guard(ctrl, true, fake_prctl,
                                            fake_read_snapshot);
    assert(ctrl.depth() == 1);
  }

  // post_guard with nested guard + restore_all before endpoint::release
  {
    yukizygisk::ioac::ScopedGuard post_guard(ctrl, true, fake_prctl,
                                             fake_read_snapshot);
    yukizygisk::ioac::ScopedGuard nested(ctrl, true, fake_prctl,
                                         fake_read_snapshot);
    assert(ctrl.depth() == 2);
    ctrl.restore_all(fake_prctl, fake_read_snapshot);
    assert(ctrl.depth() == 0);
  }

  const uint32_t expected[] = {
      YZ_IOAC_GUARD_SAVE,    YZ_IOAC_GUARD_RESTORE, YZ_IOAC_GUARD_SAVE,
      YZ_IOAC_GUARD_RESTORE, YZ_IOAC_GUARD_SAVE,    YZ_IOAC_GUARD_RESTORE,
      YZ_IOAC_GUARD_SAVE,    YZ_IOAC_GUARD_RESTORE, YZ_IOAC_GUARD_SAVE,
      YZ_IOAC_GUARD_RESTORE,
  };
  assert(g_calls.size() == sizeof(expected) / sizeof(expected[0]));
  for (size_t i = 0; i < g_calls.size(); ++i)
    assert(g_calls[i].cmd.action == expected[i]);
  assert(!ctrl.active() && ctrl.depth() == 0);
}

#if defined(__linux__)
struct IoStats {
  uint64_t rchar = 0;
  uint64_t wchar = 0;
  uint64_t syscr = 0;
  uint64_t syscw = 0;
};

bool read_self_io(IoStats &out) {
  const int fd = open("/proc/self/io", O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  char buf[512]{};
  const ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
  close(fd);
  if (n <= 0)
    return false;
  auto parse = [&](const char *key, uint64_t &dst) {
    const char *p = std::strstr(buf, key);
    assert(p != nullptr);
    dst = std::strtoull(p + std::strlen(key), nullptr, 10);
  };
  parse("rchar: ", out.rchar);
  parse("wchar: ", out.wchar);
  parse("syscr: ", out.syscr);
  parse("syscw: ", out.syscw);
  return true;
}

void test_unix_socket_send_recv_zero_ioac() {
  int sv[2] = {-1, -1};
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
  const char payload[16] = "0123456789abcde";
  char rx[16]{};

  IoStats a{}, b{}, c{}, d{};
  if (!read_self_io(a)) {
    close(sv[0]);
    close(sv[1]);
    std::puts("SKIP: /proc/self/io unavailable");
    return;
  }
  assert(read_self_io(b));
  const uint64_t base_rchar = b.rchar - a.rchar;
  const uint64_t base_wchar = b.wchar - a.wchar;
  const uint64_t base_syscr = b.syscr - a.syscr;
  const uint64_t base_syscw = b.syscw - a.syscw;

  assert(read_self_io(c));
  assert(send(sv[0], payload, sizeof(payload), MSG_NOSIGNAL) ==
         static_cast<ssize_t>(sizeof(payload)));
  assert(recv(sv[1], rx, sizeof(rx), 0) == static_cast<ssize_t>(sizeof(rx)));
  assert(read_self_io(d));
  assert(std::memcmp(payload, rx, sizeof(payload)) == 0);

  close(sv[0]);
  close(sv[1]);

  assert((d.rchar - c.rchar) == base_rchar);
  assert((d.wchar - c.wchar) == base_wchar);
  assert((d.syscr - c.syscr) == base_syscr);
  assert((d.syscw - c.syscw) == base_syscw);
}
#endif

} // namespace

namespace yukizygisk::endpoint {
bool read_snapshot(yz_child_snapshot &snapshot, uintptr_t *out_page_addr) {
  return fake_read_snapshot(snapshot, out_page_addr);
}
} // namespace yukizygisk::endpoint

int main() {
  test_controller_state_machine();
  test_failures_and_scoped_guard();
  test_nested_guards_and_restore_all();
  test_child_lifecycle_guard_sequence();
#if defined(__linux__)
  test_unix_socket_send_recv_zero_ioac();
#endif
  std::puts("PASS: ioac_guard_test");
  return 0;
}
