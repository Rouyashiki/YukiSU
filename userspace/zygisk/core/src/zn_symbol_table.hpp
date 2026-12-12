#pragma once

#include "checked_storage.hpp"
#include "module_exceptions.hpp"
#include <yukiconnector.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

struct ResolvedSymbol {
  size_t name_offset = 0;
  void *addr = nullptr;
  size_t size = 0;
};

struct ZnSymbolResolver {
  yukizygisk::CheckedString path;
  uintptr_t base = 0;
  std::unique_ptr<ResolvedSymbol[]> symbols;
  size_t symbol_count = 0;
  size_t symbol_capacity = 0;
  std::unique_ptr<char[]> names;
  size_t names_size = 0;
  size_t names_capacity = 0;
};

namespace yukizygisk::zn {

// A missing address may be retried by path. Never mask a resource error.
template <class ByAddress, class ByPath>
[[nodiscard]] int resolve_target(const char *path, void *address,
                                 ByAddress &&by_address,
                                 ByPath &&by_path) noexcept {
  static_assert(noexcept(by_address(address, path)));
  static_assert(noexcept(by_path(path)));
  static_assert(std::is_same_v<decltype(by_address(address, path)), int>);
  static_assert(std::is_same_v<decltype(by_path(path)), int>);
  if (address) {
    const int error = by_address(address, path);
    if (error != ENOENT)
      return error;
  }
  if (!path || !*path)
    return address ? ENOENT : EINVAL;
  return by_path(path);
}

// Name offsets stay valid when the pool moves. Prepare both allocations before
// replacing either buffer, so a failed append leaves the old records intact.
inline int32_t append_resolved_symbol(ZnSymbolResolver &r, const char *name,
                                      void *addr, size_t size) noexcept {
  const size_t length = std::strlen(name);
  constexpr size_t limit = PTRDIFF_MAX;
  if (r.names_size >= limit || length >= limit - r.names_size)
    return YUKICONNECTOR_C_BUFFER_TOO_SMALL;
  const size_t needed = r.names_size + length + 1;
  size_t name_capacity = r.names_capacity;
  size_t symbol_capacity = r.symbol_capacity;
  std::unique_ptr<char[]> names;
  std::unique_ptr<ResolvedSymbol[]> symbols;

  if (r.symbol_count == symbol_capacity) {
    constexpr size_t max_symbols = limit / sizeof(ResolvedSymbol);
    if (symbol_capacity >= max_symbols)
      return YUKICONNECTOR_C_BUFFER_TOO_SMALL;
    symbol_capacity = symbol_capacity == 0 ? 256
                                           : (symbol_capacity > max_symbols / 2
                                                  ? max_symbols
                                                  : symbol_capacity * 2);
  }
  if (needed > name_capacity) {
    if (!name_capacity)
      name_capacity = 4096;
    while (name_capacity < needed)
      name_capacity = name_capacity > limit / 2 ? limit : name_capacity * 2;
    names.reset(new (std::nothrow) char[name_capacity]);
    if (!names)
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
  }
  if (symbol_capacity != r.symbol_capacity) {
    symbols.reset(new (std::nothrow) ResolvedSymbol[symbol_capacity]);
    if (!symbols)
      return YUKICONNECTOR_C_OUT_OF_MEMORY;
    if (r.symbol_count)
      std::copy_n(r.symbols.get(), r.symbol_count, symbols.get());
    r.symbols = std::move(symbols);
    r.symbol_capacity = symbol_capacity;
  }
  if (names) {
    if (r.names_size)
      std::memcpy(names.get(), r.names.get(), r.names_size);
    r.names = std::move(names);
    r.names_capacity = name_capacity;
  }
  std::memcpy(r.names.get() + r.names_size, name, length + 1);
  r.symbols[r.symbol_count++] = ResolvedSymbol{r.names_size, addr, size};
  r.names_size = needed;
  return YUKICONNECTOR_C_OK;
}

template <typename Enumerate>
[[nodiscard]] std::unique_ptr<ZnSymbolResolver>
create_symbol_table(CheckedString path, uintptr_t base,
                    const yukiihook_c_image_view &view, Enumerate &&enumerate,
                    yukiconnector_c_error_info &error) noexcept {
  error = {};
  error.struct_size = sizeof(error);
  auto r = yukizygisk::try_make_unique<ZnSymbolResolver>();
  if (!r) {
    error.status = YUKICONNECTOR_C_OUT_OF_MEMORY;
    return nullptr;
  }
  r->path = std::move(path);
  r->base = base;
  auto input = view;
  input.name = r->path.empty() ? nullptr : r->path.c_str();
  struct SymbolCollector {
    ZnSymbolResolver &resolver;
    int32_t status = YUKICONNECTOR_C_OK;
  } collector{*r};
  constexpr uint32_t flags =
      YUKIIHOOK_C_RESOLVE_DYNSYM | YUKIIHOOK_C_RESOLVE_SYMTAB |
      YUKIIHOOK_C_RESOLVE_DEBUGDATA | YUKIIHOOK_C_RESOLVE_NO_CACHE;
  const auto collect = [](const yukiihook_c_symbol_info *info, const char *name,
                          const char *, void *raw) noexcept -> int {
    if (!raw)
      return 0;
    auto &c = *static_cast<SymbolCollector *>(raw);
    if (!info || !name || !*name || !info->address)
      return 0;
    c.status = append_resolved_symbol(c.resolver, name, info->address,
                                      info->symbol_size);
    return c.status != YUKICONNECTOR_C_OK;
  };
  static_assert(noexcept(std::forward<Enumerate>(enumerate)(
      input, flags, collect, &collector, error)));
  const int32_t status = std::forward<Enumerate>(enumerate)(
      input, flags, collect, &collector, error);
  if (status != YUKICONNECTOR_C_OK) {
    error.status = status;
    return nullptr;
  }
  // The visitor's nonzero return is a successful early stop to the source.
  if (collector.status != YUKICONNECTOR_C_OK || r->symbol_count == 0) {
    error.status = collector.status != YUKICONNECTOR_C_OK
                       ? collector.status
                       : YUKICONNECTOR_C_NOT_FOUND;
    return nullptr;
  }
  return r;
}

inline void api_free_symbol_resolver(ZnSymbolResolver *resolver) {
  delete resolver;
}

inline void *api_get_base_address(ZnSymbolResolver *resolver) {
  return resolver == nullptr ? nullptr
                             : reinterpret_cast<void *>(resolver->base);
}

inline void *api_symbol_lookup(ZnSymbolResolver *resolver, const char *name,
                               bool prefix, size_t *size) {
  if (resolver == nullptr || name == nullptr)
    return nullptr;
  size_t n = strlen(name);
  for (size_t i = 0; i < resolver->symbol_count; ++i) {
    const ResolvedSymbol &sym = resolver->symbols[i];
    const char *sym_name = resolver->names.get() + sym.name_offset;
    bool match =
        prefix ? strncmp(sym_name, name, n) == 0 : strcmp(sym_name, name) == 0;
    if (!match)
      continue;
    if (size != nullptr)
      *size = sym.size;
    return sym.addr;
  }
  return nullptr;
}

inline void api_for_each_symbols(ZnSymbolResolver *resolver,
                                 bool (*callback)(const char *name, void *addr,
                                                  size_t size, void *data),
                                 void *data) {
  if (resolver == nullptr || callback == nullptr)
    return;
  for (size_t i = 0; i < resolver->symbol_count; ++i) {
    const ResolvedSymbol &sym = resolver->symbols[i];
    bool keep_going = false;
    if (!module_exceptions::visit_symbol(
            callback, resolver->names.get() + sym.name_offset, sym.addr,
            sym.size, data, &keep_going)) {
      errno = ECANCELED;
      break;
    }
    if (!keep_going)
      break;
  }
}
} // namespace yukizygisk::zn
