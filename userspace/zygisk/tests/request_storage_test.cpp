#include "userspace/zygisk/core/src/checked_storage.hpp"
#include "userspace/zygisk/core/src/plt_results.hpp"

#include <algorithm>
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
bool zygisk_original_output_allowed(void **) noexcept { return true; }

#include "request_storage_types.inc"

using StagedBindings =
    yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>>;
using Requests = yukizygisk::CheckedVector<ModulePltRequest>;

bool prepare(Requests &pending, StagedBindings &result) noexcept {
#include "request_storage_prepare.inc"
  result.swap(staged);
  return true;
}

constexpr std::size_t kLimit = 64;
constexpr std::string_view kSymbol =
    "synthetic-record-with-owned-text-that-does-not-fit-inline";
constexpr std::string_view kPrevious = "previously-stored-synthetic-record";

struct GlobalGuard {
  ~GlobalGuard() { StagedBindings().swap(g_zygisk_plt); }
};

struct Fixture {
  GlobalGuard guard;
  std::array<void *, kLimit + 2> outputs{};
  std::array<char, 4096> path{};

  Fixture() {
    StagedBindings().swap(g_zygisk_plt);
    auto prior = yukizygisk::try_make_unique<ZygiskPltBinding>();
    auto image = yukizygisk::copy_plt_image({}, kPrevious);
    check(prior && image);
    prior->image = std::move(image.value());
    check(g_zygisk_plt.try_push_back(std::move(prior)));
    for (auto &out : outputs)
      out = &out;
    path.fill('a');
  }

  std::string_view name(bool second) noexcept {
    path.back() = second ? 'b' : 'a';
    return {path.data(), path.size()};
  }

  void verify(const StagedBindings &staged, std::size_t count, bool split) {
    check(staged.size() == count);
    for (std::size_t i = 0; i < count; ++i) {
      const bool second = split && i == 1;
      const std::size_t expected_batch =
          second ? 1 : (split ? count - 1 : count);
      const auto &binding = *staged[i];
      check(binding.image.path == name(second));
      check(!binding.pin && !binding.handle.valid());
      check(binding.symbol.view() == kSymbol);
      check(binding.chain.empty() &&
            binding.chain.capacity() >= expected_batch);
    }
  }

  std::size_t run(std::size_t count, bool split, std::size_t fail_at) {
    const auto live = allocations.live;
    const auto *prior = g_zygisk_plt[0].get();
    const auto *storage = g_zygisk_plt.data();
    const auto capacity = g_zygisk_plt.capacity();
    {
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

      StagedBindings result;
      allocations.calls = allocations.owners = 0;
      allocations.fail_at = fail_at;
      allocations.measuring = true;
      const bool ok = prepare(pending, result);
      allocations.measuring = false;
      pending.clear();

      check(ok == !fail_at);
      if (fail_at)
        check(allocations.calls == fail_at);
      check(g_zygisk_plt.size() == 1 && g_zygisk_plt[0].get() == prior);
      check(prior->image.path == kPrevious && prior->chain.empty());
      for (auto &out : outputs)
        check(out == &out);
      if (ok) {
        check(allocations.owners && allocations.owners < allocations.calls);
        check(g_zygisk_plt.capacity() >= 1 + result.size());
        verify(result, count, split);
      } else {
        check(result.empty() && g_zygisk_plt.data() == storage);
        check(g_zygisk_plt.capacity() == capacity);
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

void test_baseline_alias_rejected() {
  const auto baseline = allocations.live;
  {
    Fixture fixture;
    Requests pending;
    check(pending.try_reserve(1));
    auto &row = pending.emplace_reserved();
    auto copy = yukizygisk::copy_plt_image({}, fixture.name(false));
    check(copy.has_value());
    row.image = std::move(copy.value());
    check(row.symbol.try_assign(kSymbol));
    row.original = &g_zygisk_plt[0]->baseline_original;
    StagedBindings result;
    check(!prepare(pending, result) && result.empty());
  }
  check(allocations.live == baseline);
}
} // namespace

int main() {
  const auto baseline = allocations.live;
  test_allocations(4, false);
  test_allocations(kLimit + 1, true);
  test_baseline_alias_rejected();
  check(allocations.live == baseline);
}
