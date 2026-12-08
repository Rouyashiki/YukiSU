#include "catalog.hpp"

#include "../crash_evidence.hpp"
#include "../daemon_health.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <utility>

namespace yukizygisk::catalog {
namespace {

bool write_all(int fd, const std::string &text) {
  size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t count = write(fd, text.data() + offset, text.size() - offset);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0) {
      if (count == 0)
        errno = EIO;
      return false;
    }
    offset += static_cast<size_t>(count);
  }
  return true;
}

json::Value entry_json(const Entry &entry) {
  auto value = json::Value::object();
  value["kind"] = static_cast<int>(entry.kind);
  value["target_type"] = static_cast<int>(entry.target_type);
  value["has_companion"] = entry.has_companion;
  value["id"] = entry.id;
  value["target"] = entry.target;
  value["library"] = entry.library;
  value["manifest"] = entry.manifest;
  value["library_sha256"] = entry.library_sha256;
  value["manifest_sha256"] = entry.manifest_sha256;
  return value;
}

json::Value entries_json(const std::vector<Entry> &entries) {
  auto value = json::Value::array();
  for (const auto &entry : entries)
    value.push_back(entry_json(entry));
  return value;
}

bool parse_entry_json(const json::Value &value, Entry *entry) {
  if (!value.is_object() || !value.at("kind").is_number() ||
      !value.at("target_type").is_number() ||
      !value.at("has_companion").is_bool() || !value.at("id").is_string() ||
      !value.at("target").is_string() || !value.at("library").is_string() ||
      !value.at("manifest").is_string() ||
      !value.at("library_sha256").is_string() ||
      !value.at("manifest_sha256").is_string()) {
    return false;
  }
  entry->kind = value.at("kind").u32_or(0);
  entry->target_type = value.at("target_type").u32_or(0);
  entry->has_companion = value.at("has_companion").b;
  entry->id = value.at("id").s;
  entry->target = value.at("target").s;
  entry->library = value.at("library").s;
  entry->manifest = value.at("manifest").s;
  entry->library_sha256 = value.at("library_sha256").s;
  entry->manifest_sha256 = value.at("manifest_sha256").s;
  entry->library_identity.clear();
  return entry->kind >= 1 && entry->kind <= 3 && !entry->id.empty() &&
         !entry->library.empty();
}

std::string file_identity(const struct stat &status) {
  return std::to_string(status.st_dev) + ":" + std::to_string(status.st_ino) +
         ":" + std::to_string(status.st_size) + ":" +
         std::to_string(status.st_mtim.tv_sec) + ":" +
         std::to_string(status.st_mtim.tv_nsec) + ":" +
         std::to_string(status.st_ctim.tv_sec) + ":" +
         std::to_string(status.st_ctim.tv_nsec);
}

std::string publication_marker(int fd) {
  char value[128];
  const ssize_t count = pread(fd, value, sizeof(value), 0);
  return count > 0 ? std::string(value, static_cast<size_t>(count))
                   : std::string{};
}

} // namespace

void Sha256::update(const unsigned char *data, size_t size) {
  bytes_ += size;
  while (size != 0) {
    const size_t count = std::min(size, block_.size() - used_);
    memcpy(block_.data() + used_, data, count);
    used_ += count;
    data += count;
    size -= count;
    if (used_ == block_.size()) {
      transform();
      used_ = 0;
    }
  }
}

std::string Sha256::finish() {
  const uint64_t bits = bytes_ * 8;
  const unsigned char marker = 0x80;
  update(&marker, 1);
  const unsigned char zero = 0;
  while (used_ != 56)
    update(&zero, 1);
  unsigned char length[8];
  for (unsigned index = 0; index < 8; ++index)
    length[index] = static_cast<unsigned char>(bits >> (56 - index * 8));
  update(length, sizeof(length));
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(64);
  for (const auto word : state_)
    for (unsigned shift = 32; shift != 0; shift -= 4)
      result.push_back(hex[(word >> (shift - 4)) & 15]);
  return result;
}

uint32_t Sha256::rotate(uint32_t value, unsigned bits) {
  return (value >> bits) | (value << (32 - bits));
}

void Sha256::transform() {
  static constexpr std::array<uint32_t, 64> constants{
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 64> words{};
  for (size_t index = 0; index < 16; ++index)
    for (size_t byte = 0; byte < 4; ++byte)
      words[index] = (words[index] << 8) | block_[(index * 4) + byte];
  for (size_t index = 16; index < words.size(); ++index) {
    const auto x = words[index - 15], y = words[index - 2];
    words[index] =
        words[index - 16] + (rotate(x, 7) ^ rotate(x, 18) ^ (x >> 3)) +
        words[index - 7] + (rotate(y, 17) ^ rotate(y, 19) ^ (y >> 10));
  }
  auto work = state_;
  for (size_t index = 0; index < words.size(); ++index) {
    const auto a = work[0], b = work[1], c = work[2];
    const auto e = work[4], f = work[5], g = work[6];
    const uint32_t first =
        work[7] + (rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25)) +
        ((e & f) ^ (~e & g)) + constants[index] + words[index];
    const uint32_t second = (rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22)) +
                            ((a & b) ^ (a & c) ^ (b & c));
    for (size_t slot = 7; slot != 0; --slot)
      work[slot] = work[slot - 1];
    work[4] += first;
    work[0] = first + second;
  }
  for (size_t index = 0; index < state_.size(); ++index)
    state_[index] += work[index];
}

bool same_file(const struct stat &left, const struct stat &right) {
  return left.st_dev == right.st_dev && left.st_ino == right.st_ino &&
         left.st_size == right.st_size && left.st_uid == right.st_uid &&
         left.st_mtim.tv_sec == right.st_mtim.tv_sec &&
         left.st_mtim.tv_nsec == right.st_mtim.tv_nsec &&
         left.st_ctim.tv_sec == right.st_ctim.tv_sec &&
         left.st_ctim.tv_nsec == right.st_ctim.tv_nsec;
}

bool same_slot(const Entry &left, const Entry &right) {
  return left.kind == right.kind && left.target_type == right.target_type &&
         left.has_companion == right.has_companion && left.id == right.id &&
         left.target == right.target && left.library == right.library &&
         left.manifest == right.manifest;
}

std::string sha256(const std::string &text) {
  Sha256 digest;
  digest.update(reinterpret_cast<const unsigned char *>(text.data()),
                text.size());
  return digest.finish();
}

bool fingerprint_file(const std::string &path, std::string *digest,
                      std::string *identity) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return false;
  struct stat before{}, after{}, named{};
  bool ok = fstat(fd, &before) == 0;
  if (ok && (!S_ISREG(before.st_mode) || before.st_uid != 0)) {
    ok = false;
    errno = EACCES;
  }
  Sha256 hash;
  std::array<unsigned char, 32768> bytes{};
  while (ok) {
    const ssize_t count = read(fd, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0) {
      ok = false;
      break;
    }
    if (count == 0)
      break;
    hash.update(bytes.data(), static_cast<size_t>(count));
  }
  if (ok) {
    ok = fstat(fd, &after) == 0 && stat(path.c_str(), &named) == 0 &&
         same_file(before, after) && same_file(after, named);
    if (!ok)
      errno = ESTALE;
  }
  const int error = errno;
  close(fd);
  if (ok) {
    *digest = hash.finish();
    if (identity != nullptr)
      *identity = file_identity(after);
  } else
    errno = error;
  return ok;
}

bool Catalog::fingerprint_entry(
    Entry *entry,
    std::map<std::string, std::pair<std::string, std::string>> *cache) {
  for (const auto pair :
       {std::make_pair(&entry->library, &entry->library_sha256),
        std::make_pair(&entry->manifest, &entry->manifest_sha256)}) {
    if (pair.first->empty()) {
      pair.second->clear();
      continue;
    }
    auto found = cache->find(*pair.first);
    if (found == cache->end()) {
      std::string digest, identity;
      if (!fingerprint_file(*pair.first, &digest, &identity))
        return false;
      found = cache
                  ->emplace(*pair.first, std::make_pair(std::move(digest),
                                                        std::move(identity)))
                  .first;
    }
    *pair.second = found->second.first;
    if (pair.first == &entry->library)
      entry->library_identity = found->second.second;
  }
  return true;
}

bool Catalog::fingerprints(std::vector<Entry> *entries) {
  if (entries->size() > 4096) {
    errno = E2BIG;
    return false;
  }
  std::map<std::string, std::pair<std::string, std::string>> cache;
  for (auto &entry : *entries) {
    if (!fingerprint_entry(&entry, &cache))
      return false;
  }
  return true;
}

bool Catalog::initialize(const std::string &directory, uint32_t abi,
                         const std::string &boot, int lifetime_lock,
                         bool live_consumers, std::vector<Entry> *entries) {
  directory_ = directory;
  boot_ = boot;
  abi_ = abi;
  lifetime_lock_ = lifetime_lock;
  entries_.clear();
  digest_.clear();
  published_ = false;
  marker_confirmed_ = false;
  reboot_required_ = false;
  verified_ = false;
  last_error_ = 0;
  if (boot.empty() || (abi != 1 && abi != 2) || lifetime_lock < 0 ||
      entries == nullptr) {
    return failure(EINVAL);
  }
  if (entries->size() > 4096) {
    return failure(E2BIG);
  }
  std::string text;
  errno = 0;
  const std::string catalog_path = directory + "/" + health::catalog_name(abi);
  struct stat saved_status{};
  if (lstat(catalog_path.c_str(), &saved_status) == 0 &&
      (!S_ISREG(saved_status.st_mode) || saved_status.st_uid != 0 ||
       saved_status.st_nlink != 1 || (saved_status.st_mode & 0777) != 0600))
    return failure(EACCES, true);
  errno = 0;
  const bool exists =
      crash::read_bounded(catalog_path, crash::kMaxDocument, &text);
  const int read_error = errno;
  errno = 0;
  const std::string marker = publication_marker(lifetime_lock);
  if (errno != 0)
    return failure(errno);
  const bool marked = marker == boot;
  const bool prior_boot = marker.size() == 36 && marker != boot;
  auto saved = json::parse(text);
  const bool same_boot = saved.at("boot_id").string_or("") == boot;
  const bool valid = saved.is_object() && saved.at("version").u32_or(0) == 1 &&
                     saved.at("abi").u32_or(0) == abi &&
                     saved.at("published").is_bool() &&
                     saved.at("entries").is_array() &&
                     saved.at("sha256").string_or("") ==
                         sha256(json::dump(saved.at("entries")));
  if ((!exists && read_error != ENOENT) ||
      (exists && !valid && (!prior_boot || live_consumers)) ||
      ((!exists || !same_boot) && (marked || live_consumers))) {
    return failure(ESTALE, true);
  }
  if (exists && valid && same_boot) {
    const bool saved_published = saved.at("published").b;
    if (marked && !saved_published)
      return failure(ESTALE, true);
    if (saved_published || marked || live_consumers) {
      const auto &previous = saved.at("entries").a;
      if (previous.size() > 4096)
        return failure(E2BIG);
      std::map<std::string, std::pair<std::string, std::string>> cache;
      std::vector<Entry> ordered;
      ordered.reserve(previous.size() + entries->size());
      std::vector<bool> used(entries->size(), false);
      bool changed = false;
      for (const auto &value : previous) {
        Entry prior;
        if (!parse_entry_json(value, &prior))
          return failure(ESTALE, true);
        const std::string saved_lib_sha = prior.library_sha256;
        const std::string saved_manifest_sha = prior.manifest_sha256;
        size_t index = 0;
        for (; index < entries->size(); ++index) {
          if (!used[index] && same_slot((*entries)[index], prior))
            break;
        }
        Entry resolved = index < entries->size() ? (*entries)[index] : prior;
        if (index < entries->size())
          used[index] = true;
        if (!fingerprint_entry(&resolved, &cache))
          return failure(ESTALE, true);
        if (resolved.library_sha256 != saved_lib_sha ||
            resolved.manifest_sha256 != saved_manifest_sha) {
          changed = true;
        }
        ordered.push_back(std::move(resolved));
      }
      for (size_t index = 0; index < entries->size(); ++index) {
        if (used[index] || (*entries)[index].kind != 1)
          continue;
        const bool duplicate = std::any_of(
            ordered.begin(), ordered.end(), [&](const Entry &existing) {
              return existing.kind == 1 &&
                     (existing.id == (*entries)[index].id ||
                      existing.library == (*entries)[index].library);
            });
        if (duplicate || ordered.size() >= 4096)
          continue;
        Entry appended = (*entries)[index];
        if (!fingerprint_entry(&appended, &cache))
          continue;
        ordered.push_back(std::move(appended));
        changed = true;
      }
      *entries = std::move(ordered);
      if (changed)
        return save(*entries, saved_published);
      published_ = saved_published;
      entries_ = *entries;
      digest_ = sha256(json::dump(entries_json(entries_)));
      verified_ = true;
      last_error_ = 0;
      return true;
    }
  }
  if (!fingerprints(entries)) {
    verified_ = false;
    return failure(errno, false);
  }
  return save(*entries, false);
}

bool Catalog::save(const std::vector<Entry> &entries, bool published) {
  auto document = json::Value::object();
  document["version"] = 1;
  document["boot_id"] = boot_;
  document["abi"] = static_cast<int>(abi_);
  document["published"] = published;
  document["entries"] = entries_json(entries);
  document["sha256"] = sha256(json::dump(document.at("entries")));
  const std::string text = json::dump(document);
  if (text.size() > crash::kMaxDocument) {
    return failure(EFBIG);
  }
  const int directory =
      open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (directory < 0)
    return failure(errno);
  struct stat status{};
  if (fstat(directory, &status) != 0 || status.st_uid != 0 ||
      (status.st_mode & 0777) != 0700) {
    close(directory);
    return failure(EACCES);
  }
  std::string temporary;
  int fd = -1;
  for (unsigned attempt = 0; attempt < 16; ++attempt) {
    temporary = std::string(health::catalog_name(abi_)) + ".tmp." +
                std::to_string(getpid()) + "." + std::to_string(attempt);
    fd = openat(directory, temporary.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0 || errno != EEXIST)
      break;
  }
  bool ok = fd >= 0;
  if (ok)
    ok = write_all(fd, text) && fsync(fd) == 0;
  int error = ok ? 0 : errno;
  if (fd >= 0 && close(fd) != 0 && ok) {
    ok = false;
    error = errno;
  }
  if (ok) {
    ok = renameat(directory, temporary.c_str(), directory,
                  health::catalog_name(abi_)) == 0 &&
         fsync(directory) == 0;
    if (!ok)
      error = errno;
  }
  if (!ok && fd >= 0)
    (void)unlinkat(directory, temporary.c_str(), 0);
  close(directory);
  if (!ok) {
    return failure(error);
  }
  entries_ = entries;
  published_ = published;
  digest_ = sha256(json::dump(entries_json(entries_)));
  verified_ = true;
  last_error_ = 0;
  return true;
}

bool Catalog::publish() {
  if (reboot_required_) {
    return failure(ESTALE, true);
  }
  if (!verified_)
    return failure(last_error_);
  if (published_ && marker_confirmed_)
    return true;
  if (!published_ && !save(entries_, true))
    return false;
  ssize_t count;
  do {
    count = pwrite(lifetime_lock_, boot_.data(), boot_.size(), 0);
  } while (count < 0 && errno == EINTR);
  if (count != static_cast<ssize_t>(boot_.size()))
    return failure(count < 0 ? errno : EIO);
  if (ftruncate(lifetime_lock_, static_cast<off_t>(boot_.size())) != 0 ||
      fsync(lifetime_lock_) != 0) {
    return failure(errno);
  }
  marker_confirmed_ = true;
  last_error_ = 0;
  return true;
}

bool Catalog::replace(std::vector<Entry> *entries,
                      std::vector<std::string> *changed_libraries) {
  if (changed_libraries != nullptr)
    changed_libraries->clear();
  if (reboot_required_)
    return failure(ESTALE, true);
  if (entries == nullptr) {
    if (!published_)
      return failure(EINVAL);
    errno = EINVAL;
    return false;
  }
  if (entries->size() > 4096) {
    if (!published_)
      return failure(E2BIG);
    errno = E2BIG;
    return false;
  }
  if (!published_) {
    if (!fingerprints(entries)) {
      verified_ = false;
      return failure(errno, false);
    }
    return save(*entries, false);
  }

  std::map<std::string, std::pair<std::string, std::string>> cache;
  std::vector<Entry> valid_scanned;
  valid_scanned.reserve(entries->size());
  for (auto candidate : *entries) {
    if (fingerprint_entry(&candidate, &cache))
      valid_scanned.push_back(std::move(candidate));
  }

  auto record_changed_library = [&](const std::string &path) {
    if (changed_libraries == nullptr || path.empty())
      return;
    if (std::find(changed_libraries->begin(), changed_libraries->end(), path) ==
        changed_libraries->end()) {
      changed_libraries->push_back(path);
    }
  };

  const size_t prior_count = entries_.size();
  std::vector<Entry> updated = entries_;
  std::vector<bool> used(valid_scanned.size(), false);
  for (auto &slot : updated) {
    size_t index = 0;
    for (; index < valid_scanned.size(); ++index) {
      if (!used[index] && same_slot(slot, valid_scanned[index]))
        break;
    }
    if (index < valid_scanned.size()) {
      used[index] = true;
      const Entry &fresh = valid_scanned[index];
      if (slot.library_sha256 != fresh.library_sha256)
        record_changed_library(slot.library);
      slot.library_sha256 = fresh.library_sha256;
      slot.manifest_sha256 = fresh.manifest_sha256;
      slot.library_identity = fresh.library_identity;
      continue;
    }
    Entry probe = slot;
    if (fingerprint_entry(&probe, &cache)) {
      if (slot.library_sha256 != probe.library_sha256)
        record_changed_library(slot.library);
      slot.library_sha256 = probe.library_sha256;
      slot.manifest_sha256 = probe.manifest_sha256;
      slot.library_identity = probe.library_identity;
    }
  }

  for (size_t index = 0; index < valid_scanned.size(); ++index) {
    if (used[index] || valid_scanned[index].kind != 1)
      continue;
    const bool exists_already =
        std::any_of(updated.begin(), updated.end(), [&](const Entry &existing) {
          return existing.kind == 1 &&
                 (existing.id == valid_scanned[index].id ||
                  existing.library == valid_scanned[index].library);
        });
    if (exists_already || updated.size() >= 4096)
      continue;
    updated.push_back(valid_scanned[index]);
  }

  if (updated.size() > prior_count) {
    if (!save(updated, true)) {
      const int save_error = errno;
      if (changed_libraries != nullptr)
        changed_libraries->clear();
      verified_ = true;
      last_error_ = 0;
      *entries = entries_;
      errno = save_error;
      return false;
    }
    *entries = entries_;
    return true;
  }

  const std::string next_digest = sha256(json::dump(entries_json(updated)));
  entries_ = std::move(updated);
  if (next_digest != digest_) {
    if (!save(entries_, true)) {
      digest_ = next_digest;
      verified_ = true;
      last_error_ = 0;
    }
  } else {
    verified_ = true;
    last_error_ = 0;
  }
  *entries = entries_;
  return true;
}

bool Catalog::observe_library_image(const std::string &path,
                                    const struct stat &status,
                                    const std::string &library_sha256,
                                    bool settled_on_disk,
                                    bool *identity_changed,
                                    bool *content_changed) {
  if (identity_changed != nullptr)
    *identity_changed = false;
  if (content_changed != nullptr)
    *content_changed = false;
  if (reboot_required_)
    return failure(ESTALE, true);
  if (!verified_)
    return failure(last_error_ != 0 ? last_error_ : ESTALE);
  if (path.empty() || library_sha256.size() != 64) {
    errno = EINVAL;
    return false;
  }
  if (!S_ISREG(status.st_mode) || status.st_uid != 0 || status.st_size <= 0) {
    errno = EACCES;
    return false;
  }

  bool matched = false;
  bool id_changed = false;
  bool sha_changed = false;
  const std::string current_identity = file_identity(status);
  for (const auto &entry : entries_) {
    if (entry.library != path)
      continue;
    matched = true;
    if (entry.library_identity != current_identity)
      id_changed = true;
    if (entry.library_sha256 != library_sha256)
      sha_changed = true;
  }
  if (!matched) {
    errno = ENOENT;
    return false;
  }
  if (!id_changed && !sha_changed)
    return true;

  std::map<std::string, std::string> manifest_digests;
  for (auto &entry : entries_) {
    if (entry.library != path)
      continue;
    entry.library_identity = current_identity;
    entry.library_sha256 = library_sha256;
    if (!entry.manifest.empty()) {
      auto found = manifest_digests.find(entry.manifest);
      if (found == manifest_digests.end()) {
        std::string digest;
        if (fingerprint_file(entry.manifest, &digest, nullptr)) {
          found =
              manifest_digests.emplace(entry.manifest, std::move(digest)).first;
        }
      }
      if (found != manifest_digests.end())
        entry.manifest_sha256 = found->second;
    }
  }

  if (identity_changed != nullptr)
    *identity_changed = id_changed;
  if (content_changed != nullptr)
    *content_changed = sha_changed;

  const std::string next_digest = sha256(json::dump(entries_json(entries_)));
  if (next_digest != digest_) {
    if (settled_on_disk) {
      if (!save(entries_, published_)) {
        digest_ = next_digest;
        verified_ = true;
        last_error_ = 0;
      }
    } else {
      digest_ = next_digest;
    }
  }
  return true;
}

bool Catalog::validate_library_fd(const std::string &path, int fd) {
  if (reboot_required_)
    return failure(ESTALE, true);
  if (!verified_)
    return failure(last_error_ != 0 ? last_error_ : ESTALE);
  if (fd < 0) {
    errno = errno != 0 ? errno : EBADF;
    return false;
  }
  struct stat status{};
  if (fstat(fd, &status) != 0)
    return false;
  const auto entry = std::find_if(
      entries_.begin(), entries_.end(),
      [&](const auto &candidate) { return candidate.library == path; });
  if (entry == entries_.end() || !S_ISREG(status.st_mode) ||
      status.st_uid != 0 || status.st_size <= 0 ||
      entry->library_identity.empty() ||
      file_identity(status) != entry->library_identity) {
    errno = ESTALE;
    return false;
  }
  return true;
}

bool Catalog::failure(int error, bool reboot) {
  last_error_ = error != 0 ? error : EIO;
  reboot_required_ |= reboot;
  errno = last_error_;
  return false;
}

} // namespace yukizygisk::catalog
