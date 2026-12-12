#include "userspace/zygisk/core/src/no_exceptions.hpp"

#include <cstdint>
#include <dlfcn.h>
#include <link.h>
#include <unwind.h>

namespace {
uintptr_t hidden_base = 0;
struct Visit {
  int (*callback)(dl_phdr_info *, size_t, void *);
  void *data;
};
int forward_visible(dl_phdr_info *info, size_t size, void *opaque) {
  auto &visit = *static_cast<Visit *>(opaque);
  if (hidden_base != 0 && info->dlpi_addr == hidden_base)
    return 0;
  return visit.callback(info, size, visit.data);
}
int find_hidden(dl_phdr_info *info, size_t, void *) {
  return info->dlpi_addr == hidden_base ? 1 : 0;
}
} // namespace

extern "C" int __real_dl_iterate_phdr(int (*)(dl_phdr_info *, size_t, void *),
                                      void *);
extern "C" int __wrap_dl_iterate_phdr(int (*callback)(dl_phdr_info *, size_t,
                                                      void *),
                                      void *data) {
  Visit visit{callback, data};
  return __real_dl_iterate_phdr(forward_visible, &visit);
}

#if defined(__arm__)
extern "C" _Unwind_Ptr __real_dl_unwind_find_exidx(_Unwind_Ptr, int *);
extern "C" _Unwind_Ptr __wrap_dl_unwind_find_exidx(_Unwind_Ptr pc, int *count) {
  Dl_info info{};
  if (hidden_base != 0 && dladdr(reinterpret_cast<void *>(pc), &info) != 0 &&
      reinterpret_cast<uintptr_t>(info.dli_fbase) == hidden_base) {
    *count = 0;
    return 0;
  }
  return __real_dl_unwind_find_exidx(pc, count);
}
#endif

extern "C" [[gnu::visibility("default")]] bool
hide_module_exception_catcher(const void *address) {
  Dl_info info{};
  if (dladdr(address, &info) == 0)
    return false;
  hidden_base = reinterpret_cast<uintptr_t>(info.dli_fbase);
  if (hidden_base == 0 || __real_dl_iterate_phdr(find_hidden, nullptr) != 1 ||
      __wrap_dl_iterate_phdr(find_hidden, nullptr) != 0)
    return false;
#if defined(__arm__)
  int count = -1;
  if (__wrap_dl_unwind_find_exidx(reinterpret_cast<uintptr_t>(address),
                                  &count) != 0 ||
      count != 0)
    return false;
#endif
  return true;
}
