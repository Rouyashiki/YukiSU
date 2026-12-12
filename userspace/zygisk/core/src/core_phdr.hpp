#pragma once

#include <cstddef>
#include <link.h>

namespace yukizygisk::detail {

using PhdrVisitor = int (*)(dl_phdr_info *, size_t, void *);
using PhdrIterator = int (*)(PhdrVisitor, void *);

// An anonymous Core still supplies the catch frames needed by module unwinders.
inline int iterate_with_core(const dl_phdr_info &core, PhdrIterator system,
                             PhdrVisitor callback, void *data) {
  struct State {
    PhdrVisitor callback;
    void *data;
    ElfW(Addr) core_bias;
    bool reported = false;
  } state{callback, data, core.dlpi_addr};
  const auto forward = [](dl_phdr_info *info, size_t size, void *opaque) {
    auto &current = *static_cast<State *>(opaque);
    if (info->dlpi_addr == current.core_bias)
      current.reported = true;
    return current.callback(info, size, current.data);
  };
  const int result = system(forward, &state);
  if (result != 0 || state.reported)
    return result;
  auto own = core;
  return callback(&own, sizeof(own), data);
}

} // namespace yukizygisk::detail
