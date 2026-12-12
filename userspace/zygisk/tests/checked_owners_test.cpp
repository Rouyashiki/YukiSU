#include "userspace/zygisk/core/src/checked_storage.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <utility>
#include <yukiplt/detail/checked_shared.hpp>

namespace {
using yukiplt::detail::CheckedShared;
using yukiplt::detail::CheckedWeak;
using yukiplt::detail::try_make_shared;
using yukizygisk::CheckedVector;

bool fail_owner = false;
bool fail_aligned = false;
bool fail_buffer = false;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "checked_owners_test.cpp line %d failed\n",
                       line);
    std::abort();
  }
}

struct Lifetime {
  int created = 0;
  int released = 0;
};

struct Item {
  explicit Item(Lifetime &state) noexcept : lifetime(state) {
    ++lifetime.created;
  }
  Item(const Item &) = delete;
  Item(Item &&) = delete;
  Item &operator=(const Item &) = delete;
  Item &operator=(Item &&) = delete;
  ~Item() { ++lifetime.released; }
  Lifetime &lifetime;
};

using Cache = CheckedVector<CheckedWeak<Item>>;
using Snapshot = CheckedVector<CheckedShared<Item>>;

bool try_snapshot(const Cache &cache, Snapshot &out) noexcept {
  Snapshot next;
  if (!next.try_reserve_extra(cache.size()))
    return false;
  for (const auto &weak : cache) {
    if (auto owner = weak.lock())
      next.emplace_reserved(std::move(owner));
  }
  out.swap(next);
  return true;
}

void prune(Cache &cache) noexcept {
  for (auto *it = cache.begin(); it != cache.end();) {
    if (it->expired())
      it = cache.erase(it);
    else
      ++it;
  }
}
} // namespace

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return std::exchange(fail_owner, false) ? nullptr : ::operator new(size);
}

void *operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t &) noexcept {
  return std::exchange(fail_aligned, false) ? nullptr
                                            : ::operator new(size, alignment);
}

extern "C" void *__real_malloc(std::size_t size) noexcept;
extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  return std::exchange(fail_buffer, false) ? nullptr : __real_malloc(size);
}

namespace {
struct alignas(128) AlignedItem {
  static inline Lifetime lifetime;
  AlignedItem() noexcept { ++lifetime.created; }
  AlignedItem(const AlignedItem &) = delete;
  AlignedItem(AlignedItem &&) = delete;
  AlignedItem &operator=(const AlignedItem &) = delete;
  AlignedItem &operator=(AlignedItem &&) = delete;
  ~AlignedItem() { ++lifetime.released; }
};

void test_aligned_unique() {
  const auto &counts = AlignedItem::lifetime;
  fail_aligned = true;
  auto owner = yukizygisk::try_make_unique<AlignedItem>();
  check(!owner && !fail_aligned && counts.created == 0 && counts.released == 0);
  owner = yukizygisk::try_make_unique<AlignedItem>();
  check(owner && counts.created == 1 && counts.released == 0);
  check(reinterpret_cast<std::uintptr_t>(owner.get()) % alignof(AlignedItem) ==
        0);
  auto moved = std::move(owner);
  check(moved && !owner && counts.released == 0);
  moved.reset();
  check(counts.created == 1 && counts.released == 1);
}

void test_owners(Lifetime &first, Lifetime &middle, Lifetime &last) {
  fail_owner = true;
  check(!yukizygisk::try_make_unique<int>());
  auto unique = yukizygisk::try_make_unique<int>();
  check(unique && *unique == 0);
  fail_owner = true;
  check(!try_make_shared<Item>(first));
  check(!fail_owner && !first.created && !first.released);
  auto a = try_make_shared<Item>(first);
  auto b = try_make_shared<Item>(middle);
  auto c = try_make_shared<Item>(last);
  check(a && b && c && first.created == 1 && middle.created == 1 &&
        last.created == 1);

  Cache cache;
  Snapshot snapshot;
  check(cache.try_reserve(1));
  check(cache.try_emplace_back(a) && try_snapshot(cache, snapshot));
  check(snapshot.size() == 1 && snapshot[0].get() == a.get() &&
        a.use_count() == 2);
  fail_buffer = true;
  check(!cache.try_emplace_back(b) && !fail_buffer);
  check(cache.size() == 1 && cache[0].lock().get() == a.get() &&
        b.use_count() == 1);
  check(cache.try_emplace_back(b) && cache.try_emplace_back(c));
  b.reset();
  check(middle.released == 1 && cache[1].expired() && !cache[1].lock());

  const auto *before = snapshot.data();
  fail_buffer = true;
  check(!try_snapshot(cache, snapshot) && !fail_buffer);
  check(snapshot.data() == before && snapshot.size() == 1 &&
        snapshot[0].get() == a.get());
  check(a.use_count() == 2 && c.use_count() == 1);
  check(try_snapshot(cache, snapshot));
  check(snapshot.size() == 2 && snapshot[0].get() == a.get() &&
        snapshot[1].get() == c.get());
  check(a.use_count() == 2 && c.use_count() == 2);

  fail_owner = true;
  fail_buffer = true;
  auto observer = cache.back();
  auto owners = std::move(snapshot);
  auto weak = std::move(cache);
  a.reset();
  c.reset();
  check(!first.released && !last.released && observer.use_count() == 1);
  auto retained = observer.lock();
  check(retained && retained.get() == owners.back().get() &&
        retained.use_count() == 2);
  owners.clear();
  check(first.released == 1 && !last.released);
  prune(weak);
  check(weak.size() == 1 && weak[0].lock().get() == retained.get());
  retained.reset();
  check(last.released == 1 && observer.expired() && !observer.lock());
  prune(weak);
  check(weak.empty() && !observer.lock());
  observer.reset();
}
} // namespace

int main() {
  test_aligned_unique();
  Lifetime first, middle, last;
  test_owners(first, middle, last);
  check(first.released == 1 && middle.released == 1 && last.released == 1);
  check(fail_owner && fail_buffer);
  fail_owner = false;
  fail_buffer = false;
}
