#pragma once

#include "userspace/zygisk/core/src/module_exceptions.hpp"

struct ModuleExceptionState {
  bool throw_now = false;
  bool continue_visiting = true;
  unsigned calls = 0;
  unsigned module_cleanups = 0;
  unsigned exception_cleanups = 0;
  const void *first = nullptr;
  const void *second = nullptr;
  const char *name = nullptr;
  size_t size = 0;
  void *data = nullptr;
};

struct ModuleExceptionFixture {
  void (*set_state)(ModuleExceptionState *);
  void (*entry)(zygisk::internal::api_table *, _JNIEnv *);
  void (*pre_app)(zygisk::ModuleBase *, zygisk::AppSpecializeArgs *);
  void (*post_app)(zygisk::ModuleBase *, const zygisk::AppSpecializeArgs *);
  void (*pre_server)(zygisk::ModuleBase *, zygisk::ServerSpecializeArgs *);
  void (*post_server)(zygisk::ModuleBase *,
                      const zygisk::ServerSpecializeArgs *);
  void (*on_module_loaded)(void *, const ZygiskNextAPI *);
  void (*on_app_specialized)(const ZnHyosAppSpecializeArgs *);
  bool (*visit_symbol)(const char *, void *, size_t, void *);
};
