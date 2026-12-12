#include "userspace/zygisk/core/src/checked_storage.hpp"
#include "userspace/zygisk/core/src/plt_results.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string_view>
#include <utility>
#include <yukiplt/detail/checked_shared.hpp>

namespace yukizygisk::linker {
struct PrivateImage;
using PrivateImagePtr = yukiplt::detail::CheckedShared<PrivateImage>;
} // namespace yukizygisk::linker

extern "C" void *__real_malloc(std::size_t) noexcept;
extern "C" void __real_free(void *) noexcept;

namespace {
void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "request_storage_test.cpp line %d failed\n",
                       line);
    std::abort();
  }
}

struct Allocations {
  std::size_t live = 0;
  std::size_t calls = 0;
  std::size_t owners = 0;
  std::size_t fail_at = 0;
  bool measuring = false;
} allocations;

void *allocate(std::size_t size, bool owner) noexcept {
  if (allocations.measuring) {
    allocations.owners += owner;
    if (++allocations.calls == allocations.fail_at)
      return nullptr;
  }
  auto *p = __real_malloc(size ? size : 1);
  if (p)
    ++allocations.live;
  return p;
}
} // namespace

yukiplt::HookHandle::~HookHandle() { check(!valid()); }

extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  return allocate(size, false);
}
extern "C" void __wrap_free(void *p) noexcept {
  if (p) {
    check(allocations.live > 0);
    --allocations.live;
    __real_free(p);
  }
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return allocate(size, true);
}
void *operator new(std::size_t size) {
  check(!allocations.measuring);
  auto *p = allocate(size, true);
  check(p != nullptr);
  return p;
}
[[gnu::noinline]] void operator delete(void *p) noexcept { __wrap_free(p); }
void operator delete(void *p, std::size_t) noexcept { ::operator delete(p); }

namespace {
#include "request_storage_types.inc"

using Groups = yukizygisk::CheckedVector<std::unique_ptr<ModulePltGroup>>;
using Requests = yukizygisk::CheckedVector<ModulePltRequest>;
struct Module {
  Groups plt_groups;
};

bool prepare(Module *module, Requests &pending, Groups &result) noexcept {
#include "request_storage_prepare.inc"
  result.swap(groups);
  return true;
}

constexpr std::size_t kLimit = 64;
constexpr std::string_view kSymbol =
    "synthetic-record-with-owned-text-that-does-not-fit-inline";
constexpr std::string_view kPrevious = "previously-stored-synthetic-record";

struct Fixture {
  Module module;
  std::array<void *, kLimit + 1> outputs{};
  std::array<char, 4096> path{};

  Fixture() {
    auto prior = yukizygisk::try_make_unique<ModulePltGroup>();
    auto image = yukizygisk::copy_plt_image({}, kPrevious);
    check(prior && image);
    prior->image = std::move(image.value());
    check(module.plt_groups.try_push_back(std::move(prior)));
    for (auto &out : outputs)
      out = &out;
    path.fill('a');
  }

  std::string_view name(bool second) noexcept {
    path.back() = second ? 'b' : 'a';
    return {path.data(), path.size()};
  }

  void verify(const Groups &groups, std::size_t count, bool split) {
    check(groups.size() == (split ? 2u : 1u));
    for (std::size_t g = 0; g < groups.size(); ++g) {
      const auto &group = *groups[g];
      const auto rows = g == 1 ? 1 : count - split;
      check(group.image.path == name(g == 1));
      check(!group.pin && !group.handle.valid());
      check(group.requests.size() == rows && group.native.size() == rows);
      check(group.slots.size() == rows);
      for (std::size_t j = 0; j < rows; ++j) {
        // In a split batch, only the second input uses the other path.
        const auto i = g == 1 ? 1 : j + (split && j != 0);
        const auto &request = group.requests[j];
        const auto &row = group.native[j];
        check(request.image.path == group.image.path);
        check(request.image.path.data() != group.image.path.data());
        check(request.symbol.view() == kSymbol);
        check(row.symbol == request.symbol.c_str());
        check(row.out_original == &outputs[i] && !row.replacement);
        check(group.slots[j].status == yukiplt::SlotStatus::kUntouched);
      }
    }
  }

  std::size_t run(std::size_t count, bool split, std::size_t fail_at) {
    const auto live = allocations.live;
    const auto *prior = module.plt_groups[0].get();
    const auto *storage = module.plt_groups.data();
    const auto capacity = module.plt_groups.capacity();
    {
      // The preparation fragment consumes pending rows, so rebuild on retry.
      Requests pending;
      check(pending.try_reserve(count));
      for (std::size_t i = 0; i < count; ++i) {
        auto &row = pending.emplace_reserved();
        auto copy = yukizygisk::copy_plt_image({}, name(split && i == 1));
        check(copy.has_value());
        row.image = std::move(copy.value());
        check(row.symbol.try_assign(kSymbol));
        row.original = &outputs[i];
      }

      Groups result;
      allocations.calls = allocations.owners = 0;
      allocations.fail_at = fail_at;
      allocations.measuring = true;
      const bool ok = prepare(&module, pending, result);
      allocations.measuring = false;
      pending.clear();

      check(ok == (!fail_at && (count <= kLimit || split)));
      if (fail_at)
        check(allocations.calls == fail_at);
      check(module.plt_groups.size() == 1 &&
            module.plt_groups[0].get() == prior);
      check(prior->image.path == kPrevious && prior->requests.empty());
      for (auto &out : outputs)
        check(out == &out);
      if (ok) {
        check(allocations.owners && allocations.owners < allocations.calls);
        check(module.plt_groups.capacity() >= 1 + result.size());
        verify(result, count, split);
      } else {
        check(result.empty() && module.plt_groups.data() == storage);
        check(module.plt_groups.capacity() == capacity);
      }
    }
    check(allocations.live == live);
    return allocations.calls;
  }
};

void test_allocations(std::size_t count, bool split) {
  const auto baseline = allocations.live;
  const auto calls = Fixture{}.run(count, split, 0);
  check(calls != 0 && allocations.live == baseline);
  for (std::size_t n = 1; n <= calls; ++n) {
    {
      Fixture fixture;
      fixture.run(count, split, n);
      check(fixture.run(count, split, 0) == calls);
    }
    check(allocations.live == baseline);
  }
}
} // namespace

int main() {
  const auto baseline = allocations.live;
  test_allocations(kLimit, false);
  test_allocations(kLimit + 1, true);
  {
    Fixture fixture;
    fixture.run(kLimit + 1, false, 0);
    fixture.run(kLimit, false, 0);
  }
  check(allocations.live == baseline);
}
