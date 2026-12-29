#pragma once

#include <link.h>
#include <yukiconnector.hpp>
#if !YUKICONNECTOR_HAS_LINKER
#include <yukilinker.h>
#endif

#include "checked_storage.hpp"
#include "plt_results.hpp"
#include <yukiplt/detail/checked_shared.hpp>

#include <cstdint>
#include <memory>
#include <unistd.h>

namespace yukizygisk::linker {

bool initialize() noexcept;
bool ready() noexcept;
bool shutdown() noexcept;
void prepare_fork_local() noexcept;
void after_fork_parent_local() noexcept;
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
struct PrivateImage;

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
  bool owns_image(const PrivateImage *pin,
                  const yukiplt::ImageView &view) const noexcept;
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
yukiplt::Result<PrivateImagePtr> private_image(const void *address,
                                               bool allow_page_aligned = true);
yukiplt::Result<PrivateImagePtr> private_image(dev_t device, uint64_t inode,
                                               bool *ambiguous = nullptr);
yukiplt::Result<PrivateImages> private_images();
yukiplt::HookResult hook_batch(yukiplt::MapsCache &cache,
                               const yukiplt::NamedImage &image,
                               const yukiplt::HookRequest *requests,
                               size_t count, yukiplt::SlotReport *reports,
                               yukiplt::OperationDiagnostic *diagnostic);
yukiplt::HookResult hook_symbol(yukiplt::MapsCache &cache,
                                const yukiplt::NamedImage &image,
                                const char *symbol, void *replacement,
                                void **out_original,
                                yukiplt::OperationDiagnostic *diagnostic,
                                size_t *out_slot_count = nullptr,
                                const yukiplt::SymbolHookOptions &options = {});

inline uintptr_t untag_address(const void *address) noexcept {
  return yukizygisk::untag_plt_address(address);
}

inline size_t runtime_page_size() noexcept {
  const long raw = sysconf(_SC_PAGESIZE);
  const size_t ps = raw > 0 ? static_cast<size_t>(raw) : size_t{4096};
  return (ps != 0 && (ps & (ps - 1U)) == 0) ? ps : size_t{4096};
}

inline bool min_load_vaddr(const yukiplt::ImageView &view,
                           uintptr_t &min_vaddr) noexcept {
  if (view.phdr_table == nullptr || view.phdr_count == 0 ||
      reinterpret_cast<uintptr_t>(view.phdr_table) %
              alignof(yukiplt::NativeElfPhdr) !=
          0)
    return false;
  bool found = false;
  uintptr_t lowest = 0;
  for (size_t i = 0; i < view.phdr_count; ++i) {
    const auto &ph = view.phdr_table[i];
    if (ph.p_type != PT_LOAD || ph.p_memsz == 0 || ph.p_filesz > ph.p_memsz)
      continue;
    const auto vaddr = static_cast<uintptr_t>(ph.p_vaddr);
    const auto memsz = static_cast<uintptr_t>(ph.p_memsz);
    if (vaddr > UINTPTR_MAX - memsz)
      continue;
    if (!found || vaddr < lowest) {
      lowest = vaddr;
      found = true;
    }
  }
  if (!found)
    return false;
  if (lowest > UINTPTR_MAX - view.load_bias && view.instance_token == 0) {
    if (view.phdr_count > UINTPTR_MAX / sizeof(yukiplt::NativeElfPhdr))
      return false;
    const uintptr_t phdr_bytes =
        view.phdr_count * sizeof(yukiplt::NativeElfPhdr);
    const auto table_begin = reinterpret_cast<uintptr_t>(view.phdr_table);
    if (table_begin > UINTPTR_MAX - phdr_bytes)
      return false;
    const uintptr_t table_end = table_begin + phdr_bytes;
    const uintptr_t base0 = view.load_bias + lowest;
    bool anchored = false;
    for (size_t i = 0; i < view.phdr_count; ++i) {
      const auto &ph = view.phdr_table[i];
      if (ph.p_type != PT_LOAD || ph.p_filesz == 0 ||
          (ph.p_flags & PF_R) == 0 || ph.p_filesz > ph.p_memsz)
        continue;
      const auto vaddr = static_cast<uintptr_t>(ph.p_vaddr);
      const auto filesz = static_cast<uintptr_t>(ph.p_filesz);
      if (vaddr < lowest || vaddr - lowest > UINTPTR_MAX - base0)
        continue;
      const uintptr_t begin = base0 + (vaddr - lowest);
      if (filesz > UINTPTR_MAX - begin)
        continue;
      if (table_begin >= begin && table_end <= begin + filesz) {
        anchored = true;
        break;
      }
    }
    if (!anchored)
      return false;
  }
  min_vaddr = lowest;
  return true;
}

inline bool resolve_load_segment(const yukiplt::ImageView &view,
                                 uintptr_t min_vaddr,
                                 const yukiplt::NativeElfPhdr &ph,
                                 uintptr_t &seg_begin,
                                 uintptr_t &seg_end) noexcept {
  if (ph.p_type != PT_LOAD || ph.p_memsz == 0 || ph.p_filesz > ph.p_memsz)
    return false;
  const auto vaddr = static_cast<uintptr_t>(ph.p_vaddr);
  const auto memsz = static_cast<uintptr_t>(ph.p_memsz);
  if (vaddr < min_vaddr || vaddr > UINTPTR_MAX - memsz)
    return false;
  const uintptr_t base0 = view.load_bias + min_vaddr;
  const uintptr_t delta = vaddr - min_vaddr;
  if (delta > UINTPTR_MAX - base0)
    return false;
  seg_begin = base0 + delta;
  if (memsz > UINTPTR_MAX - seg_begin)
    return false;
  seg_end = seg_begin + memsz;
  return true;
}

inline bool image_contains_vma_address(const yukiplt::ImageView &view,
                                       uintptr_t address, size_t page_size,
                                       bool page_aligned) noexcept {
  if (address == 0)
    return false;
  uintptr_t min_vaddr = 0;
  if (!min_load_vaddr(view, min_vaddr))
    return false;
  if (page_aligned && address == view.load_bias)
    return true;
  const uintptr_t mask = page_size - 1U;
  for (size_t i = 0; i < view.phdr_count; ++i) {
    uintptr_t begin = 0;
    uintptr_t end = 0;
    if (!resolve_load_segment(view, min_vaddr, view.phdr_table[i], begin, end))
      continue;
    if (page_aligned) {
      begin &= ~mask;
      end = end > UINTPTR_MAX - mask ? (UINTPTR_MAX & ~mask)
                                     : ((end + mask) & ~mask);
    }
    if (address >= begin && address < end)
      return true;
  }
  return false;
}

inline bool image_is_bind_now(const yukiplt::ImageView &view) noexcept {
  uintptr_t min_vaddr = 0;
  if (!min_load_vaddr(view, min_vaddr))
    return false;
  const uintptr_t base0 = view.load_bias + min_vaddr;
  for (size_t i = 0; i < view.phdr_count; ++i) {
    const auto &ph = view.phdr_table[i];
    if (ph.p_type != PT_DYNAMIC || ph.p_memsz < sizeof(yukiplt::NativeElfDyn))
      continue;
    const auto vaddr = static_cast<uintptr_t>(ph.p_vaddr);
    const auto memsz = static_cast<uintptr_t>(ph.p_memsz);
    if (vaddr < min_vaddr || vaddr - min_vaddr > UINTPTR_MAX - base0)
      return false;
    const uintptr_t dyn_begin = base0 + (vaddr - min_vaddr);
    if (dyn_begin % alignof(yukiplt::NativeElfDyn) != 0 ||
        memsz > UINTPTR_MAX - dyn_begin)
      return false;
    const uintptr_t dyn_end = dyn_begin + memsz;
    bool readable = false;
    for (size_t j = 0; j < view.phdr_count; ++j) {
      uintptr_t seg_begin = 0;
      uintptr_t seg_end = 0;
      if ((view.phdr_table[j].p_flags & PF_R) == 0 ||
          !resolve_load_segment(view, min_vaddr, view.phdr_table[j], seg_begin,
                                seg_end))
        continue;
      if (dyn_begin >= seg_begin && dyn_end <= seg_end) {
        readable = true;
        break;
      }
    }
    if (!readable)
      return false;
    const auto *dyn =
        reinterpret_cast<const yukiplt::NativeElfDyn *>(dyn_begin);
    const size_t count = memsz / sizeof(yukiplt::NativeElfDyn);
    for (size_t k = 0; k < count; ++k) {
      if (dyn[k].d_tag == DT_NULL)
        break;
      if (dyn[k].d_tag == DT_BIND_NOW)
        return true;
      if (dyn[k].d_tag == DT_FLAGS &&
          (static_cast<uint64_t>(dyn[k].d_un.d_val) & uint64_t{0x8}) != 0)
        return true;
      if (dyn[k].d_tag == 0x6ffffffb &&
          (static_cast<uint64_t>(dyn[k].d_un.d_val) & uint64_t{0x1}) != 0)
        return true;
    }
    return false;
  }
  return false;
}

inline bool live_system_image_contains_address(
    const yukiplt::ImageView &target, uintptr_t address, size_t page_size,
    bool page_aligned, bool *out_bind_now = nullptr) noexcept {
  if (out_bind_now != nullptr)
    *out_bind_now = false;
  if (address == 0 || target.instance_token != 0)
    return false;
  struct LiveImageScan {
    const yukiplt::ImageView *target = nullptr;
    uintptr_t address = 0;
    size_t page_size = 4096;
    bool page_aligned = false;
    bool check_bind_now = false;
    bool matched = false;
    bool contains = false;
    bool bind_now = false;
  } ctx{&target, address, page_size, page_aligned, out_bind_now != nullptr};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) -> int {
        auto &state = *static_cast<LiveImageScan *>(raw);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        if (state.target->load_bias !=
                static_cast<uintptr_t>(info->dlpi_addr) ||
            state.target->phdr_table != info->dlpi_phdr ||
            state.target->phdr_count != info->dlpi_phnum)
          return 0;
        const yukiplt::ImageView live{static_cast<uintptr_t>(info->dlpi_addr),
                                      info->dlpi_phdr, info->dlpi_phnum, 0};
        state.matched = true;
        state.contains = image_contains_vma_address(
            live, state.address, state.page_size, state.page_aligned);
        if (state.contains && state.check_bind_now)
          state.bind_now = image_is_bind_now(live);
        return 1;
      },
      &ctx);
  if (!ctx.matched)
    return false;
  if (out_bind_now != nullptr)
    *out_bind_now = ctx.bind_now;
  return ctx.contains;
}

inline bool is_retryable_maps_cache_error(
    const yukiplt::Error &error,
    const yukiplt::OperationDiagnostic &diag) noexcept {
  return diag.cause == yukiplt::ErrorCause::kCacheInvalid ||
         diag.cause == yukiplt::ErrorCause::kCacheConflict ||
         diag.cause == yukiplt::ErrorCause::kMapsCoverage ||
         (error.code == yukiplt::ErrorCode::kPermissionDenied &&
          ((diag.cause == yukiplt::ErrorCause::kVmaPolicy &&
            diag.stage == yukiplt::OperationStage::kPrepare) ||
           diag.stage == yukiplt::OperationStage::kRaise));
}

inline yukiplt::Error
unhook_with_captured_maps(yukiplt::HookHandle &handle,
                          yukiplt::OperationDiagnostic *diagnostic) {
  yukiplt::OperationDiagnostic local;
  auto *const diag = diagnostic != nullptr ? diagnostic : &local;
  const auto error = yukiplt::unhook_cached(
      yukiconnector::stealth::maps_cache(), handle, nullptr, 0, diag);
  if (error.ok())
    return error;
  yukiconnector::stealth::invalidate_fork_cache();
  const bool cache_error = is_retryable_maps_cache_error(error, *diag);
  if (cache_error && handle.valid())
    return yukiconnector::stealth::unhook(handle, nullptr, 0, diagnostic);
  return error;
}

inline yukiplt::Error
rebind_with_captured_maps(yukiplt::HookHandle &handle, void *replacement,
                          void **out_previous,
                          yukiplt::OperationDiagnostic *diagnostic,
                          yukiplt::SlotReport *first_slot = nullptr) {
  yukiplt::OperationDiagnostic local;
  auto *const diag = diagnostic != nullptr ? diagnostic : &local;
  if (first_slot != nullptr)
    *first_slot = {};
  const auto error = yukiplt::rebind_cached(
      yukiconnector::stealth::maps_cache(), handle, replacement, out_previous,
      first_slot, first_slot != nullptr ? 1U : 0U, diag);
  if (error.ok())
    return error;
  const bool cache_error = is_retryable_maps_cache_error(error, *diag);
  if (cache_error || error.code == yukiplt::ErrorCode::kIndeterminate ||
      error.code == yukiplt::ErrorCode::kPermissionDenied ||
      error.code == yukiplt::ErrorCode::kImageInvalidated) {
    yukiconnector::stealth::invalidate_fork_cache();
  }
  if (cache_error && handle.valid()) {
    if (first_slot != nullptr)
      *first_slot = {};
    return yukiconnector::stealth::rebind(
        handle, replacement, out_previous, first_slot,
        first_slot != nullptr ? 1U : 0U, diagnostic);
  }
  return error;
}

inline yukiplt::Error
query_handle_slots(const yukiplt::HookHandle &handle,
                   yukiplt::SlotReport *slots, size_t cap, size_t *count,
                   bool use_captured_maps = false) noexcept {
  if (use_captured_maps || yukiconnector::stealth::cache_window_active()) {
    const auto error = yukiplt::query_cached(
        yukiconnector::stealth::maps_cache(), handle, slots, cap, count);
    if (error.ok())
      return error;
  }
  return yukiplt::query(handle, slots, cap, count);
}

inline bool handle_owns_slot_address(const yukiplt::HookHandle &handle,
                                     uintptr_t address,
                                     bool use_captured_maps = false) noexcept {
  if (!handle.valid())
    return false;
  yukiplt::RecoveryDiagnostic rec{};
  if (yukiplt::query_recovery(handle, &rec).ok() && rec.image_invalidated)
    return false;
  yukiplt::SlotReport stack_slots[64]{};
  size_t count = 0;
  if (!query_handle_slots(handle, stack_slots, 64, &count, use_captured_maps)
           .ok())
    return true;
  const size_t initial = count < 64 ? count : 64;
  for (size_t i = 0; i < initial; ++i) {
    if (untag_address(reinterpret_cast<const void *>(stack_slots[i].address)) ==
        address)
      return true;
  }
  if (count <= 64)
    return false;
  CheckedVector<yukiplt::SlotReport> heap_slots;
  if (!heap_slots.try_resize(count))
    return true;
  size_t full_count = 0;
  if (!query_handle_slots(handle, heap_slots.data(), heap_slots.size(),
                          &full_count, use_captured_maps)
           .ok() ||
      full_count > heap_slots.size())
    return true;
  for (size_t i = 0; i < full_count; ++i) {
    if (untag_address(reinterpret_cast<const void *>(heap_slots[i].address)) ==
        address)
      return true;
  }
  return false;
}

inline bool handle_all_slots_equal(const yukiplt::HookHandle &handle,
                                   void *expected,
                                   bool use_captured_maps = false) noexcept {
  if (!handle.valid())
    return false;
  const auto want = reinterpret_cast<uintptr_t>(expected);
  yukiplt::SlotReport stack_slots[64]{};
  size_t count = 0;
  if (!query_handle_slots(handle, stack_slots, 64, &count, use_captured_maps)
           .ok() ||
      count == 0)
    return false;
  if (count <= 64) {
    for (size_t i = 0; i < count; ++i) {
      if (stack_slots[i].status != yukiplt::SlotStatus::kInstalled ||
          stack_slots[i].value_observed != want)
        return false;
    }
    return true;
  }
  CheckedVector<yukiplt::SlotReport> heap_slots;
  if (!heap_slots.try_resize(count))
    return false;
  size_t full_count = 0;
  if (!query_handle_slots(handle, heap_slots.data(), heap_slots.size(),
                          &full_count, use_captured_maps)
           .ok() ||
      full_count == 0 || full_count > heap_slots.size())
    return false;
  for (size_t i = 0; i < full_count; ++i) {
    if (heap_slots[i].status != yukiplt::SlotStatus::kInstalled ||
        heap_slots[i].value_observed != want)
      return false;
  }
  return true;
}

inline bool address_in_live_elf_image(uintptr_t raw_addr) noexcept {
  const uintptr_t addr =
      untag_address(reinterpret_cast<const void *>(raw_addr));
  if (addr == 0)
    return false;
  auto priv = private_image(reinterpret_cast<const void *>(addr), false);
  if (priv && priv.value())
    return true;
  struct LiveAddrScan {
    uintptr_t query = 0;
    size_t page_size = 4096;
    bool found = false;
  } ctx{addr, runtime_page_size()};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) -> int {
        auto &state = *static_cast<LiveAddrScan *>(raw);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const yukiplt::ImageView view{static_cast<uintptr_t>(info->dlpi_addr),
                                      info->dlpi_phdr, info->dlpi_phnum, 0};
        if (image_contains_vma_address(view, state.query, state.page_size,
                                       false)) {
          state.found = true;
          return 1;
        }
        return 0;
      },
      &ctx);
  return ctx.found;
}

inline bool handle_slots_aba_reloaded(const yukiplt::HookHandle &handle,
                                      const yukiplt::ImageView &target_image,
                                      void *current_handler,
                                      bool subs_changed) noexcept {
  if (!handle.valid())
    return false;
  const auto handler_val = reinterpret_cast<uintptr_t>(current_handler);
  const size_t page_size = runtime_page_size();
  const auto verify_slots = [&](const yukiplt::SlotReport *slots,
                                size_t n) noexcept -> bool {
    for (size_t i = 0; i < n; ++i) {
      if (slots[i].status != yukiplt::SlotStatus::kInstalled ||
          (handler_val != 0 && slots[i].value_observed == handler_val))
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
      if (slots[i].value_observed == slots[i].value_before)
        continue;
      const uintptr_t obs = untag_address(
          reinterpret_cast<const void *>(slots[i].value_observed));
      const bool in_target =
          obs != 0 &&
          (target_image.instance_token != 0
               ? image_contains_vma_address(target_image, obs, page_size, false)
               : live_system_image_contains_address(target_image, obs,
                                                    page_size, false));
      if (in_target)
        continue;
      if (subs_changed && slots[i].value_before != 0 &&
          slots[i].value_observed != 0 &&
          !address_in_live_elf_image(slots[i].value_before) &&
          address_in_live_elf_image(slots[i].value_observed))
        continue;
      return false;
    }
    return true;
  };
  yukiplt::SlotReport stack_slots[64]{};
  size_t count = 0;
  if (!query_handle_slots(handle, stack_slots, 64, &count).ok() || count == 0)
    return false;
  if (count <= 64)
    return verify_slots(stack_slots, count);
  CheckedVector<yukiplt::SlotReport> heap_slots;
  if (!heap_slots.try_resize(count))
    return false;
  size_t full_count = 0;
  if (!query_handle_slots(handle, heap_slots.data(), heap_slots.size(),
                          &full_count)
           .ok() ||
      full_count == 0 || full_count > heap_slots.size())
    return false;
  return verify_slots(heap_slots.data(), full_count);
}

inline uint64_t hash_phdr_table(const yukiplt::NativeElfPhdr *table,
                                size_t count) noexcept {
  if (table == nullptr || count == 0 ||
      count > SIZE_MAX / sizeof(yukiplt::NativeElfPhdr))
    return 0;
  const auto *bytes = reinterpret_cast<const uint8_t *>(table);
  const size_t total = count * sizeof(yukiplt::NativeElfPhdr);
  uint64_t hash = UINT64_C(0xcbf29ce484222325);
  for (size_t i = 0; i < total; ++i) {
    hash ^= bytes[i];
    hash *= UINT64_C(0x100000001b3);
  }
  return hash;
}

inline bool device_matches_abi(uint64_t full_dev, dev_t abi_dev) noexcept {
  if constexpr (sizeof(dev_t) < sizeof(uint64_t)) {
    return static_cast<dev_t>(full_dev) == abi_dev;
  } else {
    return full_dev == static_cast<uint64_t>(abi_dev);
  }
}

inline bool inode_matches_abi(uint64_t full_inode, ino_t abi_inode) noexcept {
  if constexpr (sizeof(ino_t) < sizeof(uint64_t)) {
    return static_cast<ino_t>(full_inode) == abi_inode;
  } else {
    return full_inode == static_cast<uint64_t>(abi_inode);
  }
}

inline bool extract_dlpi_counters(const dl_phdr_info *info, size_t size,
                                  uint64_t &out_adds,
                                  uint64_t &out_subs) noexcept {
  if (info == nullptr ||
      size < offsetof(dl_phdr_info, dlpi_subs) + sizeof(info->dlpi_subs) ||
      info->dlpi_adds == 0)
    return false;
  out_adds = static_cast<uint64_t>(info->dlpi_adds);
  out_subs = static_cast<uint64_t>(info->dlpi_subs);
  return true;
}

} // namespace yukizygisk::linker
