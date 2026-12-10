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
#include <unistd.h>

namespace yukizygisk {

using TextCowFallbackFn = uint8_t (*)(uintptr_t addr, const void *patched,
                                      const void *saved, size_t len,
                                      void *user_data);

namespace detail {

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

inline uint8_t
discard_text_cow_page(uintptr_t addr, const void *patched, const void *saved,
                      size_t len, TextCowFallbackFn fallback = nullptr,
                      void *fallback_user_data = nullptr) noexcept {
  const int saved_errno = errno;
  if (addr == 0 || patched == nullptr || saved == nullptr || len == 0 ||
      len > YZ_PATCH_TEXT_MAX) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  const long ps_raw = getpagesize();
  if (ps_raw <= 0) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }
  const size_t page_size = static_cast<size_t>(ps_raw);
  if ((page_size & (page_size - 1)) != 0 || addr > UINTPTR_MAX - len) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  const uintptr_t page_addr = addr & ~(static_cast<uintptr_t>(page_size) - 1U);
  const size_t off = static_cast<size_t>(addr - page_addr);
  if (off >= page_size || len > page_size - off) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  if (!detail::single_threaded_for_cow_discard()) {
    errno = saved_errno;
    return YZ_PATCH_V2_REJECTED;
  }

  yz_child_snapshot snap{};
  if (endpoint::read_snapshot(snap) && (snap.flags & YZ_SNAP_F_VALID) != 0 &&
      snap.prctl_cookie != 0) {
    yz_prctl_verify_text_cmd cmd{};
    cmd.addr = static_cast<uint64_t>(addr);
    cmd.len = static_cast<uint32_t>(len);
    cmd.page_size = static_cast<uint32_t>(page_size);
    std::memcpy(cmd.patched, patched, len);
    std::memcpy(cmd.saved, saved, len);
    errno = 0;
    const long ret = prctl(
        YZ_PRCTL_CHILD_OPTION,
        static_cast<unsigned long>(static_cast<uint32_t>(snap.prctl_cookie)),
        static_cast<unsigned long>(
            static_cast<uint32_t>(snap.prctl_cookie >> 32)),
        static_cast<unsigned long>((YZ_PRCTL_SUBOP_VERIFY_TEXT_PAGE << 16) |
                                   endpoint::kAbi),
        reinterpret_cast<unsigned long>(&cmd));
    const int prctl_err = errno;
    if (ret == 0) {
      if (madvise(reinterpret_cast<void *>(page_addr), page_size,
                  MADV_DONTNEED) != 0) {
        errno = saved_errno;
        return YZ_PATCH_V2_REJECTED;
      }
      const bool restored =
          std::memcmp(reinterpret_cast<const void *>(addr), saved, len) == 0;
      errno = saved_errno;
      return restored ? YZ_PATCH_V2_APPLIED : YZ_PATCH_V2_INDETERMINATE;
    }
    if (prctl_err == EBADE || prctl_err == EBUSY) {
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

} // namespace yukizygisk
