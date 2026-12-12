#include "userspace/zygisk/core/src/zn_image_scope.hpp"
#include "userspace/zygisk/core/src/zn_symbol_table.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

extern "C" bool zn_throw_symbol_bad_alloc(const char *, void *, size_t, void *);
extern "C" bool zn_throw_symbol_foreign(const char *, void *, size_t, void *);

namespace {
using yukizygisk::CheckedString;
using yukizygisk::zn::api_for_each_symbols;
using yukizygisk::zn::api_free_symbol_resolver;
using yukizygisk::zn::api_get_base_address;
using yukizygisk::zn::api_symbol_lookup;
using yukizygisk::zn::create_symbol_table;

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "zn_symbol_table_test.cpp line %d failed\n",
                       line);
    std::abort();
  }
}

struct Allocations {
  std::size_t fail_at = 0;
  std::size_t calls = 0;
  bool fail() noexcept { return ++calls == fail_at; }
};
Allocations allocations;

constexpr std::size_t kRows = 514;
// Grow both the name pool and the row array on the same append.
constexpr std::size_t kLongRow = 256;
constexpr std::string_view kPath = "sample";
std::array<char, kRows> values{};

using Name = std::array<char, 8193>;
void make_name(Name &name, std::size_t row) noexcept {
  if (row == kLongRow) {
    name.fill('x');
    name.back() = '\0';
  } else {
    check(std::snprintf(name.data(), name.size(), "row-%04zu", row) == 8);
  }
}

constexpr auto enumerate =
    [](const yukiihook_c_image_view &view, uint32_t flags,
       yukiihook_c_symbol_visit_fn visit, void *data,
       yukiconnector_c_error_info &) noexcept -> int32_t {
  check(view.name != nullptr && view.name == kPath);
  check(flags ==
        (YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_SYMTAB |
         YUKIIHOOK_C_RESOLVE_DEBUGDATA | YUKIIHOOK_C_RESOLVE_NO_CACHE));
  yukiihook_c_symbol_info info{};
  info.struct_size = sizeof(info);
  // Reuse one scratch buffer so retained visitor pointers cannot pass the test.
  Name name{};
  for (std::size_t i = 0; i < kRows; ++i) {
    make_name(name, i);
    info.address = &values[i];
    info.symbol_size = i + 1;
    if (visit(&info, name.data(), nullptr, data) != 0)
      break;
  }
  return YUKICONNECTOR_C_OK;
};

struct Walk {
  std::size_t limit = 0;
  std::size_t count = 0;
};
bool verify_row(const char *name, void *address, std::size_t size, void *data) {
  auto &walk = *static_cast<Walk *>(data);
  const auto row = walk.count++;
  check(row < walk.limit);
  Name expected{};
  make_name(expected, row);
  check(std::strcmp(name, expected.data()) == 0);
  check(address == &values[row] && size == row + 1);
  return walk.count < walk.limit;
}

void test_table() {
  CheckedString path;
  check(path.try_assign(kPath));
  const auto base = reinterpret_cast<uintptr_t>(values.data());
  yukiconnector_c_error_info error{};
  allocations = {};
  auto table = create_symbol_table(path, base, {}, enumerate, error);
  const auto attempts = allocations.calls;
  check(table && error.status == YUKICONNECTOR_C_OK);
  check(attempts >= 5);
  check(api_get_base_address(table.get()) == values.data());
  std::size_t size = 42;
  check(api_symbol_lookup(table.get(), "row-", false, &size) == nullptr);
  check(size == 42);
  check(api_symbol_lookup(table.get(), "row-", true, &size) == values.data());
  check(size == 1);
  check(api_symbol_lookup(table.get(), "row-0513", false, &size) ==
        &values.back());
  check(size == kRows);
  Name name{};
  make_name(name, kLongRow);
  check(api_symbol_lookup(table.get(), name.data(), false, nullptr) ==
        &values[kLongRow]);
  Walk stop{2};
  errno = EDOM;
  api_for_each_symbols(table.get(), verify_row, &stop);
  check(stop.count == stop.limit && errno == EDOM);
  Walk all{kRows};
  api_for_each_symbols(table.get(), verify_row, &all);
  check(all.count == kRows && errno == EDOM);
  const auto *symbols = table->symbols.get();
  const auto *names = table->names.get();
  const auto before_walk = allocations.calls;
  for (auto callback : {zn_throw_symbol_bad_alloc, zn_throw_symbol_foreign}) {
    int calls = 0;
    errno = 0;
    api_for_each_symbols(table.get(), callback, &calls);
    check(errno == ECANCELED && calls == 2);
    check(table->symbol_count == kRows && table->symbols.get() == symbols &&
          table->names.get() == names && allocations.calls == before_walk);
    errno = 0;
    Walk retry{kRows};
    api_for_each_symbols(table.get(), verify_row, &retry);
    check(retry.count == kRows && errno == 0);
  }
  const auto stop_with_errno = [](const char *, void *, size_t, void *) {
    errno = EBUSY;
    return false;
  };
  api_for_each_symbols(table.get(), stop_with_errno, nullptr);
  check(errno == EBUSY);
  api_free_symbol_resolver(table.release());

  // Replay each observed allocation, including growth of both arrays.
  for (std::size_t fail = 1; fail <= attempts; ++fail) {
    allocations = {fail};
    error = {};
    auto failed = create_symbol_table(path, base, {}, enumerate, error);
    check(!failed && error.status == YUKICONNECTOR_C_OUT_OF_MEMORY &&
          error.struct_size == sizeof(error));
    check(allocations.calls == fail);
  }
  allocations = {};
  auto retry = create_symbol_table(std::move(path), base, {}, enumerate, error);
  check(retry && error.status == YUKICONNECTOR_C_OK);
}

void test_discard_partial_result() {
  constexpr auto failure =
      [](const yukiihook_c_image_view &, uint32_t,
         yukiihook_c_symbol_visit_fn visit, void *data,
         yukiconnector_c_error_info &error) noexcept -> int32_t {
    yukiihook_c_symbol_info info{};
    info.struct_size = sizeof(info);
    info.address = values.data();
    check(visit(&info, "first", nullptr, data) == 0);
    error = {sizeof(error),
             YUKICONNECTOR_C_BUSY,
             YUKICONNECTOR_C_SOURCE_IHOOK,
             73,
             EBUSY,
             4};
    return error.status;
  };
  yukiconnector_c_error_info error{};
  check(!create_symbol_table({}, 0, {}, failure, error));
  check(error.status == YUKICONNECTOR_C_BUSY &&
        error.source == YUKICONNECTOR_C_SOURCE_IHOOK && error.raw_code == 73 &&
        error.sys_errno == EBUSY && error.stage == 4);
}

void test_lookup_fallback() {
  int calls = 0;
  int status = 0;
  auto by_address = [&](void *address, const char *) noexcept {
    check(address == &calls);
    ++calls;
    return status;
  };
  auto by_path = [&](const char *path) noexcept {
    check(std::string_view(path) == "sample");
    calls += 10;
    return 0;
  };
  auto lookup = [&](const char *path, void *address) {
    calls = 0;
    return yukizygisk::zn::resolve_target(path, address, by_address, by_path);
  };
  check(lookup(nullptr, nullptr) == EINVAL && calls == 0);
  check(lookup("", nullptr) == EINVAL && calls == 0);
  check(lookup("sample", nullptr) == 0 && calls == 10);
  check(lookup("sample", &calls) == 0 && calls == 1);
  status = ENOENT;
  check(lookup(nullptr, &calls) == ENOENT && calls == 1);
  check(lookup("sample", &calls) == 0 && calls == 11);
  for (int failure : {ENOMEM, EOVERFLOW, EIO}) {
    status = failure;
    check(lookup("sample", &calls) == failure && calls == 1);
  }
}

void test_no_valid_rows() {
  constexpr auto empty = [](const yukiihook_c_image_view &, uint32_t,
                            yukiihook_c_symbol_visit_fn visit, void *data,
                            yukiconnector_c_error_info &) noexcept -> int32_t {
    yukiihook_c_symbol_info info{};
    info.struct_size = sizeof(info);
    check(visit(&info, "missing", nullptr, data) == 0);
    info.address = values.data();
    check(visit(&info, "", nullptr, data) == 0);
    check(visit(&info, nullptr, nullptr, data) == 0);
    check(visit(nullptr, "ignored", nullptr, data) == 0);
    return YUKICONNECTOR_C_OK;
  };
  yukiconnector_c_error_info error{};
  check(!create_symbol_table({}, 0, {}, empty, error));
  check(error.status == YUKICONNECTOR_C_NOT_FOUND);
  check(api_get_base_address(nullptr) == nullptr);
  check(api_symbol_lookup(nullptr, "row-", true, nullptr) == nullptr);
  Walk none{};
  api_for_each_symbols(nullptr, verify_row, &none);
  api_free_symbol_resolver(nullptr);
}

void test_image_scope() {
  const auto bytes = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void *image = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(image != MAP_FAILED);
  std::memcpy(image, "borrowed-dynamic-symbol", 24);
  bool inside = false;
  auto iterate = [&](int (*visit)(dl_phdr_info *, size_t, void *),
                     void *data) noexcept {
    inside = true;
    const int result = visit(nullptr, 0, data);
    inside = false;
    // Model an unload immediately after the system loader drops its lock.
    check(munmap(image, bytes) == 0);
    return result;
  };
  yukiconnector_c_error_info error{};
  std::unique_ptr<ZnSymbolResolver> result;
  auto materialize = [&]() noexcept {
    check(inside);
    result = create_symbol_table(
        {}, 0, {},
        [&](const yukiihook_c_image_view &, uint32_t,
            yukiihook_c_symbol_visit_fn visit, void *data,
            yukiconnector_c_error_info &) noexcept -> int32_t {
          check(inside);
          yukiihook_c_symbol_info symbol{};
          symbol.struct_size = sizeof(symbol);
          symbol.address = values.data();
          visit(&symbol, static_cast<const char *>(image), nullptr, data);
          return YUKICONNECTOR_C_OK;
        },
        error);
    return result ? 0 : ENOMEM;
  };
  allocations = {};
  check(yukizygisk::zn::with_system_image_scope(iterate, materialize) == 0);
  check(!inside && result);
  check(api_symbol_lookup(result.get(), "borrowed-dynamic-symbol", false,
                          nullptr) == values.data());
  auto empty = [](auto, void *) noexcept { return 0; };
  check(yukizygisk::zn::with_system_image_scope(empty, materialize) == ENOENT);
  auto failed = [](auto, void *) noexcept {
    errno = EIO;
    return -1;
  };
  check(yukizygisk::zn::with_system_image_scope(failed, materialize) == EIO);
  auto invoke = [](auto callback, void *data) noexcept {
    return callback(nullptr, 0, data);
  };
  check(yukizygisk::zn::with_system_image_scope(
            invoke, []() noexcept { return ENOMEM; }) == ENOMEM);
}
} // namespace

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return allocations.fail() ? nullptr : ::operator new(size);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
  return allocations.fail() ? nullptr : ::operator new[](size);
}

int main() {
  test_lookup_fallback();
  test_table();
  test_discard_partial_result();
  test_no_valid_rows();
  test_image_scope();
}
