#include "process_maps.hpp"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <utility>

namespace yukizygisk {
namespace {
bool space(char value) noexcept {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r' ||
         value == '\f' || value == '\v';
}

bool separator(const char *&cursor, const char *end) noexcept {
  if (cursor == end || !space(*cursor))
    return false;
  do {
    ++cursor;
  } while (cursor != end && space(*cursor));
  return true;
}

bool consume(const char *&cursor, const char *end, char expected) noexcept {
  if (cursor == end || *cursor != expected)
    return false;
  ++cursor;
  return true;
}

template <typename T>
bool number(const char *&cursor, const char *end, T &value, int base) noexcept {
  auto result = std::from_chars(cursor, end, value, base);
  if (result.ec != std::errc{})
    return false;
  cursor = result.ptr;
  return true;
}

bool parse(const char *line, size_t length, MapInfo &map,
           std::string_view &path) noexcept {
  const char *cursor = line;
  const char *end = line + length;
  uintptr_t begin = 0, limit = 0;
  uint64_t offset = 0, inode = 0;
  unsigned major_id = 0, minor_id = 0;
  if (!number(cursor, end, begin, 16) || !consume(cursor, end, '-') ||
      !number(cursor, end, limit, 16) || begin >= limit ||
      !separator(cursor, end) || end - cursor < 4)
    return false;
  const char r = cursor[0], w = cursor[1], x = cursor[2], p = cursor[3];
  if ((r != 'r' && r != '-') || (w != 'w' && w != '-') ||
      (x != 'x' && x != '-') || (p != 'p' && p != 's'))
    return false;
  cursor += 4;
  if (!separator(cursor, end) || !number(cursor, end, offset, 16) ||
      !separator(cursor, end) || !number(cursor, end, major_id, 16) ||
      !consume(cursor, end, ':') || !number(cursor, end, minor_id, 16) ||
      !separator(cursor, end) || !number(cursor, end, inode, 10))
    return false;
  if (cursor != end && !separator(cursor, end))
    return false;
  if (end != cursor && end[-1] == '\n')
    --end;
  for (const char *it = cursor; it != end; ++it)
    if (*it == '\0')
      return false;
  map.start = begin;
  map.end = limit;
  map.perms = (r == 'r' ? PROT_READ : 0) | (w == 'w' ? PROT_WRITE : 0) |
              (x == 'x' ? PROT_EXEC : 0);
  map.is_private = p == 'p';
  map.offset = offset;
  map.dev = makedev(major_id, minor_id);
  map.inode = inode;
  path = std::string_view(cursor, static_cast<size_t>(end - cursor));
  return true;
}
} // namespace

MapList MapInfo::Scan(int *error) noexcept {
  constexpr int kMaxAttempts = 4;
  MapList maps;
  char *line = nullptr;
  size_t capacity = 0;
  int failure = 0;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    maps.clear();
    errno = 0;
    std::unique_ptr<FILE, int (*)(FILE *)> stream(
        fopen("/proc/self/maps", "re"), fclose);
    if (!stream) {
      failure = errno != 0 ? errno : EIO;
      break;
    }
    failure = 0;
    bool retry = false;
    for (;;) {
      errno = 0;
      const ssize_t length = getline(&line, &capacity, stream.get());
      const int read_error = errno;
      const bool failed = ferror(stream.get()) != 0;
      if (failed || length < 0) {
        if (failed || !feof(stream.get()))
          failure = read_error != 0 ? read_error : EIO;
        break;
      }
      MapInfo map;
      std::string_view path;
      if (!parse(line, static_cast<size_t>(length), map, path)) {
        failure = EINVAL;
        break;
      }
      if (!maps.empty() && map.start < maps.back().end) {
        // Concurrent VMA changes can make seq_file restart out of order.
        failure = EINVAL;
        retry = true;
        break;
      }
      if (!map.path.try_assign(path) || !maps.try_push_back(std::move(map))) {
        failure = ENOMEM;
        break;
      }
    }
    if (!retry || attempt + 1 >= kMaxAttempts)
      break;
  }
  free(line);
  if (error != nullptr)
    *error = failure;
  if (failure != 0)
    return {};
  return maps;
}

} // namespace yukizygisk
