#pragma once

#include "uapi/yukizygisk.h"
#include "userspace/zygisk/endpoint.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/syscall.h>
#include <unistd.h>

namespace yukizygisk::ioac {

static_assert(sizeof(yz_prctl_ioac_cmd) == 16,
              "yz_prctl_ioac_cmd layout mismatch");

namespace detail {

#if defined(__GNUC__) && !defined(__clang__) && defined(__arm__)
#pragma GCC push_options
#pragma GCC target("arm")
[[nodiscard]] __attribute__((noinline, no_stack_protector))
#elif defined(__arm__)
[[nodiscard]] __attribute__((target("arm"), noinline, no_stack_protector))
#else
[[nodiscard]] __attribute__((noinline, no_stack_protector))
#endif
inline long raw_syscall5(long number, uintptr_t a1 = 0, uintptr_t a2 = 0,
                         uintptr_t a3 = 0, uintptr_t a4 = 0,
                         uintptr_t a5 = 0) noexcept {
#if defined(__aarch64__)
  register long x0 asm("x0") = static_cast<long>(a1);
  register long x1 asm("x1") = static_cast<long>(a2);
  register long x2 asm("x2") = static_cast<long>(a3);
  register long x3 asm("x3") = static_cast<long>(a4);
  register long x4 asm("x4") = static_cast<long>(a5);
  register long x8 asm("x8") = number;
  asm volatile("svc #0"
               : "+r"(x0)
               : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
               : "memory", "cc");
  return x0;
#elif defined(__arm__)
  register long r0 asm("r0") = static_cast<long>(a1);
  register long r1 asm("r1") = static_cast<long>(a2);
  register long r2 asm("r2") = static_cast<long>(a3);
  register long r3 asm("r3") = static_cast<long>(a4);
  register long r4 asm("r4") = static_cast<long>(a5);
  register long r12 asm("r12") = number;
  asm volatile("eor r12, r12, r7\n\t"
               "eor r7, r12, r7\n\t"
               "eor r12, r12, r7\n\t"
               "svc #0\n\t"
               "mov r7, r12"
               : "+r"(r0), "+r"(r12)
               : "r"(r1), "r"(r2), "r"(r3), "r"(r4)
               : "memory", "cc");
  return r0;
#else
  const int saved_errno = errno;
  errno = 0;
  const long ret = syscall(number, a1, a2, a3, a4, a5);
  const int call_errno = errno;
  errno = saved_errno;
  return ret == -1L ? -static_cast<long>(call_errno != 0 ? call_errno : EIO)
                    : ret;
#endif
}
#if defined(__GNUC__) && !defined(__clang__) && defined(__arm__)
#pragma GCC pop_options
#endif

[[nodiscard]] inline long raw_prctl(int option, uintptr_t arg2, uintptr_t arg3,
                                    uintptr_t arg4, uintptr_t arg5) noexcept {
  return raw_syscall5(__NR_prctl, static_cast<uintptr_t>(option), arg2, arg3,
                      arg4, arg5);
}

} // namespace detail

using PrctlFn = long (*)(int option, uintptr_t arg2, uintptr_t arg3,
                         uintptr_t arg4, uintptr_t arg5) noexcept;
using SnapshotFn = bool (*)(yz_child_snapshot &snapshot,
                            uintptr_t *out_page_addr);

inline bool
invoke_guard(uint32_t action, PrctlFn prctl_fn = detail::raw_prctl,
             SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept {
  const int saved_errno = errno;
  yz_child_snapshot snap{};
  uintptr_t endpoint_addr = 0;
  const bool ready = read_snap_fn != nullptr && prctl_fn != nullptr &&
                     read_snap_fn(snap, &endpoint_addr) &&
                     (snap.flags & YZ_SNAP_F_VALID) != 0 &&
                     snap.prctl_option != 0 && snap.prctl_cookie != 0 &&
                     endpoint_addr != 0;
  errno = saved_errno;
  if (!ready)
    return false;

  const auto cookie_lo =
      static_cast<uintptr_t>(static_cast<uint32_t>(snap.prctl_cookie));
  const auto cookie_hi =
      static_cast<uintptr_t>(static_cast<uint32_t>(snap.prctl_cookie >> 32));
  yz_prctl_ioac_cmd cmd{};
  cmd.endpoint_addr = static_cast<uint64_t>(endpoint_addr);
  cmd.action = action;
  cmd.reserved = 0;

  const long ret =
      prctl_fn(static_cast<int>(snap.prctl_option), cookie_lo, cookie_hi,
               static_cast<uintptr_t>((YZ_PRCTL_SUBOP_IOAC_GUARD << 16) |
                                      endpoint::kAbi),
               reinterpret_cast<uintptr_t>(&cmd));
  errno = saved_errno;
  return ret == 0;
}

class Controller {
public:
  constexpr Controller() = default;
  ~Controller() = default;
  Controller(const Controller &) = delete;
  Controller &operator=(const Controller &) = delete;
  Controller(Controller &&) = delete;
  Controller &operator=(Controller &&) = delete;

  void after_fork_child() noexcept { depth_ = 0; }
  bool active() const noexcept { return depth_ != 0; }
  uint32_t depth() const noexcept { return depth_; }

  bool save(PrctlFn prctl_fn = detail::raw_prctl,
            SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept {
    if (depth_ != 0) {
      if (depth_ == UINT32_MAX)
        return false;
      ++depth_;
      return true;
    }
    if (invoke_guard(YZ_IOAC_GUARD_SAVE, prctl_fn, read_snap_fn)) {
      depth_ = 1;
      return true;
    }
    return false;
  }

  void restore(PrctlFn prctl_fn = detail::raw_prctl,
               SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept {
    if (depth_ == 0)
      return;
    --depth_;
    if (depth_ != 0)
      return;
    (void)invoke_guard(YZ_IOAC_GUARD_RESTORE, prctl_fn, read_snap_fn);
  }

  void restore_all(PrctlFn prctl_fn = detail::raw_prctl,
                   SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept {
    if (depth_ == 0)
      return;
    depth_ = 0;
    (void)invoke_guard(YZ_IOAC_GUARD_RESTORE, prctl_fn, read_snap_fn);
  }

  void discard(PrctlFn prctl_fn = detail::raw_prctl,
               SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept {
    if (depth_ == 0)
      return;
    depth_ = 0;
    (void)invoke_guard(YZ_IOAC_GUARD_DISCARD, prctl_fn, read_snap_fn);
  }

private:
  uint32_t depth_ = 0;
};

class ScopedGuard {
public:
  explicit ScopedGuard(
      Controller &controller, bool enabled,
      PrctlFn prctl_fn = detail::raw_prctl,
      SnapshotFn read_snap_fn = endpoint::read_snapshot) noexcept
      : controller_(controller), prctl_fn_(prctl_fn),
        read_snap_fn_(read_snap_fn),
        armed_(enabled && controller_.save(prctl_fn_, read_snap_fn_)) {}

  ~ScopedGuard() noexcept { restore(); }

  ScopedGuard(const ScopedGuard &) = delete;
  ScopedGuard &operator=(const ScopedGuard &) = delete;
  ScopedGuard(ScopedGuard &&) = delete;
  ScopedGuard &operator=(ScopedGuard &&) = delete;

  void restore() noexcept {
    if (!armed_)
      return;
    armed_ = false;
    controller_.restore(prctl_fn_, read_snap_fn_);
  }

private:
  Controller &controller_;
  PrctlFn prctl_fn_;
  SnapshotFn read_snap_fn_;
  bool armed_;
};

} // namespace yukizygisk::ioac
