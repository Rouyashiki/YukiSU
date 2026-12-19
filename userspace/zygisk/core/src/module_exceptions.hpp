#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/types.h>
#include <yukilinker.h>

struct _JNIEnv;
struct ZygiskNextAPI;
struct ZnHyosAppSpecializeArgs;

namespace zygisk {
class ModuleBase;
struct AppSpecializeArgs;
struct ServerSpecializeArgs;
namespace internal {
struct api_table;
}
} // namespace zygisk

namespace yukizygisk::module_exceptions {

inline bool local_exception_caught() noexcept {
  return yukilinker_c_exception_caught();
}

inline bool any_exception_caught() noexcept {
  return yukilinker_c_exception_caught();
}

inline bool boundary_active_on_current_thread() noexcept {
  return yukilinker_c_exception_boundary_active();
}

inline void after_fork_child(pid_t parent_tid) noexcept {
  yukilinker_c_exception_after_fork_child(parent_tid);
}

// False means an exception was caught before returning to the no-EH caller.
inline bool entry(void (*callback)(zygisk::internal::api_table *, _JNIEnv *),
                  zygisk::internal::api_table *api, _JNIEnv *env) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(api),
                                  reinterpret_cast<uintptr_t>(env), 0, 0,
                                  nullptr);
}

inline bool
pre_app(void (*callback)(zygisk::ModuleBase *, zygisk::AppSpecializeArgs *),
        zygisk::ModuleBase *module, zygisk::AppSpecializeArgs *args) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(module),
                                  reinterpret_cast<uintptr_t>(args), 0, 0,
                                  nullptr);
}

inline bool post_app(void (*callback)(zygisk::ModuleBase *,
                                      const zygisk::AppSpecializeArgs *),
                     zygisk::ModuleBase *module,
                     const zygisk::AppSpecializeArgs *args) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(module),
                                  reinterpret_cast<uintptr_t>(args), 0, 0,
                                  nullptr);
}

inline bool pre_server(void (*callback)(zygisk::ModuleBase *,
                                        zygisk::ServerSpecializeArgs *),
                       zygisk::ModuleBase *module,
                       zygisk::ServerSpecializeArgs *args) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(module),
                                  reinterpret_cast<uintptr_t>(args), 0, 0,
                                  nullptr);
}

inline bool post_server(void (*callback)(zygisk::ModuleBase *,
                                         const zygisk::ServerSpecializeArgs *),
                        zygisk::ModuleBase *module,
                        const zygisk::ServerSpecializeArgs *args) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(module),
                                  reinterpret_cast<uintptr_t>(args), 0, 0,
                                  nullptr);
}

inline bool on_module_loaded(void (*callback)(void *, const ZygiskNextAPI *),
                             void *handle, const ZygiskNextAPI *api) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(handle),
                                  reinterpret_cast<uintptr_t>(api), 0, 0,
                                  nullptr);
}

inline bool
on_app_specialized(void (*callback)(const ZnHyosAppSpecializeArgs *),
                   const ZnHyosAppSpecializeArgs *args) noexcept {
  return yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                  reinterpret_cast<uintptr_t>(args), 0, 0, 0,
                                  nullptr);
}

inline bool visit_symbol(bool (*callback)(const char *, void *, size_t, void *),
                         const char *name, void *address, size_t size,
                         void *data, bool *keep_going) noexcept {
  if (keep_going != nullptr)
    *keep_going = false;
  uintptr_t result = 0;
  if (!yukilinker_c_call_module(reinterpret_cast<const void *>(callback),
                                reinterpret_cast<uintptr_t>(name),
                                reinterpret_cast<uintptr_t>(address), size,
                                reinterpret_cast<uintptr_t>(data), &result))
    return false;
  if (keep_going != nullptr)
    *keep_going = static_cast<unsigned char>(result) != 0;
  return true;
}

} // namespace yukizygisk::module_exceptions
