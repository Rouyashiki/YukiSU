#pragma once

#include <cstddef>
#include <cstdint>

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

using ExternalBridge = bool (*)(const void *, uintptr_t, uintptr_t, uintptr_t,
                                uintptr_t, uintptr_t *) noexcept;

// Bind before dispatch; retain the provider until all module calls have
// stopped.
void set_external_bridge(ExternalBridge bridge) noexcept;
bool external_bridge_bound() noexcept;
bool external_exception_caught() noexcept;

// False means an exception was caught before returning to the no-EH caller.
bool entry(void (*callback)(zygisk::internal::api_table *, _JNIEnv *),
           zygisk::internal::api_table *api, _JNIEnv *env) noexcept;
bool pre_app(void (*callback)(zygisk::ModuleBase *,
                              zygisk::AppSpecializeArgs *),
             zygisk::ModuleBase *module,
             zygisk::AppSpecializeArgs *args) noexcept;
bool post_app(void (*callback)(zygisk::ModuleBase *,
                               const zygisk::AppSpecializeArgs *),
              zygisk::ModuleBase *module,
              const zygisk::AppSpecializeArgs *args) noexcept;
bool pre_server(void (*callback)(zygisk::ModuleBase *,
                                 zygisk::ServerSpecializeArgs *),
                zygisk::ModuleBase *module,
                zygisk::ServerSpecializeArgs *args) noexcept;
bool post_server(void (*callback)(zygisk::ModuleBase *,
                                  const zygisk::ServerSpecializeArgs *),
                 zygisk::ModuleBase *module,
                 const zygisk::ServerSpecializeArgs *args) noexcept;
bool on_module_loaded(void (*callback)(void *, const ZygiskNextAPI *),
                      void *handle, const ZygiskNextAPI *api) noexcept;
bool on_app_specialized(void (*callback)(const ZnHyosAppSpecializeArgs *),
                        const ZnHyosAppSpecializeArgs *args) noexcept;
bool visit_symbol(bool (*callback)(const char *, void *, size_t, void *),
                  const char *name, void *address, size_t size, void *data,
                  bool *keep_going) noexcept;

} // namespace yukizygisk::module_exceptions
