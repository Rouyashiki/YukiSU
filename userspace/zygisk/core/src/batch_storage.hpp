#pragma once

#include "checked_storage.hpp"
#include "userspace/zygisk/daemon/zygiskd.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace yukizygisk {

struct AcquiredModuleItem {
  zygiskd::ModuleBatchEntry entry{};
  int image_fd = -1;
  int dep_dir_fd = -1;

  AcquiredModuleItem() = default;
  AcquiredModuleItem(const AcquiredModuleItem &) = delete;
  AcquiredModuleItem &operator=(const AcquiredModuleItem &) = delete;
  AcquiredModuleItem(AcquiredModuleItem &&other) noexcept
      : entry(other.entry), image_fd(std::exchange(other.image_fd, -1)),
        dep_dir_fd(std::exchange(other.dep_dir_fd, -1)) {}
  AcquiredModuleItem &operator=(AcquiredModuleItem &&other) noexcept {
    if (this != &other) {
      close_fds();
      entry = other.entry;
      image_fd = std::exchange(other.image_fd, -1);
      dep_dir_fd = std::exchange(other.dep_dir_fd, -1);
    }
    return *this;
  }
  ~AcquiredModuleItem() { close_fds(); }

  void close_fds() noexcept {
    if (image_fd >= 0)
      close(std::exchange(image_fd, -1));
    if (dep_dir_fd >= 0)
      close(std::exchange(dep_dir_fd, -1));
  }
};

struct AcquiredModuleBatch {
  static constexpr uint32_t kMaxModules = 1024;
  zygiskd::ModuleBatchHeader header{};
  CheckedVector<AcquiredModuleItem> items;

  template <class ReadEntries, class ReadDescriptors>
  [[nodiscard]] int assign(const zygiskd::ModuleBatchHeader &incoming,
                           ReadEntries &&read_entries,
                           ReadDescriptors &&read_descriptors) noexcept {
    const size_t count = incoming.total_modules;
    if (count > kMaxModules)
      return EINVAL;
    CheckedVector<zygiskd::ModuleBatchEntry> entries;
    if (!entries.try_resize(count))
      return ENOMEM;
    static_assert(noexcept(read_entries(entries.data(), count)));
    static_assert(
        std::is_same_v<decltype(read_entries(entries.data(), count)), bool>);
    if (count && !read_entries(entries.data(), count))
      return EIO;

    size_t expected = 0;
    for (const auto &entry : entries) {
      if (!std::memchr(entry.module_id, '\0', sizeof(entry.module_id)))
        return EINVAL;
      if (entry.flags & zygiskd::kModuleBatchHasImageFd)
        ++expected;
      if (entry.flags & zygiskd::kModuleBatchHasDepDirFd)
        ++expected;
    }

    // Prepare every owner before the reader can transfer any descriptors.
    CheckedVector<AcquiredModuleItem> staged;
    struct PendingDescriptors {
      CheckedVector<int> values;
      ~PendingDescriptors() {
        for (int fd : values)
          if (fd >= 0)
            close(fd);
      }
    } pending;
    if (!staged.try_resize(count) || !pending.values.try_resize(expected))
      return ENOMEM;
    for (int &fd : pending.values)
      fd = -1;
    static_assert(noexcept(read_descriptors(pending.values.data(), expected)));
    static_assert(
        std::is_same_v<
            decltype(read_descriptors(pending.values.data(), expected)), bool>);
    if (expected && !read_descriptors(pending.values.data(), expected))
      return EIO;
    for (int fd : pending.values)
      if (fd < 0)
        return EIO;

    size_t cursor = 0;
    for (size_t i = 0; i < count; ++i) {
      auto &item = staged[i];
      item.entry = entries[i];
      if (item.entry.flags & zygiskd::kModuleBatchHasImageFd)
        item.image_fd = std::exchange(pending.values[cursor++], -1);
      if (item.entry.flags & zygiskd::kModuleBatchHasDepDirFd)
        item.dep_dir_fd = std::exchange(pending.values[cursor++], -1);
    }
    header = incoming;
    items.swap(staged);
    return 0;
  }
};

} // namespace yukizygisk
