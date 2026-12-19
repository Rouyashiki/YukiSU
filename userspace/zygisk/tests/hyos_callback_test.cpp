#include "userspace/zygisk/core/src/hyos_runtime.cpp"

#include <cstdio>
#include <cstdlib>

extern "C" void zn_throw_app_specialized(const ZnHyosAppSpecializeArgs *);
extern "C" int zn_throw_app_calls();

namespace {
int executions = 0;
int barriers = 0;
int recovered = 0;
int completed = 0;
int reported = 0;
int errors = 0;
uint32_t reports[4]{};

void check(bool condition, int line = __builtin_LINE()) noexcept {
  if (!condition) {
    (void)std::fprintf(stderr, "hyos_callback_test.cpp line %d failed\n", line);
    std::abort();
  }
}

void healthy_callback(const ZnHyosAppSpecializeArgs *args) {
  check(args && args->process_name[0] != '\0' && executions == 1 &&
        barriers == 1);
  check(std::strcmp(args->package_name, "test.package") == 0);
  check(std::strcmp(args->se_info, "test-seinfo") == 0);
  ++completed;
}

void recover_callback() { ++recovered; }

bool report_callback(uint32_t module_index) {
  check(reported < 4);
  reports[reported++] = module_index;
  return true;
}
} // namespace

// The test exercises production registration and dispatch with loader/PLT
// leases isolated from platform mapping operations.
namespace yukizygisk::linker {
Library::~Library() = default;
Execution::Execution(const Library &, bool admitted) noexcept
    : active_(admitted) {
  if (active_)
    ++executions;
}
Execution::~Execution() {
  check(lease_ == nullptr);
  if (active_)
    --executions;
}
} // namespace yukizygisk::linker

extern "C" int yukiconnector_c_stealth_external_enter(uint32_t, int *out_owner,
                                                      int *out_error) noexcept {
  if (out_owner != nullptr)
    *out_owner = 1;
  if (out_error != nullptr)
    *out_error = 0;
  ++barriers;
  return 0;
}
extern "C" void yukiconnector_c_stealth_external_leave(int owner) noexcept {
  check(owner == 1);
  --barriers;
}
extern "C" int yukiconnector_c_stealth_dispatch_allowed(void) noexcept {
  return 1;
}

namespace yukiplt {
HookHandle::~HookHandle() = default;
} // namespace yukiplt

extern "C" void yz_klog(const char *, ...) { ++errors; }
extern "C" void yz_log(uint8_t, const char *, ...) { ++errors; }

int main() {
  using namespace yukizygisk::hyos;
  yukizygisk::NativeModuleBinding first, failed, last;
  first.publish(1, false);
  failed.publish(2, false);
  last.publish(3, false);
  yukizygisk::linker::Library library;
  const ZygiskNextHyosModule healthy{ZYGISK_NEXT_HYOS_API_VERSION,
                                     healthy_callback};
  const ZygiskNextHyosModule throwing{ZYGISK_NEXT_HYOS_API_VERSION,
                                      zn_throw_app_specialized};
  g_available = true;
  g_registration_open = true;
  check(runtime()->registerModule(&healthy) == ZN_FAILED);
  begin_module_registration(&first, &library);
  check(runtime()->registerModule(&healthy) == ZN_SUCCESS);
  end_module_registration();
  check(registered_module_count() == 1);

  begin_module_registration(&failed, &library);
  check(runtime()->registerModule(&throwing) == ZN_SUCCESS);
  check(runtime()->registerModule(&healthy) == ZN_SUCCESS);
  end_module_registration(false);
  check(registered_module_count() == 1);
  check(runtime()->registerModule(&healthy) == ZN_FAILED);
  end_module_registration(false);
  check(registered_module_count() == 1);

  begin_module_registration(&failed, &library);
  check(runtime()->registerModule(&throwing) == ZN_SUCCESS);
  end_module_registration();
  begin_module_registration(&last, &library);
  check(runtime()->registerModule(&healthy) == ZN_SUCCESS);
  end_module_registration();
  g_registration_open = false;
  g_hooks_ready = true;
  g_recover_plt = recover_callback;
  g_report_callback = report_callback;
  for (int attempt = 1; attempt <= 2; ++attempt) {
    reset_child_state(true);
    dispatch_specialized("test-seinfo", "test.package");
    check(completed == 2 * attempt && reported == 2 * attempt);
    check(recovered == 3 * attempt && errors == attempt);
    check(zn_throw_app_calls() == attempt);
    check(executions == 0 && barriers == 0);
    dispatch_specialized("test-seinfo", "test.package");
    check(completed == 2 * attempt && recovered == 3 * attempt);
  }
  check(reports[0] == 1 && reports[1] == 3 && reports[2] == 1 &&
        reports[3] == 3);
  g_modules.clear();
}
