#include "handoff_control.hpp"
#include "zygisk.hpp"
#include "zygisk_next_api.h"

#include <cassert>
#include <cstdlib>

namespace {
IntegrationControl *control;
zygisk::internal::api_table *module_api;
struct Cleanup {
  ~Cleanup() { ++control->exception_cleanups; }
};
struct Failure {
  ~Failure() { ++control->exception_objects; }
};
void fail() {
  const Cleanup cleanup;
  if (module_api)
    module_api->setOption(module_api->impl, zygisk::DLCLOSE_MODULE_LIBRARY);
  throw Failure{};
}
__attribute__((constructor)) void initialize() {
  control = reinterpret_cast<IntegrationControl *>(
      strtoull(getenv("YUKISU_INTEGRATION_CONTROL"), nullptr, 16));
  assert(control);
  ++control->module_constructors;
}
__attribute__((destructor)) void finalize() { ++control->module_finalizers; }
void loaded(void *, const ZygiskNextAPI *) {
  ++control->native_entries;
  fail();
}
void pre_app(zygisk::ModuleBase *, zygisk::AppSpecializeArgs *) {
  ++control->app_pre;
  if (control->exception_phase == 1)
    fail();
}
void post_app(zygisk::ModuleBase *, const zygisk::AppSpecializeArgs *) {
  ++control->app_post;
  if (control->exception_phase == 2)
    fail();
}
void pre_server(zygisk::ModuleBase *, zygisk::ServerSpecializeArgs *) {
  ++control->server_pre;
  if (control->exception_phase == 3)
    fail();
}
void post_server(zygisk::ModuleBase *, const zygisk::ServerSpecializeArgs *) {
  ++control->server_post;
  if (control->exception_phase == 4)
    fail();
}
} // namespace

extern "C" {
ZygiskNextModule zn_module{ZYGISK_NEXT_API_VERSION, loaded};
void zygisk_module_entry(zygisk::internal::api_table *api, JNIEnv *) {
  module_api = api;
  static zygisk::internal::module_abi abi(nullptr);
  abi.preAppSpecialize = pre_app;
  abi.postAppSpecialize = post_app;
  abi.preServerSpecialize = pre_server;
  abi.postServerSpecialize = post_server;
  assert(api->registerModule(api, &abi));
  ++control->ordinary_entries;
  if (control->exception_phase == 0)
    fail();
}
}
