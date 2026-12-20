#include "bionic_internal.hpp"
#include "check.hpp"
#include "proc_maps.hpp"
#include <yukilinker.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

using namespace yukilinker::bionic::detail;

namespace {
const char *g_nested_4k_path = nullptr;
int g_nested_load_runs = 0;

void nested_load_4k_callback() {
  CHECK(g_nested_4k_path != nullptr);
  const int nested_fd = open(g_nested_4k_path, O_RDONLY | O_CLOEXEC);
  CHECK(nested_fd >= 0);
  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  ext.library_fd = nested_fd;
  const auto loaded = yukilinker::bionic::load(
      "/nonexistent/caller-anchor-nested-4k.so", RTLD_NOW | RTLD_LOCAL, ext);
  CHECK(loaded.handle != nullptr);
  const auto answer =
      reinterpret_cast<int (*)()>(dlsym(loaded.handle, "caller_anchor_answer"));
  CHECK(answer != nullptr && answer() == 42);
  CHECK(dlclose(loaded.handle) == 0);
  close(nested_fd);
  ++g_nested_load_runs;
}
} // namespace

int main(int argc, char **argv) {
  CHECK(argc >= 2 && argc <= 4);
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
  if (argc >= 3) {
    const long page = sysconf(_SC_PAGESIZE);
    const int fd_4k = open(argv[2], O_RDONLY | O_CLOEXEC);
    CHECK(fd_4k >= 0);
    const auto expect_raw_rejected = [](int raw_fd) {
      const pid_t child = fork();
      CHECK(child >= 0);
      if (child == 0) {
        (void)lseek(raw_fd, 0, SEEK_SET);
        android_dlextinfo raw_ext{};
        raw_ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
        raw_ext.library_fd = raw_fd;
        dlerror();
        void *raw = android_dlopen_ext("/nonexistent/caller-anchor-4k-raw.so",
                                       RTLD_NOW | RTLD_LOCAL, &raw_ext);
        _exit(raw == nullptr ? 0 : 1);
      }
      int status = 0;
      CHECK(waitpid(child, &status, 0) == child);
      CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
            (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT));
      CHECK(lseek(raw_fd, 0, SEEK_SET) == 0);
    };
    if (page > 4096)
      expect_raw_rejected(fd_4k);
    android_dlextinfo ext_4k{};
    ext_4k.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
    ext_4k.library_fd = fd_4k;
    const auto loaded_4k =
        yukilinker::bionic::load("/nonexistent/caller-anchor-payload-4k.so",
                                 RTLD_NOW | RTLD_LOCAL, ext_4k);
    if (loaded_4k.handle == nullptr)
      (void)fprintf(stderr, "loader 4k: stage=%s reason=%s %s\n",
                    yukilinker::bionic::stage_name(loaded_4k.failure.stage),
                    yukilinker::bionic::error_name(loaded_4k.failure.error),
                    loaded_4k.loader_error);
    CHECK(loaded_4k.handle != nullptr);
    const auto answer_4k = reinterpret_cast<int (*)()>(
        dlsym(loaded_4k.handle, "caller_anchor_answer"));
    CHECK(answer_4k != nullptr && answer_4k() == 42);
    CHECK(dlclose(loaded_4k.handle) == 0);
    if (page > 4096)
      expect_raw_rejected(fd_4k);

    // Embedded 4 KB payload behind a ZIP-like prefix using FD + non-zero
    // offset.
    {
      char tmp_path[] = "/data/local/tmp/yz_offset_XXXXXX";
      const int off_fd = mkstemp(tmp_path);
      CHECK(off_fd >= 0);
      (void)unlink(tmp_path);
      const off_t prefix_len = page > 4096 ? page : 4096;
      char hdr[4] = {'P', 'K', 3, 4};
      CHECK(pwrite(off_fd, hdr, sizeof(hdr), 0) == sizeof(hdr));
      CHECK(lseek(fd_4k, 0, SEEK_SET) == 0);
      CHECK(lseek(off_fd, prefix_len, SEEK_SET) == prefix_len);
      char buf[4096];
      ssize_t n = 0;
      while ((n = read(fd_4k, buf, sizeof(buf))) > 0)
        CHECK(write(off_fd, buf, static_cast<size_t>(n)) == n);
      CHECK(n == 0);
      CHECK(lseek(off_fd, 0, SEEK_SET) == 0);
      android_dlextinfo ext_off{};
      ext_off.flags =
          ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET;
      ext_off.library_fd = off_fd;
      ext_off.library_fd_offset = prefix_len;
      const auto loaded_off =
          yukilinker::bionic::load("/nonexistent/caller-anchor-offset-4k.so",
                                   RTLD_NOW | RTLD_LOCAL, ext_off);
      CHECK(loaded_off.handle != nullptr);
      const auto answer_off = reinterpret_cast<int (*)()>(
          dlsym(loaded_off.handle, "caller_anchor_answer"));
      CHECK(answer_off != nullptr && answer_off() == 42);
      CHECK(dlclose(loaded_off.handle) == 0);
      close(off_fd);
      if (page > 4096)
        expect_raw_rejected(fd_4k);
    }

    if (argc == 4) {
      const int fd_reent = open(argv[3], O_RDONLY | O_CLOEXEC);
      CHECK(fd_reent >= 0);
      g_nested_4k_path = argv[2];
      g_nested_load_runs = 0;
      void (*cb_fn)() = nested_load_4k_callback;
      uintptr_t cb_addr = 0;
      memcpy(&cb_addr, &cb_fn, sizeof(cb_addr));
      char cb_buf[32];
      snprintf(cb_buf, sizeof(cb_buf), "%llx",
               static_cast<unsigned long long>(cb_addr));
      CHECK(setenv("YZ_REENTRANT_LOAD_CB", cb_buf, 1) == 0);
      android_dlextinfo ext_reent{};
      ext_reent.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
      ext_reent.library_fd = fd_reent;
      const auto loaded_reent =
          yukilinker::bionic::load("/nonexistent/caller-anchor-reentrant-4k.so",
                                   RTLD_NOW | RTLD_LOCAL, ext_reent);
      CHECK(unsetenv("YZ_REENTRANT_LOAD_CB") == 0);
      CHECK(loaded_reent.handle != nullptr && g_nested_load_runs == 1);
      const auto answer_reent = reinterpret_cast<int (*)()>(
          dlsym(loaded_reent.handle, "caller_anchor_answer"));
      CHECK(answer_reent != nullptr && answer_reent() == 42);
      CHECK(dlclose(loaded_reent.handle) == 0);
      close(fd_reent);
      if (page > 4096)
        expect_raw_rejected(fd_4k);
    }
    close(fd_4k);
  }
  printf(
      "PASS: real Bionic four-argument FD load caller=%p linker=%s libc=%s\n",
      reinterpret_cast<void *>(context.anchor), api.linker.path,
      context.libc.path);
}
