#pragma once

#include "checked_storage.hpp"

#include <cstdint>
#include <sys/types.h>

namespace yukizygisk {

struct MapInfo {
  uintptr_t start = 0;
  uintptr_t end = 0;
  int perms = 0;
  bool is_private = false;
  uint64_t offset = 0;
  dev_t dev = 0;
  uint64_t inode = 0;
  CheckedString path;

  static CheckedVector<MapInfo> Scan(int *error = nullptr) noexcept;
};

using MapList = CheckedVector<MapInfo>;

} // namespace yukizygisk
