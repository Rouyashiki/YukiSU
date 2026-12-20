#include "userspace/zygisk/core/src/text_cow_discard.hpp"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {

long g_remap_ret = 0;
long g_verify_ret = 0;
long g_madvise_ret = 0;
uint32_t g_remap_restore_madvise = 0;
uintptr_t g_remap_vma_start = 0;
uintptr_t g_remap_vma_len = 0;
bool g_snap_ok = true;
bool g_single_thread = true;
int g_prctl_calls = 0;
int g_madvise_calls = 0;
int g_last_madvise_advice = 0;
int g_fallback_calls = 0;
uint8_t *g_target = nullptr;
uint8_t g_saved[8] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
uint8_t g_patched[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

void reset() {
  g_remap_ret = 0;
  g_verify_ret = 0;
  g_madvise_ret = 0;
  g_remap_restore_madvise = 0;
  g_remap_vma_start = 0;
  g_remap_vma_len = 0;
  g_snap_ok = true;
  g_single_thread = true;
  g_prctl_calls = 0;
  g_madvise_calls = 0;
  g_last_madvise_advice = 0;
  g_fallback_calls = 0;
  std::memcpy(g_target, g_patched, sizeof(g_patched));
}

bool fake_read_snapshot(yz_child_snapshot &out, uintptr_t *out_addr) {
  out = {};
  if (!g_snap_ok)
    return false;
  out.flags = YZ_SNAP_F_VALID;
  out.prctl_option = 0x20801234U;
  out.prctl_cookie = 0x1122334455667788ULL;
  if (out_addr != nullptr)
    *out_addr = 0x70001000ULL;
  return true;
}

bool fake_single_threaded() noexcept { return g_single_thread; }

long fake_prctl(int, uintptr_t, uintptr_t, uintptr_t arg4,
                uintptr_t arg5) noexcept {
  ++g_prctl_calls;
  const uint32_t subop = static_cast<uint32_t>(arg4 >> 16);
  if (subop == YZ_PRCTL_SUBOP_REMAP_CLEAN_TEXT_VMA) {
    if (g_remap_ret == 0 && arg5 != 0) {
      auto *cmd = reinterpret_cast<yz_prctl_remap_text_cmd *>(arg5);
      cmd->vma_start = g_remap_vma_start;
      cmd->vma_len = g_remap_vma_len;
      cmd->restore_madvise = g_remap_restore_madvise;
      std::memcpy(g_target, g_saved, sizeof(g_saved));
    }
    return g_remap_ret;
  }
  if (subop == YZ_PRCTL_SUBOP_VERIFY_TEXT_PAGE)
    return g_verify_ret;
  return -ENOSYS;
}

long fake_madvise(uintptr_t, size_t, int advice) noexcept {
  ++g_madvise_calls;
  g_last_madvise_advice = advice;
  if (advice == MADV_DONTNEED && g_madvise_ret == 0)
    std::memcpy(g_target, g_saved, sizeof(g_saved));
  return g_madvise_ret;
}

uint8_t fake_fallback(uintptr_t, const void *, const void *, size_t, void *) {
  ++g_fallback_calls;
  return YZ_PATCH_V2_APPLIED;
}

} // namespace

int main() {
  alignas(4096) static uint8_t page_buf[4096];
  g_target = page_buf + 0x100;
  const auto target_addr = reinterpret_cast<uintptr_t>(g_target);

  reset();
  g_remap_ret = -EXDEV;
  g_verify_ret = 0;
  errno = EAGAIN;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback) == YZ_PATCH_V2_APPLIED);
  assert(errno == EAGAIN && g_prctl_calls == 2 && g_madvise_calls == 1 &&
         g_fallback_calls == 0);

  reset();
  g_remap_ret = -EXDEV;
  g_verify_ret = -EXDEV;
  errno = EBUSY;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback) == YZ_PATCH_V2_REJECTED);
  assert(errno == EBUSY && g_prctl_calls == 2 && g_madvise_calls == 0 &&
         g_fallback_calls == 0);

  for (long err : {-EBADE, -EBUSY, -EINVAL}) {
    reset();
    g_remap_ret = -EXDEV;
    g_verify_ret = err;
    assert(yukizygisk::detail::discard_text_cow_page_impl(
               target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
               fake_prctl, fake_madvise, fake_read_snapshot,
               fake_single_threaded, fake_fallback) == YZ_PATCH_V2_REJECTED);
    assert(g_prctl_calls == 2 && g_madvise_calls == 0 && g_fallback_calls == 0);
  }

  reset();
  g_remap_ret = 0;
  g_remap_vma_start = reinterpret_cast<uintptr_t>(page_buf);
  g_remap_vma_len = sizeof(page_buf);
  g_remap_restore_madvise = YZ_REMAP_MADV_DONTDUMP;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback, nullptr, 4096) == YZ_PATCH_V2_APPLIED);
  assert(g_prctl_calls == 1 && g_madvise_calls == 1 &&
         g_last_madvise_advice == MADV_DONTDUMP && g_fallback_calls == 0);

  reset();
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback, nullptr, 16384) == YZ_PATCH_V2_REJECTED);
  assert(g_prctl_calls == 0 && g_madvise_calls == 0 && g_fallback_calls == 0);

  reset();
  g_snap_ok = false;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback) == YZ_PATCH_V2_APPLIED);
  assert(g_prctl_calls == 0 && g_madvise_calls == 0 && g_fallback_calls == 1);

  reset();
  g_remap_ret = -ENOSYS;
  g_verify_ret = -ENOSYS;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback) == YZ_PATCH_V2_APPLIED);
  assert(g_prctl_calls == 2 && g_madvise_calls == 0 && g_fallback_calls == 1);

  reset();
  g_single_thread = false;
  assert(yukizygisk::detail::discard_text_cow_page_impl(
             target_addr, g_patched, g_saved, sizeof(g_patched), 4096,
             fake_prctl, fake_madvise, fake_read_snapshot, fake_single_threaded,
             fake_fallback) == YZ_PATCH_V2_REJECTED);
  assert(g_prctl_calls == 0 && g_madvise_calls == 0 && g_fallback_calls == 0);

  puts("PASS: text_cow_discard_test (-EXDEV P3S guard, remap fallback, errno "
       "preservation)");
  return 0;
}
