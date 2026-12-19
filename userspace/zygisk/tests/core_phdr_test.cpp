#include "../third_party/yukiconnector/third_party/yukilinker/src/core/core_phdr.hpp"

#include <cassert>
#include <cerrno>

namespace {
dl_phdr_info system_images[3]{};
size_t system_count = 0;
int system_error = 0;

int iterate_system(yukilinker::core::detail::PhdrVisitor callback, void *data) {
  for (size_t i = 0; i < system_count; ++i) {
    const int result = callback(&system_images[i], sizeof(dl_phdr_info), data);
    if (result != 0)
      return result;
  }
  return system_error;
}

struct Visit {
  size_t count = 0;
  size_t cores = 0;
  size_t stop = 0;
  const ElfW(Phdr) *headers = nullptr;
};

int visit(dl_phdr_info *info, size_t size, void *data) {
  auto &state = *static_cast<Visit *>(data);
  assert(size == sizeof(dl_phdr_info));
  ++state.count;
  if (info->dlpi_addr == 0x3000) {
    ++state.cores;
    assert(info->dlpi_phdr == state.headers && info->dlpi_phnum == 1);
  }
  return state.stop == state.count ? 37 : 0;
}
} // namespace

int main() {
  const ElfW(Phdr) headers[] = {{}};
  dl_phdr_info core{};
  core.dlpi_addr = 0x3000;
  core.dlpi_phdr = headers;
  core.dlpi_phnum = 1;
  system_images[0].dlpi_addr = 0x1000;
  system_images[1].dlpi_addr = 0x2000;
  system_images[2] = core;
  const size_t counts[] = {0, 2, 3};
  for (size_t count : counts) {
    system_count = count;
    Visit state{0, 0, 0, headers};
    errno = EDOM;
    assert(yukilinker::core::detail::iterate_with_core(core, iterate_system,
                                                       visit, &state) == 0);
    assert(state.cores == 1 && state.count == (count == 3 ? 3 : count + 1));
    assert(errno == EDOM);
    state = {0, 0, 1, headers};
    assert(yukilinker::core::detail::iterate_with_core(core, iterate_system,
                                                       visit, &state) == 37);
    assert(state.count == 1 && state.cores == (count == 0 ? 1 : 0));
  }
  system_count = 2;
  system_error = -1;
  Visit state{0, 0, 0, headers};
  assert(yukilinker::core::detail::iterate_with_core(core, iterate_system,
                                                     visit, &state) == -1);
  assert(state.count == 2 && state.cores == 0);
}
