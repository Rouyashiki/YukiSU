#pragma once

#include <sys/stat.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace yukizygisk::catalog {

struct Entry {
  uint32_t kind = 0;
  uint32_t target_type = 0;
  bool has_companion = false;
  std::string id;
  std::string target;
  std::string library;
  std::string manifest;
  std::string library_sha256;
  std::string manifest_sha256;
  std::string library_identity;
};

class Sha256 {
public:
  void update(const unsigned char *data, size_t size);
  std::string finish();

private:
  static uint32_t rotate(uint32_t value, unsigned bits);
  void transform();

  std::array<uint32_t, 8> state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                 0xa54ff53a, 0x510e527f, 0x9b05688c,
                                 0x1f83d9ab, 0x5be0cd19};
  std::array<unsigned char, 64> block_{};
  size_t used_ = 0;
  uint64_t bytes_ = 0;
};

bool same_file(const struct stat &left, const struct stat &right);
bool same_slot(const Entry &left, const Entry &right);
std::string sha256(const std::string &text);
bool fingerprint_file(const std::string &path, std::string *digest,
                      std::string *identity = nullptr);

class Catalog {
public:
  bool initialize(const std::string &directory, uint32_t abi,
                  const std::string &boot, int lifetime_lock,
                  bool live_consumers, std::vector<Entry> *entries);
  bool publish();
  bool replace(std::vector<Entry> *entries,
               std::vector<std::string> *changed_libraries = nullptr);
  bool observe_library_image(const std::string &path, const struct stat &status,
                             const std::string &library_sha256,
                             bool settled_on_disk,
                             bool *identity_changed = nullptr,
                             bool *content_changed = nullptr);
  bool validate_library_fd(const std::string &path, int fd);
  [[nodiscard]] bool frozen() const { return published_; }
  [[nodiscard]] bool reboot_required() const { return reboot_required_; }
  [[nodiscard]] const std::string &digest() const { return digest_; }
  [[nodiscard]] int error() const { return last_error_; }

private:
  bool save(const std::vector<Entry> &entries, bool published);
  bool failure(int error, bool reboot = false);
  static bool fingerprint_entry(
      Entry *entry,
      std::map<std::string, std::pair<std::string, std::string>> *cache);
  static bool fingerprints(std::vector<Entry> *entries);
  std::string directory_;
  std::string boot_;
  uint32_t abi_ = 0;
  int lifetime_lock_ = -1;
  std::vector<Entry> entries_;
  std::string digest_;
  bool published_ = false;
  bool marker_confirmed_ = false;
  bool reboot_required_ = false;
  bool verified_ = false;
  int last_error_ = 0;
};

} // namespace yukizygisk::catalog
