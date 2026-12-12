#include "native_bionic/check.hpp"
#include "process_maps.hpp"
#include "text_cow_discard.hpp"
#include "uapi/yukizygisk.h"
#include <yukiihook.h>
#include <yukiplt.hpp>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

struct SmapsEntry {
  bool found = false;
  std::string perms;
  size_t shared_clean = 0;
  size_t shared_dirty = 0;
  size_t private_clean = 0;
  size_t private_dirty = 0;
  size_t anonymous = 0;
};

bool parse_smaps_kb(const char *line, const char *prefix, size_t &out) {
  const size_t prefix_len = std::strlen(prefix);
  if (std::strncmp(line, prefix, prefix_len) != 0)
    return false;
  const char *p = line + prefix_len;
  while (*p == ' ' || *p == '\t')
    ++p;
  unsigned long long kb = 0;
  const char *end = line + std::strlen(line);
  const auto res = std::from_chars(p, end, kb, 10);
  if (res.ec != std::errc{})
    return false;
  out = static_cast<size_t>(kb) * 1024U;
  return true;
}

bool parse_vma_smaps(uintptr_t target, SmapsEntry &out) {
  out = {};
  FILE *f = std::fopen("/proc/self/smaps", "re");
  if (f == nullptr)
    return false;
  char line[512];
  bool in_target = false;
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    char *dash = std::strchr(line, '-');
    char *space = std::strchr(line, ' ');
    if (dash != nullptr && space != nullptr && dash < space) {
      uintptr_t start = 0;
      uintptr_t end = 0;
      const auto r1 = std::from_chars(line, dash, start, 16);
      const auto r2 = std::from_chars(dash + 1, space, end, 16);
      if (r1.ec == std::errc{} && r1.ptr == dash && r2.ec == std::errc{} &&
          r2.ptr == space) {
        if (in_target)
          break;
        if (target >= start && target < end && std::strlen(space + 1) >= 4) {
          in_target = true;
          out.found = true;
          out.perms.assign(space + 1, 4);
        }
        continue;
      }
    }
    if (!in_target)
      continue;
    (void)(parse_smaps_kb(line, "Shared_Clean:", out.shared_clean) ||
           parse_smaps_kb(line, "Shared_Dirty:", out.shared_dirty) ||
           parse_smaps_kb(line, "Private_Clean:", out.private_clean) ||
           parse_smaps_kb(line, "Private_Dirty:", out.private_dirty) ||
           parse_smaps_kb(line, "Anonymous:", out.anonymous));
  }
  std::fclose(f);
  return out.found;
}

bool read_pagemap_entry(uintptr_t addr, uint64_t &entry) {
  const long ps_raw = sysconf(_SC_PAGESIZE);
  if (ps_raw <= 0)
    return false;
  const size_t page_size = static_cast<size_t>(ps_raw);
  const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  const off64_t off = static_cast<off64_t>((addr / page_size) * sizeof(entry));
  const ssize_t n = pread64(fd, &entry, sizeof(entry), off);
  close(fd);
  return n == static_cast<ssize_t>(sizeof(entry));
}

constexpr uint64_t kPmMmapExclusive = uint64_t{1} << 56;
constexpr uint64_t kPmFile = uint64_t{1} << 61;
constexpr uint64_t kPmPresent = uint64_t{1} << 63;

int (*g_orig_fixture_value)() = nullptr;
int hook_fixture_value() {
  return g_orig_fixture_value != nullptr ? g_orig_fixture_value() + 82 : 99;
}

template <typename Fn> void run_in_fork(Fn &&fn) {
  CHECK(yukiplt::prepare_fork().ok());
  CHECK(yukiihook_c_prepare_fork() == YUKIIHOOK_C_SUCCESS);
  const pid_t pid = fork();
  if (pid < 0) {
    (void)yukiihook_c_after_fork_parent();
    (void)yukiplt::after_fork_parent();
    CHECK(false);
  }
  if (pid == 0) {
    CHECK(yukiplt::after_fork_child().ok());
    CHECK(yukiihook_c_after_fork_child() == YUKIIHOOK_C_SUCCESS);
    fn();
    _exit(0);
  }
  CHECK(yukiihook_c_after_fork_parent() == YUKIIHOOK_C_SUCCESS);
  CHECK(yukiplt::after_fork_parent().ok());
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

} // namespace

int main(int argc, char **argv) {
  CHECK(argc >= 2);
  void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  CHECK(library != nullptr);
  auto call = reinterpret_cast<int (*)()>(dlsym(library, "fixture_call"));
  CHECK(call != nullptr && call() == 17);

  auto image = yukiplt::find_image_containing(reinterpret_cast<void *>(call));
  CHECK(image);
  const auto imp = yukiplt::find_import_named(image.value(), {"fixture_value"});
  CHECK(imp && imp.value().import.slot_address != 0);
  const uintptr_t slot_addr = imp.value().import.slot_address;

  const long ps_raw = sysconf(_SC_PAGESIZE);
  CHECK(ps_raw > 0);
  const size_t page_size = static_cast<size_t>(ps_raw);

  // 1. Parent-installed and parent-retired PLT hook leaves 0 child RELRO COW.
  yukiplt::MapsCache cache;
  CHECK(cache.capture().ok());
  const yukiplt::HookRequest req{
      "fixture_value", reinterpret_cast<void *>(hook_fixture_value),
      reinterpret_cast<void **>(&g_orig_fixture_value)};
  auto hooked =
      yukiplt::hook_batch_nonnull_named_cached(cache, image.value(), &req, 1);
  CHECK(hooked.ok());
  CHECK(call() == 99);
  CHECK(yukiplt::unhook_cached(cache, hooked.handle).ok());
  CHECK(call() == 17);

  run_in_fork([&]() {
    const volatile uintptr_t slot_val =
        *reinterpret_cast<const volatile uintptr_t *>(slot_addr);
    CHECK(slot_val != 0);
    SmapsEntry smaps;
    CHECK(parse_vma_smaps(slot_addr, smaps));
    CHECK(smaps.perms == "r--p");
    CHECK(smaps.private_dirty == 0);
    CHECK(smaps.private_clean == 0);
    uint64_t pagemap = 0;
    CHECK(read_pagemap_entry(slot_addr, pagemap));
    CHECK((pagemap & kPmPresent) != 0);
    CHECK((pagemap & kPmMmapExclusive) == 0);
  });

  // 2. Control: child-side PLT unhook triggers RELRO Private_Dirty + exclusive.
  CHECK(cache.capture().ok());
  hooked =
      yukiplt::hook_batch_nonnull_named_cached(cache, image.value(), &req, 1);
  CHECK(hooked.ok());
  CHECK(call() == 99);

  run_in_fork([&]() {
    CHECK(yukiplt::unhook_cached(cache, hooked.handle).ok());
    CHECK(call() == 17);
    SmapsEntry smaps;
    CHECK(parse_vma_smaps(slot_addr, smaps));
    CHECK(smaps.perms == "r--p");
    CHECK(smaps.private_dirty >= page_size);
    uint64_t pagemap = 0;
    CHECK(read_pagemap_entry(slot_addr, pagemap));
    CHECK((pagemap & kPmPresent) != 0);
    CHECK((pagemap & kPmMmapExclusive) != 0);
  });

  CHECK(yukiplt::unhook_cached(cache, hooked.handle).ok());
  CHECK(call() == 17);

  // 3. Text COW discard via yukizygisk::discard_text_cow_page.
  const uintptr_t text_addr = reinterpret_cast<uintptr_t>(call);
  const uintptr_t text_page =
      text_addr & ~(static_cast<uintptr_t>(page_size) - 1U);
  const size_t text_off = text_addr - text_page;
  CHECK(text_off <= page_size - 4U);

  uint8_t saved[4]{};
  uint8_t patched[4]{};
  std::memcpy(saved, reinterpret_cast<const void *>(text_addr), sizeof(saved));
  for (size_t i = 0; i < sizeof(saved); ++i)
    patched[i] = static_cast<uint8_t>(saved[i] ^ 0xffU);

  // Pin the clean file page in a sibling before parent COWs it, matching
  // Zygote.
  int ack_pipe[2]{-1, -1};
  int hold_pipe[2]{-1, -1};
  CHECK(pipe(ack_pipe) == 0 && pipe(hold_pipe) == 0);
  const pid_t clean_holder = fork();
  CHECK(clean_holder >= 0);
  if (clean_holder == 0) {
    close(ack_pipe[0]);
    close(hold_pipe[1]);
    const volatile uint8_t b =
        *reinterpret_cast<const volatile uint8_t *>(text_addr);
    (void)b;
    const uint8_t ready = 1;
    CHECK(write(ack_pipe[1], &ready, 1) == 1);
    close(ack_pipe[1]);
    uint8_t done = 0;
    (void)read(hold_pipe[0], &done, 1);
    close(hold_pipe[0]);
    _exit(0);
  }
  close(ack_pipe[1]);
  close(hold_pipe[0]);
  uint8_t ready = 0;
  CHECK(read(ack_pipe[0], &ready, 1) == 1 && ready == 1);
  close(ack_pipe[0]);

  CHECK(mprotect(reinterpret_cast<void *>(text_page), page_size,
                 PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
  std::memcpy(reinterpret_cast<void *>(text_addr), patched, sizeof(patched));
  CHECK(mprotect(reinterpret_cast<void *>(text_page), page_size,
                 PROT_READ | PROT_EXEC) == 0);

  run_in_fork([&]() {
    SmapsEntry before;
    CHECK(parse_vma_smaps(text_addr, before));
    CHECK(before.perms == "r-xp");
    CHECK(before.shared_dirty >= page_size ||
          before.private_dirty >= page_size);
    CHECK(before.anonymous >= page_size);

    CHECK(yukizygisk::discard_text_cow_page(
              text_addr, patched, saved, sizeof(patched),
              yukiihook_c_userspace_discard_cow) == YZ_PATCH_V2_APPLIED);
    CHECK(std::memcmp(reinterpret_cast<const void *>(text_addr), saved,
                      sizeof(saved)) == 0);

    SmapsEntry after;
    CHECK(parse_vma_smaps(text_addr, after));
    CHECK(after.perms == "r-xp");
    CHECK(after.shared_dirty == 0);
    CHECK(after.private_dirty == 0);
    CHECK(after.private_clean == 0);
    CHECK(after.anonymous == 0);

    uint64_t pagemap = 0;
    CHECK(read_pagemap_entry(text_addr, pagemap));
    CHECK((pagemap & kPmPresent) != 0);
    CHECK((pagemap & kPmFile) != 0);
    CHECK((pagemap & kPmMmapExclusive) == 0);
  });

  // 4. Negative: mismatch on patched bytes is rejected without touching page.
  run_in_fork([&]() {
    uint8_t wrong[4]{};
    std::memcpy(wrong, patched, sizeof(wrong));
    wrong[0] ^= 0x01U;
    CHECK(yukizygisk::discard_text_cow_page(
              text_addr, wrong, saved, sizeof(wrong),
              yukiihook_c_userspace_discard_cow) == YZ_PATCH_V2_REJECTED);
    CHECK(std::memcmp(reinterpret_cast<const void *>(text_addr), patched,
                      sizeof(patched)) == 0);
  });

  // 5. Negative: unrelated dirty byte on same page is rejected.
  run_in_fork([&]() {
    const uintptr_t other_addr =
        (text_off + 8U <= page_size) ? (text_addr + 4U) : (text_addr - 4U);
    CHECK(mprotect(reinterpret_cast<void *>(text_page), page_size,
                   PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
    auto *other = reinterpret_cast<volatile uint8_t *>(other_addr);
    *other = static_cast<uint8_t>(*other ^ 0xffU);
    CHECK(mprotect(reinterpret_cast<void *>(text_page), page_size,
                   PROT_READ | PROT_EXEC) == 0);

    CHECK(yukizygisk::discard_text_cow_page(
              text_addr, patched, saved, sizeof(patched),
              yukiihook_c_userspace_discard_cow) == YZ_PATCH_V2_REJECTED);
    CHECK(std::memcmp(reinterpret_cast<const void *>(text_addr), patched,
                      sizeof(patched)) == 0);
  });

  // 6. Negative: multithreaded process is rejected.
  run_in_fork([&]() {
    std::atomic<bool> ready_flag{false};
    std::atomic<bool> stop_flag{false};
    std::thread worker([&]() {
      ready_flag.store(true, std::memory_order_release);
      while (!stop_flag.load(std::memory_order_acquire))
        usleep(1000);
    });
    while (!ready_flag.load(std::memory_order_acquire))
      usleep(1000);

    CHECK(yukizygisk::discard_text_cow_page(
              text_addr, patched, saved, sizeof(patched),
              yukiihook_c_userspace_discard_cow) == YZ_PATCH_V2_REJECTED);
    stop_flag.store(true, std::memory_order_release);
    worker.join();
    CHECK(std::memcmp(reinterpret_cast<const void *>(text_addr), patched,
                      sizeof(patched)) == 0);
  });

  close(hold_pipe[1]);
  int holder_status = 0;
  CHECK(waitpid(clean_holder, &holder_status, 0) == clean_holder);
  CHECK(WIFEXITED(holder_status) && WEXITSTATUS(holder_status) == 0);

  CHECK(madvise(reinterpret_cast<void *>(text_page), page_size,
                MADV_DONTNEED) == 0);
  __builtin___clear_cache(reinterpret_cast<char *>(text_addr),
                          reinterpret_cast<char *>(text_addr + sizeof(saved)));
  CHECK(call() == 17);

  // 7. Verify STEALTH default pool VMA naming is disabled and image dynsym
  // resolution works.
  {
    yukiihook_c_pool_policy pol{};
    pol.struct_size = sizeof(pol);
    CHECK(yukiihook_c_get_pool_policy(&pol) == YUKIIHOOK_C_SUCCESS);
    CHECK(pol.name_vmas == 0U && pol.vma_name[0] == '\0');

    struct PhdrCtx {
      uintptr_t needle;
      yukiihook_c_image_view view;
      bool found;
    } ctx{reinterpret_cast<uintptr_t>(call), {}, false};
    dl_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *raw) -> int {
          auto *c = static_cast<PhdrCtx *>(raw);
          if (info == nullptr || info->dlpi_phdr == nullptr)
            return 0;
          const uintptr_t bias = static_cast<uintptr_t>(info->dlpi_addr);
          for (size_t i = 0; i < info->dlpi_phnum; ++i) {
            const auto &ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
              continue;
            const uintptr_t lo = bias + static_cast<uintptr_t>(ph.p_vaddr);
            const uintptr_t hi = lo + static_cast<uintptr_t>(ph.p_memsz);
            if (c->needle >= lo && c->needle < hi) {
              c->view.struct_size = sizeof(c->view);
              c->view.flags = YUKIIHOOK_C_IMAGE_FLAG_SYSTEM;
              c->view.load_bias = bias;
              c->view.program_headers = info->dlpi_phdr;
              c->view.program_header_count =
                  static_cast<size_t>(info->dlpi_phnum);
              c->view.name = info->dlpi_name;
              c->found = true;
              return 1;
            }
          }
          return 0;
        },
        &ctx);
    CHECK(ctx.found);
    yukiihook_c_symbol_info sym_info{};
    sym_info.struct_size = sizeof(sym_info);
    CHECK(yukiihook_c_resolve_image_symbol(&ctx.view, "fixture_call", nullptr,
                                           YUKIIHOOK_C_RESOLVE_DYNSYM,
                                           &sym_info) == YUKIIHOOK_C_SUCCESS);
    CHECK(sym_info.address == reinterpret_cast<void *>(call));

    CHECK(yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_RESOLVER) == 1);
    CHECK(yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_GNU_DEBUGDATA) == 1);
    CHECK(yukiihook_c_has_feature(YUKIIHOOK_C_FEATURE_SYMBOL_HOOK) == 0);

    size_t owned_before = 0U;
    CHECK(yukiihook_c_enumerate_owned_mappings(nullptr, 0U, &owned_before) ==
          YUKIIHOOK_C_SUCCESS);
    struct EnumState {
      void *want;
      bool found;
      size_t count;
    } est{reinterpret_cast<void *>(call), false, 0U};
    CHECK(yukiihook_c_enumerate_image_symbols(
              &ctx.view,
              YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_SYMTAB |
                  YUKIIHOOK_C_RESOLVE_DEBUGDATA | YUKIIHOOK_C_RESOLVE_NO_CACHE,
              [](const yukiihook_c_symbol_info *info, const char *name,
                 const char *, void *raw) -> int {
                auto *s = static_cast<EnumState *>(raw);
                if (info == nullptr || name == nullptr || s == nullptr)
                  return 1;
                ++s->count;
                if (std::strcmp(name, "fixture_call") == 0) {
                  CHECK(info->address == s->want);
                  s->found = true;
                }
                return 0;
              },
              &est) == YUKIIHOOK_C_SUCCESS);
    CHECK(est.found && est.count >= 1U);
    size_t owned_after = 99U;
    CHECK(yukiihook_c_enumerate_owned_mappings(nullptr, 0U, &owned_after) ==
              YUKIIHOOK_C_SUCCESS &&
          owned_after == owned_before);
  }

  CHECK(dlclose(library) == 0);
  std::puts("PASS: relro_cow_test (RELRO 0 COW + text COW discard)");
  return 0;
}
