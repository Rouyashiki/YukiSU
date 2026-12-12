#include "userspace/zygisk/core/src/checked_bitmap.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <type_traits>
#include <utility>

namespace {
using yukizygisk::CheckedBitmap;

bool fail_next = false;
std::size_t rejected_size = 0;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "checked_bitmap_test.cpp line %d failed\n",
                       line);
    std::abort();
  }
}

static_assert(!std::is_copy_constructible_v<CheckedBitmap>);
static_assert(!std::is_copy_assignable_v<CheckedBitmap>);
static_assert(std::is_nothrow_move_constructible_v<CheckedBitmap>);
static_assert(std::is_nothrow_move_assignable_v<CheckedBitmap>);
static_assert(noexcept(std::declval<CheckedBitmap &>().try_reset(1)));
static_assert(noexcept(std::declval<CheckedBitmap &>().try_copy(
    std::declval<const CheckedBitmap &>())));
static_assert(noexcept(std::declval<CheckedBitmap &>().set(0, true)));
static_assert(noexcept(std::declval<const CheckedBitmap &>()[0]));

void check_clear(const CheckedBitmap &bits, std::size_t count) {
  check(bits.size() == count && bits.empty() == (count == 0));
  for (std::size_t i = 0; i < count; ++i)
    check(!bits[i]);
}

void test_boundaries() {
  CheckedBitmap bits;
  check_clear(bits, 0);
  fail_next = true;
  check(bits.try_reset(0) && fail_next);
  check(!bits.try_reset(1) && !fail_next && bits.empty());
  constexpr std::size_t sizes[] = {1,  7,  8,  9,  15, 16, 17,
                                   31, 32, 33, 63, 64, 65, 129};
  for (const auto count : sizes) {
    check(bits.try_reset(count));
    check_clear(bits, count);
    fail_next = true;
    for (std::size_t i = 0; i < count; ++i) {
      bits.set(i, true);
      for (std::size_t j = 0; j < count; ++j)
        check(bits[j] == (i == j));
      bits.set(i, false);
    }
    for (std::size_t i = 0; i < count; ++i)
      bits.set(i, true);
    check(bits.try_reset(count) && fail_next);
    check_clear(bits, count);
    fail_next = false;
  }
  bits.set(0, true);
  bits.set(128, true);
  fail_next = true;
  check(bits.try_reset(7) && fail_next);
  check_clear(bits, 7);
  bits.set(6, true);
  check(bits.try_reset(129) && fail_next);
  check_clear(bits, 129);
  check(bits.try_reset(0) && fail_next && bits.empty());
  fail_next = false;
}

void test_retry() {
  CheckedBitmap bits;
  check(bits.try_reset(9));
  bits.set(8, true);
  fail_next = true;
  constexpr auto max = std::numeric_limits<std::size_t>::max();
  check(!bits.try_reset(max) && !fail_next);
  check(rejected_size == (max / 8) + 1 && bits.size() == 9 && bits[8]);
  fail_next = true;
  check(!bits.try_reset(65) && !fail_next && rejected_size == 9);
  check(bits.size() == 9 && bits[8] && !bits[7]);
  check(bits.try_reset(65));
  check_clear(bits, 65);
}

void check_moved_sources(CheckedBitmap &constructed_from,
                         CheckedBitmap &assigned_from) {
  for (auto *source : {&constructed_from, &assigned_from}) {
    check_clear(*source, 0);
    check(source->try_reset(1));
    check_clear(*source, 1);
  }
}

void test_copy_and_move() {
  CheckedBitmap source, dest;
  check(source.try_reset(130) && dest.try_reset(2));
  for (std::size_t i = 0; i < source.size(); ++i)
    source.set(i, i % 3 == 0);
  dest.set(1, true);
  fail_next = true;
  check(source.try_copy(source) && fail_next);
  check(!dest.try_copy(source) && !fail_next);
  check(dest.size() == 2 && !dest[0] && dest[1]);
  check(dest.try_copy(source) && dest.size() == source.size());
  for (std::size_t i = 0; i < dest.size(); ++i)
    check(dest[i] == (i % 3 == 0) && dest[i] == source[i]);
  dest.set(129, false);
  check(source[129] && !dest[129]);
  check(source.try_reset(1));
  source.set(0, true);
  fail_next = true;
  source.swap(dest);
  check(dest.size() == 1 && dest[0] && source.size() == 130 && !source[129]);
  check(dest.try_copy(source) && dest[0] && !dest[129]);
  CheckedBitmap moved(std::move(dest));
  source = std::move(moved);
  check(fail_next && source.size() == 130 && source[126] && !source[129]);
  check(source.try_copy(CheckedBitmap{}) && source.empty() && fail_next);
  fail_next = false;
  check_moved_sources(dest, moved);
}
} // namespace

extern "C" void *__real_malloc(std::size_t size) noexcept;
extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  if (std::exchange(fail_next, false)) {
    rejected_size = size;
    return nullptr;
  }
  return __real_malloc(size);
}

int main() {
  test_boundaries();
  test_retry();
  test_copy_and_move();
  check(!fail_next);
}
