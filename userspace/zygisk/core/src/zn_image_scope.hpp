#pragma once

#include <yukiconnector.hpp>

namespace yukizygisk::zn {

template <class Iterate, class Operation>
[[nodiscard]] int with_system_image_scope(Iterate iterate,
                                          Operation &&operation) noexcept {
  return yukiconnector::with_system_image_scope(
      iterate, static_cast<Operation &&>(operation));
}

} // namespace yukizygisk::zn
