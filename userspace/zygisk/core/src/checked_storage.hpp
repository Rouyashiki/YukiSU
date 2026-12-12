#pragma once

#if defined(YUKIZYGISK_REQUIRE_NO_EXCEPTIONS)
#include "no_exceptions.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace yukizygisk {

template <class T> [[nodiscard]] std::unique_ptr<T> try_make_unique() noexcept {
  static_assert(std::is_nothrow_default_constructible_v<T>);
  static_assert(std::is_nothrow_destructible_v<T>);
  std::unique_ptr<T> value;
  value.reset(new (std::nothrow) T());
  return value;
}

// A full-width protocol field can use all N bytes without a terminator.
template <std::size_t N> class FixedText {
public:
  FixedText() noexcept = default;
  explicit FixedText(const char (&field)[N]) noexcept {
    while (size_ < N && field[size_] != '\0')
      ++size_;
    std::memcpy(bytes_, field, size_);
  }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] const char *c_str() const noexcept { return bytes_; }
  [[nodiscard]] std::string_view view() const noexcept {
    return {bytes_, size_};
  }
  operator std::string_view() const noexcept { return view(); }

private:
  char bytes_[N + 1]{};
  std::size_t size_ = 0;
};

template <class T> class CheckedVector {
public:
  CheckedVector() noexcept = default;
  CheckedVector(const CheckedVector &) = delete;
  CheckedVector &operator=(const CheckedVector &) = delete;

  CheckedVector(CheckedVector &&other) noexcept { swap(other); }
  CheckedVector &operator=(CheckedVector &&other) noexcept {
    if (this != &other) {
      CheckedVector tmp(std::move(other));
      swap(tmp);
    }
    return *this;
  }

  ~CheckedVector() {
    clear();
    std::free(data_);
  }

  [[nodiscard]] bool try_reserve(std::size_t n) noexcept {
    if (n <= capacity_)
      return true;
    if (n > max_size())
      return false;
    T *next = allocate(n);
    if (!next)
      return false;
    relocate(next, n);
    return true;
  }

  [[nodiscard]] bool try_reserve_extra(std::size_t extra) noexcept {
    if (extra <= capacity_ - size_)
      return true;
    if (extra > max_size() - size_)
      return false;
    return try_reserve(grown_capacity(size_ + extra));
  }

  // Requires size() < capacity().
  template <
      class... Args,
      std::enable_if_t<std::is_nothrow_constructible_v<T, Args &&...>, int> = 0>
  T &emplace_reserved(Args &&...args) noexcept {
    auto *item = ::new (static_cast<void *>(data_ + size_))
        T(std::forward<Args>(args)...);
    ++size_;
    return *item;
  }

  [[nodiscard]] bool try_push_back(const T &value) noexcept {
    return try_emplace_back(value);
  }

  [[nodiscard]] bool try_push_back(T &&value) noexcept {
    return try_emplace_back(std::move(value));
  }

  template <class... Args>
  [[nodiscard]] bool try_emplace_back(Args &&...args) noexcept {
    static_assert(std::is_nothrow_constructible_v<T, Args &&...>);
    if (size_ < capacity_) {
      emplace_reserved(std::forward<Args>(args)...);
      return true;
    }
    if (size_ == max_size())
      return false;
    const auto n = grown_capacity(size_ + 1);
    T *next = allocate(n);
    if (!next)
      return false;
    // Arguments may refer to an element or one of its members.
    ::new (static_cast<void *>(next + size_)) T(std::forward<Args>(args)...);
    relocate(next, n);
    ++size_;
    return true;
  }

  [[nodiscard]] bool try_resize(std::size_t n) noexcept {
    static_assert(std::is_nothrow_default_constructible_v<T>);
    if (!try_reserve(n))
      return false;
    while (size_ > n)
      pop_back();
    while (size_ < n)
      emplace_reserved();
    return true;
  }

  void swap(CheckedVector &other) noexcept {
    std::swap(data_, other.data_);
    std::swap(size_, other.size_);
    std::swap(capacity_, other.capacity_);
  }

  void clear() noexcept {
    while (size_)
      pop_back();
  }

  void pop_back() noexcept {
    static_assert(std::is_nothrow_destructible_v<T>);
    std::destroy_at(data_ + --size_);
  }

  // Requires pos to point to a live element of this vector.
  T *erase(T *pos) noexcept {
    static_assert(std::is_nothrow_move_assignable_v<T>);
    std::move(pos + 1, end(), pos);
    pop_back();
    return pos;
  }

  [[nodiscard]] T *data() noexcept { return data_; }
  [[nodiscard]] const T *data() const noexcept { return data_; }
  [[nodiscard]] T *begin() noexcept { return data_; }
  [[nodiscard]] const T *begin() const noexcept { return data_; }
  [[nodiscard]] T *end() noexcept { return size_ ? data_ + size_ : data_; }
  [[nodiscard]] const T *end() const noexcept {
    return size_ ? data_ + size_ : data_;
  }
  [[nodiscard]] T &operator[](std::size_t i) noexcept { return data_[i]; }
  [[nodiscard]] const T &operator[](std::size_t i) const noexcept {
    return data_[i];
  }
  [[nodiscard]] T &back() noexcept { return data_[size_ - 1]; }
  [[nodiscard]] const T &back() const noexcept { return data_[size_ - 1]; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] static constexpr std::size_t max_size() noexcept {
    return std::numeric_limits<std::ptrdiff_t>::max() / sizeof(T);
  }

private:
  [[nodiscard]] std::size_t
  grown_capacity(std::size_t required) const noexcept {
    const auto doubled =
        capacity_ > max_size() / 2 ? max_size() : capacity_ * 2;
    return doubled < required ? required : doubled;
  }

  static T *allocate(std::size_t count) noexcept {
    const auto bytes = count * sizeof(T);
    if constexpr (alignof(T) > alignof(std::max_align_t)) {
      void *ptr = nullptr;
      if (::posix_memalign(&ptr, alignof(T), bytes) != 0)
        return nullptr;
      return static_cast<T *>(ptr);
    }
    return static_cast<T *>(std::malloc(bytes));
  }

  void relocate(T *next, std::size_t n) noexcept {
    static_assert(std::is_nothrow_move_constructible_v<T> ||
                  std::is_nothrow_copy_constructible_v<T>);
    for (std::size_t i = 0; i < size_; ++i)
      ::new (static_cast<void *>(next + i)) T(std::move_if_noexcept(data_[i]));
    std::destroy_n(data_, size_);
    std::free(data_);
    data_ = next;
    capacity_ = n;
  }

  T *data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;
};

class CheckedString {
public:
  CheckedString() noexcept = default;
  CheckedString(const CheckedString &other) noexcept : block_(other.block_) {
    if (block_)
      block_->retain();
  }
  CheckedString(CheckedString &&other) noexcept
      : block_(std::exchange(other.block_, nullptr)) {}
  CheckedString &operator=(const CheckedString &other) noexcept {
    if (block_ != other.block_) {
      CheckedString tmp(other);
      swap(tmp);
    }
    return *this;
  }
  CheckedString &operator=(CheckedString &&other) noexcept {
    if (this != &other) {
      clear();
      block_ = std::exchange(other.block_, nullptr);
    }
    return *this;
  }
  ~CheckedString() { clear(); }

  [[nodiscard]] bool try_assign(std::string_view text) noexcept {
    if (text.empty()) {
      clear();
      return true;
    }
    if (text.size() >
        std::numeric_limits<std::size_t>::max() - sizeof(Block) - 1)
      return false;
    void *storage = std::malloc(sizeof(Block) + text.size() + 1);
    if (!storage)
      return false;
    CheckedString next;
    next.block_ = ::new (storage) Block(text.size());
    auto *chars = reinterpret_cast<char *>(next.block_ + 1);
    std::memcpy(chars, text.data(), text.size());
    chars[text.size()] = '\0';
    // The source may be a view into our current block.
    swap(next);
    return true;
  }

  void swap(CheckedString &other) noexcept { std::swap(block_, other.block_); }
  void clear() noexcept {
    if (auto *old = std::exchange(block_, nullptr))
      old->release();
  }

  [[nodiscard]] const char *c_str() const noexcept {
    return block_ ? reinterpret_cast<const char *>(block_ + 1) : "";
  }
  [[nodiscard]] const char *data() const noexcept { return c_str(); }
  [[nodiscard]] std::size_t size() const noexcept {
    return block_ ? block_->length : 0;
  }
  [[nodiscard]] bool empty() const noexcept { return !block_; }
  [[nodiscard]] std::string_view view() const noexcept {
    return {data(), size()};
  }
  operator std::string_view() const noexcept { return view(); }

  friend bool operator==(const CheckedString &lhs,
                         const CheckedString &rhs) noexcept {
    return lhs.block_ == rhs.block_ || lhs.view() == rhs.view();
  }
  friend bool operator==(const CheckedString &lhs,
                         std::string_view rhs) noexcept {
    return lhs.view() == rhs;
  }
  friend bool operator==(std::string_view lhs,
                         const CheckedString &rhs) noexcept {
    return lhs == rhs.view();
  }
  friend bool operator!=(const CheckedString &lhs,
                         const CheckedString &rhs) noexcept {
    return !(lhs == rhs);
  }
  friend bool operator!=(const CheckedString &lhs,
                         std::string_view rhs) noexcept {
    return !(lhs == rhs);
  }
  friend bool operator!=(std::string_view lhs,
                         const CheckedString &rhs) noexcept {
    return !(lhs == rhs);
  }

private:
  struct Block {
    explicit Block(std::size_t size) noexcept : length(size) {}

    // Saturation pins the block to prevent a reference count wrap.
    static constexpr auto saturated = std::numeric_limits<std::size_t>::max();
    void retain() noexcept {
      auto n = refs.load(std::memory_order_relaxed);
      while (n != saturated &&
             !refs.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) {
      }
    }

    void release() noexcept {
      auto n = refs.load(std::memory_order_relaxed);
      while (n != saturated) {
        if (!refs.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel,
                                        std::memory_order_relaxed))
          continue;
        if (n == 1) {
          std::destroy_at(this);
          std::free(this);
        }
        return;
      }
    }

    std::atomic<std::size_t> refs{1};
    const std::size_t length;
  };

  Block *block_ = nullptr;
};

} // namespace yukizygisk
