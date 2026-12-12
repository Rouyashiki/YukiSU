#include "module_exception_fixture.hpp"
#include "userspace/zygisk/core/src/no_exceptions.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>

namespace {
void check(bool condition, int line = __builtin_LINE()) {
  if (!condition) {
    std::fprintf(stderr, "module_exception_test.cpp line %d failed\n", line);
    std::abort();
  }
}
} // namespace

#if defined(MODULE_EXCEPTION_DRIVER)
int main(int argc, char **argv) {
  check(argc == 3 || argc == 4);
  void *fixture_library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  check(fixture_library != nullptr);
  void *host_library = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
  check(host_library != nullptr);
  auto fixture = reinterpret_cast<const ModuleExceptionFixture *(*)()>(
      dlsym(fixture_library, "module_exception_fixture"));
  auto run = reinterpret_cast<void (*)(const ModuleExceptionFixture *)>(
      dlsym(host_library, "run_module_exception_tests"));
  check(fixture != nullptr && run != nullptr);
  void *bridge_library = nullptr;
  if (argc == 4) {
    if (std::strcmp(argv[3], "-") != 0) {
      bridge_library = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
      check(bridge_library != nullptr);
      auto bridge =
          reinterpret_cast<yukizygisk::module_exceptions::ExternalBridge>(
              dlsym(bridge_library, "yuki_bootstrap_call_module_v1"));
      auto bind = reinterpret_cast<void (*)(
          yukizygisk::module_exceptions::ExternalBridge)>(
          dlsym(host_library, "bind_module_exception_bridge"));
      check(bridge != nullptr && bind != nullptr);
      bind(bridge);
    }
    auto hide = reinterpret_cast<bool (*)(const void *)>(
        dlsym(fixture_library, "hide_module_exception_catcher"));
    check(hide != nullptr);
    check(hide(reinterpret_cast<const void *>(run)));
  }
  struct Worker {
    void (*run)(const ModuleExceptionFixture *);
    const ModuleExceptionFixture *fixture;
  } worker{run, fixture()};
  pthread_t thread;
  check(pthread_create(
            &thread, nullptr,
            [](void *opaque) -> void * {
              auto &work = *static_cast<Worker *>(opaque);
              work.run(work.fixture);
              return nullptr;
            },
            &worker) == 0);
  check(pthread_join(thread, nullptr) == 0);
  check(dlclose(host_library) == 0);
  check(dlclose(fixture_library) == 0);
  if (bridge_library != nullptr)
    check(dlclose(bridge_library) == 0);
  std::puts(
      "PASS: typed module boundaries, DSO exceptions, cleanup and recovery");
}
#else
extern "C" [[gnu::visibility("default")]] void bind_module_exception_bridge(
    yukizygisk::module_exceptions::ExternalBridge bridge) {
  yukizygisk::module_exceptions::set_external_bridge(bridge);
  check(yukizygisk::module_exceptions::external_bridge_bound());
}

namespace {
namespace boundary = yukizygisk::module_exceptions;
struct HostScope {
  bool &active;
  unsigned &cleanups;
  HostScope(bool &value, unsigned &count) : active(value), cleanups(count) {
    check(!active);
    active = true;
  }
  ~HostScope() {
    active = false;
    ++cleanups;
  }
};

bool invoke(const ModuleExceptionFixture &fixture, unsigned kind, void *first,
            void *second, bool *keep_going) {
  auto *module = static_cast<zygisk::ModuleBase *>(first);
  switch (kind) {
  case 0:
    return boundary::entry(fixture.entry,
                           static_cast<zygisk::internal::api_table *>(first),
                           static_cast<_JNIEnv *>(second));
  case 1:
    return boundary::pre_app(fixture.pre_app, module,
                             static_cast<zygisk::AppSpecializeArgs *>(second));
  case 2:
    return boundary::post_app(fixture.post_app, module,
                              static_cast<zygisk::AppSpecializeArgs *>(second));
  case 3:
    return boundary::pre_server(
        fixture.pre_server, module,
        static_cast<zygisk::ServerSpecializeArgs *>(second));
  case 4:
    return boundary::post_server(
        fixture.post_server, module,
        static_cast<zygisk::ServerSpecializeArgs *>(second));
  case 5:
    return boundary::on_module_loaded(fixture.on_module_loaded, first,
                                      static_cast<ZygiskNextAPI *>(second));
  case 6:
    return boundary::on_app_specialized(
        fixture.on_app_specialized,
        static_cast<ZnHyosAppSpecializeArgs *>(first));
  default:
    return boundary::visit_symbol(fixture.visit_symbol, "fixture", first, 127,
                                  second, keep_going);
  }
}
} // namespace

extern "C" [[gnu::visibility("default")]] void
run_module_exception_tests(const ModuleExceptionFixture *fixture) {
  check(!boundary::external_exception_caught());
  alignas(16) char first[16]{};
  alignas(16) char second[16]{};
  for (unsigned kind = 0; kind != 8; ++kind) {
    ModuleExceptionState state;
    fixture->set_state(&state);
    bool active = false;
    unsigned cleanups = 0;
    for (unsigned pass = 0; pass != 4; ++pass) {
      // Exercise repeated recovery, with a healthy callback after each throw.
      state.throw_now = (pass % 2) == 0;
      bool keep_going = true;
      {
        const HostScope scope(active, cleanups);
        const bool completed =
            invoke(*fixture, kind, first, second, &keep_going);
        check(completed == !state.throw_now);
        check(active && cleanups == pass);
      }
      check(!active && cleanups == pass + 1);
      check(state.calls == pass + 1 && state.module_cleanups == pass + 1);
      check(state.exception_cleanups == (pass + 2) / 2);
      check(state.first == first);
      check(state.second == (kind < 6 ? second : nullptr));
      if (kind == 7) {
        check(keep_going == !state.throw_now);
        check(state.size == 127 && state.data == second);
      }
    }
    if (kind == 7) {
      state.continue_visiting = false;
      bool keep_going = true;
      check(invoke(*fixture, kind, first, second, &keep_going));
      check(!keep_going);
    }
  }
  check(!boundary::external_bridge_bound() ||
        boundary::external_exception_caught());
}
#endif
