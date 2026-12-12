#pragma once

#include <cerrno>
#include <link.h>
#include <memory>
#include <type_traits>

namespace yukizygisk::zn {

// Materialize system symbols inside the loader's enumeration callback so
// dlclose cannot invalidate borrowed PHDR or dynamic-table data.
// The operation must not enter the private-image registry under this lock.
template <class Iterate, class Operation>
[[nodiscard]] int with_system_image_scope(Iterate iterate,
                                          Operation &&operation) noexcept {
  static_assert(noexcept(operation()));
  static_assert(std::is_same_v<decltype(operation()), int>);
  struct Context {
    std::remove_reference_t<Operation> *operation;
    int error = ENOENT;
    bool visited = false;
  } context{std::addressof(operation)};
  const int result = iterate(
      [](dl_phdr_info *, size_t, void *raw) noexcept -> int {
        auto &state = *static_cast<Context *>(raw);
        state.visited = true;
        state.error = (*state.operation)();
        return 1;
      },
      &context);
  return !context.visited && result < 0 ? (errno ? errno : EIO) : context.error;
}

} // namespace yukizygisk::zn
