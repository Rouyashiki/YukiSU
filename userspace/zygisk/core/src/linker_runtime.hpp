#pragma once

#include <link.h>
#include <yukiconnector.hpp>
#if !YUKICONNECTOR_HAS_LINKER
#include <yukilinker.h>
#endif

#include "checked_storage.hpp"
#include "plt_results.hpp"
#include <yukiplt/detail/checked_shared.hpp>

#include <memory>

namespace yukizygisk::linker {

bool initialize() noexcept;
bool ready() noexcept;
bool shutdown() noexcept;
void after_fork_child_local() noexcept;
// End Core dependency-directory access after the pre-specialize callbacks.
void close_dependency_directories() noexcept;
bool handoff_ready(uintptr_t base, size_t size) noexcept;
bool fallback_allowed(const yukilinker_c_error &error) noexcept;
bool bind_native(const yukilinker_c_native_services *incoming) noexcept;
bool native_window_open() noexcept;
bool revoke_native() noexcept;

struct LibraryState;
struct LeaseState;

enum class PremapOutcome : uint8_t {
  Premapped,
  DeferredToChild,
  Failed,
};

// The Core retains failed operations until explicit cleanup succeeds.
class Library {
public:
  Library() noexcept = default;
  Library(Library &&other) noexcept;
  Library(const Library &) = delete;
  Library &operator=(const Library &) = delete;
  Library &operator=(Library &&other) noexcept;
  ~Library();

  // Borrow both fds; the directory dup lasts through pre-specialize.
  bool open(int fd, const char *name, int directory, bool use_private,
            bool file_backed, bool force_system_load,
            bool materialize_file_backed = false) noexcept;
  PremapOutcome premap(int fd, const char *name, int directory,
                       bool file_backed, bool is_fixed_context,
                       int lazy_module_id = -1,
                       int (*lazy_directory)(int) = nullptr) noexcept;
  bool activate() noexcept;
  void *symbol(const char *name) const noexcept;
  bool close() noexcept;
  bool retained() const noexcept { return state_ != nullptr; }
  bool loaded() const noexcept;
  bool is_private() const noexcept;
  bool is_premapped() const noexcept;
  const char *origin() const noexcept;

private:
  friend class Execution;
  LibraryState *state_ = nullptr;
};

class Execution {
public:
  explicit Execution(const Library &library, bool admitted = true) noexcept;
  ~Execution();
  Execution(const Execution &) = delete;
  Execution &operator=(const Execution &) = delete;
  explicit operator bool() const noexcept { return active_; }

private:
  LeaseState *lease_ = nullptr;
  bool active_ = false;
};

// A stable PHDR copy and an image lease outlive every custom YukiPLT handle.
struct PrivateImage {
  yukilinker_c_image_id id{};
  uint64_t device = 0;
  uint64_t inode = 0;
  yukiplt::NamedImage named;
  CheckedVector<ElfW(Phdr)> headers;
  LeaseState *lease = nullptr;
  ~PrivateImage();
};
using PrivateImagePtr = yukiplt::detail::CheckedShared<PrivateImage>;
using PrivateImages = CheckedVector<PrivateImagePtr>;
yukiplt::Result<PrivateImagePtr> private_image(const void *address);
yukiplt::Result<PrivateImagePtr> private_image(dev_t device, uint64_t inode,
                                               bool *ambiguous = nullptr);
yukiplt::Result<PrivateImages> private_images();
yukiplt::HookResult hook_batch(yukiplt::MapsCache &cache,
                               const yukiplt::NamedImage &image,
                               const yukiplt::HookRequest *requests,
                               size_t count, yukiplt::SlotReport *reports,
                               yukiplt::OperationDiagnostic *diagnostic);

} // namespace yukizygisk::linker
