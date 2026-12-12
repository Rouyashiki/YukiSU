#include "userspace/zygisk/core/src/batch_storage.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {
using yukizygisk::AcquiredModuleBatch;
using zygiskd::kModuleBatchHasDepDirFd;
using zygiskd::kModuleBatchHasImageFd;
using zygiskd::ModuleBatchEntry;
using zygiskd::ModuleBatchHeader;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "batch_storage_test.cpp line %d failed\n", line);
    std::abort();
  }
}

struct Allocations {
  std::size_t fail_at = 0;
  std::size_t calls = 0;
  bool active = false;
};
Allocations allocations;

enum class Fault { None, Entries, Name, Descriptors, MissingDescriptor };

ModuleBatchEntry entry(std::size_t index, std::uint32_t base) noexcept {
  ModuleBatchEntry result{};
  result.id = base + static_cast<std::uint32_t>(index);
  if (index == 0 || index == 3)
    result.flags = kModuleBatchHasImageFd;
  if (index == 2)
    result.flags = kModuleBatchHasImageFd | kModuleBatchHasDepDirFd;
  std::memset(result.module_id, 'a' + static_cast<int>(index % 26),
              sizeof(result.module_id) - 1);
  return result;
}

// Only count descriptors opened by the fixture. The numeric copies below are
// observations, not additional owners.
struct Input {
  ModuleBatchHeader header{};
  Fault fault;
  std::array<int, 4> observed{{-1, -1, -1, -1}};
  std::size_t entry_calls = 0;
  std::size_t descriptor_calls = 0;

  Input(std::uint32_t count, std::uint32_t tag,
        Fault problem = Fault::None) noexcept
      : fault(problem) {
    header.total_modules = count;
    header.catalog_cookie = tag;
    header.config_bytes[1] = static_cast<std::uint8_t>(tag);
  }

  bool read_entries(ModuleBatchEntry *records, std::size_t count) noexcept {
    check(++entry_calls == 1 && count == header.total_modules && count <= 1024);
    for (std::size_t i = 0; i < count; ++i) {
      records[i] = entry(i, static_cast<std::uint32_t>(header.catalog_cookie));
      if (fault == Fault::Entries)
        return false;
    }
    if (fault == Fault::Name) {
      check(count != 0);
      auto &name = records[count - 1].module_id;
      std::memset(name, 'x', sizeof(name));
    }
    return true;
  }

  bool read_descriptors(int *fds, std::size_t count) noexcept {
    check(++descriptor_calls == 1 && count <= observed.size());
    for (std::size_t i = 0; i < count; ++i)
      check(fds[i] == -1);
    for (std::size_t i = 0; i < count; ++i) {
      // Leave a gap so cleanup cannot stop at the first unwritten slot.
      if ((fault == Fault::Descriptors || fault == Fault::MissingDescriptor) &&
          i == 1)
        continue;
      const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
      check(fd >= 0);
      observed[i] = fds[i] = fd;
    }
    return fault != Fault::Descriptors;
  }

  [[nodiscard]] std::size_t open_count() const noexcept {
    std::size_t count = 0;
    for (int fd : observed) {
      if (fd < 0)
        continue;
      const int flags = ::fcntl(fd, F_GETFD);
      check(flags >= 0 || errno == EBADF);
      if (flags >= 0)
        ++count;
    }
    return count;
  }
};

int assign(AcquiredModuleBatch &batch, Input &input,
           std::size_t fail_at = 0) noexcept {
  auto entries = [&](ModuleBatchEntry *records, std::size_t count) noexcept {
    return input.read_entries(records, count);
  };
  auto descriptors = [&](int *fds, std::size_t count) noexcept {
    return input.read_descriptors(fds, count);
  };
  static_assert(noexcept(batch.assign(input.header, entries, descriptors)));
  allocations = {fail_at, 0, true};
  const auto result = batch.assign(input.header, entries, descriptors);
  allocations.active = false;
  return result;
}

void check_contents(const AcquiredModuleBatch &batch, const Input &source) {
  check(batch.header.catalog_cookie == source.header.catalog_cookie);
  check(batch.header.config_bytes[1] == source.header.config_bytes[1]);
  check(batch.header.total_modules == source.header.total_modules);
  check(batch.items.size() == source.header.total_modules);
  check(source.entry_calls == (batch.items.empty() ? 0U : 1U));
  std::size_t next = 0;
  auto expected_fd = [&]() {
    check(next < source.observed.size() && source.observed[next] >= 0);
    return source.observed[next++];
  };
  for (std::size_t i = 0; i < batch.items.size(); ++i) {
    const auto expected =
        entry(i, static_cast<std::uint32_t>(source.header.catalog_cookie));
    const auto &item = batch.items[i];
    check(item.entry.id == expected.id && item.entry.flags == expected.flags);
    check(std::memcmp(item.entry.module_id, expected.module_id,
                      sizeof(expected.module_id)) == 0);
    check(item.image_fd ==
          ((expected.flags & kModuleBatchHasImageFd) ? expected_fd() : -1));
    check(item.dep_dir_fd ==
          ((expected.flags & kModuleBatchHasDepDirFd) ? expected_fd() : -1));
  }
  check(source.open_count() == next);
  check(source.descriptor_calls == (next ? 1U : 0U));
}

std::size_t exercise(std::uint32_t count, Fault fault = Fault::None,
                     int expected = 0, std::size_t fail_at = 0) {
  Input old(1, 11);
  Input next(count, 22, fault);
  std::size_t attempts = 0;
  {
    AcquiredModuleBatch batch;
    check(assign(batch, old) == 0);
    check_contents(batch, old);
    const auto *before = batch.items.data();
    check(assign(batch, next, fail_at) == expected);
    attempts = allocations.calls;
    if (expected) {
      check(batch.items.data() == before && next.open_count() == 0);
      check_contents(batch, old);
      if (expected == ENOMEM)
        check(attempts == fail_at && !next.descriptor_calls);
      if (count > 1024)
        check(!attempts && !next.entry_calls && !next.descriptor_calls);
      if (fault == Fault::Name || fault == Fault::Entries)
        check(next.entry_calls == 1 && !next.descriptor_calls);
      if (fault == Fault::Descriptors || fault == Fault::MissingDescriptor)
        check(next.observed[0] >= 0 && next.observed[1] == -1 &&
              next.observed[2] >= 0 && next.observed[3] >= 0);
      next = Input(count > 1024 ? 4 : count, 22);
      check(assign(batch, next) == 0);
    }
    check(old.open_count() == 0);
    check_contents(batch, next);
  }
  check(next.open_count() == 0);
  return attempts;
}
} // namespace

extern "C" void *__real_malloc(std::size_t size) noexcept;
extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  if (allocations.active && ++allocations.calls == allocations.fail_at) {
    errno = ENOMEM;
    return nullptr;
  }
  return __real_malloc(size);
}

int main() {
  check(exercise(0) == 0);
  {
    AcquiredModuleBatch batch;
    ModuleBatchHeader header{};
    header.total_modules = 1;
    check(batch.assign(
              header,
              [](ModuleBatchEntry *records, std::size_t) noexcept {
                records[0] = entry(1, 1);
                return true;
              },
              [](int *, std::size_t) noexcept { return false; }) == 0);
    check(batch.items.size() == 1 && batch.items[0].image_fd == -1 &&
          batch.items[0].dep_dir_fd == -1);
  }
  exercise(1024);
  exercise(1025, Fault::None, EINVAL);
  exercise(4, Fault::Entries, EIO);
  exercise(4, Fault::Name, EINVAL);
  exercise(4, Fault::Descriptors, EIO);
  exercise(4, Fault::MissingDescriptor, EIO);
  const auto attempts = exercise(4);
  check(attempts != 0);
  for (std::size_t i = 1; i <= attempts; ++i)
    exercise(4, Fault::None, ENOMEM, i);
}
