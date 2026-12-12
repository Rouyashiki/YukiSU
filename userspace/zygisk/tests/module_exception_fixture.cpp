#include "module_exception_fixture.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS)
#error "The external fixture must support exceptions"
#endif

namespace {
ModuleExceptionState *state;

struct ModuleScope {
  ~ModuleScope() { ++state->module_cleanups; }
};
struct ModuleError {
  ~ModuleError() { ++state->exception_cleanups; }
};

void call(const void *first, const void *second) {
  const ModuleScope scope;
  ++state->calls;
  state->first = first;
  state->second = second;
  if (state->throw_now)
    throw ModuleError{};
}

void set_state(ModuleExceptionState *value) { state = value; }
void entry(zygisk::internal::api_table *api, _JNIEnv *env) { call(api, env); }
void pre_app(zygisk::ModuleBase *module, zygisk::AppSpecializeArgs *args) {
  call(module, args);
}
void post_app(zygisk::ModuleBase *module,
              const zygisk::AppSpecializeArgs *args) {
  call(module, args);
}
void pre_server(zygisk::ModuleBase *module,
                zygisk::ServerSpecializeArgs *args) {
  call(module, args);
}
void post_server(zygisk::ModuleBase *module,
                 const zygisk::ServerSpecializeArgs *args) {
  call(module, args);
}
void on_module_loaded(void *handle, const ZygiskNextAPI *api) {
  call(handle, api);
}
void on_app_specialized(const ZnHyosAppSpecializeArgs *args) {
  call(args, nullptr);
}
bool visit_symbol(const char *name, void *address, size_t size, void *data) {
  state->name = name;
  state->size = size;
  state->data = data;
  call(address, nullptr);
  return state->continue_visiting;
}
} // namespace

extern "C" [[gnu::visibility("default")]] const ModuleExceptionFixture *
module_exception_fixture() {
  static const ModuleExceptionFixture fixture{
      set_state,   entry,       pre_app,          post_app,
      pre_server,  post_server, on_module_loaded, on_app_specialized,
      visit_symbol};
  return &fixture;
}
