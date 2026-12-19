#include <cassert>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace {
size_t g_test_page_size = 4096;
const char *g_fake_maps_path = nullptr;

struct ReclaimCall {
  uintptr_t addr = 0;
  size_t len = 0;
  int op = 0;
};
std::vector<ReclaimCall> g_madvise_calls;
std::vector<ReclaimCall> g_mprotect_calls;

int g_open_call_count = 0;
int g_fail_open_on_call = 0;

int test_open(const char *path, int flags) {
  if (g_fake_maps_path != nullptr && strcmp(path, "/proc/self/maps") == 0) {
    ++g_open_call_count;
    if (g_fail_open_on_call != 0 && g_open_call_count == g_fail_open_on_call) {
      errno = EACCES;
      return -1;
    }
    return ::open(g_fake_maps_path, flags);
  }
  return ::open(path, flags);
}

int test_madvise(void *addr, size_t len, int advice) {
  g_madvise_calls.push_back({reinterpret_cast<uintptr_t>(addr), len, advice});
  return 0;
}

int test_mprotect(void *addr, size_t len, int prot) {
  g_mprotect_calls.push_back({reinterpret_cast<uintptr_t>(addr), len, prot});
  return 0;
}

void write_maps_fixture(const char *path, const char *content) {
  FILE *fp = fopen(path, "w");
  assert(fp != nullptr);
  const size_t len = strlen(content);
  assert(fwrite(content, 1, len, fp) == len);
  assert(fclose(fp) == 0);
}
} // namespace

namespace yukilinker::bionic::detail {
namespace {
size_t page_size() { return g_test_page_size; }
uintptr_t page_down(uintptr_t addr, size_t pg) {
  return addr & ~(static_cast<uintptr_t>(pg) - 1U);
}
uintptr_t page_up(uintptr_t addr, size_t pg) {
  return (addr + pg - 1U) & ~(static_cast<uintptr_t>(pg) - 1U);
}
void log_error(const char *, ...) noexcept {}
#define open test_open
#define madvise test_madvise
#define mprotect test_mprotect
#include "cfi_shadow_under_test.inc"
#undef mprotect
#undef madvise
#undef open
} // namespace yukilinker::bionic::detail

int main() {
  char maps_path[] = "/tmp/cfi_shadow_test_XXXXXX";
  const int tmp_fd = mkstemp(maps_path);
  assert(tmp_fd >= 0);
  close(tmp_fd);
  g_fake_maps_path = maps_path;

  // 1. Multi-VMA contiguous aggregation and adjacent r--p span coalescing.
  write_maps_fixture(
      maps_path, "10000000-10002000 ---p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10002000-10004000 r--p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10004000-10006000 r--p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10006000-10010000 ---p 00000000 00:00 0 [anon:cfi shadow]\n");
  yukilinker::bionic::detail::CfiShadowMap map{};
  assert(yukilinker::bionic::detail::scan_cfi_shadow(map));
  assert(map.base == 0x10000000U && map.end == 0x10010000U);
  assert(map.readable_count == 1);
  assert(map.readable[0].start == 0x10002000U &&
         map.readable[0].end == 0x10006000U);

  // Split r--p spans separated by ---p guard stay separate.
  write_maps_fixture(
      maps_path, "10000000-10001000 ---p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10001000-10002000 r--p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10002000-10003000 ---p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10003000-10005000 r--p 00000000 00:00 0 [anon:cfi shadow]\n");
  assert(yukilinker::bionic::detail::scan_cfi_shadow(map));
  assert(map.readable_count == 2);

  // Non-adjacent shadow VMAs fail validation instead of silently slicing.
  write_maps_fixture(
      maps_path, "10000000-10001000 ---p 00000000 00:00 0 [anon:cfi shadow]\n"
                 "10002000-10003000 r--p 00000000 00:00 0 [anon:cfi shadow]\n");
  assert(!yukilinker::bionic::detail::scan_cfi_shadow(map));

  // Line parser rejects missing delimiter, shared mappings, and inverted ends.
  yukilinker::bionic::detail::CfiShadowSpan span{};
  auto parse_line = [&](const char *line) {
    return yukilinker::bionic::detail::parse_cfi_shadow_line(line, strlen(line),
                                                             span);
  };
  assert(
      !parse_line("10000000-10001000 r--p 00000000 00:00 0[anon:cfi shadow]"));
  assert(parse_line(
      "10000000-10001000 r--s 00000000 00:00 0 [anon:cfi shadow]\r\n"));
  assert(span.prot == -1);
  assert(
      !parse_line("10002000-10001000 r--p 00000000 00:00 0 [anon:cfi shadow]"));

  // 2. 4 KB page reclaim: reclaim all-zero page, preserve non-zero page, skip
  // ---p.
  g_test_page_size = 4096;
  const size_t total4 = 6 * g_test_page_size;
  void *buf4 = mmap(nullptr, total4, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf4 != MAP_FAILED);
  memset(buf4, 0, total4);
  const uintptr_t base4 = reinterpret_cast<uintptr_t>(buf4);
  reinterpret_cast<uint16_t *>(base4 + 2 * g_test_page_size)[0] = 0x1234U;
  char fixture[1024];
  snprintf(fixture, sizeof(fixture),
           "%" PRIxPTR "-%" PRIxPTR " ---p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR " r--p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR
           " ---p 00000000 00:00 0 [anon:cfi shadow]\n",
           base4, base4 + g_test_page_size, base4 + g_test_page_size,
           base4 + 3 * g_test_page_size, base4 + 3 * g_test_page_size,
           base4 + total4);
  write_maps_fixture(maps_path, fixture);

  g_madvise_calls.clear();
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(0x20000000U, 0x20040000U);
  assert(g_madvise_calls.size() == 1 &&
         g_madvise_calls[0].addr == base4 + g_test_page_size &&
         g_madvise_calls[0].len == g_test_page_size &&
         g_madvise_calls[0].op == MADV_DONTNEED);
  assert(g_mprotect_calls.size() == 1 &&
         g_mprotect_calls[0].addr == base4 + g_test_page_size &&
         g_mprotect_calls[0].len == g_test_page_size &&
         g_mprotect_calls[0].op == PROT_NONE);
  assert(reinterpret_cast<const uint16_t *>(base4 + 2 * g_test_page_size)[0] ==
         0x1234U);

  // Skip ---p pages and ignore empty/overflow ranges.
  g_madvise_calls.clear();
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(0, 0x1000U);
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(0x1000U, 0);
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(UINTPTR_MAX - 0xfffU,
                                                      0x2000U);
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(0x60000000U, 0x1000U);
  assert(g_madvise_calls.empty() && g_mprotect_calls.empty());
  assert(munmap(buf4, total4) == 0);

#if UINTPTR_MAX > UINT32_MAX
  // 3. 16 KB page alignment and selective reclamation.
  g_test_page_size = 16384;
  const size_t total16 = 6 * g_test_page_size;
  void *buf16 = mmap(nullptr, total16, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf16 != MAP_FAILED);
  memset(buf16, 0, total16);
  const uintptr_t raw16 = reinterpret_cast<uintptr_t>(buf16);
  const uintptr_t base16 =
      (raw16 + g_test_page_size - 1) & ~(g_test_page_size - 1);
  reinterpret_cast<uint16_t *>(base16 + 2 * g_test_page_size)[0] = 0x5678U;
  snprintf(fixture, sizeof(fixture),
           "%" PRIxPTR "-%" PRIxPTR " ---p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR " r--p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR
           " ---p 00000000 00:00 0 [anon:cfi shadow]\n",
           base16, base16 + g_test_page_size, base16 + g_test_page_size,
           base16 + 3 * g_test_page_size, base16 + 3 * g_test_page_size,
           base16 + 4 * g_test_page_size);
  write_maps_fixture(maps_path, fixture);

  g_madvise_calls.clear();
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::reclaim_cfi_shadow_impl(uintptr_t{0x80000000U},
                                                      size_t{0x80040000U});
  assert(g_madvise_calls.size() == 1 &&
         g_madvise_calls[0].addr == base16 + g_test_page_size &&
         g_madvise_calls[0].len == g_test_page_size &&
         g_madvise_calls[0].op == MADV_DONTNEED);
  assert(g_mprotect_calls.size() == 1 &&
         g_mprotect_calls[0].addr == base16 + g_test_page_size &&
         g_mprotect_calls[0].len == g_test_page_size &&
         g_mprotect_calls[0].op == PROT_NONE);
  assert(reinterpret_cast<const uint16_t *>(base16 + 2 * g_test_page_size)[0] ==
         0x5678U);
  assert(munmap(buf16, total16) == 0);
#endif

  unlink(maps_path);
  // 4. sync_cfi_shadow_impl: 0xFFFFU unaligned rejection, aligned/unaligned
  // collision rejection, rescan-failure fail-closed, and valid copy.
  char sync_maps_path[] = "/tmp/cfi_shadow_sync_XXXXXX";
  const int sync_fd = mkstemp(sync_maps_path);
  assert(sync_fd >= 0);
  close(sync_fd);
  g_fake_maps_path = sync_maps_path;
  g_test_page_size = 4096;
  const size_t sync_total = 4 * g_test_page_size;
  void *sync_buf = mmap(nullptr, sync_total, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(sync_buf != MAP_FAILED);
  memset(sync_buf, 0, sync_total);
  const uintptr_t sbase = reinterpret_cast<uintptr_t>(sync_buf);
  const uintptr_t rstart = sbase + g_test_page_size;
  const uintptr_t rend = sbase + 3 * g_test_page_size;
  snprintf(fixture, sizeof(fixture),
           "%" PRIxPTR "-%" PRIxPTR " ---p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR " r--p 00000000 00:00 0 [anon:cfi shadow]\n"
           "%" PRIxPTR "-%" PRIxPTR
           " ---p 00000000 00:00 0 [anon:cfi shadow]\n",
           sbase, rstart, rstart, rend, rend, sbase + sync_total);
  write_maps_fixture(sync_maps_path, fixture);
  auto *slots = reinterpret_cast<uint16_t *>(sbase);
  const uintptr_t src_addr = uintptr_t{0x20000000U};
  const size_t src_idx = (src_addr >> 18);
  const uintptr_t dst_aligned = uintptr_t{0x20040000U};
  const size_t dst_aligned_idx = (dst_aligned >> 18);
  const uintptr_t dst_unaligned = uintptr_t{0x20041000U};
  const size_t dst_unaligned_idx = (dst_unaligned >> 18);
  // 4a. 0xFFFFU with unaligned delta rejected.
  memset(sync_buf, 0, sync_total);
  slots[src_idx] = 0xFFFFU;
  g_mprotect_calls.clear();
  g_open_call_count = g_fail_open_on_call = 0;
  yukilinker::bionic::detail::sync_cfi_shadow_impl(src_addr, dst_unaligned,
                                                   0x1000U);
  assert(g_mprotect_calls.empty() && slots[dst_unaligned_idx] == 0);
  // 4b. Occupied destination rejected for BOTH aligned and unaligned new_start.
  slots[src_idx] = 1U;
  slots[dst_aligned_idx] = 0x2222U;
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::sync_cfi_shadow_impl(src_addr, dst_aligned,
                                                   0x40000U);
  assert(g_mprotect_calls.empty() && slots[dst_aligned_idx] == 0x2222U);
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::sync_cfi_shadow_impl(src_addr, dst_unaligned,
                                                   0x1000U);
  assert(g_mprotect_calls.empty() && slots[dst_unaligned_idx] == 0x2222U);
  // 4c. Destination rescan failure fails closed without touching memory.
  slots[dst_aligned_idx] = 0;
  g_mprotect_calls.clear();
  g_open_call_count = 0;
  g_fail_open_on_call = 2;
  yukilinker::bionic::detail::sync_cfi_shadow_impl(src_addr, dst_aligned,
                                                   0x40000U);
  g_fail_open_on_call = 0;
  assert(g_mprotect_calls.empty() && slots[dst_aligned_idx] == 0);
  // 4d. Valid non-overlapping aligned copy succeeds and restores PROT_READ.
  g_mprotect_calls.clear();
  yukilinker::bionic::detail::sync_cfi_shadow_impl(src_addr, dst_aligned,
                                                   0x40000U);
  assert(g_mprotect_calls.size() == 2 &&
         g_mprotect_calls[0].op == (PROT_READ | PROT_WRITE) &&
         g_mprotect_calls[1].op == PROT_READ && slots[dst_aligned_idx] == 1U);
  assert(munmap(sync_buf, sync_total) == 0);
  unlink(sync_maps_path);
  puts("PASS: cfi_shadow_test (multi-VMA parsing, 4K/16K zero-page reclaim, "
       "sync guards)");
  return 0;
}
