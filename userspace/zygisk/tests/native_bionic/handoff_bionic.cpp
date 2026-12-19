#include "handoff_control.hpp"
#include "kernel/feature/yukizygisk/native_stub.h"
#include "uapi/yukizygisk.h"
#include <android/dlext.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#include <yukiconnector.h>
#if defined(__aarch64__)
#include "kernel/feature/yukizygisk/native_blob64.h"
#define NATIVE_RESOLVER yz_native_resolver64
#define NATIVE_START yz_native_start64
#else
#include "kernel/feature/yukizygisk/native_blob32.h"
#define NATIVE_RESOLVER yz_native_resolver32
#define NATIVE_START yz_native_start32
#endif

namespace {
extern "C" int native_register_probe(void *);
extern "C" void native_test_resume();
unsigned resumed;
bool mapping_present(int fd) {
  struct stat identity{};
  assert(fstat(fd, &identity) == 0);
  FILE *maps = fopen("/proc/self/maps", "re");
  assert(maps);
  char line[4096];
  bool present = false;
  while (fgets(line, sizeof(line), maps)) {
    unsigned device_major = 0, device_minor = 0;
    unsigned long long inode = 0;
    if (sscanf(line, "%*s %*s %*s %x:%x %llu", &device_major, &device_minor,
               &inode) == 3 &&
        device_major == major(identity.st_dev) &&
        device_minor == minor(identity.st_dev) && inode == identity.st_ino)
      present = true;
  }
  const bool complete = !ferror(maps);
  assert(fclose(maps) == 0 && complete);
  return present;
}
int loader_memfd(const char *path) {
  const int source = open(path, O_RDONLY | O_CLOEXEC);
  const int backing = memfd_create("libyloader-fixture", MFD_CLOEXEC);
  assert(source >= 0 && backing >= 0);
  char buffer[4096];
  ssize_t bytes;
  while ((bytes = read(source, buffer, sizeof(buffer))) > 0)
    assert(write(backing, buffer, static_cast<size_t>(bytes)) == bytes);
  assert(bytes == 0 && close(source) == 0);
  return backing;
}
void native_bootstrap(const char *loader_path, int fd, int packet_fd,
                      unsigned fault = 0,
                      void (*invoke)(void (*)(void *), void *) = nullptr) {
  const size_t page = getpagesize();
  const size_t length = (sizeof(NATIVE_RESOLVER) + page - 1) & ~(page - 1);
  // Core allocations may reuse the resolver's address after its successful
  // unmap. A unique backing object identifies the mapping across that reuse.
  const int resolver_file =
      memfd_create("native-resolver-fixture", MFD_CLOEXEC);
  assert(resolver_file >= 0 && ftruncate(resolver_file, length) == 0);
  void *parser = mmap(nullptr, length, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE, resolver_file, 0);
  auto *launch = static_cast<unsigned char *>(
      mmap(nullptr, page, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(parser != MAP_FAILED && launch != MAP_FAILED);
  assert(mapping_present(resolver_file));
  memcpy(parser, NATIVE_RESOLVER, sizeof(NATIVE_RESOLVER));
  memcpy(launch, NATIVE_START, sizeof(NATIVE_START));
  auto *data = reinterpret_cast<yz_native_stub *>(launch + YZ_NATIVE_STUB_DATA);
  data->magic = YZ_NATIVE_STUB_MAGIC;
  data->version = YZ_NATIVE_STUB_VERSION;
  uintptr_t fake_at_entry_slot = reinterpret_cast<uintptr_t>(launch);
  data->entry = reinterpret_cast<uintptr_t>(native_test_resume);
  data->entry_slot = reinterpret_cast<uintptr_t>(&fake_at_entry_slot);
  data->linker = getauxval(AT_BASE);
  if (fault == 1)
    data->linker = reinterpret_cast<uintptr_t>(parser);
  if (fault == 2)
    data->version = 99;
  if (fault == 5) {
    Dl_info libc{};
    assert(dladdr(reinterpret_cast<void *>(getpid), &libc));
    data->linker = reinterpret_cast<uintptr_t>(libc.dli_fbase);
  }
  data->resolver = reinterpret_cast<uintptr_t>(parser);
  data->resolver_size = length;
  data->process = getpid();
  data->generation = 1;
  data->report_fd = memfd_create("bootstrap-result", MFD_CLOEXEC);
  const int report = dup(data->report_fd);
  assert(report >= 0);
  data->loader_fd = loader_memfd(loader_path);
  if (fault == 6) {
    assert(close(data->loader_fd) == 0);
    data->loader_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  }
  data->core_fd = fd;
  data->packet_argument = packet_fd + 1;
  data->cleanup_fds[data->cleanup_count++] = fd;
  data->cleanup_fds[data->cleanup_count++] = packet_fd;
  yz_bootstrap_packet_header header{};
  assert(pread(packet_fd, &header, sizeof(header), 0) == sizeof(header));
  data->cleanup_fds[data->cleanup_count++] = header.endpoint_fd;
  for (unsigned i = 0; i < header.count; ++i) {
    yz_early_native_packet_entry entry{};
    assert(pread(packet_fd, &entry, sizeof(entry),
                 sizeof(header) + i * sizeof(entry)) == sizeof(entry));
    data->cleanup_fds[data->cleanup_count++] = entry.fd;
  }
  __builtin___clear_cache(static_cast<char *>(parser),
                          static_cast<char *>(parser) + length);
  __builtin___clear_cache(reinterpret_cast<char *>(launch),
                          reinterpret_cast<char *>(launch) + page);
  auto probe = [](void *code) {
    assert(native_register_probe(code) == 1);
    ++resumed;
  };
  if (invoke)
    invoke(probe, launch);
  else
    probe(launch);
  fprintf(stderr,
          "native generated stub: status=%d stage=%u object=%llx resumed=%u "
          "message=%s\n",
          data->status, data->stage, (unsigned long long)data->loader, resumed,
          data->message);
  const int expected = fault == 1                 ? 2
                       : fault == 2               ? 1
                       : fault == 3               ? 5
                       : fault == 4               ? 4
                       : fault == 5               ? 3
                       : fault == 6               ? 6
                       : fault == 9               ? 8
                       : fault == 7 || fault == 8 ? data->completion.error
                                                  : 0;
  assert(fake_at_entry_slot == data->entry);
  assert(data->status == expected && resumed == 1 && !data->resolver &&
         !data->resolver_size);
  if (fault == 7 || fault == 8)
    assert(data->completion.error &&
           data->completion.ownership == YUKILINKER_C_NATIVE_LOADER_RETURNED &&
           !data->loader);
  assert(fcntl(data->loader_fd, F_GETFD) < 0);
  assert(fcntl(data->report_fd, F_GETFD) < 0);
  int reported_status = -1;
  assert(pread(report, &reported_status, sizeof(reported_status), 0) ==
         sizeof(reported_status));
  assert(reported_status == data->status && close(report) == 0);
  assert(!mapping_present(resolver_file));
  assert(close(resolver_file) == 0);
  assert(munmap(launch, page) == 0);
}

void *foreign_library(const char *directory, const char *file,
                      const char *domain, bool link_platform) {
  void *android = dlopen("libdl_android.so", RTLD_NOW);
  auto create = reinterpret_cast<
      android_namespace_t *(*)(const char *, const char *, const char *,
                               uint64_t, const char *, android_namespace_t *)>(
      dlsym(android, "android_create_namespace"));
  auto link = reinterpret_cast<bool (*)(android_namespace_t *,
                                        android_namespace_t *, const char *)>(
      dlsym(android, "android_link_namespaces"));
  assert(create && link);
  auto *space = create(domain, directory, directory, 1, directory, nullptr);
  assert(space &&
         (!link_platform || link(space, nullptr, "libc.so:libdl.so:libm.so")));
  char path[4096];
  snprintf(path, sizeof(path), "%s/%s", directory, file);
  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
  ext.library_namespace = space;
  void *handle = android_dlopen_ext(path, RTLD_NOW | RTLD_GLOBAL, &ext);
  if (!handle)
    fprintf(stderr, "foreign: %s\n", dlerror());
  assert(handle);
  assert(dlclose(android) == 0);
  return handle;
}
struct HostThread {
  pthread_t thread{};
  int channel[2]{-1, -1};

  static void *wait_for_stop(void *opaque) {
    auto &worker = *static_cast<HostThread *>(opaque);
    char byte = 1;
    assert(write(worker.channel[1], &byte, 1) == 1);
    assert(read(worker.channel[1], &byte, 1) == 1);
    return nullptr;
  }
  void start() {
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel) == 0);
    assert(pthread_create(&thread, nullptr, wait_for_stop, this) == 0);
    char ready;
    assert(read(channel[0], &ready, 1) == 1);
  }
  void finish() {
    if (channel[0] < 0)
      return;
    const char stop = 1;
    assert(write(channel[0], &stop, 1) == 1);
    assert(pthread_join(thread, nullptr) == 0);
    close(channel[0]);
    close(channel[1]);
  }
};

int loader_visit(dl_phdr_info *info, size_t, void *) {
  return info->dlpi_name && strstr(info->dlpi_name, "libyloader") ? 1 : 0;
}
void read_linker_counters(unsigned long long &adds, unsigned long long &subs) {
  struct State {
    unsigned long long adds = 0;
    unsigned long long subs = 0;
    bool seen = false;
  } state{};
  dl_iterate_phdr(
      [](dl_phdr_info *info, size_t size, void *opaque) -> int {
        if (size < sizeof(dl_phdr_info))
          return 0;
        auto &out = *static_cast<State *>(opaque);
        out.adds = info->dlpi_adds;
        out.subs = info->dlpi_subs;
        out.seen = true;
        return 1;
      },
      &state);
  assert(state.seen);
  adds = state.adds;
  subs = state.subs;
}
void find_loader_range(uintptr_t &start, uintptr_t &end) {
  struct State {
    size_t page = 0;
    uintptr_t low = UINTPTR_MAX;
    uintptr_t high = 0;
    bool found = false;
  } state{static_cast<size_t>(getpagesize())};
  dl_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *opaque) -> int {
        if (!info || !info->dlpi_name || !strstr(info->dlpi_name, "libyloader"))
          return 0;
        auto &out = *static_cast<State *>(opaque);
        const uintptr_t mask = out.page - 1;
        for (size_t i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr) &ph = info->dlpi_phdr[i];
          if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;
          const uintptr_t seg_start =
              static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
          const uintptr_t seg_end = seg_start + ph.p_memsz;
          const uintptr_t aligned_start = seg_start & ~mask;
          const uintptr_t aligned_end = (seg_end + mask) & ~mask;
          if (aligned_start < out.low)
            out.low = aligned_start;
          if (aligned_end > out.high)
            out.high = aligned_end;
          out.found = true;
        }
        return 1;
      },
      &state);
  assert(state.found && state.high > state.low);
  start = state.low;
  end = state.high;
}
bool has_readable_zero_cfi_shadow(uintptr_t range_start, uintptr_t range_end) {
  if (range_start == 0 || range_end <= range_start)
    return false;
  FILE *maps = fopen("/proc/self/maps", "re");
  assert(maps != nullptr);
  uintptr_t cfi_base = 0;
  uintptr_t cfi_end = 0;
  struct Span {
    uintptr_t start = 0;
    uintptr_t end = 0;
  };
  Span readable[64]{};
  size_t readable_count = 0;
  char line[4096];
  while (fgets(line, sizeof(line), maps)) {
    if (!strstr(line, "[anon:cfi shadow]"))
      continue;
    unsigned long long begin = 0, end = 0;
    char perms[5] = {};
    if (sscanf(line, "%llx-%llx %4s", &begin, &end, perms) != 3)
      continue;
    if (cfi_base == 0) {
      cfi_base = static_cast<uintptr_t>(begin);
      cfi_end = static_cast<uintptr_t>(end);
    } else if (static_cast<uintptr_t>(begin) == cfi_end) {
      cfi_end = static_cast<uintptr_t>(end);
    }
    if (perms[0] == 'r' && perms[1] == '-' && perms[2] == '-' &&
        perms[3] == 'p') {
      if (readable_count > 0 &&
          readable[readable_count - 1].end == static_cast<uintptr_t>(begin)) {
        readable[readable_count - 1].end = static_cast<uintptr_t>(end);
      } else if (readable_count < sizeof(readable) / sizeof(readable[0])) {
        readable[readable_count++] = {static_cast<uintptr_t>(begin),
                                      static_cast<uintptr_t>(end)};
      }
    }
  }
  const bool complete = !ferror(maps);
  assert(fclose(maps) == 0 && complete);
  if (cfi_base == 0 || readable_count == 0)
    return false;

  const size_t pg = static_cast<size_t>(getpagesize());
  const uintptr_t off_start = (range_start >> 18) << 1;
  const uintptr_t off_end = (((range_end - 1) >> 18) << 1) + sizeof(uint16_t);
  if (off_start >= cfi_end - cfi_base || off_end > cfi_end - cfi_base)
    return false;
  const uintptr_t mask = static_cast<uintptr_t>(pg) - 1;
  const uintptr_t prot_start = (cfi_base + off_start) & ~mask;
  const uintptr_t prot_end = (cfi_base + off_end + mask) & ~mask;
  for (uintptr_t page = prot_start; page < prot_end; page += pg) {
    bool is_readable = false;
    for (size_t i = 0; i < readable_count; ++i) {
      if (readable[i].start <= page && readable[i].end >= page + pg) {
        is_readable = true;
        break;
      }
    }
    if (!is_readable)
      continue;
    const auto *words = reinterpret_cast<const uint64_t *>(page);
    bool zero = true;
    for (size_t i = 0; i < pg / sizeof(uint64_t); ++i) {
      if (words[i] != 0) {
        zero = false;
        break;
      }
    }
    if (zero)
      return true;
  }
  return false;
}
bool has_cfi_shadow_private_dirty(uintptr_t range_start, uintptr_t range_end) {
  if (range_start == 0 || range_end <= range_start)
    return false;
  FILE *smaps = fopen("/proc/self/smaps", "re");
  assert(smaps != nullptr);
  struct Span {
    uintptr_t start = 0;
    uintptr_t end = 0;
    unsigned long long private_dirty_kb = 0;
  };
  Span spans[64]{};
  size_t span_count = 0;
  uintptr_t cfi_base = 0;
  uintptr_t cfi_end = 0;
  bool in_cfi_shadow = false;
  size_t active_index = 0;
  char line[4096];
  while (fgets(line, sizeof(line), smaps)) {
    unsigned long long begin = 0, end = 0;
    char perms[5] = {};
    if (sscanf(line, "%llx-%llx %4s", &begin, &end, perms) == 3 &&
        strchr(line, '-') != nullptr && end > begin) {
      in_cfi_shadow = strstr(line, "[anon:cfi shadow]") != nullptr;
      if (in_cfi_shadow) {
        if (cfi_base == 0) {
          cfi_base = static_cast<uintptr_t>(begin);
          cfi_end = static_cast<uintptr_t>(end);
        } else if (static_cast<uintptr_t>(begin) == cfi_end) {
          cfi_end = static_cast<uintptr_t>(end);
        }
        if (span_count < sizeof(spans) / sizeof(spans[0])) {
          active_index = span_count++;
          spans[active_index] = {static_cast<uintptr_t>(begin),
                                 static_cast<uintptr_t>(end), 0};
        } else {
          in_cfi_shadow = false;
        }
      }
      continue;
    }
    if (!in_cfi_shadow)
      continue;
    unsigned long long kb = 0;
    if (sscanf(line, "Private_Dirty: %llu kB", &kb) == 1)
      spans[active_index].private_dirty_kb = kb;
  }
  const bool complete = !ferror(smaps);
  assert(fclose(smaps) == 0 && complete);
  if (cfi_base == 0 || span_count == 0)
    return false;

  const size_t pg = static_cast<size_t>(getpagesize());
  const uintptr_t off_start = (range_start >> 18) << 1;
  const uintptr_t off_end = (((range_end - 1) >> 18) << 1) + sizeof(uint16_t);
  if (off_start >= cfi_end - cfi_base || off_end > cfi_end - cfi_base)
    return false;
  const uintptr_t mask = static_cast<uintptr_t>(pg) - 1;
  const uintptr_t prot_start = (cfi_base + off_start) & ~mask;
  const uintptr_t prot_end = (cfi_base + off_end + mask) & ~mask;
  for (size_t i = 0; i < span_count; ++i) {
    if (spans[i].end > prot_start && spans[i].start < prot_end &&
        spans[i].private_dirty_kb != 0)
      return true;
  }
  return false;
}
unsigned anonymous_core_count(int core_fd) {
  unsigned char expected[4096], actual[4096];
  ElfW(Ehdr) header{};
  assert(pread(core_fd, &header, sizeof(header), 0) == sizeof(header));
  const size_t bytes = header.e_phoff + header.e_phnum * sizeof(ElfW(Phdr));
  assert(bytes <= sizeof(expected) &&
         pread(core_fd, expected, bytes, 0) == bytes);
  FILE *maps = fopen("/proc/self/maps", "re");
  int memory = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
  assert(maps && memory >= 0);
  char line[8192], permissions[5];
  unsigned long long begin, end;
  unsigned matches = 0;
  while (fgets(line, sizeof(line), maps)) {
    if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) != 3 ||
        permissions[0] != 'r' || end - begin < bytes)
      continue;
    if (pread64(memory, actual, bytes, static_cast<off64_t>(begin)) == bytes &&
        memcmp(actual, expected, bytes) == 0)
      ++matches;
  }
  close(memory);
  fclose(maps);
  return matches;
}
int packet(const char *module = nullptr, unsigned count = 1,
           const char *module_id = "integration") {
  int endpoint = memfd_create("endpoint", MFD_CLOEXEC);
  assert(endpoint >= 0 && ftruncate(endpoint, getpagesize()) == 0);
  yz_endpoint_state state{};
  state.size = sizeof(state);
  state.version = YZ_ENDPOINT_VERSION;
  state.abi = sizeof(void *) == 8 ? YZ_RUNTIME_ABI_64 : YZ_RUNTIME_ABI_32;
  assert(pwrite(endpoint, &state, sizeof(state), 0) == sizeof(state));
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", endpoint);
  int readonly = open(path, O_RDONLY | O_CLOEXEC);
  assert(readonly >= 0);
  close(endpoint);
  int fd = memfd_create("packet", MFD_CLOEXEC);
  yz_bootstrap_packet_header header{YZ_BOOTSTRAP_PACKET_MAGIC,
                                    YZ_BOOTSTRAP_PACKET_VERSION,
                                    sizeof(header),
                                    sizeof(yz_early_native_packet_entry),
                                    0,
                                    module ? count : 0U,
                                    readonly,
                                    0};
  assert(fd >= 0 && write(fd, &header, sizeof(header)) == sizeof(header));
  for (unsigned i = 0; module && i < count; ++i) {
    yz_early_native_packet_entry entry{};
    entry.module.target_type = YZ_NATIVE_TARGET_NAME;
    snprintf(entry.module.module_id, sizeof(entry.module.module_id), "%s",
             module_id);
    strcpy(entry.module.target, "handoff_bionic");
    snprintf(entry.module.lib_path, sizeof(entry.module.lib_path), "%s",
             module);
    entry.fd = open(module, O_RDONLY | O_CLOEXEC);
    assert(entry.fd >= 0 && write(fd, &entry, sizeof(entry)) == sizeof(entry));
  }
  return fd;
}
void run(const char *directory, const char *core_name, bool native,
         const char *module_name, unsigned count = 1, bool rejected = false,
         bool tango = false, bool foreign = false, bool adapter = false,
         bool exception_only = false) {
  const bool module = module_name != nullptr;
  IntegrationControl control{};
  control.native_policy = native;
  control.adapter_only = adapter;
  control.exception_only = exception_only;
  char pointer[32], path[4096], loader_path[4096], module_path[4096];
  void *android = dlopen("libdl_android.so", RTLD_NOW | RTLD_LOCAL);
  assert(android);
  auto anonymous_namespace =
      reinterpret_cast<bool (*)(const char *, const char *)>(
          dlsym(android, "android_init_anonymous_namespace"));
  assert(anonymous_namespace &&
         anonymous_namespace("libc.so:libdl.so:libm.so:libdl_android.so", ""));
  snprintf(path, sizeof(path), "%s/libintegration_host.so", directory);
  void *host_library = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
  assert(host_library && dlsym(RTLD_DEFAULT, "integration_system_probe"));
  snprintf(
      pointer, sizeof(pointer), "%llx",
      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&control)));
  assert(setenv("YUKISU_INTEGRATION_CONTROL", pointer, 1) == 0);
  snprintf(loader_path, sizeof(loader_path), "%s/core/libyloader%zu.so",
           directory, sizeof(void *) * 8);
  unsigned long long adds_before_loader = 0;
  unsigned long long subs_before_loader = 0;
  read_linker_counters(adds_before_loader, subs_before_loader);
  void *loader = nullptr;
  if (!native) {
    const int backing = loader_memfd(loader_path);
    android_dlextinfo extension{};
    extension.flags = ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_FORCE_LOAD;
    extension.library_fd = backing;
    loader = android_dlopen_ext(sizeof(void *) == 8 ? "libyloader64.so"
                                                    : "libyloader32.so",
                                RTLD_NOW | RTLD_LOCAL, &extension);
    assert(close(backing) == 0);
  }
  if (!native && !loader)
    fprintf(stderr, "loader: %s\n", dlerror());
  assert(native || loader);
  auto bootstrap = native ? nullptr
                          : reinterpret_cast<void (*)(int, int)>(
                                dlsym(loader, "yuki_bootstrap"));
  assert(native || bootstrap);
  uintptr_t loader_start = 0;
  uintptr_t loader_end = 0;
  if (!native)
    find_loader_range(loader_start, loader_end);
  snprintf(path, sizeof(path), "%s/%s", directory, core_name);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  assert(fd >= 0);
  const int inspection_fd = dup(fd);
  assert(inspection_fd >= 0 && anonymous_core_count(inspection_fd) == 0);
  snprintf(module_path, sizeof(module_path), "%s/libintegration_%s.so",
           directory, module_name ? module_name : "private");
  const int packet_fd =
      packet(module ? module_path : nullptr, count,
             foreign ? "different_native_module" : "integration");
  void *foreign_host = nullptr;
  void (*invoke)(void (*)(void *), void *) = nullptr;
  if (foreign) {
    assert(prctl(PR_SET_NAME, "scope-renamed", 0, 0, 0) == 0);
    foreign_host = foreign_library(directory, "libintegration_foreign.so",
                                   "renamed_domain", true);
    auto query = reinterpret_cast<int (*)()>(
        dlsym(foreign_host, "integration_scope_probe"));
    invoke = reinterpret_cast<decltype(invoke)>(
        dlsym(foreign_host, "integration_invoke"));
    assert(query && query() == 999 && invoke);
  }
  HostThread unrelated;
  if (native)
    unrelated.start();
#if defined(__arm__)
  if (tango) {
    auto call =
        reinterpret_cast<void (*)(uint32_t, uint32_t, uint32_t, int, int)>(
            dlsym(loader, "yuki_bootstrap_tango"));
    auto *slot = static_cast<uint32_t *>(
        mmap(nullptr, getpagesize(), PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(call && slot != MAP_FAILED);
    const auto stub = reinterpret_cast<uintptr_t>(slot) + 64;
    *slot = stub | 1U;
    assert(mprotect(slot, getpagesize(), PROT_READ) == 0);
    call(reinterpret_cast<uintptr_t>(slot), 0x12345678U, stub, fd,
         packet_fd + 1);
    assert(*slot == 0x12345678U);
    // The synthetic trampoline page lives until this short-lived host exits.
  } else
#else
  assert(!tango);
#endif
      if (native)
    native_bootstrap(loader_path, fd, packet_fd, 0, invoke);
  else
    bootstrap(fd, packet_fd + 1);
  fprintf(stderr, "bootstrap core=%s errno=%d\n", core_name, errno);
  assert(fcntl(fd, F_GETFD) < 0 && fcntl(packet_fd, F_GETFD) < 0);
  assert(dl_iterate_phdr(loader_visit, nullptr) == 0);
  assert(anonymous_core_count(inspection_fd) ==
         (native && (!module || rejected) ? 0U : 1U));
  close(inspection_fd);
  {
    unsigned long long adds_after = 0;
    unsigned long long subs_after = 0;
    read_linker_counters(adds_after, subs_after);
    const bool emutls_native =
        native && module && strcmp(module_name, "emutls") == 0;
    if (native && rejected) {
      // Native modules use SYSTEM dlopen; rejected loads close via dlclose
      // while libyloader itself is still cleaned with zero net adds/subs.
      assert(adds_after == adds_before_loader + 1 &&
             subs_after == subs_before_loader + 1);
    } else if (emutls_native) {
      // module.cpp runs concurrent dlopen/dlclose tests under SYSTEM fallback.
      assert(adds_after > adds_before_loader &&
             subs_after > subs_before_loader);
    } else {
      assert(subs_after == subs_before_loader);
      if (!native || !module)
        assert(adds_after == adds_before_loader);
    }
  }
  if (!native)
    assert(!has_readable_zero_cfi_shadow(loader_start, loader_end));
  if (control.fork_process) {
    const pid_t child = control.fork_process();
    assert(child >= 0);
    if (child) {
      int status = 0;
      assert(waitpid(child, &status, 0) == child && status == 0);
      return;
    }
    if (!native)
      assert(!has_cfi_shadow_private_dirty(loader_start, loader_end));
  }
  if (control.exercise) {
    assert(control.exercise_exit_lifecycle &&
           control.exercise_exit_lifecycle(directory) == 0);
    unrelated.start();
    assert(control.exercise(directory) == 0);
    const uintptr_t base = control.base;
    const uintptr_t bridge =
        control.caller_bridge & ~(getpagesize() - uintptr_t{1});
    unsigned char residency;
    if (!exception_only)
      assert(bridge && mincore(reinterpret_cast<void *>(bridge), getpagesize(),
                               &residency) == 0);
    unsigned long long adds_before_retire = 0;
    unsigned long long subs_before_retire = 0;
    read_linker_counters(adds_before_retire, subs_before_retire);
    assert(control.retire(nullptr) == 0);
    assert(mincore(reinterpret_cast<void *>(base), getpagesize(), &residency) ==
           -1);
    if (!exception_only)
      assert(mincore(reinterpret_cast<void *>(bridge), getpagesize(),
                     &residency) == -1);
    assert(dl_iterate_phdr(loader_visit, nullptr) == 0);
    unsigned long long adds_after = 0;
    unsigned long long subs_after = 0;
    read_linker_counters(adds_after, subs_after);
    assert(adds_after == adds_before_retire &&
           subs_after == subs_before_retire);
    if (adapter) {
      // exercise_adapter opens and closes libintegration_emutls.so via SYSTEM.
      assert(adds_after == adds_before_loader + 1 &&
             subs_after == subs_before_loader + 1);
    } else {
      assert(adds_after == adds_before_loader &&
             subs_after == subs_before_loader);
    }
    assert(!has_readable_zero_cfi_shadow(loader_start, loader_end));
    puts("PASS Core and caller-bridge unmapping with an unrelated host thread");
  }
  unrelated.finish();
  if (rejected)
    assert(control.module_constructors == 1 && control.module_finalizers == 1 &&
           control.native_entries == 0);
  if (module && !rejected) {
    assert(control.module_constructors == 1 && control.native_entries == 1);
    if (strcmp(module_name, "exception") == 0) {
      assert(control.exception_cleanups == 1 &&
             control.exception_objects == 1 && control.module_finalizers == 0);
      puts("PASS anonymous native Core catches SYSTEM module exception and "
           "retains published state");
      return;
    }
    if (strcmp(module_name, "emutls") == 0) {
      assert(control.system_symbols_completed == 1);
      puts("PASS native SYSTEM symbols, partial ELF rejection and concurrent "
           "unload");
      return;
    }
    assert(control.module_probe && control.module_probe());
    if (native) {
      unsigned active = 1;
      pthread_t thread;
      assert(control.native_thread && control.native_fork);
      assert(pthread_create(&thread, nullptr, control.native_thread, &active) ==
             0);
      fprintf(stderr, "native resident: worker started\n");
      for (unsigned i = 0; i < 2000; ++i)
        assert(control.module_probe());
      fprintf(stderr, "native resident: concurrent queries complete\n");
      __atomic_store_n(&active, 0U, __ATOMIC_RELEASE);
      assert(pthread_join(thread, nullptr) == 0 &&
             control.thread_destructors == 1);
      // Bionic's linker mutex is not reset by fork. Quiesce system libdl calls
      // before exercising libdl in the child; post-fork concurrent libdl is not
      // an async-signal-safe contract, even without this Core.
      assert(control.native_fork() == 0);
      fprintf(stderr,
              "native resident: module fork after query drain complete\n");
    }
  }
  if (foreign_host)
    assert(dlclose(foreign_host) == 0);
  assert(dlclose(android) == 0 && dlclose(host_library) == 0);
  fflush(stdout);
  const pid_t child = fork();
  assert(child >= 0);
  if (!child)
    exit(0);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && status == 0);
  printf("PASS integrated %s module=%d\n", core_name, module);
}
} // namespace
int main(int argc, char **argv) {
  assert(argc == 2 || argc == 3);
  const char *selected = getenv("YUKIZYGISK_INTEGRATION_MODE");
  const int modes = 15;
  for (int mode = 0; mode < modes; ++mode) {
    if (selected && mode != atoi(selected))
      continue;
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      alarm(60);
      if (mode == 9 && sizeof(void *) != 4)
        _exit(0);
      char core[128];
      if (mode == 0 || mode == 4 || mode == 9 || mode == 13)
        strcpy(core, "libintegration_ordinary_core.so");
      else
        snprintf(core, sizeof(core), "lib%s%zu.so",
                 mode == 1 ? "zygisk" : "yukizncore", sizeof(void *) * 8);
      const char *module_name = mode == 14   ? "emutls"
                                : mode == 12 ? "exception"
                                : mode == 11 ? "private_ifunc"
                                : mode == 3 || mode == 8 || mode == 10
                                    ? "private"
                                : mode == 5 ? "missing"
                                : mode == 6 ? "invalid"
                                : mode == 7 ? "null_entry"
                                            : nullptr;
      run(argv[1], core,
          mode != 0 && mode != 1 && mode != 4 && mode != 9 && mode != 13,
          module_name, mode == 8 ? 2 : 1, mode >= 5 && mode <= 7, mode == 9,
          mode == 10, mode == 0, mode == 13);
      fflush(stdout);
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    if (status)
      fprintf(stderr, "mode=%d status=%d\n", mode, status);
    assert(status == 0);
  }
  for (unsigned fault = 1; !selected && fault <= (argc == 3 ? 9U : 8U);
       ++fault) {
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      char loader[4096], core[4096];
      snprintf(loader, sizeof(loader), "%s/core/libyloader%zu.so", argv[1],
               sizeof(void *) * 8);
      if (fault == 9)
        snprintf(loader, sizeof(loader), "%s", argv[2]);
      snprintf(core, sizeof(core), "%s/libyukizncore%zu.so", argv[1],
               sizeof(void *) * 8);
      if (fault == 8)
        snprintf(core, sizeof(core), "%s/libintegration_ordinary_core.so",
                 argv[1]);
      void *existing = fault == 3 ? dlopen(loader, RTLD_NOW) : nullptr;
      if (fault == 3)
        assert(existing);
      if (fault == 4)
        existing = foreign_library(argv[1], "libintegration_duplicate_libc.so",
                                   "duplicate_candidate", false);
      const int fd =
          open(fault == 7 ? "/dev/null" : core, O_RDONLY | O_CLOEXEC);
      const int inspection = open(core, O_RDONLY | O_CLOEXEC);
      const int packet_fd = packet();
      assert(fd >= 0 && inspection >= 0);
      native_bootstrap(loader, fd, packet_fd, fault);
      assert(fcntl(fd, F_GETFD) < 0 && fcntl(packet_fd, F_GETFD) < 0);
      assert(anonymous_core_count(inspection) == 0 && close(inspection) == 0);
      if (existing)
        assert(dlclose(existing) == 0);
      puts("PASS generated native refusal, descriptor cleanup and original "
           "entry");
      fflush(stdout);
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && status == 0);
  }
}
