#include "bionic_internal.hpp"
#include "check.hpp"
#include "proc_maps.hpp"
#include <yukilinker.hpp>

#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>

using namespace yukilinker::bionic::detail;

int main(int argc, char **argv) {
  CHECK(argc == 2);
  ProcMaps maps;
  CHECK(scan_proc_maps(maps));
  yukilinker_c_bionic_loader_api api{};
  yukilinker_c_bionic_failure failure{};
  if (!resolve_loader(maps, api, failure))
    (void)fprintf(stderr, "resolver: %s errno=%d AT_BASE=%p\n",
                  yukilinker::bionic::error_name(failure.error),
                  failure.system_error,
                  reinterpret_cast<void *>(getauxval(AT_BASE)));
  CHECK(failure.error == YUKILINKER_C_BIONIC_NONE);
  yukilinker_c_bionic_caller_context context{};
  const bool found = yukilinker::bionic::prepare_caller(context, failure);
  if (!found) {
    Dl_info provider{};
    api.address_info(reinterpret_cast<const void *>(getpid), &provider);
    (void)fprintf(stderr,
                  "anchor: %s errno=%d reference=%p provider=%s base=%p\n",
                  yukilinker::bionic::error_name(failure.error),
                  failure.system_error, reinterpret_cast<const void *>(getpid),
                  provider.dli_fname != nullptr ? provider.dli_fname : "",
                  provider.dli_fbase);
  }
  CHECK(found);
  const void *caller = reinterpret_cast<const void *>(context.anchor);
  CHECK(context.api.lookup(RTLD_DEFAULT, "getpid", caller) ==
        reinterpret_cast<void *>(getpid));
  CHECK(context.api.lookup_version(RTLD_DEFAULT, "getpid", "LIBC", caller) ==
        reinterpret_cast<void *>(getpid));
  const int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
  CHECK(fd >= 0);
  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  ext.library_fd = fd;
  const auto loaded = yukilinker::bionic::load(
      "/nonexistent/caller-anchor-payload.so", RTLD_NOW | RTLD_LOCAL, ext);
  void *handle = loaded.handle;
  if (handle == nullptr)
    (void)fprintf(stderr, "loader: stage=%s reason=%s %s\n",
                  yukilinker::bionic::stage_name(loaded.failure.stage),
                  yukilinker::bionic::error_name(loaded.failure.error),
                  loaded.loader_error);
  CHECK(handle != nullptr);
  CHECK(fcntl(fd, F_GETFD) >= 0);
  close(fd);
  const auto answer =
      reinterpret_cast<int (*)()>(dlsym(handle, "caller_anchor_answer"));
  CHECK(answer != nullptr && answer() == 42);
  Dl_info provider{};
  CHECK(context.api.address_info(reinterpret_cast<const void *>(answer),
                                 &provider) != 0);
  CHECK(provider.dli_fbase != nullptr);
  CHECK(dlclose(handle) == 0);
  printf(
      "PASS: real Bionic four-argument FD load caller=%p linker=%s libc=%s\n",
      reinterpret_cast<void *>(context.anchor), api.linker.path,
      context.libc.path);
}
