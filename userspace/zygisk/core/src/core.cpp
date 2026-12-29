#include "process_maps.hpp"
#include "userspace/zygisk/endpoint.hpp"
#include <yukiconnector.hpp>

#include "batch_storage.hpp"
#include "connector_runtime.hpp"
#include "hook.hpp"
#include "ioac_guard.hpp"
#include "linker_runtime.hpp"
#include "load_config.hpp"
#include "log.hpp"
#include "module_exceptions.hpp"
#include "text_cow_discard.hpp"
#include "userspace/zygisk/daemon/zygiskd.hpp"
#include "zygisk.hpp"
#include <yukilinker.hpp>

#include "uapi/fixed_policy.h"
#include "uapi/supercall.h"
#include "uapi/yukizygisk.h"

#include <android/dlext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <regex.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

using zygisk::Option;
using zygisk::internal::api_table;
using zygisk::internal::module_abi;

extern uintptr_t g_loader_base;

namespace {

#define LOGE(...) ZLOGE(__VA_ARGS__)
#define LOGI(...) ZLOGI(__VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif // #ifndef MFD_CLOEXEC

/* Module-facing API table. */
struct CoreApiTable {
  void *impl;
  bool (*registerModule)(CoreApiTable *, module_abi *);
  void *slot[8];
};

struct ModulePltRequest {
  yukiplt::NamedImage image;
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedString symbol;
  void *replacement = nullptr;
  void **original = nullptr;
  yukizygisk::CheckedString match_path;
};
struct ModulePltExclusion {
  yukizygisk::CheckedString path_regex;
  yukizygisk::CheckedString symbol;
};
struct ZygiskPltBinding {
  static constexpr size_t kMaxNodeOriginalSlots = 4;
  struct ChainNode {
    int module_id = -1;
    void *handler = nullptr;
    void *previous = nullptr;
    uintptr_t original_slots[kMaxNodeOriginalSlots]{};
    void *slot_values[kMaxNodeOriginalSlots]{};
    uint64_t slot_gens[kMaxNodeOriginalSlots]{};
    uint8_t original_slot_count = 0;

    [[nodiscard]] bool has_original_slot(uintptr_t slot) const noexcept {
      if (slot == 0)
        return false;
      for (uint8_t i = 0; i < original_slot_count; ++i) {
        if (original_slots[i] == slot)
          return true;
      }
      return false;
    }

    [[nodiscard]] bool find_original_slot(uintptr_t slot, void *&out_value,
                                          uint64_t &out_gen) const noexcept {
      if (slot == 0)
        return false;
      for (uint8_t i = 0; i < original_slot_count; ++i) {
        if (original_slots[i] == slot) {
          out_value = slot_values[i];
          out_gen = slot_gens[i];
          return true;
        }
      }
      return false;
    }

    bool record_original_slot(uintptr_t slot, void *published_value,
                              uint64_t commit_gen) noexcept {
      if (slot == 0)
        return true;
      for (uint8_t i = 0; i < original_slot_count; ++i) {
        if (original_slots[i] == slot)
          return true;
      }
      if (original_slot_count >= kMaxNodeOriginalSlots)
        return false;
      const uint8_t idx = original_slot_count++;
      original_slots[idx] = slot;
      slot_values[idx] = published_value;
      slot_gens[idx] = commit_gen;
      return true;
    }

    void sync_slot_value(uintptr_t slot, void *published_value,
                         uint64_t commit_gen) noexcept {
      if (slot == 0)
        return;
      for (uint8_t i = 0; i < original_slot_count; ++i) {
        if (original_slots[i] == slot && slot_gens[i] == commit_gen) {
          slot_values[i] = published_value;
          return;
        }
      }
    }
  };
  static ChainNode make_chain_node(int module_id, void *handler, void *previous,
                                   uintptr_t orig_slot,
                                   void *published_value = nullptr,
                                   uint64_t commit_gen = 0) noexcept {
    ChainNode node{module_id, handler, previous};
    (void)node.record_original_slot(
        orig_slot, published_value != nullptr ? published_value : previous,
        commit_gen);
    return node;
  }
  yukiplt::NamedImage image;
  yukizygisk::linker::PrivateImagePtr pin;
  yukizygisk::CheckedString symbol;
  void *baseline_original = nullptr;
  yukizygisk::CheckedVector<ChainNode> chain;
  yukiplt::HookHandle handle;
  yukiplt::OperationDiagnostic install;
  yukiplt::OperationDiagnostic restore;
  uint64_t system_dlpi_adds = 0;
  uint64_t system_dlpi_subs = 0;
  uint64_t system_phdr_digest = 0;
  int owner_id = -1;
  int recovery = 0;
  uint8_t baseline_rank = 0;
  bool published = false;
  bool has_system_dlpi_counters = false;
  bool has_system_phdr_digest = false;
};

yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>> g_zygisk_plt;

struct Module {
  module_abi *abi = nullptr;
  int id = -1; // zygiskd module index
  long version = 0;
  yukizygisk::linker::Library library;
  yukiconnector::unwind_bridge::Binding system_unwind{};
  yukizygisk::CheckedVector<ModulePltRequest> plt_pending;
  yukizygisk::CheckedVector<ModulePltExclusion> plt_exclusions;
  bool plt_retained = false;
  bool plt_registration_failed = false;
  bool callback_failed = false;
  uint32_t option = 0; // zygisk::Option bits set via setOption
  CoreApiTable api{};  // per-module, filled by RegisterModuleImpl
};

// Reserved to the zygiskd module count before the first emplace_back, so
// g_cur/g_loading stay valid for the whole load and the per-specialize walks
// below get contiguous storage. Never push past that reserve.
yukizygisk::CheckedVector<Module> g_modules;
std::atomic<pid_t> g_plt_callback_tid{0};
Module *g_cur = nullptr;     // module currently in onLoad/pre/post
Module *g_loading = nullptr; // module currently being registered
int g_loading_id = -1;       // zygiskd index of the module being loaded

// zygiskd-backed helpers.
int zd_module_dir(int id);
int zd_connect_companion(int id);
bool zd_get_module_info(int id, char *module_id, size_t module_id_size);
void zd_report_zygote_module(const char *module_id, uint8_t state);
std::atomic<uint64_t> g_process_flags{0};
bool g_module_policy_armed = false;
uint32_t g_monitor_zygote_pid = 0;
uint32_t g_monitor_zygote_generation = 0;

void api_hook_jni_native_methods(JNIEnv *env, const char *cls,
                                 JNINativeMethod *methods, int n) {
  if (g_cur != nullptr)
    zygisk_hook_jni_methods(env, cls, methods, n, g_cur->id);
}

bool same_module_image(const yukiplt::NamedImage &left,
                       const yukiplt::NamedImage &right) {
  return left.image.load_bias == right.image.load_bias &&
         left.image.phdr_table == right.image.phdr_table &&
         left.image.phdr_count == right.image.phdr_count &&
         left.image.instance_token == right.image.instance_token &&
         left.path == right.path;
}

bool is_android_runtime_path(std::string_view path) noexcept {
  constexpr char kRuntimeSuffix[] = "/libandroid_runtime.so";
  constexpr size_t kSuffixLen = sizeof(kRuntimeSuffix) - 1;
  return path.size() >= kSuffixLen &&
         std::memcmp(path.data() + (path.size() - kSuffixLen), kRuntimeSuffix,
                     kSuffixLen) == 0;
}

Module *plt_module() {
  return g_plt_callback_tid.load(std::memory_order_acquire) == gettid()
             ? g_cur
             : nullptr;
}

bool has_writable_dynamic_phdrs(const yukiplt::ImageView &view) noexcept {
  if (view.phdr_table == nullptr || view.phdr_count == 0 ||
      reinterpret_cast<uintptr_t>(view.phdr_table) %
              alignof(yukiplt::NativeElfPhdr) !=
          0)
    return false;
  bool has_dynamic = false;
  bool has_writable_load = false;
  for (size_t i = 0; i < view.phdr_count; ++i) {
    const auto &ph = view.phdr_table[i];
    if (ph.p_type == PT_DYNAMIC && ph.p_memsz != 0)
      has_dynamic = true;
    else if (ph.p_type == PT_LOAD && ph.p_memsz != 0 &&
             (ph.p_flags & PF_W) != 0)
      has_writable_load = true;
  }
  return has_dynamic && has_writable_load;
}

bool is_internal_loader_image(const yukiplt::ImageView &view) noexcept {
  return ::g_loader_base != 0 &&
         yukizygisk::linker::image_contains_vma_address(
             view, ::g_loader_base, yukizygisk::linker::runtime_page_size(),
             true);
}

bool is_loaded_zygisk_module_image(const yukizygisk::linker::PrivateImage *pin,
                                   const yukiplt::ImageView &view) noexcept {
  for (const auto &m : g_modules) {
    if (m.library.owns_image(pin, view))
      return true;
  }
  return false;
}

bool is_replacement_owner_image(const yukiplt::ImageView &view,
                                const void *new_func) noexcept {
  const uintptr_t target = yukizygisk::linker::untag_address(new_func);
  return target != 0 &&
         yukizygisk::linker::image_contains_vma_address(
             view, target, yukizygisk::linker::runtime_page_size(), false);
}

bool is_active_plt_restore_target(const yukiplt::ImageView &view,
                                  const yukizygisk::CheckedString &symbol,
                                  const void *new_func) noexcept {
  if (new_func == nullptr)
    return false;
  for (const auto &binding : g_zygisk_plt) {
    if (!binding || binding->recovery != 0 || !binding->handle.valid() ||
        binding->chain.empty())
      continue;
    if (binding->image.image.load_bias != view.load_bias ||
        binding->image.image.phdr_table != view.phdr_table ||
        binding->image.image.phdr_count != view.phdr_count ||
        binding->image.image.instance_token != view.instance_token ||
        binding->symbol != symbol)
      continue;
    if (binding->baseline_original == new_func)
      return true;
    for (const auto &node : binding->chain) {
      if (node.handler == new_func)
        return true;
    }
  }
  return false;
}

bool match_image_backing_map(const yukiplt::ImageView &view,
                             const yukizygisk::MapList &maps,
                             bool filter_identity, dev_t want_dev,
                             ino_t want_inode, const char **out_path) noexcept {
  if (out_path != nullptr)
    *out_path = nullptr;
  uintptr_t min_vaddr = 0;
  if (!yukizygisk::linker::min_load_vaddr(view, min_vaddr))
    return false;
  for (size_t i = 0; i < view.phdr_count; ++i) {
    uintptr_t seg_begin = 0;
    uintptr_t seg_end = 0;
    if (!yukizygisk::linker::resolve_load_segment(
            view, min_vaddr, view.phdr_table[i], seg_begin, seg_end))
      continue;
    const auto *const it =
        std::lower_bound(maps.begin(), maps.end(), seg_begin,
                         [](const yukizygisk::MapInfo &entry, uintptr_t addr) {
                           return entry.end <= addr;
                         });
    for (const auto *cur = it; cur != maps.end() && cur->start < seg_end;
         ++cur) {
      if (cur->perms == 0 || cur->inode == 0)
        continue;
      if (filter_identity) {
        if (cur->dev != want_dev ||
            !yukizygisk::linker::inode_matches_abi(cur->inode, want_inode))
          continue;
        if (out_path != nullptr && !cur->path.empty())
          *out_path = cur->path.c_str();
        return true;
      }
      if (!cur->path.empty()) {
        if (out_path != nullptr)
          *out_path = cur->path.c_str();
        return true;
      }
    }
  }
  return false;
}

const char *find_backing_map_path(const yukiplt::ImageView &view,
                                  const yukizygisk::MapList &maps) noexcept {
  const char *path = nullptr;
  (void)match_image_backing_map(view, maps, false, 0, 0, &path);
  return path;
}

bool append_module_plt_images(Module &module, size_t first_request, dev_t dev,
                              ino_t inode,
                              const yukizygisk::CheckedString &symbol,
                              void *new_func, void **old_func) noexcept {
  const auto private_snapshot = yukizygisk::linker::private_images();
  if (!private_snapshot)
    return false;
  yukizygisk::MapList initial_maps;
  bool initial_maps_scanned = false;
  for (const auto &pin : private_snapshot.value()) {
    if (!yukizygisk::linker::device_matches_abi(pin->device, dev) ||
        !yukizygisk::linker::inode_matches_abi(pin->inode, inode) ||
        !has_writable_dynamic_phdrs(pin->named.image) ||
        is_internal_loader_image(pin->named.image) ||
        is_loaded_zygisk_module_image(pin.get(), pin->named.image) ||
        (is_replacement_owner_image(pin->named.image, new_func) &&
         !is_active_plt_restore_target(pin->named.image, symbol, new_func)))
      continue;
    const bool duplicate = std::any_of(
        module.plt_pending.begin() + static_cast<ptrdiff_t>(first_request),
        module.plt_pending.end(), [&](const auto &req) {
          return same_module_image(req.image, pin->named);
        });
    if (duplicate)
      continue;
    if (!initial_maps_scanned) {
      int map_error = 0;
      initial_maps = yukizygisk::MapInfo::Scan(&map_error);
      initial_maps_scanned = true;
      if (map_error != 0)
        return false;
    }
    const char *map_path =
        find_backing_map_path(pin->named.image, initial_maps);
    yukizygisk::CheckedString alt_path;
    if (map_path != nullptr &&
        std::strcmp(map_path, pin->named.path.c_str()) != 0 &&
        !alt_path.try_assign(map_path)) {
      return false;
    }
    auto copied = yukizygisk::copy_plt_image(pin->named);
    if (!copied || !module.plt_pending.try_push_back(
                       {std::move(copied.value()), pin, symbol, new_func,
                        old_func, std::move(alt_path)})) {
      return false;
    }
  }
  struct InodeContext {
    Module *module = nullptr;
    size_t first_request = 0;
    dev_t dev = 0;
    ino_t inode = 0;
    const yukizygisk::CheckedString *symbol = nullptr;
    void *new_func = nullptr;
    void **old_func = nullptr;
    yukizygisk::MapList maps;
    bool maps_scanned = false;
    bool ok = true;
    bool visited = false;
  } context{&module,
            first_request,
            dev,
            inode,
            &symbol,
            new_func,
            old_func,
            std::move(initial_maps),
            initial_maps_scanned};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *data) -> int {
        auto &state = *static_cast<InodeContext *>(data);
        state.visited = true;
        if (!state.maps_scanned) {
          int map_error = 0;
          state.maps = yukizygisk::MapInfo::Scan(&map_error);
          state.maps_scanned = true;
          if (map_error != 0) {
            state.ok = false;
            return 1;
          }
        }
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const yukiplt::ImageView view{static_cast<uintptr_t>(info->dlpi_addr),
                                      info->dlpi_phdr, info->dlpi_phnum, 0};
        if (!has_writable_dynamic_phdrs(view) ||
            is_internal_loader_image(view) ||
            is_loaded_zygisk_module_image(nullptr, view) ||
            (is_replacement_owner_image(view, state.new_func) &&
             !is_active_plt_restore_target(view, *state.symbol,
                                           state.new_func)))
          return 0;
        const char *map_path = nullptr;
        if (!match_image_backing_map(view, state.maps, true, state.dev,
                                     state.inode, &map_path))
          return 0;
        const char *dl_path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        auto copied = yukizygisk::copy_plt_image(view, dl_path);
        if (!copied) {
          state.ok = false;
          return 1;
        }
        const bool duplicate =
            std::any_of(state.module->plt_pending.begin() +
                            static_cast<ptrdiff_t>(state.first_request),
                        state.module->plt_pending.end(), [&](const auto &req) {
                          return same_module_image(req.image, copied.value());
                        });
        if (duplicate)
          return 0;
        yukizygisk::CheckedString alt_path;
        if (map_path != nullptr && std::strcmp(map_path, dl_path) != 0 &&
            !alt_path.try_assign(map_path)) {
          state.ok = false;
          return 1;
        }
        if (!state.module->plt_pending.try_push_back({std::move(copied.value()),
                                                      {},
                                                      *state.symbol,
                                                      state.new_func,
                                                      state.old_func,
                                                      std::move(alt_path)})) {
          state.ok = false;
          return 1;
        }
        return 0;
      },
      &context);
  return context.visited && context.ok;
}

void api_plt_hook_register(dev_t dev, ino_t inode, const char *symbol,
                           void *new_func, void **old_func) noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return;
  yukiconnector::stealth::Operation operation;
  if (!operation || inode == 0 || symbol == nullptr || *symbol == '\0' ||
      new_func == nullptr || yukizygisk::untag_plt_address(new_func) == 0 ||
      (old_func != nullptr &&
       (yukizygisk::untag_plt_address(old_func) == 0 ||
        reinterpret_cast<uintptr_t>(old_func) % alignof(void *) != 0))) {
    module->plt_registration_failed = true;
    return;
  }
  const size_t first_request = module->plt_pending.size();
  yukizygisk::CheckedString name;
  if (!name.try_assign(symbol) ||
      !append_module_plt_images(*module, first_request, dev, inode, name,
                                new_func, old_func)) {
    while (module->plt_pending.size() > first_request)
      module->plt_pending.pop_back();
    module->plt_registration_failed = true;
    LOGE("module %d PLT registration failed", module->id);
  }
}

void api_plt_hook_register_byname(const char *path_regex, const char *symbol,
                                  void *new_func, void **old_func) noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return;
  regex_t expression;
  if (path_regex == nullptr || *path_regex == '\0' || symbol == nullptr ||
      *symbol == '\0' || new_func == nullptr ||
      yukizygisk::untag_plt_address(new_func) == 0 ||
      (old_func != nullptr &&
       (yukizygisk::untag_plt_address(old_func) == 0 ||
        reinterpret_cast<uintptr_t>(old_func) % alignof(void *) != 0)) ||
      regcomp(&expression, path_regex, REG_EXTENDED | REG_NOSUB) != 0) {
    module->plt_registration_failed = true;
    return;
  }
  const size_t first_request = module->plt_pending.size();
  yukiconnector::stealth::Operation operation;
  if (!operation) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  yukizygisk::CheckedString name;
  if (!name.try_assign(symbol)) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  const auto snapshot = yukizygisk::linker::private_images();
  if (!snapshot) {
    module->plt_registration_failed = true;
    regfree(&expression);
    return;
  }
  const auto &private_images = snapshot.value();
  struct BynameContext {
    Module *module = nullptr;
    const regex_t *expression = nullptr;
    const yukizygisk::CheckedString *symbol = nullptr;
    void *new_func = nullptr;
    void **old_func = nullptr;
    size_t first_request = 0;
    yukizygisk::MapList maps;
    bool maps_scanned = false;
    bool visited = false;
  } context{module, &expression, &name, new_func, old_func, first_request};
  // Enumerate loaded system images and sample maps in one loader window.
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *data) -> int {
        auto &state = *static_cast<BynameContext *>(data);
        state.visited = true;
        if (!state.maps_scanned) {
          int map_error = 0;
          state.maps = yukizygisk::MapInfo::Scan(&map_error);
          state.maps_scanned = true;
          if (map_error != 0) {
            state.module->plt_registration_failed = true;
            return 1;
          }
        }
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const yukiplt::ImageView view{static_cast<uintptr_t>(info->dlpi_addr),
                                      info->dlpi_phdr, info->dlpi_phnum, 0};
        if (!has_writable_dynamic_phdrs(view) ||
            is_internal_loader_image(view) ||
            is_loaded_zygisk_module_image(nullptr, view) ||
            (is_replacement_owner_image(view, state.new_func) &&
             !is_active_plt_restore_target(view, *state.symbol,
                                           state.new_func)))
          return 0;
        const char *dl_path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        const char *map_path = find_backing_map_path(view, state.maps);
        const bool dl_matched =
            dl_path[0] != '\0' &&
            regexec(state.expression, dl_path, 0, nullptr, 0) == 0;
        const bool map_matched =
            map_path != nullptr && std::strcmp(map_path, dl_path) != 0 &&
            regexec(state.expression, map_path, 0, nullptr, 0) == 0;
        if (!dl_matched && !map_matched)
          return 0;
        auto copied = yukizygisk::copy_plt_image(view, dl_path);
        if (!copied) {
          state.module->plt_registration_failed = true;
          return 1;
        }
        const bool duplicate =
            std::any_of(state.module->plt_pending.begin() +
                            static_cast<ptrdiff_t>(state.first_request),
                        state.module->plt_pending.end(), [&](const auto &req) {
                          return same_module_image(req.image, copied.value());
                        });
        if (duplicate)
          return 0;
        yukizygisk::CheckedString alt_path;
        if (map_path != nullptr && std::strcmp(map_path, dl_path) != 0 &&
            !alt_path.try_assign(map_path)) {
          state.module->plt_registration_failed = true;
          return 1;
        }
        if (!state.module->plt_pending.try_push_back({std::move(copied.value()),
                                                      {},
                                                      *state.symbol,
                                                      state.new_func,
                                                      state.old_func,
                                                      std::move(alt_path)})) {
          state.module->plt_registration_failed = true;
          return 1;
        }
        return 0;
      },
      &context);
  if (!context.visited)
    module->plt_registration_failed = true;
  if (!module->plt_registration_failed && !private_images.empty() &&
      !context.maps_scanned) {
    int map_error = 0;
    context.maps = yukizygisk::MapInfo::Scan(&map_error);
    context.maps_scanned = true;
    if (map_error != 0)
      module->plt_registration_failed = true;
  }
  for (const auto &pin : private_images) {
    if (module->plt_registration_failed)
      break;
    if (!has_writable_dynamic_phdrs(pin->named.image) ||
        is_internal_loader_image(pin->named.image) ||
        is_loaded_zygisk_module_image(pin.get(), pin->named.image) ||
        (is_replacement_owner_image(pin->named.image, new_func) &&
         !is_active_plt_restore_target(pin->named.image, name, new_func)))
      continue;
    const bool already_selected =
        first_request != module->plt_pending.size() &&
        std::any_of(module->plt_pending.begin() +
                        static_cast<ptrdiff_t>(first_request),
                    module->plt_pending.end(), [&](const auto &request) {
                      return same_module_image(request.image, pin->named);
                    });
    if (already_selected)
      continue;
    const char *dl_path = pin->named.path.c_str();
    const char *map_path =
        find_backing_map_path(pin->named.image, context.maps);
    const bool dl_matched =
        dl_path[0] != '\0' && regexec(&expression, dl_path, 0, nullptr, 0) == 0;
    const bool map_matched = map_path != nullptr &&
                             std::strcmp(map_path, dl_path) != 0 &&
                             regexec(&expression, map_path, 0, nullptr, 0) == 0;
    if (!dl_matched && !map_matched)
      continue;
    yukizygisk::CheckedString alt_path;
    if (map_path != nullptr && std::strcmp(map_path, dl_path) != 0 &&
        !alt_path.try_assign(map_path)) {
      module->plt_registration_failed = true;
      break;
    }
    auto image = yukizygisk::copy_plt_image(pin->named);
    if (!image || !module->plt_pending.try_push_back(
                      {std::move(image.value()), pin, name, new_func, old_func,
                       std::move(alt_path)})) {
      module->plt_registration_failed = true;
      break;
    }
  }
  regfree(&expression);
  if (module->plt_registration_failed) {
    while (module->plt_pending.size() > first_request)
      module->plt_pending.pop_back();
  }
}

void api_plt_hook_exclude(const char *path_regex, const char *symbol) noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return;
  if (path_regex == nullptr || *path_regex == '\0') {
    module->plt_registration_failed = true;
    return;
  }
  regex_t expression;
  if (regcomp(&expression, path_regex, REG_EXTENDED | REG_NOSUB) != 0) {
    module->plt_registration_failed = true;
    return;
  }
  regfree(&expression);
  ModulePltExclusion exclusion;
  if (!exclusion.path_regex.try_assign(path_regex) ||
      (symbol != nullptr && *symbol != '\0' &&
       !exclusion.symbol.try_assign(symbol)) ||
      !module->plt_exclusions.try_push_back(std::move(exclusion))) {
    module->plt_registration_failed = true;
  }
}

bool zygisk_original_aliases_slot(void **original,
                                  bool use_captured_maps = false) noexcept {
  if (original == nullptr)
    return false;
  const uintptr_t address = yukizygisk::linker::untag_address(original);
  for (const auto &candidate : g_zygisk_plt) {
    if (yukizygisk::linker::handle_owns_slot_address(candidate->handle, address,
                                                     use_captured_maps))
      return true;
  }
  return false;
}

bool module_has_active_plt(const Module &module) noexcept {
  if (module.plt_retained)
    return true;
  for (const auto &binding : g_zygisk_plt) {
    if (binding->owner_id == module.id &&
        (binding->handle.valid() || binding->published))
      return true;
    for (const auto &node : binding->chain)
      if (node.module_id == module.id)
        return true;
  }
  return false;
}

std::unique_ptr<ZygiskPltBinding> take_staged_plt_binding(
    yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>> &staged,
    const ModulePltRequest &request) noexcept {
  for (size_t i = 0; i < staged.size(); ++i) {
    if (staged[i] && same_module_image(staged[i]->image, request.image) &&
        staged[i]->symbol == request.symbol) {
      auto chosen = std::move(staged[i]);
      if (i + 1 != staged.size())
        staged[i] = std::move(staged.back());
      staged.pop_back();
      return chosen;
    }
  }
  return nullptr;
}

bool should_keep_plt_recovery(
    const yukiplt::HookHandle &handle, int prior_recovery,
    const yukiplt::Error &error,
    const yukiplt::OperationDiagnostic &diag) noexcept {
  if (!handle.valid())
    return false;
  if (error.code == yukiplt::ErrorCode::kIndeterminate)
    return true;
  if (prior_recovery == 0)
    return false;
  return error.code != yukiplt::ErrorCode::kSlotModifiedExternally ||
         diag.residual_page_count != 0 || diag.rollback_failed;
}

void retire_invalidated_plt_binding(size_t existing_index,
                                    bool &recovery_triggered) noexcept {
  auto &existing = *g_zygisk_plt[existing_index];
  if (existing.handle.valid()) {
    const int prior_recovery = existing.recovery;
    const auto retire_error = yukizygisk::linker::unhook_with_captured_maps(
        existing.handle, &existing.restore);
    yukiconnector::stealth::set_recovery(
        existing.recovery,
        should_keep_plt_recovery(existing.handle, prior_recovery, retire_error,
                                 existing.restore));
    recovery_triggered = existing.recovery != 0;
  }
  if (!existing.handle.valid() && existing.recovery == 0) {
    g_zygisk_plt.erase(g_zygisk_plt.begin() +
                       static_cast<ptrdiff_t>(existing_index));
  }
}

void capture_system_plt_identity(const yukiplt::NamedImage &target,
                                 uint64_t &out_adds, uint64_t &out_subs,
                                 bool &has_counters, uint64_t &out_digest,
                                 bool &has_digest) noexcept {
  struct IdentityCtx {
    const yukiplt::NamedImage *target = nullptr;
    uint64_t adds = 0;
    uint64_t subs = 0;
    uint64_t digest = 0;
    bool has_counters = false;
    bool has_digest = false;
  } ctx{&target};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t size, void *raw) -> int {
        auto &state = *static_cast<IdentityCtx *>(raw);
        if (!state.has_counters)
          state.has_counters = yukizygisk::linker::extract_dlpi_counters(
              info, size, state.adds, state.subs);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        const auto &img = *state.target;
        if (img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
            img.image.phdr_table == info->dlpi_phdr &&
            img.image.phdr_count == info->dlpi_phnum &&
            std::string_view(img.path.c_str()) == path) {
          state.digest = yukizygisk::linker::hash_phdr_table(info->dlpi_phdr,
                                                             info->dlpi_phnum);
          state.has_digest = true;
          return 1;
        }
        return 0;
      },
      &ctx);
  has_counters = ctx.has_counters;
  if (ctx.has_counters) {
    out_adds = ctx.adds;
    out_subs = ctx.subs;
  }
  has_digest = ctx.has_digest;
  if (ctx.has_digest)
    out_digest = ctx.digest;
}

bool is_system_plt_image_live(const yukiplt::NamedImage &target,
                              bool has_digest, uint64_t digest) noexcept {
  struct LiveCheckCtx {
    const yukiplt::NamedImage *target = nullptr;
    uint64_t digest = 0;
    bool has_digest = false;
    bool matched = false;
    bool visited = false;
  } ctx{&target, digest, has_digest};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t, void *raw) -> int {
        auto &state = *static_cast<LiveCheckCtx *>(raw);
        state.visited = true;
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        const auto &img = *state.target;
        if (img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
            img.image.phdr_table == info->dlpi_phdr &&
            img.image.phdr_count == info->dlpi_phnum &&
            std::string_view(img.path.c_str()) == path &&
            (!state.has_digest ||
             yukizygisk::linker::hash_phdr_table(
                 info->dlpi_phdr, info->dlpi_phnum) == state.digest)) {
          state.matched = true;
          return 1;
        }
        return 0;
      },
      &ctx);
  return !ctx.visited || ctx.matched;
}

void prune_unloaded_system_plt_bindings() noexcept {
  constexpr uint8_t kPruneUnloaded = 0;
  constexpr uint8_t kPruneLive = 1;
  constexpr uint8_t kPruneAbaReloaded = 2;
  const size_t total = g_zygisk_plt.size();
  bool has_system = false;
  for (size_t i = 0; i < total; ++i) {
    if (g_zygisk_plt[i]->image.image.instance_token == 0) {
      has_system = true;
      break;
    }
  }
  if (!has_system)
    return;
  uint8_t stack_alive[64]{};
  yukizygisk::CheckedVector<uint8_t> heap_alive;
  uint8_t *alive = stack_alive;
  if (total > 64) {
    if (!heap_alive.try_resize(total))
      return;
    alive = heap_alive.data();
  }
  for (size_t i = 0; i < total; ++i) {
    if (g_zygisk_plt[i]->image.image.instance_token != 0)
      alive[i] = kPruneLive;
  }
  struct LiveScanContext {
    uint8_t *alive = nullptr;
    size_t count = 0;
    uint64_t dlpi_adds = 0;
    uint64_t dlpi_subs = 0;
    bool has_dlpi_counters = false;
    bool visited = false;
  } ctx{alive, total};
  yukilinker_c_core_system_iterate_phdr(
      [](dl_phdr_info *info, size_t info_size, void *data) -> int {
        auto &state = *static_cast<LiveScanContext *>(data);
        state.visited = true;
        if (!state.has_dlpi_counters)
          state.has_dlpi_counters = yukizygisk::linker::extract_dlpi_counters(
              info, info_size, state.dlpi_adds, state.dlpi_subs);
        if (info == nullptr || info->dlpi_phdr == nullptr ||
            info->dlpi_phnum == 0)
          return 0;
        const char *path = info->dlpi_name != nullptr ? info->dlpi_name : "";
        uint64_t digest = 0;
        bool digest_computed = false;
        for (size_t i = 0; i < state.count; ++i) {
          if (state.alive[i] != kPruneUnloaded)
            continue;
          const auto &binding = *g_zygisk_plt[i];
          const auto &img = binding.image;
          if (img.image.instance_token == 0 &&
              img.image.load_bias == static_cast<uintptr_t>(info->dlpi_addr) &&
              img.image.phdr_table == info->dlpi_phdr &&
              img.image.phdr_count == info->dlpi_phnum &&
              std::string_view(img.path.c_str()) == path) {
            if (binding.has_system_phdr_digest) {
              if (!digest_computed) {
                digest = yukizygisk::linker::hash_phdr_table(info->dlpi_phdr,
                                                             info->dlpi_phnum);
                digest_computed = true;
              }
              if (digest != binding.system_phdr_digest)
                continue;
            }
            state.alive[i] = kPruneLive;
          }
        }
        return 0;
      },
      &ctx);
  if (!ctx.visited)
    return;
  for (size_t i = 0; i < total; ++i) {
    if (alive[i] != kPruneLive)
      continue;
    auto &binding = *g_zygisk_plt[i];
    if (binding.image.image.instance_token != 0 || !binding.handle.valid() ||
        binding.recovery != 0)
      continue;
    const bool have_counters =
        ctx.has_dlpi_counters && binding.has_system_dlpi_counters;
    if (have_counters && (binding.system_dlpi_adds == ctx.dlpi_adds ||
                          binding.system_dlpi_subs == ctx.dlpi_subs))
      continue;
    void *const top_handler =
        binding.chain.empty() ? nullptr : binding.chain.back().handler;
    if (top_handler != nullptr && yukizygisk::linker::handle_all_slots_equal(
                                      binding.handle, top_handler)) {
      if (ctx.has_dlpi_counters) {
        binding.system_dlpi_adds = ctx.dlpi_adds;
        binding.system_dlpi_subs = ctx.dlpi_subs;
        binding.has_system_dlpi_counters = true;
      }
    } else if (yukizygisk::linker::handle_slots_aba_reloaded(
                   binding.handle, binding.image.image, top_handler,
                   have_counters)) {
      alive[i] = kPruneAbaReloaded;
    }
  }
  bool pruned = false;
  for (size_t i = total; i > 0; --i) {
    const uint8_t state = alive[i - 1];
    if (state == kPruneLive)
      continue;
    auto &binding = *g_zygisk_plt[i - 1];
    if (binding.handle.valid()) {
      if (state == kPruneAbaReloaded) {
        (void)yukiplt::abandon(binding.handle);
        yukiconnector::stealth::set_recovery(binding.recovery,
                                             binding.handle.valid());
      } else {
        const int prior_recovery = binding.recovery;
        const auto error = yukiplt::unhook_diagnosed(binding.handle, nullptr, 0,
                                                     &binding.restore);
        yukiconnector::stealth::set_recovery(
            binding.recovery,
            should_keep_plt_recovery(binding.handle, prior_recovery, error,
                                     binding.restore));
      }
    }
    if (!binding.handle.valid() && binding.recovery == 0) {
      g_zygisk_plt.erase(g_zygisk_plt.begin() + static_cast<ptrdiff_t>(i - 1));
      pruned = true;
    }
  }
  if (pruned)
    yukiconnector::stealth::invalidate_fork_cache();
}

struct BoundPltOriginal {
  uintptr_t slot = 0;
  void *value = nullptr;
  uint8_t rank = 0;
  bool alias_rejected = false;
  void *fallback_value = nullptr;
  uint8_t fallback_rank = 0;
};

constexpr uint8_t kBoundRankLazyStub = 1;
constexpr uint8_t kBoundRankChained = 2;
constexpr uint8_t kBoundRankConflictLazy = 3;
constexpr uint8_t kBoundRankResolvedBaseline = 4;

uint8_t baseline_original_rank(const yukiplt::ImageView &view, void *value,
                               size_t page_sz) noexcept {
  const uintptr_t addr = yukizygisk::untag_plt_address(value);
  const bool in_image =
      addr != 0 && yukizygisk::linker::image_contains_vma_address(
                       view, addr, page_sz, false);
  return (in_image && !yukizygisk::linker::image_is_bind_now(view))
             ? kBoundRankLazyStub
             : kBoundRankResolvedBaseline;
}

uint8_t binding_baseline_rank(const ZygiskPltBinding &binding) noexcept {
  return binding.baseline_rank != 0 ? binding.baseline_rank
                                    : kBoundRankResolvedBaseline;
}

uint8_t compute_fresh_baseline_rank(const ZygiskPltBinding &binding,
                                    void *value, size_t page_sz) noexcept {
  const uintptr_t addr = yukizygisk::untag_plt_address(value);
  if (addr == 0)
    return kBoundRankResolvedBaseline;
  if (binding.image.image.instance_token != 0)
    return baseline_original_rank(binding.image.image, value, page_sz);
  bool bind_now = false;
  const bool in_image = yukizygisk::linker::live_system_image_contains_address(
      binding.image.image, addr, page_sz, false, &bind_now);
  return (in_image && !bind_now) ? kBoundRankLazyStub
                                 : kBoundRankResolvedBaseline;
}

void publish_bound_original(
    void **out, uintptr_t orig_slot, BoundPltOriginal *bound,
    yukizygisk::CheckedVector<BoundPltOriginal> &bound_originals,
    void *candidate_val, uint8_t candidate_rank,
    void *conflict_fallback_val = nullptr,
    uint8_t conflict_fallback_rank = 0) noexcept {
  if (out == nullptr || orig_slot == 0)
    return;
  if (bound == nullptr) {
    __atomic_store_n(out, candidate_val, __ATOMIC_RELEASE);
    bound_originals.emplace_reserved(BoundPltOriginal{
        orig_slot, candidate_val, candidate_rank, false, conflict_fallback_val,
        conflict_fallback_val != nullptr ? conflict_fallback_rank
                                         : uint8_t{0}});
    return;
  }
  if (conflict_fallback_val != nullptr &&
      conflict_fallback_rank > bound->fallback_rank) {
    bound->fallback_value = conflict_fallback_val;
    bound->fallback_rank = conflict_fallback_rank;
  }
  if (candidate_rank > bound->rank) {
    bound->value = candidate_val;
    bound->rank = candidate_rank;
    __atomic_store_n(out, candidate_val, __ATOMIC_RELEASE);
    return;
  }
  if (candidate_rank == kBoundRankChained && bound->rank == kBoundRankChained &&
      candidate_val != bound->value && bound->fallback_value != nullptr) {
    bound->value = bound->fallback_value;
    bound->rank = bound->fallback_rank >= kBoundRankResolvedBaseline
                      ? kBoundRankResolvedBaseline
                      : kBoundRankConflictLazy;
    __atomic_store_n(out, bound->value, __ATOMIC_RELEASE);
    return;
  }
  if (bound->rank == kBoundRankConflictLazy &&
      bound->fallback_value != nullptr &&
      bound->fallback_rank >= kBoundRankResolvedBaseline) {
    bound->value = bound->fallback_value;
    bound->rank = kBoundRankResolvedBaseline;
    __atomic_store_n(out, bound->value, __ATOMIC_RELEASE);
  }
}

bool apply_zygisk_plt_request(
    Module &module, ModulePltRequest &request,
    yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>> &staged,
    yukizygisk::CheckedVector<BoundPltOriginal> &bound_originals,
    uint64_t commit_gen, bool &recovery_triggered) noexcept {
  if (zygisk_original_aliases_slot(request.original, true))
    return false;
  const uintptr_t orig_slot =
      request.original != nullptr
          ? yukizygisk::untag_plt_address(request.original)
          : 0;
  BoundPltOriginal *bound = nullptr;
  if (orig_slot != 0) {
    for (auto &item : bound_originals) {
      if (item.slot == orig_slot) {
        bound = &item;
        break;
      }
    }
  }
  if (bound != nullptr && bound->alias_rejected)
    return false;

  size_t existing_index = g_zygisk_plt.size();
  for (size_t i = 0; i < g_zygisk_plt.size(); ++i) {
    const auto &candidate = g_zygisk_plt[i];
    if (request.original != nullptr &&
        orig_slot ==
            yukizygisk::untag_plt_address(&candidate->baseline_original))
      return false;
    if (same_module_image(candidate->image, request.image) &&
        candidate->symbol == request.symbol) {
      if (candidate->recovery || !candidate->handle.valid() ||
          candidate->chain.empty())
        return false;
      existing_index = i;
    }
  }

  const auto slot_conflicts_surviving_chain =
      [&](const ZygiskPltBinding &existing, size_t surviving_count) noexcept {
        if (orig_slot == 0)
          return false;
        for (size_t m = 0; m < surviving_count; ++m) {
          if (existing.chain[m].has_original_slot(orig_slot))
            return true;
        }
        return false;
      };
  const auto slot_conflicts_other_live_binding =
      [&](size_t self_index, void *write_value) noexcept {
        if (orig_slot == 0)
          return false;
        for (size_t idx = 0; idx < g_zygisk_plt.size(); ++idx) {
          if (idx == self_index)
            continue;
          const auto &other = *g_zygisk_plt[idx];
          for (const auto &node : other.chain) {
            void *published_val = nullptr;
            uint64_t slot_gen = 0;
            if (!node.find_original_slot(orig_slot, published_val, slot_gen) ||
                slot_gen == commit_gen)
              continue;
            if (other.symbol != request.symbol || published_val != write_value)
              return true;
          }
        }
        return false;
      };

  const size_t page_sz = yukizygisk::linker::runtime_page_size();
  if (existing_index < g_zygisk_plt.size()) {
    auto &existing = *g_zygisk_plt[existing_index];
    const bool existing_is_system = existing.image.image.instance_token == 0;
    const uint8_t base_rank = binding_baseline_rank(existing);
    if (is_android_runtime_path(existing.image.path))
      yz_mark_runtime_header_touched();
    const auto &top = existing.chain.back();
    if (request.replacement == existing.baseline_original) {
      void *const prior_top = top.handler;
      if (slot_conflicts_other_live_binding(existing_index, prior_top))
        return false;
      const auto error = yukizygisk::linker::unhook_with_captured_maps(
          existing.handle, &existing.restore);
      yukiconnector::stealth::set_recovery(
          existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                                 existing.handle.valid());
      recovery_triggered = existing.recovery != 0;
      const bool ok = error.ok();
      if (ok) {
        publish_bound_original(request.original, orig_slot, bound,
                               bound_originals, prior_top, kBoundRankChained,
                               existing.baseline_original, base_rank);
      }
      if (!ok) {
        LOGI("module %d PLT unhook: path=%s symbol=%s result=%s errno=%d "
             "recovery=%d",
             module.id, existing.image.path.c_str(), request.symbol.c_str(),
             yukiplt::error_name(error.code), error.sys_errno,
             existing.recovery);
      }
      if (!existing.handle.valid() && existing.recovery == 0) {
        g_zygisk_plt.erase(g_zygisk_plt.begin() +
                           static_cast<ptrdiff_t>(existing_index));
      }
      if (!ok && existing_is_system &&
          error.code == yukiplt::ErrorCode::kImageInvalidated) {
        return true;
      }
      return ok;
    }
    if (request.replacement == top.handler) {
      void *idempotent_val = top.previous;
      uint64_t prior_gen = 0;
      const bool reused_same_slot =
          top.find_original_slot(orig_slot, idempotent_val, prior_gen);
      if (slot_conflicts_surviving_chain(existing, existing.chain.size() - 1) ||
          slot_conflicts_other_live_binding(existing_index, idempotent_val))
        return false;
      if (orig_slot != 0 && !reused_same_slot &&
          top.original_slot_count >= ZygiskPltBinding::kMaxNodeOriginalSlots)
        return false;
      if (!yukizygisk::linker::handle_all_slots_equal(
              existing.handle, request.replacement, true)) {
        yukiplt::RecoveryDiagnostic rec{};
        const bool custom_invalidated =
            yukiplt::query_recovery(existing.handle, &rec).ok() &&
            rec.image_invalidated;
        const bool system_unloaded =
            existing_is_system &&
            !is_system_plt_image_live(existing.image,
                                      existing.has_system_phdr_digest,
                                      existing.system_phdr_digest);
        if (custom_invalidated || system_unloaded) {
          retire_invalidated_plt_binding(existing_index, recovery_triggered);
          return existing_is_system;
        }
        return false;
      }
      (void)existing.chain.back().record_original_slot(
          orig_slot, idempotent_val, commit_gen);
      const uint8_t pred_rank = (existing.chain.size() > 1 &&
                                 idempotent_val != existing.baseline_original)
                                    ? kBoundRankChained
                                    : base_rank;
      publish_bound_original(request.original, orig_slot, bound,
                             bound_originals, idempotent_val, pred_rank,
                             existing.baseline_original, base_rank);
      module.plt_retained = true;
      return true;
    }
    for (size_t i = 0; i + 1 < existing.chain.size(); ++i) {
      if (existing.chain[i].handler != request.replacement)
        continue;
      if (slot_conflicts_surviving_chain(existing, i + 1) ||
          slot_conflicts_other_live_binding(existing_index, top.handler))
        return false;
      void *prev_handler = nullptr;
      yukiplt::SlotReport first_slot{};
      const auto error = yukizygisk::linker::rebind_with_captured_maps(
          existing.handle, request.replacement, &prev_handler,
          &existing.install, &first_slot);
      if (existing.install.stage >= yukiplt::OperationStage::kCommit &&
          existing.install.raise_errno == 0) {
        existing.published = true;
      }
      yukiconnector::stealth::set_recovery(
          existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                                 existing.handle.valid());
      recovery_triggered = existing.recovery != 0;
      const bool committed_all =
          error.ok() || (error.code == yukiplt::ErrorCode::kIndeterminate &&
                         first_slot.status == yukiplt::SlotStatus::kInstalled);
      if (committed_all) {
        void *const popped_top = yukiplt::load_original(&prev_handler);
        if (bound == nullptr && orig_slot != 0) {
          __atomic_store_n(request.original, popped_top, __ATOMIC_RELEASE);
          bound_originals.emplace_reserved(
              BoundPltOriginal{orig_slot, popped_top, kBoundRankChained, false,
                               existing.baseline_original, base_rank});
        } else {
          publish_bound_original(request.original, orig_slot, bound,
                                 bound_originals, popped_top, kBoundRankChained,
                                 existing.baseline_original, base_rank);
        }
        while (existing.chain.size() > i + 1)
          existing.chain.pop_back();
        existing.owner_id = existing.chain.back().module_id;
      }
      if (!error.ok()) {
        if (error.code == yukiplt::ErrorCode::kImageInvalidated) {
          retire_invalidated_plt_binding(existing_index, recovery_triggered);
          return existing_is_system;
        }
        return false;
      }
      return true;
    }
    if (existing.chain.size() == existing.chain.capacity() ||
        slot_conflicts_surviving_chain(existing, existing.chain.size()) ||
        slot_conflicts_other_live_binding(existing_index, top.handler))
      return false;
    void *prev_handler = nullptr;
    void **const chain_out = (request.original != nullptr && bound == nullptr)
                                 ? request.original
                                 : &prev_handler;
    yukiplt::SlotReport first_slot{};
    const auto error = yukizygisk::linker::rebind_with_captured_maps(
        existing.handle, request.replacement, chain_out, &existing.install,
        &first_slot);
    const bool published =
        existing.install.stage >= yukiplt::OperationStage::kCommit &&
        existing.install.raise_errno == 0;
    if (published) {
      existing.published = true;
      module.plt_retained = true;
    }
    yukiconnector::stealth::set_recovery(
        existing.recovery, error.code == yukiplt::ErrorCode::kIndeterminate &&
                               existing.handle.valid());
    recovery_triggered = existing.recovery != 0;
    const bool committed_all =
        error.ok() || (error.code == yukiplt::ErrorCode::kIndeterminate &&
                       first_slot.status == yukiplt::SlotStatus::kInstalled);
    if (committed_all) {
      void *const linked_prev = yukiplt::load_original(chain_out);
      if (bound == nullptr && orig_slot != 0) {
        bound_originals.emplace_reserved(
            BoundPltOriginal{orig_slot, linked_prev, kBoundRankChained, false,
                             existing.baseline_original, base_rank});
      } else {
        publish_bound_original(request.original, orig_slot, bound,
                               bound_originals, linked_prev, kBoundRankChained,
                               existing.baseline_original, base_rank);
      }
      existing.chain.emplace_reserved(ZygiskPltBinding::make_chain_node(
          module.id, request.replacement, linked_prev, orig_slot, linked_prev,
          commit_gen));
      existing.owner_id = module.id;
      module.plt_retained = true;
    }
    LOGI("module %d PLT chain: path=%s symbol=%s result=%s cause=%s errno=%d "
         "recovery=%d",
         module.id, existing.image.path.c_str(), request.symbol.c_str(),
         yukiplt::error_name(error.code),
         yukiplt::error_cause_name(existing.install.cause), error.sys_errno,
         existing.recovery);
    if (error.code == yukiplt::ErrorCode::kImageInvalidated) {
      retire_invalidated_plt_binding(existing_index, recovery_triggered);
      return existing_is_system;
    }
    return error.ok();
  }

  auto binding = take_staged_plt_binding(staged, request);
  if (!binding || binding->chain.capacity() == 0 ||
      g_zygisk_plt.size() == g_zygisk_plt.capacity())
    return false;
  binding->owner_id = module.id;
  if (is_android_runtime_path(binding->image.path))
    yz_mark_runtime_header_touched();
  if (binding->image.image.instance_token == 0) {
    capture_system_plt_identity(
        binding->image, binding->system_dlpi_adds, binding->system_dlpi_subs,
        binding->has_system_dlpi_counters, binding->system_phdr_digest,
        binding->has_system_phdr_digest);
  }
  bool has_preexisting_orig = false;
  void *expected_preexisting_orig = nullptr;
  if (orig_slot != 0) {
    for (const auto &other : g_zygisk_plt) {
      for (size_t m = 0; m < other->chain.size(); ++m) {
        void *published_val = nullptr;
        uint64_t slot_gen = 0;
        if (!other->chain[m].find_original_slot(orig_slot, published_val,
                                                slot_gen) ||
            slot_gen == commit_gen)
          continue;
        if (other->symbol != request.symbol || m != 0)
          return false;
        if (has_preexisting_orig && published_val != expected_preexisting_orig)
          return false;
        has_preexisting_orig = true;
        expected_preexisting_orig = published_val;
      }
    }
  }
  const bool write_direct = request.original != nullptr && bound == nullptr;
  void **const hook_out =
      write_direct ? request.original : &binding->baseline_original;
  yukiplt::SymbolHookOptions hook_opts{};
  if (has_preexisting_orig) {
    hook_opts.require_original = true;
    hook_opts.expected_original = expected_preexisting_orig;
  }
  size_t slot_count = 0;
  auto result = yukizygisk::linker::hook_symbol(
      yukiconnector::stealth::maps_cache(), binding->image,
      binding->symbol.c_str(), request.replacement, hook_out, &binding->install,
      &slot_count, hook_opts);
  if (!result.ok() && !result.handle.valid() &&
      yukizygisk::linker::is_retryable_maps_cache_error(result.error,
                                                        binding->install)) {
    prune_unloaded_system_plt_bindings();
    if (binding->image.image.instance_token == 0) {
      capture_system_plt_identity(
          binding->image, binding->system_dlpi_adds, binding->system_dlpi_subs,
          binding->has_system_dlpi_counters, binding->system_phdr_digest,
          binding->has_system_phdr_digest);
    }
    if (yukiconnector::stealth::capture_maps().ok()) {
      result = yukizygisk::linker::hook_symbol(
          yukiconnector::stealth::maps_cache(), binding->image,
          binding->symbol.c_str(), request.replacement, hook_out,
          &binding->install, &slot_count, hook_opts);
    }
  }
  if (!result.ok() && !result.handle.valid() &&
      (result.error.code == yukiplt::ErrorCode::kSymbolNotFound ||
       (result.error.code == yukiplt::ErrorCode::kImageInvalidated &&
        binding->image.image.instance_token == 0) ||
       (result.error.code == yukiplt::ErrorCode::kInvalidArgument &&
        (binding->install.cause == yukiplt::ErrorCause::kOwnImage ||
         (request.original == nullptr &&
          binding->install.cause ==
              yukiplt::ErrorCause::kReplacementIsCurrent))))) {
    return true;
  }
  if (!result.ok() && !result.handle.valid() && orig_slot != 0 &&
      binding->install.cause == yukiplt::ErrorCause::kOutputAlias) {
    if (bound != nullptr) {
      bound->alias_rejected = true;
    } else {
      bound_originals.emplace_reserved(
          BoundPltOriginal{orig_slot, nullptr, 0, true});
    }
  }
  binding->handle = std::move(result.handle);
  if (!write_direct && binding->handle.valid() && orig_slot != 0 &&
      yukizygisk::linker::handle_owns_slot_address(binding->handle, orig_slot,
                                                   true)) {
    if (bound != nullptr) {
      bound->alias_rejected = true;
    } else {
      bound_originals.emplace_reserved(
          BoundPltOriginal{orig_slot, nullptr, 0, true});
    }
    const auto undo = yukizygisk::linker::unhook_with_captured_maps(
        binding->handle, &binding->restore);
    yukiconnector::stealth::set_recovery(
        binding->recovery,
        should_keep_plt_recovery(binding->handle, 1, undo, binding->restore));
    recovery_triggered = binding->recovery != 0;
    if (binding->handle.valid()) {
      binding->published =
          binding->install.stage >= yukiplt::OperationStage::kCommit &&
          binding->install.raise_errno == 0;
      if (binding->published) {
        void *const published_orig =
            yukiplt::load_original(&binding->baseline_original);
        binding->baseline_rank =
            compute_fresh_baseline_rank(*binding, published_orig, page_sz);
        module.plt_retained = true;
      }
      if (result.ok() || binding->published) {
        binding->chain.emplace_reserved(ZygiskPltBinding::make_chain_node(
            module.id, request.replacement,
            yukiplt::load_original(&binding->baseline_original), 0));
      }
      g_zygisk_plt.emplace_reserved(std::move(binding));
    }
    return false;
  }
  binding->published =
      binding->install.stage >= yukiplt::OperationStage::kCommit &&
      binding->install.raise_errno == 0;
  if (binding->published) {
    void *const published_orig = yukiplt::load_original(hook_out);
    if (write_direct) {
      __atomic_store_n(&binding->baseline_original, published_orig,
                       __ATOMIC_RELEASE);
    }
    const uint8_t rank =
        compute_fresh_baseline_rank(*binding, published_orig, page_sz);
    binding->baseline_rank = rank;
    if (bound == nullptr && orig_slot != 0) {
      bound_originals.emplace_reserved(BoundPltOriginal{
          orig_slot, published_orig, rank, false, published_orig, rank});
    } else if (bound != nullptr) {
      publish_bound_original(request.original, orig_slot, bound,
                             bound_originals, published_orig, rank,
                             published_orig, rank);
    }
  }
  if (result.ok() || (binding->handle.valid() && binding->published)) {
    void *const base_val = yukiplt::load_original(&binding->baseline_original);
    binding->chain.emplace_reserved(ZygiskPltBinding::make_chain_node(
        module.id, request.replacement, base_val, orig_slot, base_val,
        commit_gen));
  }
  yukiconnector::stealth::set_recovery(binding->recovery,
                                       !result.ok() && binding->handle.valid());
  recovery_triggered = binding->recovery != 0;
  LOGI("module %d PLT: path=%s symbol=%s slots=%zu result=%s cause=%s "
       "errno=%d recovery=%d",
       module.id, binding->image.path.c_str(), binding->symbol.c_str(),
       slot_count, yukiplt::error_name(result.error.code),
       yukiplt::error_cause_name(binding->install.cause),
       result.error.sys_errno, binding->recovery);
  if (binding->published)
    module.plt_retained = true;
  if (binding->handle.valid())
    g_zygisk_plt.emplace_reserved(std::move(binding));
  return result.ok();
}

bool api_plt_hook_commit() noexcept {
  Module *module = plt_module();
  if (module == nullptr)
    return false;
  yukiconnector::stealth::Operation operation;
  if (!operation) {
    if (yukiconnector::stealth::recovery_pending()) {
      module->plt_registration_failed = false;
      module->plt_pending.clear();
      module->plt_exclusions.clear();
    }
    return false;
  }
  if (module->plt_registration_failed) {
    module->plt_registration_failed = false;
    module->plt_pending.clear();
    module->plt_exclusions.clear();
    return false;
  }
  auto pending = std::move(module->plt_pending);
  auto exclusions = std::move(module->plt_exclusions);
  if (pending.empty())
    return true;
  for (const auto &excl : exclusions) {
    regex_t expression;
    if (regcomp(&expression, excl.path_regex.c_str(),
                REG_EXTENDED | REG_NOSUB) != 0)
      return false;
    size_t write_idx = 0;
    for (size_t i = 0; i < pending.size(); ++i) {
      auto &req = pending[i];
      const bool path_matched =
          (!req.image.path.empty() &&
           regexec(&expression, req.image.path.c_str(), 0, nullptr, 0) == 0) ||
          (!req.match_path.empty() &&
           regexec(&expression, req.match_path.c_str(), 0, nullptr, 0) == 0);
      const bool sym_matched = excl.symbol.empty() || req.symbol == excl.symbol;
      if (path_matched && sym_matched)
        continue;
      if (write_idx != i)
        pending[write_idx] = std::move(req);
      ++write_idx;
    }
    while (pending.size() > write_idx)
      pending.pop_back();
    regfree(&expression);
  }
  if (pending.empty())
    return true;
  prune_unloaded_system_plt_bindings();
  {
    const size_t n = pending.size();
    const size_t page_sz = yukizygisk::linker::runtime_page_size();
    uint8_t stack_in_target[64]{};
    yukizygisk::CheckedVector<uint8_t> heap_in_target;
    uint8_t *in_target = stack_in_target;
    if (n > 64) {
      if (!heap_in_target.try_resize(n))
        return false;
      in_target = heap_in_target.data();
    }
    bool any_system_orig = false;
    bool any_in_target = false;
    for (size_t i = 0; i < n; ++i) {
      if (pending[i].original == nullptr)
        continue;
      if (pending[i].image.image.instance_token == 0) {
        any_system_orig = true;
      } else if (yukizygisk::linker::image_contains_vma_address(
                     pending[i].image.image,
                     yukizygisk::untag_plt_address(pending[i].original),
                     page_sz, false)) {
        in_target[i] = 1;
        any_in_target = true;
      }
    }
    if (any_system_orig) {
      struct OrigTargetScan {
        const ModulePltRequest *pending = nullptr;
        uint8_t *in_target = nullptr;
        size_t count = 0;
        size_t page_sz = 4096;
        bool any_in_target = false;
      } scan{pending.data(), in_target, n, page_sz, any_in_target};
      yukilinker_c_core_system_iterate_phdr(
          [](dl_phdr_info *info, size_t, void *raw) -> int {
            auto &state = *static_cast<OrigTargetScan *>(raw);
            if (info == nullptr || info->dlpi_phdr == nullptr ||
                info->dlpi_phnum == 0)
              return 0;
            const char *path =
                info->dlpi_name != nullptr ? info->dlpi_name : "";
            const yukiplt::ImageView live{
                static_cast<uintptr_t>(info->dlpi_addr), info->dlpi_phdr,
                info->dlpi_phnum, 0};
            for (size_t i = 0; i < state.count; ++i) {
              if (state.in_target[i] != 0 ||
                  state.pending[i].original == nullptr ||
                  state.pending[i].image.image.instance_token != 0)
                continue;
              const auto &img = state.pending[i].image;
              if (img.image.load_bias == live.load_bias &&
                  img.image.phdr_table == live.phdr_table &&
                  img.image.phdr_count == live.phdr_count &&
                  std::string_view(img.path.c_str()) == path &&
                  yukizygisk::linker::image_contains_vma_address(
                      live,
                      yukizygisk::untag_plt_address(state.pending[i].original),
                      state.page_sz, false)) {
                state.in_target[i] = 1;
                state.any_in_target = true;
              }
            }
            return 0;
          },
          &scan);
      any_in_target = scan.any_in_target;
    }
    if (any_in_target && n > 1) {
      size_t stack_group[64]{};
      yukizygisk::CheckedVector<size_t> heap_group;
      size_t *group_of = stack_group;
      if (n > 64) {
        if (!heap_group.try_resize(n))
          return false;
        group_of = heap_group.data();
      }
      size_t group_count = 0;
      for (size_t i = 0; i < n; ++i) {
        size_t found = group_count;
        for (size_t prev = 0; prev < i; ++prev) {
          if (same_module_image(pending[prev].image, pending[i].image) &&
              pending[prev].symbol == pending[i].symbol) {
            found = group_of[prev];
            break;
          }
        }
        if (found == group_count)
          ++group_count;
        group_of[i] = found;
      }
      if (group_count > 1) {
        uint8_t stack_emitted[64]{};
        yukizygisk::CheckedVector<uint8_t> heap_emitted;
        uint8_t *emitted = stack_emitted;
        size_t stack_order[64]{};
        yukizygisk::CheckedVector<size_t> heap_order;
        size_t *order = stack_order;
        if (group_count > 64) {
          if (!heap_emitted.try_resize(group_count) ||
              !heap_order.try_resize(group_count))
            return false;
          emitted = heap_emitted.data();
          order = heap_order.data();
        }
        const auto group_precedes = [&](size_t a, size_t b) noexcept {
          if (a == b)
            return false;
          for (size_t i = 0; i < n; ++i) {
            if (group_of[i] != a || in_target[i] == 0 ||
                pending[i].original == nullptr)
              continue;
            const uintptr_t slot_a =
                yukizygisk::untag_plt_address(pending[i].original);
            for (size_t j = 0; j < n; ++j) {
              if (group_of[j] == b && pending[j].original != nullptr &&
                  yukizygisk::untag_plt_address(pending[j].original) == slot_a)
                return true;
            }
          }
          return false;
        };
        for (size_t step = 0; step < group_count; ++step) {
          size_t chosen = group_count;
          for (size_t g = 0; g < group_count; ++g) {
            if (emitted[g] != 0)
              continue;
            bool blocked = false;
            for (size_t a = 0; a < group_count; ++a) {
              if (emitted[a] == 0 && group_precedes(a, g)) {
                blocked = true;
                break;
              }
            }
            if (!blocked) {
              chosen = g;
              break;
            }
          }
          if (chosen == group_count)
            return false;
          emitted[chosen] = 1;
          order[step] = chosen;
        }
        yukizygisk::CheckedVector<ModulePltRequest> reordered;
        if (!reordered.try_reserve(n))
          return false;
        for (size_t step = 0; step < group_count; ++step) {
          const size_t g = order[step];
          for (size_t i = 0; i < n; ++i) {
            if (group_of[i] == g)
              reordered.emplace_reserved(std::move(pending[i]));
          }
        }
        pending.swap(reordered);
      }
    }
  }
  for (size_t i = 0; i < pending.size(); ++i) {
    if (pending[i].original == nullptr)
      continue;
    const uintptr_t slot_i = yukizygisk::untag_plt_address(pending[i].original);
    for (size_t j = i + 1; j < pending.size(); ++j) {
      if (pending[j].original == nullptr ||
          yukizygisk::untag_plt_address(pending[j].original) != slot_i)
        continue;
      if (pending[i].symbol != pending[j].symbol)
        return false;
      if (same_module_image(pending[i].image, pending[j].image) &&
          pending[i].replacement != pending[j].replacement)
        return false;
    }
  }
  for (size_t i = 0; i < pending.size(); ++i) {
    bool seen = false;
    for (size_t prev = 0; prev < i; ++prev) {
      if (same_module_image(pending[prev].image, pending[i].image) &&
          pending[prev].symbol == pending[i].symbol) {
        seen = true;
        break;
      }
    }
    if (seen)
      continue;
    const ZygiskPltBinding *existing = nullptr;
    size_t existing_index = g_zygisk_plt.size();
    for (size_t idx = 0; idx < g_zygisk_plt.size(); ++idx) {
      const auto &binding_ptr = g_zygisk_plt[idx];
      if (same_module_image(binding_ptr->image, pending[i].image) &&
          binding_ptr->symbol == pending[i].symbol) {
        if (binding_ptr->recovery || !binding_ptr->handle.valid() ||
            binding_ptr->chain.empty())
          return false;
        existing = binding_ptr.get();
        existing_index = idx;
        break;
      }
    }
    const auto other_live_binding_conflicts = [&](uintptr_t slot,
                                                  void *write_value) noexcept {
      if (slot == 0)
        return false;
      for (size_t idx = 0; idx < g_zygisk_plt.size(); ++idx) {
        if (idx == existing_index)
          continue;
        const auto &other = *g_zygisk_plt[idx];
        for (const auto &node : other.chain) {
          void *published_val = nullptr;
          uint64_t slot_gen = 0;
          if (!node.find_original_slot(slot, published_val, slot_gen))
            continue;
          if (other.symbol != pending[i].symbol || published_val != write_value)
            return true;
        }
      }
      return false;
    };
    const auto other_live_binding_fresh_conflicts =
        [&](uintptr_t slot) noexcept {
          if (slot == 0)
            return false;
          bool has_expected = false;
          void *expected_val = nullptr;
          for (size_t idx = 0; idx < g_zygisk_plt.size(); ++idx) {
            if (idx == existing_index)
              continue;
            const auto &other = *g_zygisk_plt[idx];
            for (size_t m = 0; m < other.chain.size(); ++m) {
              void *published_val = nullptr;
              uint64_t slot_gen = 0;
              if (!other.chain[m].find_original_slot(slot, published_val,
                                                     slot_gen))
                continue;
              if (other.symbol != pending[i].symbol || m != 0)
                return true;
              if (has_expected && published_val != expected_val)
                return true;
              has_expected = true;
              expected_val = published_val;
            }
          }
          return false;
        };
    const auto other_live_binding_owns_slot = [&](uintptr_t slot) noexcept {
      if (slot == 0)
        return false;
      for (size_t idx = 0; idx < g_zygisk_plt.size(); ++idx) {
        if (idx == existing_index)
          continue;
        for (const auto &node : g_zygisk_plt[idx]->chain) {
          if (node.has_original_slot(slot))
            return true;
        }
      }
      return false;
    };
    size_t extra = 0;
    for (size_t j = i; j < pending.size(); ++j) {
      if (same_module_image(pending[j].image, pending[i].image) &&
          pending[j].symbol == pending[i].symbol)
        ++extra;
    }
    struct SimNode {
      void *handler = nullptr;
      void *previous = nullptr;
      uintptr_t original_slots[ZygiskPltBinding::kMaxNodeOriginalSlots]{};
      void *slot_values[ZygiskPltBinding::kMaxNodeOriginalSlots]{};
      uint8_t original_slot_count = 0;

      [[nodiscard]] bool has_original_slot(uintptr_t slot) const noexcept {
        if (slot == 0)
          return false;
        for (uint8_t idx = 0; idx < original_slot_count; ++idx) {
          if (original_slots[idx] == slot)
            return true;
        }
        return false;
      }

      [[nodiscard]] bool find_original_slot(uintptr_t slot,
                                            void *&out_value) const noexcept {
        if (slot == 0)
          return false;
        for (uint8_t idx = 0; idx < original_slot_count; ++idx) {
          if (original_slots[idx] == slot) {
            out_value = slot_values[idx];
            return true;
          }
        }
        return false;
      }

      bool record_original_slot(uintptr_t slot, void *published_val) noexcept {
        if (slot == 0)
          return true;
        for (uint8_t idx = 0; idx < original_slot_count; ++idx) {
          if (original_slots[idx] == slot)
            return true;
        }
        if (original_slot_count >= ZygiskPltBinding::kMaxNodeOriginalSlots)
          return false;
        const uint8_t idx = original_slot_count++;
        original_slots[idx] = slot;
        slot_values[idx] = published_val;
        return true;
      }

      static SimNode make(void *fn, void *prev, uintptr_t slot) noexcept {
        SimNode node{fn, prev};
        (void)node.record_original_slot(slot, prev);
        return node;
      }
    };
    yukizygisk::CheckedVector<SimNode> sim;
    const size_t initial_size =
        existing != nullptr ? existing->chain.size() : 0;
    if (!sim.try_reserve(initial_size + extra))
      return false;
    if (existing != nullptr) {
      for (const auto &node : existing->chain) {
        SimNode copied{node.handler, node.previous};
        for (uint8_t idx = 0; idx < node.original_slot_count; ++idx)
          (void)copied.record_original_slot(node.original_slots[idx],
                                            node.slot_values[idx]);
        sim.emplace_reserved(copied);
      }
    }
    void *const known_baseline =
        existing != nullptr ? existing->baseline_original : nullptr;
    for (size_t j = i; j < pending.size(); ++j) {
      const auto &req = pending[j];
      if (!same_module_image(req.image, pending[i].image) ||
          req.symbol != pending[i].symbol)
        continue;
      const uintptr_t req_slot =
          req.original != nullptr ? yukizygisk::untag_plt_address(req.original)
                                  : 0;
      if (sim.empty()) {
        if (other_live_binding_fresh_conflicts(req_slot))
          return false;
        sim.emplace_reserved(
            SimNode::make(req.replacement, known_baseline, req_slot));
        continue;
      }
      if (known_baseline != nullptr && req.replacement == known_baseline) {
        if (other_live_binding_conflicts(req_slot, sim.back().handler))
          return false;
        sim.clear();
        continue;
      }
      if (req.replacement == sim.back().handler) {
        for (size_t m = 0; m + 1 < sim.size(); ++m) {
          if (sim[m].has_original_slot(req_slot))
            return false;
        }
        void *idempotent_val = sim.back().previous;
        const bool reused_slot =
            sim.back().find_original_slot(req_slot, idempotent_val);
        if (sim.back().previous == nullptr) {
          if (!reused_slot && other_live_binding_owns_slot(req_slot))
            return false;
        } else if (other_live_binding_conflicts(req_slot, idempotent_val)) {
          return false;
        }
        if (!sim.back().record_original_slot(req_slot, idempotent_val))
          return false;
        continue;
      }
      bool rolled_back = false;
      for (size_t k = 0; k + 1 < sim.size(); ++k) {
        if (sim[k].handler != req.replacement)
          continue;
        for (size_t m = 0; m <= k; ++m) {
          if (sim[m].has_original_slot(req_slot))
            return false;
        }
        if (other_live_binding_conflicts(req_slot, sim.back().handler))
          return false;
        while (sim.size() > k + 1)
          sim.pop_back();
        rolled_back = true;
        break;
      }
      if (rolled_back)
        continue;
      for (const auto &node : sim) {
        if (node.has_original_slot(req_slot))
          return false;
      }
      if (other_live_binding_conflicts(req_slot, sim.back().handler))
        return false;
      sim.emplace_reserved(
          SimNode::make(req.replacement, sim.back().handler, req_slot));
    }
  }
  yukizygisk::CheckedVector<BoundPltOriginal> bound_originals;
  if (!bound_originals.try_reserve(pending.size()))
    return false;
  struct StagedChain {
    size_t index = 0;
    yukizygisk::CheckedVector<ZygiskPltBinding::ChainNode> nodes;
  };
  yukizygisk::CheckedVector<StagedChain> chains;
  yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>> staged;
  for (const auto &request : pending) {
    if (!zygisk_original_output_allowed(request.original))
      return false;
    size_t batch_same = 0;
    for (const auto &other : pending) {
      if (same_module_image(other.image, request.image) &&
          other.symbol == request.symbol)
        ++batch_same;
    }
    size_t existing_index = g_zygisk_plt.size();
    for (size_t j = 0; j < g_zygisk_plt.size(); ++j) {
      const auto &candidate = g_zygisk_plt[j];
      if (request.original != nullptr &&
          yukizygisk::untag_plt_address(request.original) ==
              yukizygisk::untag_plt_address(&candidate->baseline_original))
        return false;
      if (same_module_image(candidate->image, request.image) &&
          candidate->symbol == request.symbol) {
        if (candidate->recovery || !candidate->handle.valid() ||
            candidate->chain.empty())
          return false;
        existing_index = j;
      }
    }
    if (existing_index < g_zygisk_plt.size()) {
      const auto &existing = *g_zygisk_plt[existing_index];
      const size_t needed = existing.chain.size() + batch_same;
      const bool already_staged =
          std::any_of(chains.begin(), chains.end(), [&](const auto &item) {
            return item.index == existing_index;
          });
      if (!already_staged && existing.chain.capacity() < needed) {
        StagedChain replacement{existing_index, {}};
        if (!replacement.nodes.try_reserve(needed) ||
            !chains.try_reserve_extra(1))
          return false;
        for (const auto &node : existing.chain)
          replacement.nodes.emplace_reserved(node);
        chains.emplace_reserved(std::move(replacement));
      }
    }
    auto binding = yukizygisk::try_make_unique<ZygiskPltBinding>();
    if (!binding)
      return false;
    auto image_copy = yukizygisk::copy_plt_image(request.image);
    if (!image_copy || !binding->symbol.try_assign(request.symbol.view()) ||
        !binding->chain.try_reserve(batch_same) || !staged.try_reserve_extra(1))
      return false;
    binding->image = std::move(image_copy.value());
    binding->pin = request.pin;
    staged.emplace_reserved(std::move(binding));
  }
  if (!g_zygisk_plt.try_reserve_extra(staged.size()))
    return false;
  for (auto &item : chains)
    g_zygisk_plt[item.index]->chain.swap(item.nodes);
  const auto captured = yukiconnector::stealth::capture_maps();
  if (!captured.ok()) {
    LOGE("module %d PLT maps: %s errno=%d", module->id,
         yukiplt::error_name(captured.code), captured.sys_errno);
    return false;
  }
  for (const auto &request : pending) {
    if (zygisk_original_aliases_slot(request.original, true))
      return false;
  }
  static uint64_t g_plt_commit_gen = 0;
  const uint64_t commit_gen = ++g_plt_commit_gen;
  bool success = true;
  for (auto &request : pending) {
    bool recovery_triggered = false;
    success &=
        apply_zygisk_plt_request(*module, request, staged, bound_originals,
                                 commit_gen, recovery_triggered);
    if (recovery_triggered)
      break;
  }
  for (const auto &bound : bound_originals) {
    if (bound.slot == 0 || bound.alias_rejected)
      continue;
    for (auto &binding_ptr : g_zygisk_plt) {
      for (auto &node : binding_ptr->chain)
        node.sync_slot_value(bound.slot, bound.value, commit_gen);
    }
  }
  return success;
}

void recover_module_plt(Module &module) noexcept {
  {
    yukiconnector::stealth::Operation operation(
        yukiconnector::stealth::Access::Recover);
    if (!operation)
      return;
    for (size_t i = g_zygisk_plt.size(); i > 0; --i) {
      auto &binding = g_zygisk_plt[i - 1];
      if (!binding->recovery)
        continue;
      if (is_android_runtime_path(binding->image.path))
        yz_mark_runtime_header_touched();
      const auto error = yukiconnector::stealth::unhook(
          binding->handle, nullptr, 0, &binding->restore);
      const bool still_indeterminate =
          binding->handle.valid() &&
          (error.code != yukiplt::ErrorCode::kSlotModifiedExternally ||
           binding->restore.residual_page_count != 0 ||
           binding->restore.rollback_failed);
      yukiconnector::stealth::set_recovery(binding->recovery,
                                           still_indeterminate);
      LOGI("module %d PLT recovery: %s errno=%d consumed=%d", module.id,
           yukiplt::error_name(error.code), error.sys_errno,
           binding->restore.handle_consumed);
      if (!binding->handle.valid() && binding->recovery == 0) {
        g_zygisk_plt.erase(g_zygisk_plt.begin() +
                           static_cast<ptrdiff_t>(i - 1));
      }
    }
  }
  (void)yukiconnector::unwind_bridge::recover();
}

bool module_plt_can_unload(Module &module) {
  yukiconnector::stealth::Operation operation(
      yukiconnector::stealth::Access::Recover);
  if (!operation)
    return false;
  module.plt_pending.clear();
  module.plt_exclusions.clear();
  return !module_has_active_plt(module);
}

class ModuleCallbackScope {
public:
  explicit ModuleCallbackScope(Module &module)
      : module_(module),
        execution_(module.library, static_cast<bool>(external_)) {
    if (!external_ || !execution_) {
      LOGE("module %d callback barrier: errno=%d", module.id,
           external_.error());
      return;
    }
    g_cur = &module;
    g_plt_callback_tid.store(gettid(), std::memory_order_release);
  }
  ~ModuleCallbackScope() {
    if (!external_ || !execution_)
      return;
    g_plt_callback_tid.store(0, std::memory_order_release);
    g_cur = nullptr;
    recover_module_plt(module_);
  }
  ModuleCallbackScope(const ModuleCallbackScope &) = delete;
  ModuleCallbackScope &operator=(const ModuleCallbackScope &) = delete;
  ModuleCallbackScope(ModuleCallbackScope &&) = delete;
  ModuleCallbackScope &operator=(ModuleCallbackScope &&) = delete;
  explicit operator bool() const noexcept {
    return static_cast<bool>(external_) && static_cast<bool>(execution_);
  }

private:
  Module &module_;
  yukiconnector::stealth::ExternalScope external_;
  yukizygisk::linker::Execution execution_;
};

void quarantine_module(Module &module, const char *phase) {
  module.callback_failed = true;
  module.abi = nullptr;
  LOGE("module %d threw in %s; disabling callbacks and retaining library",
       module.id, phase);
}

bool api_exempt_fd(int fd) { return zygisk_exempt_fd(fd); }

int api_connect_companion(void * /*impl*/) {
  return g_cur != nullptr ? zd_connect_companion(g_cur->id) : -1;
}

void api_set_option(void * /*impl*/, Option opt) {
  if (g_cur != nullptr)
    g_cur->option |= (1u << static_cast<int>(opt));
}

int api_get_module_dir(void * /*impl*/) {
  // Fresh fd; fork sanitization closes it unless exempted.
  int fd = g_cur != nullptr ? zd_module_dir(g_cur->id) : -1;
  if (fd >= 0)
    g_module_policy_armed = true;
  return fd;
}

uint32_t api_get_flags(void * /*impl*/) {
  const uint64_t snapshot = g_process_flags.load(std::memory_order_acquire);
  return (snapshot >> 32) == static_cast<uint32_t>(getpid())
             ? static_cast<uint32_t>(snapshot)
             : 0;
}

bool RegisterModuleImpl(CoreApiTable *tbl, module_abi *abi) {
  long v = abi == nullptr ? 0 : abi->api_version;
  if (v < 1 || v > ZYGISK_API_VERSION) {
    LOGE("module api_version %ld unsupported (need 1..%d), rejecting", v,
         ZYGISK_API_VERSION);
    return false;
  }
  if (g_loading == nullptr)
    return false;
  g_loading->abi = abi;
  g_loading->version = v;
  g_cur = g_loading;
  g_plt_callback_tid.store(
      gettid(),
      std::memory_order_release); // current module for onLoad's api calls

  tbl->slot[0] = reinterpret_cast<void *>(api_hook_jni_native_methods);
  tbl->slot[3] = reinterpret_cast<void *>(api_plt_hook_commit);
  tbl->slot[4] = reinterpret_cast<void *>(api_connect_companion);
  tbl->slot[5] = reinterpret_cast<void *>(api_set_option);
  if (v >= 4) {
    tbl->slot[1] = reinterpret_cast<void *>(api_plt_hook_register); // dev/inode
    tbl->slot[2] = reinterpret_cast<void *>(api_exempt_fd);
  } else {
    tbl->slot[1] = reinterpret_cast<void *>(api_plt_hook_register_byname);
    tbl->slot[2] = reinterpret_cast<void *>(api_plt_hook_exclude);
  }
  if (v >= 2) {
    tbl->slot[6] = reinterpret_cast<void *>(api_get_module_dir);
    tbl->slot[7] = reinterpret_cast<void *>(api_get_flags);
  }
  LOGI("registered module %d (api v%ld)", g_loading_id, v);
  return true;
}

/* Constructors may not run at AT_ENTRY. */
volatile int g_ctors_done = 0;
__attribute__((constructor)) void mark_ctors_done() { g_ctors_done = 1; }

using ZdRequest = zygiskd::Request;

bool read_all(int fd, void *buf, size_t n) {
  auto *p = static_cast<uint8_t *>(buf);
  while (n > 0) {
    ssize_t r = recv(fd, p, n, 0);
    if (r < 0 && errno == ENOTSOCK)
      r = read(fd, p, n);
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

bool write_all(int fd, const void *buf, size_t n) {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (n > 0) {
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == ENOTSOCK)
      w = write(fd, p, n);
    if (w < 0 && errno == EINTR)
      continue;
    if (w <= 0)
      return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

int recv_fd(int sock) {
  char data = 0;
  char cbuf[CMSG_SPACE(sizeof(int))] = {};
  iovec io{&data, 1};
  msghdr msg{};
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);
  ssize_t r;
  do {
    r = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  } while (r < 0 && errno == EINTR);
  if (r <= 0 || (msg.msg_flags & MSG_CTRUNC) != 0)
    return -1;
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c))
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int fd = -1;
      memcpy(&fd, CMSG_DATA(c), sizeof(fd));
      return fd;
    }
  return -1;
}

bool recv_fds(int sock, int *out_fds, size_t expected) {
  for (size_t i = 0; i < expected; ++i)
    out_fds[i] = -1;
  size_t offset = 0;
  const auto fail_close = [&]() {
    for (size_t i = 0; i < expected; ++i) {
      if (out_fds[i] >= 0) {
        close(out_fds[i]);
        out_fds[i] = -1;
      }
    }
    return false;
  };
  while (offset < expected) {
    const size_t want =
        std::min<size_t>(expected - offset, zygiskd::kBatchChunkMaxFds);
    char data = 0;
    char cbuf[CMSG_SPACE(sizeof(int) * zygiskd::kBatchChunkMaxFds)]{};
    iovec io{&data, 1};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t r;
    do {
      r = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (r < 0 && errno == EINTR);
    if (r != 1)
      return fail_close();

    size_t got = 0;
    bool bad = (msg.msg_flags & MSG_CTRUNC) != 0;
    for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr;
         c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
          c->cmsg_len < CMSG_LEN(0))
        continue;
      const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const auto *payload =
          reinterpret_cast<const unsigned char *>(CMSG_DATA(c));
      for (size_t j = 0; j < count; ++j) {
        int fd = -1;
        memcpy(&fd, payload + (j * sizeof(int)), sizeof(int));
        if (fd < 0) {
          bad = true;
          continue;
        }
        if (!bad && got < want)
          out_fds[offset + got] = fd;
        else
          close(fd);
        ++got;
      }
    }
    if (bad || got != want)
      return fail_close();
    offset += want;
  }
  return true;
}

int connect_zygiskd() {
  const int fd = yukizygisk::endpoint::connect();
  if (fd < 0)
    return -1;
  timeval timeout{5, 0};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
    const int err = errno;
    close(fd);
    errno = err;
    return -1;
  }
  return fd;
}

/* One-shot fd request to zygiskd. */
int zd_request_fd(ZdRequest req, uint32_t arg) {
  int sock = connect_zygiskd();
  if (sock < 0)
    return -1;
  uint8_t packet[1 + sizeof(arg)];
  packet[0] = static_cast<uint8_t>(req);
  memcpy(packet + 1, &arg, sizeof(arg));
  if (!write_all(sock, packet, sizeof(packet))) {
    close(sock);
    return -1;
  }
  int fd = recv_fd(sock);
  close(sock);
  return fd;
}

int zd_module_dir(int id) {
  return zd_request_fd(ZdRequest::GetModuleDir, static_cast<uint32_t>(id));
}

int zd_connect_companion(int id) {
  return zd_request_fd(ZdRequest::ConnectCompanion, static_cast<uint32_t>(id));
}

bool zd_get_flags_legacy(int uid, uint32_t *flags) {
  int sock = connect_zygiskd();
  if (sock < 0)
    return false;
  auto r = static_cast<uint8_t>(ZdRequest::GetProcessFlags);
  auto u = static_cast<uint32_t>(uid);
  const bool ok = write_all(sock, &r, sizeof(r)) &&
                  write_all(sock, &u, sizeof(u)) &&
                  read_all(sock, flags, sizeof(*flags));
  close(sock);
  return ok;
}

using module_entry_fn = void (*)(api_table *, JNIEnv *);
constexpr char kSystemModuleName[] = "libzygiskmodule.so";

constexpr const char *abi_so_name() noexcept {
#if defined(__aarch64__)
  return "arm64-v8a";
#elif defined(__arm__)
  return "armeabi-v7a";
#elif defined(__x86_64__)
  return "x86_64";
#elif defined(__i386__)
  return "x86";
#elif defined(__riscv) && __riscv_xlen == 64
  return "riscv64";
#else
  return sizeof(void *) == 8 ? "arm64-v8a" : "armeabi-v7a";
#endif
}

bool verify_sealed_ro_image(int src_fd, bool *is_fixed_context) {
  if (is_fixed_context != nullptr)
    *is_fixed_context = false;
  struct stat st{};
  if (src_fd < 0 || fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size <= 0)
    return false;
  const int flags = fcntl(src_fd, F_GETFL);
  const int seals = fcntl(src_fd, F_GET_SEALS);
  if (flags < 0 || seals < 0)
    return false;
  constexpr int kRequiredSeals =
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  if ((flags & O_ACCMODE) != O_RDONLY ||
      (seals & kRequiredSeals) != kRequiredSeals) {
    errno = EPERM;
    return false;
  }
  const ssize_t length =
      TEMP_FAILURE_RETRY(fgetxattr(src_fd, "security.selinux", nullptr, 0));
  if (length < 0)
    return errno == EOPNOTSUPP || errno == ENODATA;
  constexpr ssize_t label_length = sizeof(YZ_FIXED_FILE_CONTEXT) - 1;
  if (length == label_length || length == label_length + 1) {
    char context[sizeof(YZ_FIXED_FILE_CONTEXT)]{};
    const ssize_t actual = TEMP_FAILURE_RETRY(
        fgetxattr(src_fd, "security.selinux", context, sizeof(context)));
    if (actual < 0)
      return false;
    if (actual != length) {
      errno = EAGAIN;
      return false;
    }
    if ((length == label_length || context[label_length] == '\0') &&
        memcmp(context, YZ_FIXED_FILE_CONTEXT, label_length) == 0 &&
        is_fixed_context != nullptr) {
      *is_fixed_context = true;
    }
  }
  return true;
}

/* Runtime config from zygiskd. */
yz_config g_yz_config = yukizygisk::config::defaults;

void zd_load_config() { (void)yukizygisk::config::read_runtime(&g_yz_config); }

uint32_t zd_get_runtime_generation(uint8_t kind) {
  int s = connect_zygiskd();
  if (s < 0)
    return 0;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::GetRuntimeGeneration);
  uint32_t generation = 0;
  if (!write_all(s, &req, sizeof(req)) || !write_all(s, &kind, sizeof(kind)) ||
      !read_all(s, &generation, sizeof(generation)))
    generation = 0;
  close(s);
  return generation;
}

void zd_report_zygote(uint32_t generation) {
  if (generation == 0)
    return;
  int s = connect_zygiskd();
  if (s < 0)
    return;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::ReportZygote);
  uint8_t ack = 0;
  if (write_all(s, &req, sizeof(req)) &&
      write_all(s, &generation, sizeof(generation)))
    (void)read_all(s, &ack, sizeof(ack));
  close(s);
}

bool zd_get_module_info(int id, char *module_id, size_t module_id_size) {
  if (module_id == nullptr || module_id_size == 0)
    return false;
  int s = connect_zygiskd();
  if (s < 0)
    return false;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::GetModuleInfo);
  uint32_t index = static_cast<uint32_t>(id);
  zygiskd::ModuleInfo info{};
  const bool ok = write_all(s, &req, sizeof(req)) &&
                  write_all(s, &index, sizeof(index)) &&
                  read_all(s, &info, sizeof(info));
  close(s);
  info.module_id[sizeof(info.module_id) - 1] = '\0';
  if (!ok || info.module_id[0] == '\0')
    return false;
  (void)std::snprintf(module_id, module_id_size, "%s", info.module_id);
  return true;
}

bool zd_module_suspended(uint32_t index) {
  const int socket = connect_zygiskd();
  if (socket < 0)
    return false;
  const uint8_t request = static_cast<uint8_t>(ZdRequest::GetModuleLoadState);
  uint8_t state = 0;
  uint8_t packet[sizeof(request) + sizeof(index)]{request};
  memcpy(packet + sizeof(request), &index, sizeof(index));
  const bool ok = send(socket, packet, sizeof(packet), MSG_NOSIGNAL) ==
                      static_cast<ssize_t>(sizeof(packet)) &&
                  read_all(socket, &state, sizeof(state));
  close(socket);
  return ok && state == 1;
}

void zd_report_zygote_module(const char *module_id, uint8_t state) {
  if (g_monitor_zygote_generation == 0 || module_id == nullptr ||
      module_id[0] == '\0')
    return;
  int s = connect_zygiskd();
  if (s < 0)
    return;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::ReportZygoteModule);
  zygiskd::ZygoteModuleReport report{};
  report.zygote_pid = g_monitor_zygote_pid;
  report.generation = g_monitor_zygote_generation;
  report.state = state;
  (void)std::snprintf(report.module_id, sizeof(report.module_id), "%s",
                      module_id);
  uint8_t ack = 0;
  if (write_all(s, &req, sizeof(req)) && write_all(s, &report, sizeof(report)))
    (void)read_all(s, &ack, sizeof(ack));
  close(s);
}

void zd_restore_load_policy() {
  int s = connect_zygiskd();
  if (s < 0)
    return;
  uint8_t req = static_cast<uint8_t>(ZdRequest::RestoreLoadPolicy);
  uint8_t ack = 0;
  if (write_all(s, &req, 1) && read_all(s, &ack, sizeof(ack))) {
    LOGI("zygote load policy restore: ok=%u", ack ? 1U : 0U);
    if (ack != 0)
      g_module_policy_armed = false;
  } else {
    LOGE("zygote load policy restore request failed");
  }
  close(s);
}

void zd_restore_module_load_policy() {
  if (!g_module_policy_armed)
    return;
  zd_restore_load_policy();
}

bool arm_module_load_policy(int id) {
  if (g_module_policy_armed)
    return true;
  int dir_fd = zd_module_dir(id);
  if (dir_fd < 0) {
    LOGE("module %d load policy unavailable", id);
    return false;
  }
  close(dir_fd);
  g_module_policy_armed = true;
  return true;
}

using yukizygisk::AcquiredModuleBatch;

bool zd_acquire_module_batch(bool premap_only, bool include_mask_only,
                             uint64_t requested_mask, AcquiredModuleBatch *out,
                             bool *out_legacy_fallback = nullptr,
                             bool *out_policy_armed = nullptr) {
  if (out_legacy_fallback != nullptr)
    *out_legacy_fallback = false;
  if (out_policy_armed != nullptr)
    *out_policy_armed = false;
  if (out == nullptr)
    return false;
  zygiskd::ModuleBatchHeader header{};

  const int sock = connect_zygiskd();
  if (sock < 0)
    return false;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::AcquireModuleBatch);
  zygiskd::AcquireModuleBatchRequest req{};
  req.requested_mask = requested_mask;
  req.premap_only = premap_only ? 1 : 0;
  req.include_mask_only = include_mask_only ? 1 : 0;
  if (!write_all(sock, &op, sizeof(op)) ||
      !write_all(sock, &req, sizeof(req)) ||
      !read_all(sock, &header, sizeof(header))) {
    close(sock);
    if (out_legacy_fallback != nullptr)
      *out_legacy_fallback = true;
    return false;
  }
  if (header.policy_armed && out_policy_armed != nullptr)
    *out_policy_armed = true;
  const int error = out->assign(
      header,
      [sock](zygiskd::ModuleBatchEntry *entries, size_t count) noexcept {
        return read_all(sock, entries, count * sizeof(*entries));
      },
      [sock](int *fds, size_t count) noexcept {
        return recv_fds(sock, fds, count);
      });
  close(sock);
  if (error)
    errno = error;
  return error == 0;
}

uint8_t zd_finish_module_batch(
    const yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome> &outcomes,
    bool restore_policy, bool *out_connected = nullptr) {
  if (out_connected != nullptr)
    *out_connected = false;
  const bool need_report =
      g_monitor_zygote_generation != 0 && !outcomes.empty();
  if (!need_report && !restore_policy)
    return zygiskd::kFinishBatchAckHandled |
           zygiskd::kFinishBatchAckPolicyRestored |
           zygiskd::kFinishBatchAckReportsAccepted;
  const int sock = connect_zygiskd();
  if (sock < 0)
    return 0;
  if (out_connected != nullptr)
    *out_connected = true;
  const uint8_t op = static_cast<uint8_t>(ZdRequest::FinishModuleBatch);
  zygiskd::FinishModuleBatchRequest req{};
  req.zygote_pid = need_report ? g_monitor_zygote_pid : 0;
  req.generation = need_report ? g_monitor_zygote_generation : 0;
  req.report_count = need_report ? static_cast<uint32_t>(outcomes.size()) : 0;
  req.restore_policy = restore_policy ? 1 : 0;
  uint8_t ack = 0;
  bool ok =
      write_all(sock, &op, sizeof(op)) && write_all(sock, &req, sizeof(req));
  if (ok && req.report_count > 0)
    ok = write_all(sock, outcomes.data(),
                   outcomes.size() * sizeof(zygiskd::ZygoteModuleOutcome));
  if (ok)
    ok = read_all(sock, &ack, sizeof(ack));
  close(sock);
  return ok ? ack : 0;
}

struct ChildDecisionSnapshot {
  pid_t pid = 0;
  int uid = -1;
  bool valid = false;
  uint32_t process_flags = 0;
  uint64_t catalog_cookie = 0;
  uint32_t total_modules = 0;
  uint64_t suspended_mask_low64 = 0;
};

ChildDecisionSnapshot g_child_decision;
yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome>
    g_pending_module_outcomes;

bool zd_get_flags(int uid, uint32_t *out_flags);

bool try_prctl_query_uid_flags(const yz_child_snapshot &snap, int uid,
                               uint32_t *out_flags) {
  if (out_flags == nullptr || snap.prctl_option == 0 ||
      snap.prctl_cookie == 0 || uid < 0)
    return false;
  const long ret = prctl(
      static_cast<int>(snap.prctl_option),
      static_cast<unsigned long>(static_cast<uint32_t>(snap.prctl_cookie)),
      static_cast<unsigned long>(
          static_cast<uint32_t>(snap.prctl_cookie >> 32)),
      static_cast<unsigned long>((YZ_PRCTL_SUBOP_QUERY_UID_FLAGS << 16) |
                                 yukizygisk::endpoint::kAbi),
      static_cast<unsigned long>(static_cast<uint32_t>(uid)));
  if (ret >= 0 && (static_cast<uint32_t>(ret) & YZ_PRCTL_UID_FLAGS_TAG) != 0) {
    *out_flags = static_cast<uint32_t>(ret) & 0x3U;
    return true;
  }
  return false;
}

bool zd_get_flags(int uid, uint32_t *out_flags) {
  static_assert(sizeof(yz_config) ==
                sizeof(zygiskd::QueryChildDecisionResponse::config_bytes));
  yz_child_snapshot snap{};
  if (yukizygisk::endpoint::read_snapshot(snap) &&
      (snap.flags & YZ_SNAP_F_VALID) != 0) {
    yz_log_set_child_mode(true, (snap.flags & YZ_SNAP_F_DEBUG_CHILD_LOG) != 0);
    uint32_t flags = 0;
    bool resolved = false;
    if (uid == 0) {
      resolved = out_flags == nullptr;
    } else if (uid > 0) {
      resolved = yukizygisk::endpoint::lookup_uid_flags(
          snap, static_cast<uint32_t>(uid), &flags);
      if (resolved && snap.manager_appid != YZ_SNAPSHOT_MANAGER_NONE) {
        const uint32_t appid = static_cast<uint32_t>(uid) % 100000U;
        if (appid >= 10000U && appid <= 19999U && appid == snap.manager_appid)
          flags = (flags | YZ_UID_POLICY_F_GRANTED_ROOT) &
                  ~YZ_UID_POLICY_F_SHOULD_UMOUNT;
      }
      if (!resolved)
        resolved = try_prctl_query_uid_flags(snap, uid, &flags);
    }
    if (resolved) {
      memcpy(&g_yz_config, &snap.yz_config_raw, sizeof(g_yz_config));
      g_child_decision.pid = getpid();
      g_child_decision.uid = uid;
      g_child_decision.valid = true;
      g_child_decision.process_flags = flags;
      g_child_decision.catalog_cookie = snap.catalog_cookie;
      g_child_decision.total_modules = snap.total_modules;
      g_child_decision.suspended_mask_low64 = snap.suspended_mask_low64;
      if (out_flags != nullptr)
        *out_flags = flags;
      return true;
    }
  }
  const int sock = connect_zygiskd();
  if (sock < 0) {
    g_child_decision = {};
    g_child_decision.pid = getpid();
    g_child_decision.uid = uid;
    if (out_flags != nullptr)
      *out_flags = 0;
    return false;
  }
  const uint8_t op = static_cast<uint8_t>(ZdRequest::QueryChildDecision);
  zygiskd::QueryChildDecisionRequest req{static_cast<uint32_t>(uid)};
  zygiskd::QueryChildDecisionResponse resp{};
  const bool decision_ok = write_all(sock, &op, sizeof(op)) &&
                           write_all(sock, &req, sizeof(req)) &&
                           read_all(sock, &resp, sizeof(resp));
  close(sock);
  if (decision_ok) {
    memcpy(&g_yz_config, resp.config_bytes, sizeof(g_yz_config));
    g_child_decision.pid = getpid();
    g_child_decision.uid = uid;
    g_child_decision.valid = true;
    g_child_decision.process_flags = resp.process_flags;
    g_child_decision.catalog_cookie = resp.catalog_cookie;
    g_child_decision.total_modules = resp.total_modules;
    g_child_decision.suspended_mask_low64 = resp.suspended_mask_low64;
    if (out_flags != nullptr)
      *out_flags = resp.process_flags;
    return true;
  }
  zd_load_config();
  uint32_t flags = 0;
  const bool ok = zd_get_flags_legacy(uid, &flags);
  g_child_decision = {};
  g_child_decision.pid = getpid();
  g_child_decision.uid = uid;
  g_child_decision.valid = false;
  g_child_decision.process_flags = ok ? flags : 0;
  if (out_flags != nullptr)
    *out_flags = ok ? flags : 0;
  return ok;
}

enum class PremapSlotKind : uint8_t {
  Premapped,
  DeferredToChild,
  FailedAtBoot,
};

struct PremapSlot {
  uint32_t id = 0;
  PremapSlotKind kind = PremapSlotKind::DeferredToChild;
  bool has_private_deps = false;
  char module_id[zygiskd::kNativeModuleNameMax]{};
  yukizygisk::linker::Library library;
};

bool g_premap_initialized = false;
uint64_t g_premap_catalog_cookie = 0;
bool g_premap_file_backed = false;
yukizygisk::CheckedVector<PremapSlot> g_premap_slots;

void flush_module_load_session() {
  yukizygisk::CheckedVector<zygiskd::ZygoteModuleOutcome> outcomes;
  outcomes.swap(g_pending_module_outcomes);
  const bool restore = g_module_policy_armed;
  if (outcomes.empty() && !restore)
    return;
  if (!restore && g_monitor_zygote_generation != 0 &&
      g_premap_catalog_cookie != 0) {
    yz_child_snapshot snap{};
    if (yukizygisk::endpoint::read_snapshot(snap) &&
        (snap.flags & YZ_SNAP_F_VALID) != 0 &&
        snap.catalog_cookie == g_premap_catalog_cookie) {
      uint64_t reported_mask = 0;
      bool matched_gen = false;
      for (size_t i = 0; i < YZ_ZYGOTE_VARIANT_MAX; ++i) {
        if (snap.reported_zygote_generations[i] ==
            g_monitor_zygote_generation) {
          reported_mask = snap.reported_success_masks_low64[i];
          matched_gen = true;
          break;
        }
      }
      if (matched_gen) {
        const bool all_reported = std::all_of(
            outcomes.begin(), outcomes.end(),
            [reported_mask](const zygiskd::ZygoteModuleOutcome &item) {
              return item.state == YZ_RUNTIME_STATE_INJECTED && item.id < 64 &&
                     ((reported_mask >> item.id) & 1ULL) != 0;
            });
        if (all_reported)
          return;
      }
    }
  }
  bool connected = false;
  const uint8_t ack = zd_finish_module_batch(outcomes, restore, &connected);
  if ((ack & zygiskd::kFinishBatchAckHandled) != 0) {
    if ((ack & zygiskd::kFinishBatchAckPolicyRestored) != 0)
      g_module_policy_armed = false;
    else if (restore)
      zd_restore_module_load_policy();
    return;
  }
  if (!connected)
    return;
  for (const auto &item : outcomes)
    zd_report_zygote_module(item.module_id, item.state);
  if (restore)
    zd_restore_module_load_policy();
}

int open_lazy_zygisk_subdir(int module_id) {
  const int dir_fd = zd_module_dir(module_id);
  if (dir_fd < 0)
    return -1;
  g_module_policy_armed = true;
  const int sub_fd =
      openat(dir_fd, "zygisk", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  close(dir_fd);
  return sub_fd;
}

void format_module_origin(char *origin, size_t size, const char *module_id,
                          uint32_t index) {
  if (module_id != nullptr && module_id[0] != '\0')
    (void)snprintf(origin, size, "/data/adb/modules/%s/zygisk/%s.so", module_id,
                   abi_so_name());
  else
    (void)snprintf(origin, size, "libzygiskmodule-%u.so", index);
}

void premap_zygote_modules() {
  static_assert(sizeof(yz_config) ==
                sizeof(zygiskd::ModuleBatchHeader::config_bytes));
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("zygote premap barrier: errno=%d", external.error());
    return;
  }
  zygisk_discard_preloaded_modules();

  AcquiredModuleBatch batch;
  if (!zd_acquire_module_batch(/*premap_only=*/true,
                               /*include_mask_only=*/false, 0, &batch))
    return;
  memcpy(&g_yz_config, batch.header.config_bytes, sizeof(g_yz_config));
  if (g_yz_config.yukilinker == 0 || batch.header.catalog_cookie == 0 ||
      batch.items.empty())
    return;

  const bool file_backed = !yukizygisk::config::anonymous(g_yz_config);
  if (!g_premap_slots.try_reserve_extra(batch.items.size())) {
    LOGE("zygote premap slot allocation failed");
    return;
  }

  size_t premapped_count = 0;
  size_t deferred_count = 0;
  size_t failed_count = 0;
  for (auto &item : batch.items) {
    PremapSlot &slot = g_premap_slots.emplace_reserved();
    slot.id = item.entry.id;
    slot.has_private_deps =
        (item.entry.flags & zygiskd::kModuleBatchHasDepDirFd) != 0;
    memcpy(slot.module_id, item.entry.module_id, sizeof(slot.module_id));
    slot.module_id[sizeof(slot.module_id) - 1] = '\0';

    if (item.entry.flags &
        (zygiskd::kModuleBatchSuspended | zygiskd::kModuleBatchDeferred)) {
      slot.kind = PremapSlotKind::DeferredToChild;
      ++deferred_count;
      item.close_fds();
      continue;
    }
    if ((item.entry.flags & zygiskd::kModuleBatchLoadFailed) ||
        item.image_fd < 0) {
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      item.close_fds();
      continue;
    }

    bool verified_fixed = false;
    if (!verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      item.close_fds();
      continue;
    }

    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), slot.module_id, slot.id);
    const auto outcome = slot.library.premap(
        item.image_fd, origin, item.dep_dir_fd, file_backed, verified_fixed,
        static_cast<int>(slot.id),
        slot.has_private_deps ? open_lazy_zygisk_subdir : nullptr);
    item.close_fds();

    switch (outcome) {
    case yukizygisk::linker::PremapOutcome::Premapped:
      slot.kind = PremapSlotKind::Premapped;
      ++premapped_count;
      break;
    case yukizygisk::linker::PremapOutcome::DeferredToChild:
      slot.kind = PremapSlotKind::DeferredToChild;
      ++deferred_count;
      break;
    case yukizygisk::linker::PremapOutcome::Failed:
      slot.kind = PremapSlotKind::FailedAtBoot;
      ++failed_count;
      break;
    }
  }

  g_premap_catalog_cookie = batch.header.catalog_cookie;
  g_premap_file_backed = file_backed;
  g_premap_initialized = g_premap_catalog_cookie != 0;
  LOGI("zygote premap: total=%zu premapped=%zu deferred=%zu failed=%zu "
       "cookie=%llx",
       g_premap_slots.size(), premapped_count, deferred_count, failed_count,
       static_cast<unsigned long long>(g_premap_catalog_cookie));
}

void record_module_outcome(uint32_t id, const char *module_id, uint8_t state) {
  if (g_monitor_zygote_generation == 0 || module_id == nullptr ||
      module_id[0] == '\0')
    return;
  zygiskd::ZygoteModuleOutcome item{};
  item.id = id;
  item.state = state;
  (void)snprintf(item.module_id, sizeof(item.module_id), "%s", module_id);
  if (!g_pending_module_outcomes.try_push_back(item))
    zd_report_zygote_module(module_id, state);
}

bool register_loaded_module(Module &m, uint32_t index, const char *module_id,
                            JNIEnv *env) {
  module_entry_fn entry = nullptr;
  if (yukiconnector::stealth::dispatch_allowed())
    entry = reinterpret_cast<module_entry_fn>(
        m.library.symbol("zygisk_module_entry"));
  if (entry == nullptr) {
    LOGE("module %u entry lookup failed", index);
    m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
    if (m.library.close())
      g_modules.pop_back();
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  if (!m.library.is_private() && yukizygisk::config::anonymous(g_yz_config))
    (void)yukilinker::bionic::spoof_loaded_object_maps(
        reinterpret_cast<uintptr_t>(entry), true);
  if (!m.library.is_private() &&
      !yukiconnector::unwind_bridge::attach(
          reinterpret_cast<const void *>(entry), &m.system_unwind)) {
    LOGE("module %u system unwind bridge attach failed", index);
    if (yukiconnector::stealth::recovery_pending())
      (void)yukiconnector::unwind_bridge::recover();
  }
  m.api.impl = nullptr;
  m.api.registerModule = RegisterModuleImpl;
  g_loading = &m;
  g_loading_id = static_cast<int>(index);
  {
    ModuleCallbackScope callback(m);
    if (callback && !yukizygisk::module_exceptions::entry(
                        entry, reinterpret_cast<api_table *>(&m.api), env))
      quarantine_module(m, "zygisk_module_entry");
  }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  g_loading = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed()) {
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return false;
  }
  if (m.callback_failed) {
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  if (m.version == 0) {
    m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
    if (yukiconnector::unwind_bridge::detach(m.system_unwind) &&
        m.library.close())
      g_modules.pop_back();
    record_module_outcome(index, module_id, YZ_RUNTIME_STATE_FAILED);
    return true;
  }
  record_module_outcome(index, module_id, YZ_RUNTIME_STATE_INJECTED);
  return true;
}

void load_modules_legacy(JNIEnv *env) {
  zd_load_config();
  int sock = connect_zygiskd();
  if (sock < 0) {
    LOGE("cannot connect zygiskd");
    return;
  }
  auto req = static_cast<uint8_t>(ZdRequest::GetModuleCount);
  uint32_t count = 0;
  if (!write_all(sock, &req, 1) || !read_all(sock, &count, sizeof(count))) {
    close(sock);
    return;
  }
  close(sock);
  count = std::min(count, AcquiredModuleBatch::kMaxModules);
  if (!g_modules.try_reserve_extra(count)) {
    return;
  }
  if (count > 0)
    (void)arm_module_load_policy(0);

  for (uint32_t i = 0; i < count; ++i) {
    if (!yukiconnector::stealth::dispatch_allowed())
      break;
    if (zd_module_suspended(i))
      continue;
    char module_id[YZ_NATIVE_MODULE_ID_MAX]{};
    (void)zd_get_module_info(static_cast<int>(i), module_id, sizeof(module_id));
    int s = connect_zygiskd();
    if (s < 0) {
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    req = static_cast<uint8_t>(ZdRequest::GetModuleFd);
    if (!write_all(s, &req, 1) || !write_all(s, &i, sizeof(i))) {
      close(s);
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    int lib_fd = recv_fd(s);
    close(s);
    bool verified_fixed = false;
    if (lib_fd < 0 || !verify_sealed_ro_image(lib_fd, &verified_fixed)) {
      if (lib_fd >= 0)
        close(lib_fd);
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!verified_fixed)
      g_module_policy_armed = true;
    Module &m = g_modules.emplace_reserved();
    m.id = static_cast<int>(i);
    int directory = zd_module_dir(m.id);
    int libraries = directory >= 0 ? openat(directory, "zygisk",
                                            O_RDONLY | O_DIRECTORY | O_CLOEXEC)
                                   : -1;
    if (directory >= 0)
      close(directory);
    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), module_id, i);
    const bool loaded = m.library.open(
        lib_fd, origin, libraries, g_yz_config.yukilinker != 0,
        !yukizygisk::config::anonymous(g_yz_config), true, !verified_fixed);
    close(lib_fd);
    if (libraries >= 0)
      close(libraries);
    if (!loaded) {
      m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
      if (m.library.close())
        g_modules.pop_back();
      record_module_outcome(i, module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!register_loaded_module(m, i, module_id, env))
      return;
  }
}

/* libzygisk mapping range from yukilinker. */
uintptr_t g_self_base = 0;
size_t g_self_size = 0;

void load_modules_impl(JNIEnv *env) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("module load barrier: errno=%d", external.error());
    return;
  }
  if (!g_modules.empty())
    return;

  if (g_child_decision.pid != getpid())
    (void)zd_get_flags(static_cast<int>(getuid()), nullptr);

  if (g_premap_initialized) {
    const bool file_backed_now = !yukizygisk::config::anonymous(g_yz_config);
    const bool premap_valid =
        g_yz_config.yukilinker != 0 &&
        file_backed_now == g_premap_file_backed && g_child_decision.valid &&
        g_premap_catalog_cookie != 0 &&
        g_child_decision.catalog_cookie == g_premap_catalog_cookie &&
        g_child_decision.total_modules == g_premap_slots.size();
    if (!premap_valid) {
      LOGI("premap invalidated (yukilinker=%u file_backed=%d/%d valid=%d "
           "cookie=%llx/%llx); falling back to full batch load",
           g_yz_config.yukilinker, file_backed_now ? 1 : 0,
           g_premap_file_backed ? 1 : 0, g_child_decision.valid ? 1 : 0,
           static_cast<unsigned long long>(g_child_decision.catalog_cookie),
           static_cast<unsigned long long>(g_premap_catalog_cookie));
      zygisk_discard_preloaded_modules();
    } else {
      const size_t count = g_premap_slots.size();
      uint64_t deferred_mask = 0;
      bool need_deferred_fetch = false;
      bool need_full_deferred_batch = false;
      if (count > AcquiredModuleBatch::kMaxModules)
        return;
      std::bitset<AcquiredModuleBatch::kMaxModules> active_slot;

      for (size_t i = 0; i < count; ++i) {
        auto &slot = g_premap_slots[i];
        const bool suspended_now =
            i < 64 ? ((g_child_decision.suspended_mask_low64 >> i) & 1ULL) != 0
                   : zd_module_suspended(static_cast<uint32_t>(i));
        if (suspended_now) {
          if (slot.library.retained() && !slot.library.close())
            LOGE("failed to discard suspended premapped module %u", slot.id);
          continue;
        }
        active_slot[i] = true;
        if (slot.kind == PremapSlotKind::DeferredToChild) {
          need_deferred_fetch = true;
          if (i < 64)
            deferred_mask |= (uint64_t{1} << i);
          else
            need_full_deferred_batch = true;
        }
      }

      AcquiredModuleBatch deferred_batch;
      bool deferred_batch_ok = false;
      bool deferred_policy_armed = false;
      bool fallback_to_full_batch = false;
      if (need_deferred_fetch) {
        deferred_batch_ok = zd_acquire_module_batch(
            /*premap_only=*/false,
            /*include_mask_only=*/!need_full_deferred_batch, deferred_mask,
            &deferred_batch, nullptr, &deferred_policy_armed);
        if (deferred_policy_armed)
          g_module_policy_armed = true;
        if (deferred_batch_ok &&
            (deferred_batch.header.catalog_cookie != g_premap_catalog_cookie ||
             deferred_batch.header.total_modules != count)) {
          LOGI("premap catalog cookie drifted before deferred fetch "
               "(%llx -> %llx); falling back to full batch load",
               static_cast<unsigned long long>(g_premap_catalog_cookie),
               static_cast<unsigned long long>(
                   deferred_batch.header.catalog_cookie));
          zygisk_discard_preloaded_modules();
          fallback_to_full_batch = true;
        }
      }

      if (!fallback_to_full_batch) {
        if (!g_modules.try_reserve_extra(count)) {
          LOGE("module ownership allocation failed: count=%zu", count);
          zygisk_discard_preloaded_modules();
          return;
        }

        for (size_t i = 0; i < count; ++i) {
          if (!yukiconnector::stealth::dispatch_allowed())
            break;
          if (!active_slot[i])
            continue;
          auto &slot = g_premap_slots[i];
          const uint32_t idx = static_cast<uint32_t>(i);
          if (slot.kind == PremapSlotKind::FailedAtBoot) {
            record_module_outcome(idx, slot.module_id, YZ_RUNTIME_STATE_FAILED);
            continue;
          }

          Module &m = g_modules.emplace_reserved();
          m.id = static_cast<int>(idx);
          bool loaded = false;
          if (slot.kind == PremapSlotKind::Premapped) {
            m.library = std::move(slot.library);
            loaded = m.library.activate();
          } else if (slot.kind == PremapSlotKind::DeferredToChild &&
                     deferred_batch_ok && i < deferred_batch.items.size()) {
            auto &item = deferred_batch.items[i];
            bool verified_fixed = false;
            if ((item.entry.flags & zygiskd::kModuleBatchHasImageFd) &&
                !(item.entry.flags & zygiskd::kModuleBatchLoadFailed) &&
                verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
              char origin[PATH_MAX]{};
              format_module_origin(origin, sizeof(origin), slot.module_id, idx);
              loaded = m.library.open(item.image_fd, origin, item.dep_dir_fd,
                                      g_yz_config.yukilinker != 0,
                                      file_backed_now, true, !verified_fixed);
            }
            item.close_fds();
          }

          if (!loaded) {
            LOGE("module %u (%s) load or activation failed", idx,
                 slot.module_id);
            m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
            if (m.library.close())
              g_modules.pop_back();
            record_module_outcome(idx, slot.module_id, YZ_RUNTIME_STATE_FAILED);
            continue;
          }
          if (!register_loaded_module(m, idx, slot.module_id, env)) {
            zygisk_discard_preloaded_modules();
            return;
          }
        }

        zygisk_discard_preloaded_modules();
        g_loading = nullptr;
        g_plt_callback_tid.store(0, std::memory_order_release);
        g_cur = nullptr;
        LOGI("loaded %zu module(s) via zygote premap path", g_modules.size());
        return;
      }
    }
  }

  AcquiredModuleBatch batch;
  bool legacy_fallback = false;
  bool batch_policy_armed = false;
  if (!zd_acquire_module_batch(/*premap_only=*/false,
                               /*include_mask_only=*/false, 0, &batch,
                               &legacy_fallback, &batch_policy_armed)) {
    if (batch_policy_armed)
      g_module_policy_armed = true;
    if (legacy_fallback)
      load_modules_legacy(env);
    g_loading = nullptr;
    g_plt_callback_tid.store(0, std::memory_order_release);
    g_cur = nullptr;
    if (legacy_fallback)
      LOGI("loaded %zu module(s) via legacy path", g_modules.size());
    return;
  }

  memcpy(&g_yz_config, batch.header.config_bytes, sizeof(g_yz_config));
  if (batch_policy_armed || batch.header.policy_armed)
    g_module_policy_armed = true;

  const size_t count = batch.items.size();
  LOGI("zygiskd batch reports %zu module(s)", count);
  if (!g_modules.try_reserve_extra(count)) {
    LOGE("module ownership allocation failed: count=%zu", count);
    return;
  }

  const bool file_backed = !yukizygisk::config::anonymous(g_yz_config);
  for (size_t i = 0; i < count; ++i) {
    if (!yukiconnector::stealth::dispatch_allowed())
      break;
    auto &item = batch.items[i];
    const uint32_t idx = item.entry.id;
    if (item.entry.flags & zygiskd::kModuleBatchSuspended) {
      LOGI("module %u injection suspended for this boot", idx);
      item.close_fds();
      continue;
    }
    bool verified_fixed = false;
    if ((item.entry.flags & zygiskd::kModuleBatchLoadFailed) ||
        !(item.entry.flags & zygiskd::kModuleBatchHasImageFd) ||
        !verify_sealed_ro_image(item.image_fd, &verified_fixed)) {
      LOGE("no valid image fd for module %u", idx);
      item.close_fds();
      record_module_outcome(idx, item.entry.module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }

    Module &m = g_modules.emplace_reserved();
    m.id = static_cast<int>(idx);
    char origin[PATH_MAX]{};
    format_module_origin(origin, sizeof(origin), item.entry.module_id, idx);
    const bool loaded = m.library.open(item.image_fd, origin, item.dep_dir_fd,
                                       g_yz_config.yukilinker != 0, file_backed,
                                       true, !verified_fixed);
    item.close_fds();
    if (!loaded) {
      LOGE("module %u load failed", idx);
      m.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
      if (m.library.close())
        g_modules.pop_back();
      record_module_outcome(idx, item.entry.module_id, YZ_RUNTIME_STATE_FAILED);
      continue;
    }
    if (!register_loaded_module(m, idx, item.entry.module_id, env))
      return;
  }

  g_loading = nullptr;
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  LOGI("loaded %zu module(s)", g_modules.size());
}

/* zygisk API v1/v2 AppSpecializeArgs layout. */
struct AppSpecializeArgs_v1 {
  jint &uid;
  jint &gid;
  jintArray &gids;
  jint &runtime_flags;
  jint &mount_external;
  jstring &se_info;
  jstring &nice_name;
  jstring &instruction_set;
  jstring &app_data_dir;
  jboolean *const is_child_zygote;
  jboolean *const is_top_app;
  jobjectArray *const pkg_data_info_list;
  jobjectArray *const whitelisted_data_info_list;
  jboolean *const mount_data_dirs;
  jboolean *const mount_storage_dirs;

  explicit AppSpecializeArgs_v1(zygisk::AppSpecializeArgs *a)
      : uid(a->uid), gid(a->gid), gids(a->gids),
        runtime_flags(a->runtime_flags), mount_external(a->mount_external),
        se_info(a->se_info), nice_name(a->nice_name),
        instruction_set(a->instruction_set), app_data_dir(a->app_data_dir),
        is_child_zygote(a->is_child_zygote), is_top_app(a->is_top_app),
        pkg_data_info_list(a->pkg_data_info_list),
        whitelisted_data_info_list(a->whitelisted_data_info_list),
        mount_data_dirs(a->mount_data_dirs),
        mount_storage_dirs(a->mount_storage_dirs) {}
};

// Module ABI layout bridge.
void *app_args_for(const Module &m, zygisk::AppSpecializeArgs *v5,
                   AppSpecializeArgs_v1 *v1) {
  return m.version <= 2 ? static_cast<void *>(v1) : static_cast<void *>(v5);
}

// Resident modules retain their linker registration for TLS and live callbacks.
void unload_requested_modules(JNIEnv *env) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("module unload barrier: errno=%d", external.error());
    return;
  }
  size_t unloaded = 0;
  bool unloaded_system_module = false;
  for (size_t remaining = g_modules.size(); remaining != 0; --remaining) {
    if (!yukiconnector::stealth::dispatch_allowed())
      return;
    auto &m = g_modules[remaining - 1];
    // A failed callback may already have published hooks or module pointers.
    if (m.callback_failed || !m.library.retained() ||
        !(m.option & (1u << zygisk::DLCLOSE_MODULE_LIBRARY)))
      continue;
    if (!module_plt_can_unload(m) || !zygisk_restore_module_hooks(env, m.id)) {
      LOGE("module %d unload blocked by active hooks", m.id);
      continue;
    }
    if (!yukiconnector::unwind_bridge::detach(m.system_unwind)) {
      LOGE("module %d unload blocked by active system unwind hooks", m.id);
      continue;
    }
    const bool was_private = m.library.is_private();
    m.abi = nullptr;
    if (!m.library.close()) {
      LOGI("module %d retirement deferred", m.id);
      continue;
    }
    if (!was_private)
      unloaded_system_module = true;
    ++unloaded;
    LOGI("module %d DLCLOSE'd after post-specialize", m.id);
  }
  if (unloaded_system_module && yukiconnector::stealth::dispatch_allowed()) {
    yukiconnector::stealth::Operation recover_op(
        yukiconnector::stealth::Access::Recover);
    if (recover_op)
      prune_unloaded_system_plt_bindings();
  }
  if (unloaded && yukiconnector::stealth::dispatch_allowed()) {
    const auto result = yukilinker::bionic::compact_exit_handlers();
    const char *status = "registration-failed";
    if (result.status == YUKILINKER_C_BIONIC_EXIT_COMPLETE)
      status = "completed";
    else if (result.status == YUKILINKER_C_BIONIC_EXIT_UNAVAILABLE)
      status = "skipped";
    LOGI("exit cleanup: modules=%zu registered=%zu/%zu status=%s errno=%d "
         "duration_us=%llu",
         unloaded, result.registered, result.requested, status, result.error,
         static_cast<unsigned long long>(result.elapsed_us));
  }
}

struct PreSpecializeCleanup {
  PreSpecializeCleanup() = default;
  PreSpecializeCleanup(const PreSpecializeCleanup &) = delete;
  PreSpecializeCleanup &operator=(const PreSpecializeCleanup &) = delete;
  PreSpecializeCleanup(PreSpecializeCleanup &&) = delete;
  PreSpecializeCleanup &operator=(PreSpecializeCleanup &&) = delete;
  ~PreSpecializeCleanup() {
    yukizygisk::linker::close_dependency_directories();
    flush_module_load_session();
  }
};

void run_app_pre_impl(zygisk::AppSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  const PreSpecializeCleanup cleanup;
  if (!external) {
    LOGE("app pre-specialize barrier: errno=%d", external.error());
    return;
  }
  if ((g_process_flags.load(std::memory_order_acquire) >> 32) !=
      static_cast<uint32_t>(getpid()))
    zygisk_snapshot_process_flags(args->uid);
  AppSpecializeArgs_v1 v1args(args);
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->preAppSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::pre_app(
              m.abi->preAppSpecialize, m.abi->impl,
              reinterpret_cast<zygisk::AppSpecializeArgs *>(
                  app_args_for(m, args, &v1args))))
        quarantine_module(m, "preAppSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
}

void run_app_post_impl(JNIEnv *env, const zygisk::AppSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("app post-specialize barrier: errno=%d", external.error());
    return;
  }
  auto *mut = const_cast<zygisk::AppSpecializeArgs *>(args);
  AppSpecializeArgs_v1 v1args(mut);
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->postAppSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::post_app(
              m.abi->postAppSpecialize, m.abi->impl,
              reinterpret_cast<const zygisk::AppSpecializeArgs *>(
                  app_args_for(m, mut, &v1args))))
        quarantine_module(m, "postAppSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  unload_requested_modules(env);
  if (yukiconnector::stealth::dispatch_allowed())
    yz_drop_runtime_header_pages();
}

void run_server_pre_impl(zygisk::ServerSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  const PreSpecializeCleanup cleanup;
  if (!external) {
    LOGE("server pre-specialize barrier: errno=%d", external.error());
    return;
  }
  if ((g_process_flags.load(std::memory_order_acquire) >> 32) !=
      static_cast<uint32_t>(getpid()))
    zygisk_snapshot_process_flags(args->uid);
  LOGI("run_server_pre: uid=%d, %zu module(s)", args->uid, g_modules.size());
  for (auto &m : g_modules) {
    LOGI("  module %d: preServer=%p postServer=%p", m.id,
         m.abi ? reinterpret_cast<void *>(m.abi->preServerSpecialize) : nullptr,
         m.abi ? reinterpret_cast<void *>(m.abi->postServerSpecialize)
               : nullptr);
    if (m.abi != nullptr && m.abi->preServerSpecialize != nullptr) {
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::pre_server(m.abi->preServerSpecialize,
                                                     m.abi->impl, args))
        quarantine_module(m, "preServerSpecialize");
    }
  }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
}

void run_server_post_impl(JNIEnv *env,
                          const zygisk::ServerSpecializeArgs *args) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("server post-specialize barrier: errno=%d", external.error());
    return;
  }
  LOGI("run_server_post: %zu module(s)", g_modules.size());
  for (auto &m : g_modules)
    if (m.abi != nullptr && m.abi->postServerSpecialize != nullptr) {
      LOGI("  module %d postServerSpecialize", m.id);
      ModuleCallbackScope callback(m);
      if (!callback)
        break;
      if (!yukizygisk::module_exceptions::post_server(
              m.abi->postServerSpecialize, m.abi->impl, args))
        quarantine_module(m, "postServerSpecialize");
    }
  g_plt_callback_tid.store(0, std::memory_order_release);
  g_cur = nullptr;
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  unload_requested_modules(env);
}

} // namespace

/* Patch our own text through zygiskd/kernel. */
extern "C" bool yz_patch_text(uintptr_t addr, const void *bytes,
                              unsigned int len) {
  if (bytes == nullptr || len == 0 || len > 64)
    return false;
  int s = connect_zygiskd();
  if (s < 0)
    return false;
  uint8_t req = static_cast<uint8_t>(ZdRequest::PatchText);
  uint64_t a64 = addr;
  uint32_t l32 = len;
  uint8_t ack = 0;
  uint8_t frame[1 + sizeof(a64) + sizeof(l32) + 64];
  frame[0] = req;
  memcpy(frame + 1, &a64, sizeof(a64));
  memcpy(frame + 1 + sizeof(a64), &l32, sizeof(l32));
  memcpy(frame + 1 + sizeof(a64) + sizeof(l32), bytes, len);
  bool ok = write_all(s, frame, 1 + sizeof(a64) + sizeof(l32) + len);
  if (ok)
    ok = read_all(s, &ack, 1) && ack != 0;
  close(s);
  return ok;
}

extern "C" uint8_t yz_patch_text_checked(uintptr_t addr, const void *expected,
                                         const void *replacement,
                                         unsigned int len) {
  if (expected == nullptr || replacement == nullptr || len == 0 || len > 64)
    return 0;
  int s = connect_zygiskd();
  if (s < 0) {
    return 0;
  }
  const uint8_t req = static_cast<uint8_t>(ZdRequest::PatchTextV2);
  const uint64_t a64 = addr;
  const uint32_t l32 = len;
  uint8_t result = 2;
  const bool sent = write_all(s, &req, 1) && write_all(s, &a64, sizeof(a64)) &&
                    write_all(s, &l32, sizeof(l32)) &&
                    write_all(s, expected, len) &&
                    write_all(s, replacement, len);
  const bool received = sent && read_all(s, &result, 1);
  close(s);
  return received && result <= 2 ? result : 2;
}

extern "C" uint8_t yz_discard_text_cow(uintptr_t addr, const void *patched,
                                       const void *saved, unsigned int len) {
#if YUKICONNECTOR_HAS_IHOOK
  return yukizygisk::discard_text_cow_page(addr, patched, saved, len,
                                           yukiihook_c_userspace_discard_cow);
#else
  return yukizygisk::discard_text_cow_page(addr, patched, saved, len);
#endif
}

#if YUKICONNECTOR_HAS_IHOOK
namespace {
using QuiesceClock = std::chrono::steady_clock;
using QuiesceDeadline = QuiesceClock::time_point;

bool quiesce_wait_event(int fd, short event,
                        const QuiesceDeadline &deadline) noexcept {
  for (;;) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - QuiesceClock::now());
    if (remaining.count() <= 0)
      return false;
    pollfd pfd{fd, event, 0};
    const int ready = poll(
        &pfd, 1, static_cast<int>(std::max<int64_t>(1, remaining.count())));
    if (ready < 0 && errno == EINTR)
      continue;
    return ready == 1 && (pfd.revents & event) != 0;
  }
}

bool quiesce_send_all(int fd, const void *buf, size_t len,
                      const QuiesceDeadline &deadline) noexcept {
  const auto *p = static_cast<const uint8_t *>(buf);
  while (len > 0) {
    const ssize_t n = send(fd, p, len, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n > 0) {
      p += static_cast<size_t>(n);
      len -= static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        quiesce_wait_event(fd, POLLOUT, deadline))
      continue;
    return false;
  }
  return true;
}

bool quiesce_recv_all(int fd, void *buf, size_t len,
                      const QuiesceDeadline &deadline) noexcept {
  auto *p = static_cast<uint8_t *>(buf);
  while (len > 0) {
    const ssize_t n = recv(fd, p, len, MSG_DONTWAIT);
    if (n > 0) {
      p += static_cast<size_t>(n);
      len -= static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        quiesce_wait_event(fd, POLLIN, deadline))
      continue;
    return false;
  }
  return true;
}
} // namespace

extern "C" int yz_pause_blocked_peers(const int32_t *tids, size_t count,
                                      yukiihook_c_paused_peer_frame *out_frames,
                                      uint64_t *out_session) {
  if (out_session != nullptr)
    *out_session = 0;
  if (tids == nullptr || out_frames == nullptr || out_session == nullptr ||
      count == 0 || count > zygiskd::kQuiescePeersMax)
    return YUKIIHOOK_C_INVALID_ARGUMENT;
  const int saved_errno = errno;
  const QuiesceDeadline deadline =
      QuiesceClock::now() + std::chrono::milliseconds(1000);
  const int hold_fd = connect_zygiskd();
  if (hold_fd < 0) {
    errno = saved_errno;
    return YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  const uint8_t op = static_cast<uint8_t>(ZdRequest::QuiescePeers);
  const uint32_t req_count = static_cast<uint32_t>(count);
  uint8_t ok = 0;
  if (!quiesce_send_all(hold_fd, &op, 1, deadline) ||
      !quiesce_send_all(hold_fd, &req_count, sizeof(req_count), deadline) ||
      !quiesce_send_all(hold_fd, tids, count * sizeof(int32_t), deadline) ||
      !quiesce_recv_all(hold_fd, &ok, 1, deadline) || ok == 0) {
    close(hold_fd);
    errno = saved_errno;
    return YUKIIHOOK_C_CONCURRENT_UNSAFE;
  }
  for (size_t i = 0; i < count; ++i) {
    zygiskd::QuiescedPeerFrame wf{};
    if (!quiesce_recv_all(hold_fd, &wf, sizeof(wf), deadline)) {
      close(hold_fd);
      errno = saved_errno;
      return YUKIIHOOK_C_CONCURRENT_UNSAFE;
    }
    out_frames[i].tid = wf.tid;
    out_frames[i].flags = (wf.flags & zygiskd::kQuiescedPeerFlagExited) != 0U
                              ? YUKIIHOOK_C_PAUSED_PEER_FLAG_EXITED
                              : YUKIIHOOK_C_PAUSED_PEER_FLAG_NONE;
    out_frames[i].pc = static_cast<uintptr_t>(wf.pc);
    out_frames[i].sp = static_cast<uintptr_t>(wf.sp);
    out_frames[i].lr = static_cast<uintptr_t>(wf.lr);
    out_frames[i].arch_flags = wf.arch_flags;
  }
  *out_session = static_cast<uint64_t>(hold_fd) + 1ULL;
  errno = saved_errno;
  return YUKIIHOOK_C_SUCCESS;
}

extern "C" void yz_resume_blocked_peers(uint64_t session) {
  if (session == 0ULL)
    return;
  const int saved_errno = errno;
  const int hold_fd = static_cast<int>(session - 1ULL);
  const QuiesceDeadline deadline =
      QuiesceClock::now() + std::chrono::milliseconds(1000);
  const uint8_t cmd = 1;
  uint8_t ack = 0;
  if (quiesce_send_all(hold_fd, &cmd, 1, deadline))
    (void)quiesce_recv_all(hold_fd, &ack, 1, deadline);
  close(hold_fd);
  errno = saved_errno;
}
#endif

extern "C" {
extern void (*__init_array_start[])(void) __attribute__((visibility("hidden")));
extern void (*__init_array_end[])(void) __attribute__((visibility("hidden")));
}

/* Shared core startup. */
static void core_start(const char *self_path) {
  if (!g_ctors_done) {
    for (void (**p)(void) = __init_array_start; p < __init_array_end; ++p)
      if (*p)
        (*p)();
  }
  if (!yukizygisk::linker::initialize()) {
    LOGE("Core linker runtime initialization failed");
    zd_restore_load_policy();
    return;
  }
  (void)yukilinker::bionic::prepare_linker();
  zd_load_config();
  const uint32_t runtime_generation =
      zd_get_runtime_generation(YZ_RUNTIME_KIND_ZYGOTE);
  g_monitor_zygote_pid = static_cast<uint32_t>(getpid());
  g_monitor_zygote_generation = runtime_generation;
  LOGI("core start, self=%s", self_path ? self_path : "(null)");
  if (zygisk_hook_bootstrap(self_path)) {
    zd_report_zygote(runtime_generation);
    if (g_yz_config.yukilinker != 0)
      premap_zygote_modules();
  }
  zd_restore_load_policy();
}

/* Address inside the first-stage loader mapping. */
uintptr_t g_loader_base = 0;

extern "C" void __cxa_finalize(void *);

static bool first_stage_handoff_complete() {
  if (!yukilinker::handoff::anonymous_image_matches(g_self_base, g_self_size) ||
      !yukilinker::core::runtime_profile_ready(g_self_base, g_self_size))
    return false;
  if (!yukizygisk::linker::handoff_ready(g_self_base, g_self_size))
    return false;
  const auto result =
      g_self_base == 0
          ? yukilinker::handoff::verify_loaded(
                reinterpret_cast<uintptr_t>(core_start), g_loader_base)
          : yukilinker::handoff::verify(g_self_base, g_self_size,
                                        g_loader_base);
  LOGI("loader handoff: %s; slot=%p target=%p", result.reason,
       reinterpret_cast<void *>(result.slot),
       reinterpret_cast<void *>(result.target));
  if (!result.complete && !result.tls_retained)
    LOGE("loader verification failed: %s", result.reason);
  return result.complete;
}

bool g_loader_unmap_safe = false;

extern "C" [[gnu::visibility("default")]] void
zygisk_set_load_config(const yz_config *config) {
  if (config != nullptr)
    g_yz_config = *config;
}

extern "C" [[gnu::visibility("default")]] void
zygisk_core_entry(const char *self_path, void *loader_self, void *core_base,
                  void *core_size, int early_packet_fd_plus1) {
  const int packet_fd =
      early_packet_fd_plus1 > 0 ? early_packet_fd_plus1 - 1 : -1;
  g_yz_config = yukizygisk::config::early_config(packet_fd);
  const bool endpoint_ready = yukizygisk::endpoint::initialize(packet_fd, true);
  yukizygisk::endpoint::close_packet(packet_fd, false);
  if (!endpoint_ready)
    return;
  g_loader_base = reinterpret_cast<uintptr_t>(loader_self);
  g_self_base = reinterpret_cast<uintptr_t>(core_base);
  g_self_size = reinterpret_cast<size_t>(core_size);
  core_start(self_path);
  // Never turn the first stage into an unmapped trampoline. A partial handoff
  // is safe only while its mapping remains pinned.
  const bool all_pointers_handed_off = first_stage_handoff_complete();
  g_loader_unmap_safe = all_pointers_handed_off;
  if (!g_loader_unmap_safe)
    LOGI("loader handoff is incomplete; retaining first-stage mapping");
  else
    LOGI("loader handoff is complete; first-stage mapping may be unmapped");
}

extern "C" [[gnu::visibility("default")]] bool
zygisk_bootstrap_handoff_ready() {
  return yukiconnector::stealth::dispatch_allowed() && g_loader_unmap_safe;
}

extern "C" [[gnu::visibility("default")]] bool
zygisk_bootstrap_handoff_complete() {
  return yukiconnector::stealth::dispatch_allowed() && g_loader_unmap_safe &&
         yukilinker::handoff::retirement_ready();
}

namespace {
uintptr_t g_tango_stub = 0;
uint32_t g_tango_stub_size = 0;
} // namespace

extern "C" [[gnu::visibility("default")]] bool
zygisk_set_tango_stub(uint32_t stub, uint32_t size) {
  if (g_tango_stub != 0 || stub == 0 || size != YZ_TANGO_BOOTSTRAP_SIZE ||
      stub > UINT32_MAX - size)
    return false;
  g_tango_stub = stub;
  g_tango_stub_size = size;
  return true;
}

void zygisk_cleanup_tango_stub() {
  if (g_tango_stub == 0)
    return;
  const uint8_t zeros[64]{};
  while (g_tango_stub_size != 0) {
    const auto size = g_tango_stub_size < sizeof(zeros)
                          ? g_tango_stub_size
                          : static_cast<uint32_t>(sizeof(zeros));
    if (!yz_patch_text(g_tango_stub, zeros, size)) {
      LOGE("Tango trampoline cleanup failed");
      return;
    }
    __builtin___clear_cache(reinterpret_cast<char *>(g_tango_stub),
                            reinterpret_cast<char *>(g_tango_stub + size));
    g_tango_stub += size;
    g_tango_stub_size -= size;
  }
  g_tango_stub = 0;
}

/* Retire the first stage only after both references and ownership moved. */
extern "C" [[gnu::visibility("default")]] void zygisk_finalize_loader(int,
                                                                      int) {
  yukiconnector::stealth::ExternalScope external;
  if (!external) {
    LOGE("loader retirement barrier: errno=%d", external.error());
    return;
  }
  if (!zygisk_bootstrap_handoff_complete()) {
    LOGI("loader retirement not authorized; retaining loader and dependencies");
    return;
  }

  zd_load_config();
  LOGI("finalize_loader: finalizing loader at base=%p munmap=%d",
       reinterpret_cast<void *>(g_loader_base), g_loader_unmap_safe);
  const bool released = yukilinker::handoff::close_loader_reference();
  LOGI("finalize_loader: bootstrap reference released=%d", released);
  if (released)
    g_loader_base = 0;
}

extern "C" [[gnu::visibility("default")]] void
zygisk_finalize_loader_tango(uint32_t /*got*/, uint32_t /*original*/,
                             uint32_t /*stub*/, int /*core_fd*/,
                             int /*packet_fd*/) {
  zygisk_finalize_loader(0, 0);
}

uint32_t zygisk_snapshot_process_flags(int uid) {
  uint32_t flags = 0;
  if (!zd_get_flags(uid, &flags)) {
    g_process_flags.store(0, std::memory_order_release);
    return 0;
  }
  const uint64_t owner = static_cast<uint32_t>(getpid());
  g_process_flags.store((owner << 32) | flags, std::memory_order_release);
  return flags;
}

/* 0=inject, 1=inject+umount, 2=skip+umount. */
int zygisk_inject_decision(int uid) {
  const uint32_t flags = zygisk_snapshot_process_flags(uid);
  int dec = 0;
  if (flags & zygisk::PROCESS_ON_DENYLIST) {
    if (g_yz_config.denylist_mode == 1)
      dec = 2;
    else if (g_yz_config.denylist_mode == 2)
      dec = 1;
  }
  LOGI("inject_decision: uid=%d flags=0x%x mode=%d -> decision=%d", uid, flags,
       g_yz_config.denylist_mode, dec);
  return dec;
}

bool zygisk_process_on_denylist() {
  const uint64_t snapshot = g_process_flags.load(std::memory_order_acquire);
  const uint64_t owner = static_cast<uint32_t>(getpid());
  if ((snapshot >> 32) != owner)
    return false;
  return (static_cast<uint32_t>(snapshot) & zygisk::PROCESS_ON_DENYLIST) != 0;
}

bool zygisk_modules_force_denylist_unmount() {
  constexpr uint32_t kBit = 1u
                            << static_cast<int>(zygisk::FORCE_DENYLIST_UNMOUNT);
  for (const auto &m : g_modules) {
    if ((m.option & kBit) != 0)
      return true;
  }
  return false;
}

bool zygisk_enter_clean_mount_ns() {
  if (g_monitor_zygote_generation == 0)
    return false;
  yz_child_snapshot snap{};
  if (yukizygisk::endpoint::read_snapshot(snap) &&
      (snap.flags & YZ_SNAP_F_VALID) != 0) {
    if ((snap.flags & YZ_SNAP_F_KERNEL_UMOUNT_ENABLED) == 0 ||
        (snap.flags & YZ_SNAP_F_MODULE_MOUNTED) == 0)
      return false;
    bool clean_ns_cached = false;
    for (uint32_t gen : snap.clean_mnt_ns_generations) {
      if (gen == g_monitor_zygote_generation) {
        clean_ns_cached = true;
        break;
      }
    }
    if (snap.prctl_option != 0 && snap.prctl_cookie != 0 && clean_ns_cached) {
      errno = 0;
      const long ret = prctl(
          static_cast<int>(snap.prctl_option),
          static_cast<unsigned long>(static_cast<uint32_t>(snap.prctl_cookie)),
          static_cast<unsigned long>(
              static_cast<uint32_t>(snap.prctl_cookie >> 32)),
          static_cast<unsigned long>(
              (YZ_PRCTL_SUBOP_INSTALL_CLEAN_MNT_NS << 16) |
              yukizygisk::endpoint::kAbi),
          static_cast<unsigned long>(g_monitor_zygote_generation));
      if (ret == 0) {
        LOGI("clean-mnt-ns: switched to clean mount namespace (gen=%u)",
             g_monitor_zygote_generation);
        return true;
      }
      if (errno == ECANCELED)
        return false;
    }
  }
  int s = connect_zygiskd();
  if (s < 0) {
    LOGE("clean-mnt-ns: cannot request daemon switch: %s", strerror(errno));
    return false;
  }
  volatile int32_t kernel_status = -EAGAIN;
  const uint8_t req = static_cast<uint8_t>(ZdRequest::InstallCleanMountNs);
  zygiskd::InstallCleanMountNsRequest payload{};
  payload.generation = g_monitor_zygote_generation;
  payload.reserved = 0;
  payload.user_status_ptr =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&kernel_status));
  uint8_t ack = zygiskd::kCleanMountNsAckFailed;
  const bool ok = write_all(s, &req, sizeof(req)) &&
                  write_all(s, &payload, sizeof(payload)) &&
                  read_all(s, &ack, sizeof(ack));
  close(s);

  if (!ok || ack == zygiskd::kCleanMountNsAckDisabled)
    return false;
  const int32_t status = kernel_status;
  if (ack != zygiskd::kCleanMountNsAckScheduled || status != 0) {
    if (ack == zygiskd::kCleanMountNsAckScheduled && status != 0 &&
        status != -ECANCELED) {
      LOGE("clean-mnt-ns: kernel switch failed: %s (%d)",
           strerror(status < 0 ? -status : status), status);
    }
    return false;
  }

  LOGI("clean-mnt-ns: switched to clean mount namespace (gen=%u)",
       g_monitor_zygote_generation);
  return true;
}

namespace {
bool g_core_retiring = false;
yukizygisk::ioac::Controller g_ioac_controller;
} // namespace

void zygisk_ioac_after_fork_child() noexcept {
  g_ioac_controller.after_fork_child();
}

bool zygisk_ioac_save() noexcept { return g_ioac_controller.save(); }

void zygisk_ioac_restore() noexcept { g_ioac_controller.restore(); }

void zygisk_ioac_restore_all() noexcept { g_ioac_controller.restore_all(); }

void zygisk_discard_preloaded_modules() {
  const bool any_retained = std::any_of(
      g_premap_slots.begin(), g_premap_slots.end(),
      [](const PremapSlot &slot) { return slot.library.retained(); });
  if (!any_retained) {
    yukizygisk::CheckedVector<PremapSlot>().swap(g_premap_slots);
    g_premap_initialized = false;
    g_premap_catalog_cookie = 0;
    return;
  }
  yukiconnector::stealth::ExternalScope external;
  if (!external)
    return;
  size_t remaining = 0;
  for (auto &slot : g_premap_slots) {
    if (!slot.library.retained())
      continue;
    if (!slot.library.close()) {
      LOGE("failed to discard premapped module %u (%s)", slot.id,
           slot.module_id);
      ++remaining;
    }
  }
  if (remaining == 0) {
    yukizygisk::CheckedVector<PremapSlot>().swap(g_premap_slots);
    g_premap_initialized = false;
    g_premap_catalog_cookie = 0;
  }
}

void zygisk_self_destruct(JNIEnv *env, bool /*isolated*/) {
  if (!yukiconnector::stealth::dispatch_allowed())
    return;
  zygisk_discard_preloaded_modules();
  if (yukilinker::core::runtime_closed()) {
    if (gettid() != getpid() || !yz_capture_ready() ||
        !yz_capture_outside(g_self_base, g_self_size))
      return;
    const int status = yukilinker::core::finish_runtime_retirement();
    yukilinker_self_unmap_tail(
        reinterpret_cast<void *>(g_self_base), g_self_size,
        status == 0 ? yukilinker::core::retirement_unmap() : nullptr);
  }
  if (!g_core_retiring) {
    const auto result = zygisk_self_unhook(env);
    yz_drop_runtime_header_pages();
    if (!result.jni_restored || result.plt_pending || !result.plt_quiescent) {
      LOGE("core retirement incomplete: jni=%d pending=%d quiescent=%d",
           result.jni_restored, result.plt_pending, result.plt_quiescent);
      return;
    }
    if (!zygisk_app_core_unload_safe() ||
        !yukilinker::handoff::anonymous_image_matches(g_self_base,
                                                      g_self_size) ||
        !yukilinker::core::runtime_profile_ready(g_self_base, g_self_size))
      return;
  }
  if (!yukiconnector::stealth::retirement_window_ready(false) ||
      g_loader_base != 0 || !yz_capture_ready() ||
      !yz_capture_outside(g_self_base, g_self_size) || gettid() != getpid())
    return;
  const auto unmap = yukilinker::core::retirement_unmap();
  if (unmap == nullptr)
    return;
  if (!yukilinker::core::runtime_closed()) {
    {
      yukiconnector::stealth::Operation operation(
          yukiconnector::stealth::Access::Retire);
      if (!operation || yukiconnector::stealth::recovery_pending() ||
          !zygisk_inline_hooks_idle() ||
          !yukizygisk::connector::shutdown_stealth())
        return;
      operation.seal();
      g_core_retiring = true;
      // SDK shutdown drains its participants and removes its keys. Only keys
      // remaining afterwards require the conservative Core thread check.
      if (!yukizygisk::linker::shutdown())
        return;
      if (!yukiconnector::stealth::retirement_window_ready(
              yukilinker::core::private_tsd_used())) {
        LOGI("core retirement deferred by remaining thread state");
        return;
      }
      if (!zygisk_release_hook_storage())
        return;
      yukizygisk::CheckedVector<std::unique_ptr<ZygiskPltBinding>>().swap(
          g_zygisk_plt);
      yukizygisk::CheckedVector<Module>().swap(g_modules);
      yukiconnector::unwind_bridge::trim_idle_storage();
      if (!yukizygisk::connector::trim_idle_storage())
        return;
    }
    g_cur = nullptr;
    g_loading = nullptr;
    g_plt_callback_tid.store(0, std::memory_order_release);
    LOGI("core retirement prepared; leaving private runtime");
    // Restore task_io_accounting while the endpoint VMA is still mapped.
    zygisk_ioac_restore_all();
    yukizygisk::endpoint::release();
  }
  // No owning C++ locals or runtime-using calls may follow this boundary.
  const int status = yukilinker::core::finish_runtime_retirement();
  if (!yukilinker::core::runtime_closed())
    return;
  yukilinker_self_unmap_tail(reinterpret_cast<void *>(g_self_base), g_self_size,
                             status == 0 ? unmap : nullptr);
}

bool zygisk_app_core_unload_safe() {
  if (!yukiconnector::stealth::dispatch_allowed())
    return false;
  if (yukiconnector::unwind_bridge::has_active_hooks() ||
      yukizygisk::module_exceptions::any_exception_caught()) {
    LOGI("core unload deferred by active unwind hooks or caught exception");
    return false;
  }
  size_t retained = 0;
  for (const auto &m : g_modules)
    if (m.library.retained() || module_has_active_plt(m))
      retained++;
  for (const auto &slot : g_premap_slots)
    if (slot.library.retained())
      retained++;
  if (retained != 0 || !g_zygisk_plt.empty()) {
    LOGI("core unload deferred: %zu module(s) remain resident (plt=%zu)",
         retained, g_zygisk_plt.size());
    return false;
  }
  return true;
}

void zygisk_load_modules(JNIEnv *env) { load_modules_impl(env); }
void zygisk_run_app_pre(zygisk::AppSpecializeArgs *args) {
  run_app_pre_impl(args);
}
void zygisk_run_app_post(JNIEnv *env, const zygisk::AppSpecializeArgs *args) {
  run_app_post_impl(env, args);
}
void zygisk_run_server_pre(zygisk::ServerSpecializeArgs *args) {
  run_server_pre_impl(args);
}
void zygisk_run_server_post(JNIEnv *env,
                            const zygisk::ServerSpecializeArgs *args) {
  run_server_post_impl(env, args);
}
