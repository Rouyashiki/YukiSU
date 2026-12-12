#pragma once

#include "checked_storage.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace yukizygisk {

class CheckedBitmap {
public:
  CheckedBitmap() noexcept = default;
  CheckedBitmap(const CheckedBitmap &) = delete;
  CheckedBitmap &operator=(const CheckedBitmap &) = delete;
  CheckedBitmap(CheckedBitmap &&other) noexcept { swap(other); }
  CheckedBitmap &operator=(CheckedBitmap &&other) noexcept {
    if (this != &other) {
      bytes_ = std::move(other.bytes_);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }
  ~CheckedBitmap() = default;

  [[nodiscard]] bool try_reset(std::size_t bits) noexcept {
    const auto count = (bits / kBitsPerByte) + (bits % kBitsPerByte != 0);
    const auto kept = std::min(count, bytes_.size());
    if (!bytes_.try_resize(count))
      return false;
    // try_resize zeroes new bytes but preserves the old prefix.
    if (kept)
      std::memset(bytes_.data(), 0, kept);
    size_ = bits;
    return true;
  }

  [[nodiscard]] bool try_copy(const CheckedBitmap &other) noexcept {
    if (this == &other)
      return true;
    if (!bytes_.try_resize(other.bytes_.size()))
      return false;
    if (!bytes_.empty())
      std::memcpy(bytes_.data(), other.bytes_.data(), bytes_.size());
    size_ = other.size_;
    return true;
  }

  // Both accessors require index < size().
  void set(std::size_t index, bool value) noexcept {
    auto &byte = bytes_[index / kBitsPerByte];
    const auto bit = mask(index);
    if (value)
      byte |= bit;
    else
      byte &= static_cast<std::uint8_t>(~bit);
  }

  [[nodiscard]] bool operator[](std::size_t index) const noexcept {
    return (bytes_[index / kBitsPerByte] & mask(index)) != 0;
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  void swap(CheckedBitmap &other) noexcept {
    bytes_.swap(other.bytes_);
    std::swap(size_, other.size_);
  }

private:
  static constexpr std::size_t kBitsPerByte =
      std::numeric_limits<std::uint8_t>::digits;
  static constexpr std::uint8_t mask(std::size_t index) noexcept {
    return static_cast<std::uint8_t>(1U << (index % kBitsPerByte));
  }

  CheckedVector<std::uint8_t> bytes_;
  std::size_t size_ = 0;
};

} // namespace yukizygisk
