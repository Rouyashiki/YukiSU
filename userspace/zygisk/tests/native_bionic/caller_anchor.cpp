#include "check.hpp"

#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#if !defined(__arm__) && !defined(__aarch64__)
#define __aarch64__ 1
#define FIXTURE_HOST_AARCH64
#ifndef R_AARCH64_TLS_DTPMOD64
#define R_AARCH64_TLS_DTPMOD64 1028
#endif
#ifndef R_AARCH64_TLS_DTPREL64
#define R_AARCH64_TLS_DTPREL64 1029
#endif
#ifndef R_AARCH64_TLS_TPREL64
#define R_AARCH64_TLS_TPREL64 1030
#endif
#endif
#include "bionic_internal.hpp"
#include "internal/elf_arch.hpp"
#include "linker_syms.hpp"
#include "proc_maps.hpp"
#include <yukilinker.hpp>
#ifdef FIXTURE_HOST_AARCH64
#undef __aarch64__
#undef FIXTURE_HOST_AARCH64
#endif

using namespace yukilinker::bionic::detail;

static_assert(sizeof(ProcMapEntry{}.inode) >=
              sizeof(std::declval<struct stat>().st_ino));
static_assert(sizeof(ProcMapEntry{}.offset) == sizeof(uint64_t));

namespace {
ProcMaps real_maps() {
  ProcMaps maps;
  CHECK(scan_proc_maps(maps));
  return maps;
}

struct Image {
  int fd = -1;
  char directory[64] = "/tmp/yz-caller-XXXXXX";
  char path[96]{};
  void *memory = MAP_FAILED;
  uintptr_t base = 0;
  size_t size = 0;
  ElfW(Ehdr) *eh = nullptr;
  ElfW(Phdr) *ph = nullptr;
  yukilinker_c_bionic_identity identity;

  explicit Image(bool symbols) {
    const size_t page = sysconf(_SC_PAGESIZE);
    size = page * 2;
    CHECK(mkdtemp(directory) != nullptr);
    CHECK(snprintf(path, sizeof(path), "%s/%s", directory,
                   symbols ? "linker" : "libc.so") > 0);
    fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    memory = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED,
                  fd, 0);
    CHECK(memory != MAP_FAILED);
    initialize(symbols);
  }
  void initialize(bool symbols) {
    const size_t page = size / 2;
    base = reinterpret_cast<uintptr_t>(memory);
    eh = static_cast<ElfW(Ehdr) *>(memory);
    memcpy(eh->e_ident, ELFMAG, SELFMAG);
    eh->e_ident[EI_CLASS] = sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_version = EV_CURRENT;
    eh->e_machine = sizeof(void *) == 8 ? EM_AARCH64 : EM_ARM;
    eh->e_type = ET_DYN;
    eh->e_ehsize = sizeof(*eh);
    eh->e_phoff = sizeof(*eh);
    eh->e_phnum = 2;
    eh->e_phentsize = sizeof(ElfW(Phdr));
    ph = reinterpret_cast<ElfW(Phdr) *>(base + eh->e_phoff);
    ph[0].p_type = PT_LOAD;
    ph[0].p_flags = PF_R;
    ph[0].p_vaddr = page * 2;
    ph[0].p_filesz = ph[0].p_memsz = page;
    ph[0].p_align = page;
    ph[1] = ph[0];
    ph[1].p_flags = PF_R | PF_X;
    ph[1].p_vaddr += page;
    ph[1].p_offset = page;
    if (symbols) {
      eh->e_shoff = 512;
      eh->e_shnum = 3;
      eh->e_shentsize = sizeof(ElfW(Shdr));
      auto *sh = reinterpret_cast<ElfW(Shdr) *>(base + eh->e_shoff);
      sh[1].sh_type = SHT_DYNSYM;
      sh[1].sh_offset = 1024;
      sh[1].sh_size = 6 * sizeof(ElfW(Sym));
      sh[1].sh_entsize = sizeof(ElfW(Sym));
      sh[1].sh_link = 2;
      sh[2].sh_type = SHT_STRTAB;
      sh[2].sh_offset = 2048;
      char *names = reinterpret_cast<char *>(base + sh[2].sh_offset);
      auto *sym = reinterpret_cast<ElfW(Sym) *>(base + sh[1].sh_offset);
      size_t cursor = 1;
      const char *exports[] = {"__loader_android_dlopen_ext",
                               "__loader_dl_iterate_phdr", "__loader_dladdr",
                               "__loader_dlsym", "__loader_dlvsym"};
      for (size_t i = 0; i < 5; ++i) {
        sym[i + 1].st_name = cursor;
        strcpy(names + cursor, exports[i]);
        cursor += strlen(exports[i]) + 1;
        sym[i + 1].st_value = ph[1].p_vaddr + i * 4;
        sym[i + 1].st_size = 4;
        sym[i + 1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        sym[i + 1].st_shndx = 1;
      }
      sh[2].sh_size = cursor;
    }
    struct stat st{};
    CHECK(fstat(fd, &st) == 0);
    identity = {static_cast<uint64_t>(st.st_dev),
                static_cast<uint64_t>(st.st_ino)};
  }
  Image(const Image &) = delete;
  Image &operator=(const Image &) = delete;
  Image(Image &&) = delete;
  Image &operator=(Image &&) = delete;
  ~Image() {
    munmap(memory, size);
    close(fd);
    unlink(path);
    rmdir(directory);
  }
};

Image *linker_image;
Image *libc_image;
alignas(ElfW(Phdr)) char executable_image[4096];
Image *foreign_libc;
uintptr_t alias_base;
bool include_alias;
bool select_alias;
bool wrong_provider;
pid_t (*fixture_getpid)();
bool duplicate;
bool omit_libc;
bool wrong_dladdr;
bool resolver_error;
bool corrupt_after_find;
bool loader_error;
int internal_calls;
int wrapper_calls;
int expected_fd;
uintptr_t observed_caller;
bool fixture_host_compat_active;
bool fixture_fatal_appcompat_policy;
uint8_t fixture_compat_flag_value;
int fixture_appcompat_enable_calls;
int fixture_appcompat_disable_calls;
bool fixture_reenter_once;
bool (*fixture_open_compat_fn)(const char *, int, const android_dlextinfo *,
                               yukilinker_c_bionic_load_result &,
                               bool) noexcept;
yukilinker_c_bionic_caller_context fixture_ctx_for_reenter;
pthread_mutex_t fixture_dl_mutex;
pthread_mutex_t *fixture_dl_mutex_ptr;
const uint8_t *fixture_compat_flag_ptr;
void fixture_set_appcompat(bool enable) {
  fixture_compat_flag_value = enable ? 1 : 0;
  if (enable)
    ++fixture_appcompat_enable_calls;
  else
    ++fixture_appcompat_disable_calls;
}

unsigned long fixture_auxval(unsigned long key) {
  if (key == AT_BASE)
    return linker_image->base;
  if (key == AT_PHDR)
    return reinterpret_cast<uintptr_t>(executable_image);
  if (key == AT_PHNUM)
    return 3;
  if (key == AT_PHENT)
    return sizeof(ElfW(Phdr));
  return getauxval(key);
}

void initialize_executable() {
  memset(executable_image, 0, sizeof(executable_image));
  auto *ph = reinterpret_cast<ElfW(Phdr) *>(executable_image);
  ph[0].p_type = PT_PHDR;
  ph[1].p_type = PT_LOAD;
  ph[1].p_memsz = sizeof(executable_image);
  ph[2].p_type = PT_INTERP;
  ph[2].p_vaddr = 3 * sizeof(ElfW(Phdr));
  ph[2].p_filesz = strlen(linker_image->path) + 1;
  strcpy(executable_image + ph[2].p_vaddr, linker_image->path);
}
} // namespace

#define getauxval fixture_auxval
#include "caller_linker_under_test.inc"
#undef getauxval

namespace {
bool allow_early_iterate_stop = false;
int fixture_iterate(int (*callback)(dl_phdr_info *, size_t, void *),
                    void *data) {
  if (omit_libc)
    return 0;
  dl_phdr_info unrelated{};
  unrelated.dlpi_name = foreign_libc->path;
  if (allow_early_iterate_stop) {
    if (callback(&unrelated, sizeof(unrelated), data) != 0)
      return 1;
  } else {
    CHECK(callback(&unrelated, sizeof(unrelated), data) == 0);
  }
  if (include_alias) {
    dl_phdr_info alias{};
    alias.dlpi_name = libc_image->path;
    alias.dlpi_addr = alias_base - libc_image->ph[0].p_vaddr;
    alias.dlpi_phdr = reinterpret_cast<const ElfW(Phdr) *>(
        alias_base + libc_image->eh->e_phoff);
    alias.dlpi_phnum = libc_image->eh->e_phnum;
    if (callback(&alias, sizeof(alias), data) != 0)
      return 1;
  }
  dl_phdr_info info{};
  info.dlpi_name = libc_image->path;
  info.dlpi_addr = libc_image->base - libc_image->ph[0].p_vaddr;
  info.dlpi_phdr = libc_image->ph;
  info.dlpi_phnum = libc_image->eh->e_phnum;
  const int result = callback(&info, sizeof(info), data);
  return result == 0 && duplicate ? callback(&info, sizeof(info), data)
                                  : result;
}
int fixture_dladdr(const void *address, Dl_info *out) {
  const uintptr_t base = select_alias ? alias_base : libc_image->base;
  const uintptr_t code = code_address(reinterpret_cast<uintptr_t>(address));
  CHECK(code == base || code == base + (libc_image->size / 2));
  out->dli_fbase = reinterpret_cast<void *>(base + (wrong_dladdr ? 1 : 0));
  out->dli_fname = wrong_provider ? foreign_libc->path : libc_image->path;
  if (corrupt_after_find && code == libc_image->base)
    CHECK(mprotect(libc_image->memory, libc_image->size / 2, PROT_NONE) == 0);
  return 1;
}
void *fixture_open(const char *name, int flags, const android_dlextinfo *ext,
                   const void *caller) {
  ++internal_calls;
  CHECK(strcmp(name, "/logical/module.so") == 0);
  CHECK(flags == (RTLD_NOW | RTLD_LOCAL));
  CHECK(ext->flags == ANDROID_DLEXT_USE_LIBRARY_FD);
  CHECK(ext->library_fd == expected_fd && fcntl(expected_fd, F_GETFD) >= 0);
  observed_caller = reinterpret_cast<uintptr_t>(caller);
  if (fixture_reenter_once) {
    fixture_reenter_once = false;
    CHECK(fixture_compat_flag_value == 1);
    CHECK(fixture_open_compat_fn != nullptr);
    yukilinker_c_bionic_load_result nested{};
    nested.context = fixture_ctx_for_reenter;
    android_dlextinfo nested_ext = *ext;
    CHECK(fixture_open_compat_fn(name, flags, &nested_ext, nested, true));
    CHECK(nested.handle != nullptr);
    // Inner return must NOT clear app-compat while outer load is active.
    CHECK(fixture_compat_flag_value == 1);
  }
  if (loader_error) {
    dlopen("/yz-deliberately-absent-caller-test.so", RTLD_NOW);
    errno = ENOENT;
    return nullptr;
  }
  return reinterpret_cast<void *>(1);
}
void *fixture_wrapper(const char *path, int flags,
                      const android_dlextinfo *ext) {
  ++wrapper_calls;
  const auto before = internal_calls;
  auto *result = fixture_open(path, flags, ext, nullptr);
  internal_calls = before;
  return result;
}
void *fixture_lookup(void *, const char *, const void *) { return nullptr; }
void *fixture_lookup_version(void *, const char *, const char *, const void *) {
  return nullptr;
}
yukilinker_c_bionic_loader_api mock_api() {
  yukilinker_c_bionic_loader_api api{};
  api.open = fixture_open;
  api.iterate = fixture_iterate;
  api.address_info = fixture_dladdr;
  api.lookup = fixture_lookup;
  api.lookup_version = fixture_lookup_version;
  for (const auto &map : real_maps())
    if (map.start <= reinterpret_cast<uintptr_t>(fixture_open) &&
        map.end > reinterpret_cast<uintptr_t>(fixture_open))
      api.linker.identity = {static_cast<uint64_t>(map.dev),
                             static_cast<uint64_t>(map.inode)};
  size_t index = 0;
  for (const auto entry :
       {reinterpret_cast<uintptr_t>(fixture_open),
        reinterpret_cast<uintptr_t>(fixture_iterate),
        reinterpret_cast<uintptr_t>(fixture_dladdr),
        reinterpret_cast<uintptr_t>(fixture_lookup),
        reinterpret_cast<uintptr_t>(fixture_lookup_version)}) {
    for (const auto &map : real_maps())
      if (map.start <= code_address(entry) && map.end > code_address(entry))
        api.file_offsets[index] = map.offset + code_address(entry) - map.start;
    ++index;
  }
  CHECK(api.linker.identity.inode != 0);
  return api;
}
} // namespace

bool yukilinker::bionic::detail::resolve_loader(
    const ProcMaps &, yukilinker_c_bionic_loader_api &api,
    yukilinker_c_bionic_failure &failure) noexcept {
  if (resolver_error) {
    failure = {YUKILINKER_C_BIONIC_STAGE_LINKER,
               YUKILINKER_C_BIONIC_SYMBOL_UNAVAILABLE, 0};
    return false;
  }
  api = mock_api();
  return true;
}

#define CALLER_ANCHOR_HOST_COMPAT_HOOK 1
#define getpid fixture_getpid
#define android_dlopen_ext fixture_wrapper
#include "caller_native_under_test.inc"
#undef android_dlopen_ext
#undef getpid
#undef CALLER_ANCHOR_HOST_COMPAT_HOOK

int main() {
  ProcMapEntry wide_identity;
  wide_identity.dev = 1;
  wide_identity.inode = UINT64_C(0x100000002);
  CHECK(identity_matches({1, UINT64_C(0x100000002)}, wide_identity));
  CHECK(!identity_matches({1, 2}, wide_identity));
  Image linker(true), libc(false), foreign(false);
  linker_image = &linker;
  libc_image = &libc;
  foreign_libc = &foreign;
  void *alias =
      mmap(nullptr, libc.size, PROT_READ | PROT_EXEC, MAP_PRIVATE, libc.fd, 0);
  CHECK(alias != MAP_FAILED);
  alias_base = reinterpret_cast<uintptr_t>(alias);
  fixture_getpid = reinterpret_cast<pid_t (*)()>(libc.base + (libc.size / 2));
  expected_fd = libc.fd;
  initialize_executable();
  auto maps = real_maps();
  yukilinker_c_bionic_loader_api api{};
  yukilinker_c_bionic_failure failure{};
  CHECK(checked_resolve(maps, api, failure));
  CHECK(reinterpret_cast<uintptr_t>(api.open) ==
        linker.base + sysconf(_SC_PAGESIZE));
  CHECK(api.linker.bias != api.linker.base);
  auto *symbols = reinterpret_cast<ElfW(Sym) *>(linker.base + 1024);
  for (size_t i : {4U, 5U}) {
    const auto symbol = symbols[i];
    symbols[i].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_GNU_IFUNC);
    CHECK(!checked_resolve(maps, api, failure));
    symbols[i] = symbol;
  }
  const auto saved = symbols[1];
#if defined(__arm__)
  symbols[1].st_value |= 1;
  CHECK(checked_resolve(maps, api, failure));
  CHECK((reinterpret_cast<uintptr_t>(api.open) & 1) != 0);
  CHECK(api.file_offsets[0] == linker.size / 2);
  symbols[1] = saved;
  symbols[1].st_value += 2;
  CHECK(!checked_resolve(maps, api, failure));
  symbols[1] = saved;
#endif
  symbols[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_GNU_IFUNC);
  CHECK(!checked_resolve(maps, api, failure));
  symbols[1] = saved;
  symbols[1].st_name += strlen("__loader_");
  CHECK(!checked_resolve(maps, api, failure) &&
        failure.error == YUKILINKER_C_BIONIC_SYMBOL_UNAVAILABLE);
  symbols[1] = saved;
  symbols[1].st_name = UINT32_MAX;
  CHECK(!checked_resolve(maps, api, failure));
  symbols[1] = saved;
  symbols[1].st_value = UINTPTR_MAX;
  CHECK(!checked_resolve(maps, api, failure));
  symbols[1] = saved;
  symbols[2] = symbols[1];
  CHECK(!checked_resolve(maps, api, failure) &&
        failure.error == YUKILINKER_C_BIONIC_SYMBOL_AMBIGUOUS);
  symbols[2] = saved;
  symbols[2].st_name =
      saved.st_name + strlen("__loader_android_dlopen_ext") + 1;
  symbols[2].st_value += 4;
  symbols[1].st_value = linker.ph[0].p_vaddr;
  CHECK(!checked_resolve(maps, api, failure));
  symbols[1] = saved;
  const auto machine = linker.eh->e_machine;
  linker.eh->e_machine = EM_NONE;
  CHECK(!checked_resolve(maps, api, failure));
  linker.eh->e_machine = machine;
  const auto table = linker.eh->e_shoff;
  linker.eh->e_shoff = linker.size - 1;
  CHECK(!checked_resolve(maps, api, failure));
  linker.eh->e_shoff = table;
  for (auto &map : maps)
    if (map.start <= linker.base && map.end > linker.base)
      ++map.inode;
  CHECK(!checked_resolve(maps, api, failure) &&
        failure.error == YUKILINKER_C_BIONIC_IDENTITY_MISMATCH);
  CHECK(!checked_resolve({}, api, failure));
  CHECK(checked_resolve(real_maps(), api, failure));
  maps = real_maps();
  for (auto &map : maps)
    if (map.start <= linker.base && map.end > linker.base)
      map.perms &= ~PROT_EXEC;
  CHECK(!checked_resolve(maps, api, failure));

  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  ext.library_fd = libc.fd;
  const auto run = [&] {
    return yukilinker::bionic::load("/logical/module.so", RTLD_NOW | RTLD_LOCAL,
                                    ext);
  };
  auto result = run();
  CHECK(result.handle != nullptr && internal_calls == 1 && wrapper_calls == 0);
  CHECK(observed_caller == libc.base);
  CHECK(fcntl(libc.fd, F_GETFD) >= 0);
  include_alias = true;
  CHECK(run().handle != nullptr && observed_caller == libc.base);
  select_alias = true;
  fixture_getpid = reinterpret_cast<pid_t (*)()>(alias_base + (libc.size / 2));
  CHECK(run().handle != nullptr && observed_caller == alias_base);
  select_alias = false;
  include_alias = false;
  fixture_getpid = reinterpret_cast<pid_t (*)()>(libc.base + (libc.size / 2));
#if defined(__arm__)
  fixture_getpid =
      reinterpret_cast<pid_t (*)()>((libc.base + (libc.size / 2)) | 1);
  CHECK(run().handle != nullptr && observed_caller == libc.base);
#endif
  const int successful_calls = internal_calls;
  duplicate = true;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_ANCHOR_AMBIGUOUS);
  duplicate = false;
  omit_libc = true;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_ANCHOR_UNAVAILABLE);
  omit_libc = false;
  wrong_dladdr = true;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_IDENTITY_MISMATCH);
  wrong_dladdr = false;
  corrupt_after_find = true;
  CHECK(run().failure.stage == YUKILINKER_C_BIONIC_STAGE_REVALIDATE);
  CHECK(mprotect(libc.memory, libc.size / 2,
                 PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
  corrupt_after_find = false;
  resolver_error = true;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_SYMBOL_UNAVAILABLE);
  resolver_error = false;
  auto old_size = libc.ph[0].p_filesz;
  libc.ph[0].p_filesz = UINTPTR_MAX;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_INVALID_ELF);
  libc.ph[0].p_filesz = old_size;
  yukilinker_c_bionic_caller_context context{};
  maps = real_maps();
  for (auto &map : maps)
    if (map.start <= libc.base && map.end > libc.base)
      map.perms &= ~PROT_READ;
  CHECK(!find_caller(mock_api(), maps,
                     reinterpret_cast<const void *>(fixture_getpid), context,
                     failure));
  CHECK(find_caller(mock_api(), real_maps(),
                    reinterpret_cast<const void *>(fixture_getpid), context,
                    failure));
  ++context.api.file_offsets[0];
  CHECK(!validate_context(context, real_maps(), failure));
  CHECK(internal_calls == successful_calls && wrapper_calls == 0);
  loader_error = true;
  result = run();
  CHECK(result.failure.error == YUKILINKER_C_BIONIC_LOADER_FAILURE &&
        result.failure.system_error == ENOENT);
  dlerror();
  CHECK(std::string_view(result.loader_error).find("yz-deliberately-absent") !=
        std::string_view::npos);
  CHECK(wrapper_calls == 0);
  loader_error = false;
  wrong_provider = true;
  CHECK(run().failure.error == YUKILINKER_C_BIONIC_IDENTITY_MISMATCH &&
        wrapper_calls == 0);
  wrong_provider = false;
  uintptr_t address = 0;
  CHECK(!add_address(UINTPTR_MAX, 1, address));
  CHECK(!mapped_range(real_maps(), UINTPTR_MAX, 4, PROT_READ));
  // MTE-style anonymous PF_R|PF_W libc segment still passes find_caller,
  // while tampering a read-only segment identity fails with IDENTITY_MISMATCH.
  {
    const size_t pg = sysconf(_SC_PAGESIZE);
    ProcMaps src = real_maps();
    src.sort_by_start();
    uintptr_t gap = 0;
    const ProcMapEntry *entries = src.begin();
    for (size_t i = 0; i + 1 < src.size(); ++i) {
      if (entries[i].end >= libc.base + libc.size &&
          entries[i + 1].start > entries[i].end &&
          entries[i + 1].start - entries[i].end >= pg) {
        gap = entries[i].end;
        break;
      }
    }
    CHECK(gap != 0);
    ProcMapEntry anon_entry{};
    anon_entry.start = gap;
    anon_entry.end = gap + pg;
    anon_entry.perms = PROT_READ | PROT_WRITE;
    anon_entry.is_private = true;
    ProcMaps mte_maps;
    for (const auto &map : src)
      CHECK(mte_maps.push_back(map));
    CHECK(mte_maps.push_back(anon_entry));
    mte_maps.sort_by_start();
    const auto saved_ph2 = libc.ph[2];
    const auto saved_phnum = libc.eh->e_phnum;
    libc.ph[2] = libc.ph[0];
    libc.ph[2].p_flags = PF_R | PF_W;
    libc.ph[2].p_offset = 0;
    libc.ph[2].p_vaddr = libc.ph[0].p_vaddr + (gap - libc.base);
    libc.ph[2].p_filesz = libc.ph[2].p_memsz = pg;
    libc.eh->e_phnum = 3;
    CHECK(find_caller(mock_api(), mte_maps,
                      reinterpret_cast<const void *>(fixture_getpid), context,
                      failure));
    libc.ph[2].p_flags = PF_R;
    CHECK(!find_caller(mock_api(), mte_maps,
                       reinterpret_cast<const void *>(fixture_getpid), context,
                       failure) &&
          failure.error == YUKILINKER_C_BIONIC_IDENTITY_MISMATCH);
    libc.ph[2] = saved_ph2;
    libc.eh->e_phnum = saved_phnum;
  }
  // LinkerSyms alignment validation and SHN_ABS filtering on maps_ == nullptr.
  {
    const auto saved_shoff = linker.eh->e_shoff;
    linker.eh->e_shoff = saved_shoff + 1;
    {
      LinkerSyms bad_shoff;
      CHECK(!bad_shoff.init());
    }
    linker.eh->e_shoff = saved_shoff;
    auto *sh = reinterpret_cast<ElfW(Shdr) *>(linker.base + saved_shoff);
    const auto saved_type = sh[1].sh_type;
    const auto saved_sym_off = sh[1].sh_offset;
    sh[1].sh_type = SHT_SYMTAB;
    sh[1].sh_offset = saved_sym_off + 1;
    {
      LinkerSyms bad_sym_off;
      CHECK(!bad_sym_off.init());
    }
    sh[1].sh_offset = saved_sym_off;
    auto *sym = reinterpret_cast<ElfW(Sym) *>(linker.base + saved_sym_off);
    const auto saved_shndx = sym[1].st_shndx;
    sym[1].st_shndx = SHN_ABS;
    LinkerSyms sym_check;
    CHECK(sym_check.init());
    CHECK(sym_check.find("__loader_android_dlopen_ext") == 0);
    CHECK(sym_check.find("__loader_dl_iterate_phdr") != 0);
    // Only .__uniq. and .llvm. clone suffixes are accepted by LinkerSyms::find.
    const auto saved_sym2_name = sym[2].st_name;
    const auto saved_strsz = sh[2].sh_size;
    char *names = reinterpret_cast<char *>(linker.base + sh[2].sh_offset);
    const char *suffix_cases[] = {"__loader_dl_iterate_phdr.__uniq.123",
                                  "__loader_dl_iterate_phdr.llvm.456",
                                  "__loader_dl_iterate_phdr.part.0",
                                  "__loader_dl_iterate_phdr.cold",
                                  "__loader_dl_iterate_phdr.llvm.456.cold",
                                  "__loader_dl_iterate_phdr.__uniq.123.cfi"};
    const bool suffix_expect[] = {true, true, false, false, false, false};
    for (size_t i = 0; i < 6; ++i) {
      sym[2].st_name = static_cast<ElfW(Word)>(saved_strsz);
      const size_t slen = strlen(suffix_cases[i]) + 1;
      strcpy(names + saved_strsz, suffix_cases[i]);
      sh[2].sh_size = static_cast<ElfW(Xword)>(saved_strsz + slen);
      sym[1].st_shndx = SHN_ABS;
      LinkerSyms suffix_check;
      CHECK(suffix_check.init());
      CHECK((suffix_check.find("__loader_dl_iterate_phdr") != 0) ==
            suffix_expect[i]);
    }
    sym[2].st_name = saved_sym2_name;
    sh[2].sh_size = saved_strsz;
    sym[1].st_shndx = saved_shndx;
    sh[1].sh_type = saved_type;
  }
  CHECK(munmap(alias, libc.size) == 0);
  // Exercise FD-offset 4K precheck, sparse >2GiB offset, p_align==0/1 handling,
  // recursive constructor reentrancy, and stripped-symtab preservation.
  {
    char tmp_path[] = "/tmp/yz-offset-align-XXXXXX";
    const int off_fd = mkstemp(tmp_path);
    CHECK(off_fd >= 0);
    (void)unlink(tmp_path);
    auto write_elf = [&](off64_t base_off, ElfW(Xword) p_align) {
      ElfW(Ehdr) eh{};
      memcpy(eh.e_ident, ELFMAG, SELFMAG);
      eh.e_ident[EI_CLASS] = sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32;
      eh.e_ident[EI_DATA] = ELFDATA2LSB;
      eh.e_type = ET_DYN;
      eh.e_phoff = sizeof(eh);
      eh.e_phentsize = sizeof(ElfW(Phdr));
      eh.e_phnum = 1;
      ElfW(Phdr) ph{};
      ph.p_type = PT_LOAD;
      ph.p_memsz = 4096;
      ph.p_align = p_align;
      CHECK(pwrite64(off_fd, &eh, sizeof(eh), base_off) ==
            static_cast<ssize_t>(sizeof(eh)));
      CHECK(pwrite64(off_fd, &ph, sizeof(ph),
                     base_off + static_cast<off64_t>(sizeof(eh))) ==
            static_cast<ssize_t>(sizeof(ph)));
    };
    const char zip_hdr[4] = {'P', 'K', 3, 4};
    CHECK(pwrite64(off_fd, zip_hdr, sizeof(zip_hdr), 0) == sizeof(zip_hdr));
    write_elf(4096, 4096);
    android_dlextinfo off_ext{};
    off_ext.flags =
        ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET;
    off_ext.library_fd = off_fd;
    off_ext.library_fd_offset = 4096;
    CHECK(source_has_subpage_load_align(nullptr, &off_ext, 16384));
    write_elf(4096, 16384);
    CHECK(!source_has_subpage_load_align(nullptr, &off_ext, 16384));
    write_elf(4096, 0);
    CHECK(source_has_subpage_load_align(nullptr, &off_ext, 16384));
    write_elf(4096, 1);
    CHECK(source_has_subpage_load_align(nullptr, &off_ext, 16384));
    // Sparse offset > 2 GiB (exercises 64-bit pread64 path without truncation).
    const off64_t high_off = static_cast<off64_t>(0x80001000LL);
    write_elf(high_off, 4096);
    off_ext.library_fd_offset = high_off;
    CHECK(source_has_subpage_load_align(nullptr, &off_ext, 16384));
    close(off_fd);

    // Recursive constructor load with recursive dl_mutex + compat_flag.
    pthread_mutexattr_t attr;
    CHECK(pthread_mutexattr_init(&attr) == 0);
    CHECK(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == 0);
    CHECK(pthread_mutex_init(&fixture_dl_mutex, &attr) == 0);
    CHECK(pthread_mutexattr_destroy(&attr) == 0);
    fixture_host_compat_active = true;
    fixture_fatal_appcompat_policy = false;
    fixture_dl_mutex_ptr = &fixture_dl_mutex;
    fixture_compat_flag_ptr = &fixture_compat_flag_value;
    fixture_compat_flag_value = 0;
    fixture_appcompat_enable_calls = 0;
    fixture_appcompat_disable_calls = 0;
    fixture_reenter_once = true;
    yukilinker_c_bionic_load_result compat_res{};
    CHECK(yukilinker::bionic::prepare_caller(compat_res.context,
                                             compat_res.failure));
    fixture_ctx_for_reenter = compat_res.context;
    CHECK(open_with_16kb_appcompat("/logical/module.so", RTLD_NOW | RTLD_LOCAL,
                                   &ext, compat_res, true));
    CHECK(compat_res.handle != nullptr && !fixture_reenter_once);
    CHECK(fixture_appcompat_enable_calls == 1 &&
          fixture_appcompat_disable_calls == 1 &&
          fixture_compat_flag_value == 0);

    // Stripped symtab (compat_flag == nullptr, dl_mutex == nullptr):
    // non-fatal prechecked open defers to plain dlopen, preserving ART state.
    fixture_dl_mutex_ptr = nullptr;
    fixture_compat_flag_ptr = nullptr;
    fixture_compat_flag_value = 1;
    fixture_appcompat_enable_calls = 0;
    fixture_appcompat_disable_calls = 0;
    CHECK(!open_with_16kb_appcompat("/logical/module.so", RTLD_NOW | RTLD_LOCAL,
                                    &ext, compat_res, true));
    CHECK(fixture_appcompat_enable_calls == 0 &&
          fixture_appcompat_disable_calls == 0 &&
          fixture_compat_flag_value == 1);

    // Stripped symtab under fatal policy enables app-compat without blindly
    // disabling it on exit since the original flag value is unknown.
    fixture_fatal_appcompat_policy = true;
    fixture_compat_flag_value = 0;
    fixture_reenter_once = true;
    allow_early_iterate_stop = true;
    CHECK(open_with_16kb_appcompat("/logical/module.so", RTLD_NOW | RTLD_LOCAL,
                                   &ext, compat_res, true));
    allow_early_iterate_stop = false;
    CHECK(compat_res.handle != nullptr && !fixture_reenter_once);
    CHECK(fixture_appcompat_enable_calls == 2 &&
          fixture_appcompat_disable_calls == 0 &&
          fixture_compat_flag_value == 1);

    fixture_host_compat_active = false;
    fixture_fatal_appcompat_policy = false;
    pthread_mutex_destroy(&fixture_dl_mutex);
  }
  puts("PASS: checked linker, nonzero-bias anchor, bound libc instance, four "
       "arguments, no fallback, revalidation and borrowed FD");
}
