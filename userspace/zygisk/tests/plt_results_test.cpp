#include "userspace/zygisk/core/src/plt_results.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string_view>
#include <utility>

using yukiplt::ErrorCode;
using yukiplt::detail::SmallVecStatus;

namespace {
using namespace std::string_view_literals;
using yukiplt::FunctionImport;
using yukizygisk::append_plt_import;
using yukizygisk::copy_plt_image;
using yukizygisk::PltImports;

bool fail_next = false;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "plt_results_test.cpp line %d failed\n", line);
    std::abort();
  }
}

constexpr auto kPath =
    "/sample\0/long-path-with-a-trailing-component/metadata"sv;
constexpr auto kSymbol = "sample-name-long-enough-to-require-owned-storage"sv;
constexpr yukiplt::NativeElfPhdr kHeader{};
constexpr yukiplt::ImageView kImage{123, &kHeader, 1, 456};

static_assert(noexcept(copy_plt_image(kImage, kPath)));
static_assert(
    noexcept(copy_plt_image(std::declval<const yukiplt::NamedImage &>())));
static_assert(noexcept(append_plt_import(std::declval<PltImports &>(),
                                         std::declval<FunctionImport &&>())));

void check_image(const yukiplt::NamedImage &copy) {
  check(copy.image.load_bias == kImage.load_bias &&
        copy.image.phdr_table == kImage.phdr_table &&
        copy.image.phdr_count == kImage.phdr_count &&
        copy.image.instance_token == kImage.instance_token);
  check(copy.path == kPath && copy.path.c_str()[kPath.size()] == '\0');
}

void test_copy() {
  fail_next = true;
  const auto empty = copy_plt_image(kImage, {});
  check(empty && empty.value().path.empty() && fail_next);
  const auto failed = copy_plt_image(kImage, kPath);
  check(!failed && failed.error().code == ErrorCode::kOutOfMemory &&
        !fail_next);
  auto source = copy_plt_image(kImage, kPath);
  check(source.has_value());
  check_image(source.value());
  const auto *original = source.value().path.data();
  check(original != kPath.data());

  fail_next = true;
  const auto rejected = copy_plt_image(source.value());
  check(!rejected && rejected.error().code == ErrorCode::kOutOfMemory &&
        !fail_next);
  check(source.value().path.data() == original);
  check_image(source.value());
  const auto retry = copy_plt_image(source.value());
  check(retry && retry.value().path.data() != original);
  check_image(source.value());
  check(source.value().path.try_assign("changed") == SmallVecStatus::kOk);
  check_image(retry.value());
}

void check_row(const FunctionImport &row, std::size_t index) {
  check(row.base.import.relocation_index == index);
  check(row.base.import.symbol == kSymbol && row.base.version.name == "v1");
}

void check_growth_failure(PltImports &rows, FunctionImport &row) {
  const auto *before = rows.data();
  const auto count = rows.size();
  fail_next = true;
  const auto error = append_plt_import(rows, std::move(row));
  check(error.code == ErrorCode::kOutOfMemory && !fail_next);
  check(rows.data() == before && rows.size() == count &&
        rows.capacity() == count);
  for (std::size_t j = 0; j < count; ++j)
    check_row(rows[j], j);
}

void test_append() {
  PltImports rows;
  bool tested_growth = false;
  for (std::size_t i = 0; i < 32; ++i) {
    FunctionImport row{};
    row.base.import.relocation_index = i;
    check(row.base.import.symbol.try_assign(kSymbol) == SmallVecStatus::kOk);
    check(row.base.version.name.try_assign("v1") == SmallVecStatus::kOk);
    const auto *symbol = row.base.import.symbol.data();
    if (rows.size() == rows.capacity()) {
      check_growth_failure(rows, row);
      check(row.base.import.symbol.data() == symbol);
      check_row(row, i);
      tested_growth = i != 0;
    }
    check(append_plt_import(rows, std::move(row)).ok());
    check(rows.size() == i + 1 && rows[i].base.import.symbol.data() == symbol);
  }
  check(tested_growth);
  for (std::size_t i = 0; i < rows.size(); ++i)
    check_row(rows[i], i);
}
} // namespace

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return std::exchange(fail_next, false) ? nullptr : ::operator new(size);
}

int main() {
  test_copy();
  test_append();
}
