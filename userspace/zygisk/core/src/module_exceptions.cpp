#include "module_exceptions.hpp"

#include <atomic>

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#error "The module exception boundary requires exception handling"
#endif

namespace __cxxabiv1 {
struct __cxa_eh_globals {
  void *caughtExceptions;
  unsigned int uncaughtExceptions;
};
extern "C" __cxa_eh_globals *__cxa_get_globals_fast() noexcept;
} // namespace __cxxabiv1

namespace yukizygisk::module_exceptions {

namespace {
std::atomic<ExternalBridge> external_bridge{nullptr};
std::atomic<bool> external_caught{false};

void repair_uncaught_exceptions_underflow() noexcept {
  if (auto *globals = __cxxabiv1::__cxa_get_globals_fast();
      globals != nullptr && static_cast<int>(globals->uncaughtExceptions) < 0) {
    globals->uncaughtExceptions = 0;
  }
}

bool invoke_external(ExternalBridge bridge, const void *callback, uintptr_t a0,
                     uintptr_t a1, uintptr_t a2, uintptr_t a3,
                     uintptr_t *result) noexcept {
  const bool completed = bridge(callback, a0, a1, a2, a3, result);
  if (!completed)
    external_caught.store(true, std::memory_order_release);
  return completed;
}
} // namespace

void set_external_bridge(ExternalBridge bridge) noexcept {
  external_bridge.store(bridge, std::memory_order_release);
}

bool external_bridge_bound() noexcept {
  return external_bridge.load(std::memory_order_acquire) != nullptr;
}
bool external_exception_caught() noexcept {
  return external_caught.load(std::memory_order_acquire);
}

[[gnu::noinline]] bool
entry(void (*callback)(zygisk::internal::api_table *, _JNIEnv *),
      zygisk::internal::api_table *api, _JNIEnv *env) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(api),
                           reinterpret_cast<uintptr_t>(env), 0, 0, &result);
  }
  try {
    callback(api, env);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool
pre_app(void (*callback)(zygisk::ModuleBase *, zygisk::AppSpecializeArgs *),
        zygisk::ModuleBase *module, zygisk::AppSpecializeArgs *args) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(module),
                           reinterpret_cast<uintptr_t>(args), 0, 0, &result);
  }
  try {
    callback(module, args);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool post_app(
    void (*callback)(zygisk::ModuleBase *, const zygisk::AppSpecializeArgs *),
    zygisk::ModuleBase *module,
    const zygisk::AppSpecializeArgs *args) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(module),
                           reinterpret_cast<uintptr_t>(args), 0, 0, &result);
  }
  try {
    callback(module, args);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool pre_server(
    void (*callback)(zygisk::ModuleBase *, zygisk::ServerSpecializeArgs *),
    zygisk::ModuleBase *module, zygisk::ServerSpecializeArgs *args) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(module),
                           reinterpret_cast<uintptr_t>(args), 0, 0, &result);
  }
  try {
    callback(module, args);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool
post_server(void (*callback)(zygisk::ModuleBase *,
                             const zygisk::ServerSpecializeArgs *),
            zygisk::ModuleBase *module,
            const zygisk::ServerSpecializeArgs *args) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(module),
                           reinterpret_cast<uintptr_t>(args), 0, 0, &result);
  }
  try {
    callback(module, args);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool
on_module_loaded(void (*callback)(void *, const ZygiskNextAPI *), void *handle,
                 const ZygiskNextAPI *api) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(handle),
                           reinterpret_cast<uintptr_t>(api), 0, 0, &result);
  }
  try {
    callback(handle, api);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool
on_app_specialized(void (*callback)(const ZnHyosAppSpecializeArgs *),
                   const ZnHyosAppSpecializeArgs *args) noexcept {
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    return invoke_external(bridge, reinterpret_cast<const void *>(callback),
                           reinterpret_cast<uintptr_t>(args), 0, 0, 0, &result);
  }
  try {
    callback(args);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

[[gnu::noinline]] bool
visit_symbol(bool (*callback)(const char *, void *, size_t, void *),
             const char *name, void *address, size_t size, void *data,
             bool *keep_going) noexcept {
  *keep_going = false;
  if (const ExternalBridge bridge =
          external_bridge.load(std::memory_order_acquire);
      bridge != nullptr) {
    uintptr_t result = 0;
    if (!invoke_external(bridge, reinterpret_cast<const void *>(callback),
                         reinterpret_cast<uintptr_t>(name),
                         reinterpret_cast<uintptr_t>(address), size,
                         reinterpret_cast<uintptr_t>(data), &result))
      return false;
    *keep_going = static_cast<unsigned char>(result) != 0;
    return true;
  }
  try {
    *keep_going = callback(name, address, size, data);
    return true;
  } catch (...) {
    repair_uncaught_exceptions_underflow();
    return false;
  }
}

} // namespace yukizygisk::module_exceptions
