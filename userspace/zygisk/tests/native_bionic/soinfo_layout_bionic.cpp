#include "check.hpp"
#include "proc_maps.hpp"
#include "soinfo_layout.hpp"

#include <yukilinker.hpp>

#include <fcntl.h>
#include <link.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <array>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cstring>
#include <memory>

namespace {
volatile unsigned char main_padding[0x260000];

struct LinkerCounters {
  unsigned long long adds = 0;
  unsigned long long subs = 0;
  bool seen = false;
};

int read_counters_cb(dl_phdr_info *info, size_t size, void *data) {
  if (size < sizeof(dl_phdr_info))
    return 0;
  auto *out = static_cast<LinkerCounters *>(data);
  out->adds = info->dlpi_adds;
  out->subs = info->dlpi_subs;
  out->seen = true;
  return 1;
}

LinkerCounters read_counters() {
  LinkerCounters counters{};
  dl_iterate_phdr(read_counters_cb, &counters);
  CHECK(counters.seen);
  return counters;
}
} // namespace

int main(int argc, char **argv) {
  CHECK(argc == 3);
  main_padding[0] = 1;
  main_padding[sizeof(main_padding) - 1] = 2;
  CHECK(yukilinker::bionic::prepare_linker());
  yukilinker::bionic::detail::ProcMaps maps;
  CHECK(yukilinker::bionic::detail::scan_proc_maps(maps));
  yukilinker::bionic::detail::LayoutImage executable;
  CHECK(yukilinker::bionic::detail::main_layout_image(
      {maps}, getauxval(AT_PHDR), getauxval(AT_PHNUM), getpagesize(),
      executable));
  CHECK(executable.size > 0x100000);
  const LinkerCounters before = read_counters();
  void *handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  const LinkerCounters loaded = read_counters();
  CHECK(loaded.adds > before.adds);
  auto answer =
      reinterpret_cast<int (*)()>(dlsym(handle, "caller_anchor_answer"));
  CHECK(answer != nullptr && answer() == 42);
  const uintptr_t address = reinterpret_cast<uintptr_t>(answer);
  const bool keep = strcmp(argv[2], "keep") == 0;
  CHECK(yukilinker::bionic::drop_lib_containing(address, keep) == 1);
  const LinkerCounters after_counters = read_counters();
  CHECK(after_counters.adds == loaded.adds - 1);
  CHECK(after_counters.subs == loaded.subs);
  Dl_info identity{};
  CHECK(dladdr(reinterpret_cast<void *>(address), &identity) == 0);
  yukilinker::bionic::detail::ProcMaps after;
  CHECK(yukilinker::bionic::detail::scan_proc_maps(after));
  CHECK(yukilinker::bionic::detail::LayoutMemory{after}.covers(
            address & ~uintptr_t{1}, 1) == keep);
  if (keep)
    CHECK(answer() == 42);
  (void)printf(
      "Bionic soinfo: %zu-byte executable; production unload keep=%d passed\n",
      executable.size, keep);
}
