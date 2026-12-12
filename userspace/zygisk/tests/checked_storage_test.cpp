#include "userspace/zygisk/core/src/checked_storage.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
using yukizygisk::CheckedString;
using yukizygisk::CheckedVector;

std::atomic<bool> fail_next{false};

struct AllocationRecord {
  std::size_t calls = 0;
  std::size_t bytes = 0;
};
thread_local AllocationRecord *reject_allocations = nullptr;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "checked_storage_test.cpp line %d failed\n",
                       line);
    std::abort();
  }
}

struct Value {
  static inline int live = 0;
  explicit Value(int number = 0) noexcept : value(number) { ++live; }
  Value(const Value &other) noexcept : Value(other.value) {}
  Value(Value &&other) noexcept : Value(std::exchange(other.value, -1)) {}
  Value &operator=(const Value &) = delete;
  Value &operator=(Value &&) = delete;
  ~Value() { --live; }
  int value;
};

static_assert(!std::is_copy_constructible_v<CheckedVector<Value>>);
static_assert(!std::is_copy_assignable_v<CheckedVector<Value>>);
static_assert(std::is_nothrow_move_constructible_v<CheckedVector<Value>>);
static_assert(std::is_nothrow_move_assignable_v<CheckedVector<Value>>);
static_assert(
    noexcept(std::declval<CheckedVector<Value> &>().try_reserve_extra(1)));
static_assert(
    noexcept(std::declval<CheckedVector<Value> &>().emplace_reserved(1)));
static_assert(std::is_same_v<decltype(std::declval<CheckedVector<Value> &>()
                                          .emplace_reserved(1)),
                             Value &>);
static_assert(std::is_nothrow_copy_constructible_v<CheckedString>);
static_assert(std::is_nothrow_copy_assignable_v<CheckedString>);
static_assert(std::is_nothrow_move_constructible_v<CheckedString>);
static_assert(std::is_nothrow_move_assignable_v<CheckedString>);
static_assert(!std::is_constructible_v<CheckedString, std::string_view>);

void test_vector() {
  CheckedVector<Value> values;
  check(values.empty() && values.begin() == values.end());
  fail_next = true;
  check(values.try_reserve(0) && values.try_resize(0));
  check(!values.try_reserve(std::numeric_limits<std::size_t>::max()));
  check(!values.try_resize(CheckedVector<Value>::max_size() + 1));
  check(fail_next && !values.try_emplace_back(42));
  check(values.empty() && values.capacity() == 0 && Value::live == 0);
  check(values.try_emplace_back(42));
  auto *before = values.data();
  fail_next = true;
  check(!values.try_push_back(std::move(values[0])));
  check(values.data() == before && values.size() == 1 && values[0].value == 42);
  check(values.try_push_back(values[0]));
  check(values[0].value == 42 && values[1].value == 42);
  check(values.try_push_back(std::move(values[1])));
  check(values[0].value == 42 && values[1].value == -1 &&
        values.back().value == 42);
  check(values.try_emplace_back(7));
  check(values.try_emplace_back(values.back().value));
  check(values.back().value == 7 && Value::live == 5);

  before = values.data();
  const auto capacity = values.capacity();
  fail_next = true;
  check(values.try_reserve(capacity) && !values.try_resize(capacity + 1));
  check(values.data() == before && values.size() == 5 &&
        values.capacity() == capacity);
  check(values.back().value == 7 && Value::live == 5);
  check(values.try_resize(capacity + 1) && values.back().value == 0);
  check(values.try_resize(2) && Value::live == 2);
  values.pop_back();
  check(values.back().value == 42 && Value::live == 1);

  before = values.data();
  auto moved = std::exchange(values, {});
  check(values.empty() && values.capacity() == 0 && moved.data() == before);
  check(values.try_emplace_back(14));
  moved.swap(values);
  check(moved.back().value == 14 && values.data() == before);
  moved = std::move(values);
  const auto &read = moved;
  check(read.data() == before && read.begin() + read.size() == read.end());
  check(read[0].value == 42 && read.back().value == 42 && Value::live == 1);
  moved.clear();
  check(moved.empty() && moved.data() == before && Value::live == 0);
}

struct CopyPreferred : Value {
  static inline int copies = 0;
  static inline int moves = 0;
  using Value::Value;
  CopyPreferred(const CopyPreferred &other) noexcept : Value(other) {
    ++copies;
  }
  CopyPreferred(CopyPreferred &&other) noexcept(false)
      : Value(std::move(other)) {
    ++moves;
  }
  CopyPreferred &operator=(const CopyPreferred &) = delete;
  CopyPreferred &operator=(CopyPreferred &&) = delete;
  ~CopyPreferred() = default;
};

void test_copy_relocation() {
  static_assert(std::is_nothrow_copy_constructible_v<CopyPreferred>);
  static_assert(!std::is_nothrow_move_constructible_v<CopyPreferred>);
  CheckedVector<CopyPreferred> values;
  check(values.try_reserve(2));
  values.emplace_reserved(11);
  values.emplace_reserved(29);
  const auto *before = values.data();
  fail_next = true;
  check(!values.try_reserve(3) && !fail_next);
  check(values.data() == before && values.capacity() == 2 &&
        values.size() == 2);
  check(values[0].value == 11 && values[1].value == 29 && Value::live == 2);
  check(CopyPreferred::copies == 0 && CopyPreferred::moves == 0);
  check(values.try_reserve(3));
  check(CopyPreferred::copies == 2 && CopyPreferred::moves == 0);
  check(values.size() == 2 && values[0].value == 11 && values[1].value == 29);
  check(Value::live == 2);
  values.clear();
  check(Value::live == 0);
}

void test_capacity_limit() {
  CheckedVector<Value> values;
  check(values.try_emplace_back(37));
  const auto *before = values.data();
  const auto capacity = values.capacity();
  constexpr auto limit = CheckedVector<Value>::max_size();
  static_assert(limit ==
                std::numeric_limits<std::ptrdiff_t>::max() / sizeof(Value));
  const auto remaining = limit - values.size();

  // Reject every request in this scope, including retries at the size limit.
  AllocationRecord record;
  reject_allocations = &record;
  check(!values.try_reserve_extra(remaining));
  check(record.calls == 1 && record.bytes == limit * sizeof(Value));
  check(!values.try_reserve_extra(remaining + 1));
  check(!values.try_reserve(limit + 1));
  check(record.calls == 1);
  reject_allocations = nullptr;
  check(values.data() == before && values.capacity() == capacity);
  check(values.size() == 1 && values[0].value == 37 && Value::live == 1);
}

void test_reserved() {
  struct MoveOnly : Value {
    using Value::Value;
    MoveOnly(const MoveOnly &) = delete;
    MoveOnly(MoveOnly &&) noexcept = default;
    MoveOnly &operator=(const MoveOnly &) = delete;
    MoveOnly &operator=(MoveOnly &&) = delete;
    ~MoveOnly() = default;
  };
  CheckedVector<MoveOnly> values;
  fail_next = true;
  check(values.try_reserve_extra(0) && fail_next);
  check(!values.try_reserve_extra(4) && !fail_next);
  check(values.empty() && !values.data() && values.capacity() == 0);
  check(values.try_reserve_extra(4) && values.capacity() >= 4);
  auto *before = values.data();
  const auto capacity = values.capacity();
  fail_next = true;
  auto &first = values.emplace_reserved(11);
  auto &second = values.emplace_reserved(first.value);
  check(&first == before && &second == &values.back() && second.value == 11);
  check(!values.try_reserve_extra(std::numeric_limits<std::size_t>::max()));
  check(!values.try_reserve_extra(CheckedVector<MoveOnly>::max_size() -
                                  values.size() + 1));
  const auto remaining = capacity - values.size();
  check(values.try_reserve_extra(remaining) && fail_next);
  check(!values.try_reserve_extra(remaining + 1) && !fail_next);
  check(values.data() == before && values.capacity() == capacity &&
        values.size() == 2 && Value::live == 2);
  check(first.value == 11 && second.value == 11);
  check(values.try_reserve_extra(remaining + 1));
  check(values.capacity() == capacity * 2 && values.size() == 2 &&
        values[0].value == 11 && values[1].value == 11 && Value::live == 2);

  fail_next = true;
  before = values.data();
  auto &moved = values.emplace_reserved(std::move(values[1]));
  check(values[1].value == -1 && moved.value == 11 && &moved == &values[2]);
  while (values.size() < values.capacity())
    values.emplace_reserved(17);
  check(values.data() == before && values.back().value == 17 &&
        Value::live == static_cast<int>(values.size()));
  check(values.try_reserve_extra(0) && fail_next);
  const auto count = values.size();
  const auto extra = (count * 2) + 1;
  check(!values.try_reserve_extra(extra) && !fail_next);
  check(values.try_reserve_extra(extra) && values.capacity() >= count + extra);
  check(values.size() == count && values[2].value == 11 &&
        Value::live == static_cast<int>(count));
}

struct EraseValue : Value {
  static inline int assignments = 0;
  static inline const EraseValue *last_destroyed = nullptr;
  using Value::Value;
  EraseValue(const EraseValue &) = delete;
  EraseValue(EraseValue &&) noexcept = default;
  EraseValue &operator=(const EraseValue &) = delete;
  EraseValue &operator=(EraseValue &&other) noexcept {
    ++assignments;
    value = std::exchange(other.value, -1);
    return *this;
  }
  ~EraseValue() { last_destroyed = this; }
};

void test_erase() {
  CheckedVector<EraseValue> values;
  static_assert(noexcept(values.erase(values.begin())));
  static_assert(
      std::is_same_v<decltype(values.erase(values.begin())), EraseValue *>);
  check(values.try_reserve(4));
  for (int i = 1; i <= 4; ++i)
    values.emplace_reserved(i);
  auto *storage = values.data();
  fail_next = true;
  auto erase = [&](std::size_t index, int moves) {
    const auto old_size = values.size();
    EraseValue::assignments = 0;
    auto *next = values.erase(values.begin() + index);
    check(values.data() == storage && values.capacity() == 4 && fail_next);
    check(values.size() == old_size - 1 && next == storage + index);
    check(EraseValue::assignments == moves &&
          EraseValue::last_destroyed == values.end());
    check(Value::live == static_cast<int>(values.size()));
    return next;
  };
  auto *next = erase(1, 2);
  check(values[0].value == 1 && next->value == 3 && values[2].value == 4);
  next = erase(0, 2);
  check(next->value == 3 && values[1].value == 4);
  next = erase(1, 0);
  check(next == values.end() && values.back().value == 3);
  next = erase(0, 0);
  check(next == values.end() && values.empty());
  EraseValue::last_destroyed = nullptr;
  fail_next = false;
}

void test_alignment_and_nested_vectors() {
  struct alignas(128) Aligned {
    int value = 17;
  };
  CheckedVector<Aligned> aligned;
  check(aligned.try_resize(1) && aligned.try_push_back(aligned[0]));
  check(reinterpret_cast<std::uintptr_t>(aligned.data()) % alignof(Aligned) ==
        0);
  check(aligned[0].value == 17 && aligned[1].value == 17);
  const auto *previous = aligned.data();
  fail_next = true;
  check(!aligned.try_push_back(aligned[0]));
  check(aligned.data() == previous && aligned.size() == 2 &&
        aligned[0].value == 17);
  CheckedVector<CheckedVector<Aligned>> nested;
  check(nested.try_push_back(std::move(aligned)));
  fail_next = true;
  check(!nested.try_push_back(std::move(nested[0])));
  check(nested.size() == 1 && nested[0].size() == 2);
  check(nested.try_push_back(std::move(nested[0])));
  check(nested[0].empty() && nested[1][1].value == 17);
}

void test_fixed_text() {
  const char full[4] = {'a', 'b', 'c', 'd'};
  const char padded[4] = {'a', '\0', 'b', 'c'};
  yukizygisk::FixedText<4> text;
  check(text.empty() && text.c_str()[0] == '\0');
  text = yukizygisk::FixedText(full);
  check(text.view() == "abcd" && text.c_str()[4] == '\0');
  const auto kept = text;
  text = yukizygisk::FixedText(padded);
  check(text.view() == "a" && text.c_str()[1] == '\0');
  check(kept.view() == "abcd");
}

void test_string() {
  CheckedString text;
  check(text.empty() && text.c_str() && text.data()[0] == '\0');
  check(text.try_assign("abcdef"));
  const auto *before = text.data();
  fail_next = true;
  CheckedString shared(text);
  CheckedString another;
  another = shared;
  check(shared.data() == before && another.data() == before && fail_next);
  check(!text.try_assign(text.view().substr(2)));
  check(text.data() == before && text == "abcdef" && shared == text);
  check(text.try_assign(std::string_view(text.data() + 1, 3)));
  check(!text.empty() && text.size() == 3 && text.c_str()[text.size()] == '\0');
  const std::string_view expected = "bcd";
  check(text == expected && expected == text && text != shared);
  check(shared != expected && expected != shared && shared == "abcdef");
  auto moved = std::exchange(another, {});
  check(another.empty() && another.c_str()[0] == '\0');
  shared.clear();
  check(moved.data() == before && "abcdef" == moved);
  text = std::exchange(moved, {});
  check(moved.empty() && text.data() == before);
  check(text.try_assign(text.view().substr(2)));
  check(std::strcmp(text.c_str(), "cdef") == 0);

  constexpr std::string_view binary("a\0b", 3);
  check(text.try_assign(binary));
  const std::string_view view = text;
  check(view == binary && text.size() == 3 && text.c_str()[3] == '\0');
  CheckedVector<CheckedString> strings;
  check(strings.try_push_back(text) && strings.try_push_back(strings[0]));
  check(strings[0].data() == text.data() && strings[1].data() == text.data());
  fail_next = true;
  check(text.try_assign({}) && text.empty() && fail_next);
  check(!text.try_assign("new") && text.empty() && strings[1] == binary);
}

void test_concurrent_copies() {
  CheckedString source;
  check(source.try_assign("shared"));
  auto copy = [&source] {
    for (int i = 0; i < 10000; ++i) {
      CheckedString local = source;
      CheckedString duplicate;
      duplicate = local;
      local.clear();
      check(duplicate.data() == source.data() && duplicate == "shared");
    }
  };
  std::thread first(copy);
  std::thread second(copy);
  copy();
  first.join();
  second.join();
  check(source == "shared");
}
} // namespace

extern "C" void *__real_malloc(std::size_t size) noexcept;
extern "C" void *__wrap_malloc(std::size_t size) noexcept {
  if (reject_allocations) {
    ++reject_allocations->calls;
    reject_allocations->bytes = size;
    return nullptr;
  }
  if (fail_next.exchange(false, std::memory_order_relaxed))
    return nullptr;
  return __real_malloc(size);
}

extern "C" int __real_posix_memalign(void **ptr, std::size_t alignment,
                                     std::size_t size) noexcept;
extern "C" int __wrap_posix_memalign(void **ptr, std::size_t alignment,
                                     std::size_t size) noexcept {
  if (fail_next.exchange(false, std::memory_order_relaxed))
    return ENOMEM;
  return __real_posix_memalign(ptr, alignment, size);
}

int main() {
  test_vector();
  test_copy_relocation();
  test_capacity_limit();
  test_reserved();
  check(Value::live == 0 && !fail_next);
  test_erase();
  test_alignment_and_nested_vectors();
  test_fixed_text();
  test_string();
  test_concurrent_copies();
  check(Value::live == 0 && !fail_next);
}
