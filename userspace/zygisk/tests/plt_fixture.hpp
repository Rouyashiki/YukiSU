#pragma once

#include "connector_runtime.hpp"
#include "linker_runtime.hpp"
#include "native_bionic/check.hpp"
#include "process_maps.hpp"
#include <yukiconnector.hpp>

#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

struct PltFixture {
  void *library = nullptr;
  yukizygisk::MapInfo map;
  int (*call)() = nullptr;

  explicit PltFixture(const char *path) {
    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    CHECK(library != nullptr);
    call = reinterpret_cast<int (*)()>(dlsym(library, "fixture_call"));
    CHECK(call != nullptr && call() == 17);
    const auto address = reinterpret_cast<uintptr_t>(call);
    for (const auto &entry : yukizygisk::MapInfo::Scan()) {
      if (entry.start <= address && address < entry.end)
        map = entry;
    }
    CHECK(map.inode != 0);
  }
  ~PltFixture() { CHECK(dlclose(library) == 0); }
  PltFixture(const PltFixture &) = delete;
  PltFixture &operator=(const PltFixture &) = delete;

  yukiplt::NamedImage image() const {
    auto found = yukiplt::find_image_containing(reinterpret_cast<void *>(call));
    CHECK(found);
    return std::move(found.value());
  }
};

inline void write_fixture_slot(uintptr_t address, void *value) {
  const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  void *base = reinterpret_cast<void *>(address & ~(page - 1));
  CHECK(mprotect(base, page, PROT_READ | PROT_WRITE) == 0);
  __atomic_store_n(reinterpret_cast<void **>(address), value, __ATOMIC_RELEASE);
  CHECK(mprotect(base, page, PROT_READ) == 0);
}

// Glibc adjusts writable PT_DYNAMIC d_ptr tags in-place on dlopen, whereas
// custom YukiPLT views (instance_token != 0) expect link-relative d_ptr values.
struct ScopedCustomDynamicView {
  std::vector<std::pair<ElfW(Dyn) *, ElfW(Addr)>> saved;
  uintptr_t prot_base = 0;
  size_t prot_len = 0;

  explicit ScopedCustomDynamicView(const yukiplt::ImageView &img) {
#if defined(__GLIBC__) && !defined(__ANDROID__) && !defined(__riscv)
    const ElfW(Phdr) *dyn_ph = nullptr;
    uintptr_t seg_end = img.load_bias;
    for (size_t i = 0; i < img.phdr_count; ++i) {
      const auto &ph = img.phdr_table[i];
      if (ph.p_type == PT_LOAD) {
        const uintptr_t end = img.load_bias + ph.p_vaddr + ph.p_memsz;
        if (end > seg_end)
          seg_end = end;
      } else if (ph.p_type == PT_DYNAMIC) {
        dyn_ph = &ph;
      }
    }
    if (!dyn_ph || img.load_bias == 0)
      return;
    const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t dyn_addr = img.load_bias + dyn_ph->p_vaddr;
    prot_base = dyn_addr & ~(page - 1);
    prot_len =
        ((dyn_addr + dyn_ph->p_memsz + page - 1) & ~(page - 1)) - prot_base;
    CHECK(mprotect(reinterpret_cast<void *>(prot_base), prot_len,
                   PROT_READ | PROT_WRITE) == 0);
    auto *dyn = reinterpret_cast<ElfW(Dyn) *>(dyn_addr);
    const size_t count = dyn_ph->p_memsz / sizeof(ElfW(Dyn));
    for (size_t i = 0; i < count && dyn[i].d_tag != DT_NULL; ++i) {
      switch (dyn[i].d_tag) {
      case DT_HASH:
      case DT_PLTGOT:
      case DT_STRTAB:
      case DT_SYMTAB:
      case DT_RELA:
      case DT_REL:
      case DT_JMPREL:
      case DT_GNU_HASH:
      case DT_VERSYM:
        if (dyn[i].d_un.d_ptr >= img.load_bias && dyn[i].d_un.d_ptr < seg_end) {
          saved.emplace_back(&dyn[i], dyn[i].d_un.d_ptr);
          dyn[i].d_un.d_ptr -= img.load_bias;
        }
        break;
      default:
        break;
      }
    }
    CHECK(mprotect(reinterpret_cast<void *>(prot_base), prot_len, PROT_READ) ==
          0);
#else
    (void)img;
#endif
  }

  ~ScopedCustomDynamicView() {
    if (saved.empty())
      return;
    CHECK(mprotect(reinterpret_cast<void *>(prot_base), prot_len,
                   PROT_READ | PROT_WRITE) == 0);
    for (const auto &entry : saved)
      entry.first->d_un.d_ptr = entry.second;
    CHECK(mprotect(reinterpret_cast<void *>(prot_base), prot_len, PROT_READ) ==
          0);
  }

  ScopedCustomDynamicView(const ScopedCustomDynamicView &) = delete;
  ScopedCustomDynamicView &operator=(const ScopedCustomDynamicView &) = delete;
  ScopedCustomDynamicView(ScopedCustomDynamicView &&) = delete;
  ScopedCustomDynamicView &operator=(ScopedCustomDynamicView &&) = delete;
};
