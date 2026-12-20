#pragma once

#include "uapi/yukizygisk.h"
#include "userspace/zygisk/endpoint.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MADV_RANDOM
#define MADV_RANDOM 1
#endif
#ifndef MADV_SEQUENTIAL
#define MADV_SEQUENTIAL 2
#endif
#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4
#endif
#ifndef MADV_DONTFORK
#define MADV_DONTFORK 10
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
#endif
#ifndef MADV_DONTDUMP
#define MADV_DONTDUMP 16
#endif
#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif

namespace yukizygisk {

using TextCowFallbackFn = uint8_t (*)(uintptr_t addr, const void *patched,
                                      const void *saved, size_t len,
                                      void *user_data);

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

[[nodiscard]] inline long raw_madvise(uintptr_t addr, size_t len,
                                      int advice) noexcept {
  return raw_syscall5(__NR_madvise, addr, static_cast<uintptr_t>(len),
                      static_cast<uintptr_t>(advice));
}

[[nodiscard]] inline bool
bytes_equal_no_plt(uintptr_t addr, const void *expected, size_t len) noexcept {
  const auto *live = reinterpret_cast<volatile const uint8_t *>(addr);
  const auto *want = static_cast<const uint8_t *>(expected);
  for (size_t i = 0; i < len; ++i) {
    if (live[i] != want[i])
      return false;
  }
  return true;
}

using PrctlFn = long (*)(int option, uintptr_t arg2, uintptr_t arg3,
                         uintptr_t arg4, uintptr_t arg5) noexcept;
using MadviseFn = long (*)(uintptr_t addr, size_t len, int advice) noexcept;
using ReadSnapshotFn = bool (*)(yz_child_snapshot &out, uintptr_t *out_addr);
using SingleThreadedFn = bool (*)() noexcept;

inline void apply_restore_madvise(uintptr_t start, size_t len, uint32_t mask,
                                  MadviseFn madvise_fn) noexcept {
  if (start == 0 || len == 0 || mask == 0 || madvise_fn == nullptr)
    return;
  if ((mask & YZ_REMAP_MADV_HUGEPAGE) != 0)
    (void)madvise_fn(start, len, MADV_HUGEPAGE);
  else if ((mask & YZ_REMAP_MADV_NOHUGEPAGE) != 0)
    (void)madvise_fn(start, len, MADV_NOHUGEPAGE);
  if ((mask & YZ_REMAP_MADV_SEQUENTIAL) != 0)
    (void)madvise_fn(start, len, MADV_SEQUENTIAL);
  else if ((mask & YZ_REMAP_MADV_RANDOM) != 0)
    (void)madvise_fn(start, len, MADV_RANDOM);
  if ((mask & YZ_REMAP_MADV_DONTDUMP) != 0)
    (void)madvise_fn(start, len, MADV_DONTDUMP);
  if ((mask & YZ_REMAP_MADV_DONTFORK) != 0)
    (void)madvise_fn(start, len, MADV_DONTFORK);
  if ((mask & YZ_REMAP_MADV_WIPEONFORK) != 0)
    (void)madvise_fn(start, len, MADV_WIPEONFORK);
}

inline bool single_threaded_for_cow_discard() noexcept {
  DIR *dir = opendir("/proc/self/task");
  if (dir == nullptr)
    return false;
  unsigned count = 0;
  errno = 0;
  while (const dirent *entry = readdir(dir)) {
    if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9') {
      if (++count > 1)
        break;
    }
  }
  const int read_err = errno;
  const int close_ret = closedir(dir);
  return read_err == 0 && close_ret == 0 && count == 1;
}

} // namespace detail

namespace detail {

inline uint8_t discard_text_cow_page_impl(
    uintptr_t addr, const void *patched, const void *saved, size_t len,
    size_t page_size, PrctlFn prctl_fn, MadviseFn madvise_fn,
    ReadSnapshotFn read_snapshot_fn, SingleThreadedFn single_threaded_fn,
    TextCowFallbackFn fallback = nullptr, void *fallback_user_data = nullptr,
    size_t endpoint_mapped_size = 0) noexcept {
  static_assert(sizeof(yz_prctl_verify_text_cmd) == 24 + 2 * YZ_PATCH_TEXT_MAX,
                "yz_prctl_verify_text_cmd layout mismatch");
  static_assert(sizeof(yz_prctl_remap_text_cmd) == 48 + 2 * YZ_PATCH_TEXT_MAX,
                "yz_prctl_remap_text_cmd layout mismatch");

  const int saved_errno = errno;
  if (addr == 0 || patched == nullptr || saved == nullptr || len == 0 ||
      len > YZ_PATCH_TEXT_MAX || page_size == 0 ||
      (page_size & (page_size - 1)) != 0 || addr > UINTPTR_MAX - len) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  const uintptr_t page_addr = addr & ~(static_cast<uintptr_t>(page_size) - 1U);
  const size_t off = static_cast<size_t>(addr - page_addr);
  if (off >= page_size || len > page_size - off) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  if (single_threaded_fn == nullptr || !single_threaded_fn()) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  yz_child_snapshot snap{};
  uintptr_t endpoint_addr = 0;
  const bool has_prctl_fastpath =
      read_snapshot_fn != nullptr && read_snapshot_fn(snap, &endpoint_addr) &&
      (snap.flags & YZ_SNAP_F_VALID) != 0 && snap.prctl_option != 0 &&
      snap.prctl_cookie != 0 && endpoint_addr != 0;
  errno = saved_errno;

  if (endpoint_mapped_size > page_size) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  if (has_prctl_fastpath && prctl_fn != nullptr && madvise_fn != nullptr) {
    const auto cookie_lo =
        static_cast<uintptr_t>(static_cast<uint32_t>(snap.prctl_cookie));
    const auto cookie_hi =
        static_cast<uintptr_t>(static_cast<uint32_t>(snap.prctl_cookie >> 32));

    yz_prctl_remap_text_cmd remap_cmd{};
    remap_cmd.addr = static_cast<uint64_t>(addr);
    remap_cmd.endpoint_addr = static_cast<uint64_t>(endpoint_addr);
    remap_cmd.len = static_cast<uint32_t>(len);
    remap_cmd.page_size = static_cast<uint32_t>(page_size);
    std::memcpy(remap_cmd.patched, patched, len);
    std::memcpy(remap_cmd.saved, saved, len);

    const long remap_ret = prctl_fn(
        static_cast<int>(snap.prctl_option), cookie_lo, cookie_hi,
        static_cast<uintptr_t>((YZ_PRCTL_SUBOP_REMAP_CLEAN_TEXT_VMA << 16) |
                               endpoint::kAbi),
        reinterpret_cast<uintptr_t>(&remap_cmd));
    if (remap_ret == 0) {
      if (remap_cmd.vma_start <= UINTPTR_MAX && remap_cmd.vma_len <= SIZE_MAX) {
        apply_restore_madvise(static_cast<uintptr_t>(remap_cmd.vma_start),
                              static_cast<size_t>(remap_cmd.vma_len),
                              remap_cmd.restore_madvise, madvise_fn);
      }
      errno = saved_errno;
      return bytes_equal_no_plt(addr, saved, len) ? YZ_PATCH_V2_APPLIED
                                                  : YZ_PATCH_V2_INDETERMINATE;
    }
    if (remap_ret == -EBADE || remap_ret == -EBUSY) {
      errno = saved_errno;
      return YZ_PATCH_V2_REJECTED;
    }
    if (remap_ret == -EIO) {
      errno = saved_errno;
      return YZ_PATCH_V2_INDETERMINATE;
    }

    yz_prctl_verify_text_cmd cmd{};
    cmd.addr = static_cast<uint64_t>(addr);
    cmd.endpoint_addr = static_cast<uint64_t>(endpoint_addr);
    cmd.len = static_cast<uint32_t>(len);
    cmd.page_size = static_cast<uint32_t>(page_size);
    std::memcpy(cmd.patched, patched, len);
    std::memcpy(cmd.saved, saved, len);
    const long verify_ret =
        prctl_fn(static_cast<int>(snap.prctl_option), cookie_lo, cookie_hi,
                 static_cast<uintptr_t>(
                     (YZ_PRCTL_SUBOP_VERIFY_TEXT_PAGE << 16) | endpoint::kAbi),
                 reinterpret_cast<uintptr_t>(&cmd));
    if (verify_ret == 0) {
      if (madvise_fn(page_addr, page_size, MADV_DONTNEED) != 0) {
        errno = saved_errno;
        return YZ_PATCH_V2_REJECTED;
      }
      errno = saved_errno;
      return bytes_equal_no_plt(addr, saved, len) ? YZ_PATCH_V2_APPLIED
                                                  : YZ_PATCH_V2_INDETERMINATE;
    }
    if (verify_ret != -ENOSYS) {
      errno = saved_errno;
      return YZ_PATCH_V2_REJECTED;
    }
  }

  const uint8_t rc =
      fallback != nullptr
          ? fallback(addr, patched, saved, len, fallback_user_data)
          : static_cast<uint8_t>(YZ_PATCH_V2_REJECTED);
  errno = saved_errno;
  return rc;
}

} // namespace detail

inline uint8_t
discard_text_cow_page(uintptr_t addr, const void *patched, const void *saved,
                      size_t len, TextCowFallbackFn fallback = nullptr,
                      void *fallback_user_data = nullptr) noexcept {
  const long ps_raw = getpagesize();
  if (ps_raw <= 0)
    return YZ_PATCH_V2_REJECTED;
  return detail::discard_text_cow_page_impl(
      addr, patched, saved, len, static_cast<size_t>(ps_raw), detail::raw_prctl,
      detail::raw_madvise, endpoint::read_snapshot,
      detail::single_threaded_for_cow_discard, fallback, fallback_user_data,
      endpoint::mapped_size());
}

} // namespace yukizygisk
