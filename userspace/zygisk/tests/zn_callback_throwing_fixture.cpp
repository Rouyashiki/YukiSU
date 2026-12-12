#include <cstddef>
#include <new>

struct ZnHyosAppSpecializeArgs;

extern "C" bool zn_throw_symbol_bad_alloc(const char *, void *, size_t,
                                          void *data) {
  if (++*static_cast<int *>(data) == 2)
    throw std::bad_alloc();
  return true;
}

extern "C" bool zn_throw_symbol_foreign(const char *, void *, size_t,
                                        void *data) {
  if (++*static_cast<int *>(data) == 2)
    throw 73;
  return true;
}

namespace {
int specialized_calls = 0;
}

extern "C" void zn_throw_app_specialized(const ZnHyosAppSpecializeArgs *) {
  ++specialized_calls;
  throw 73;
}

extern "C" int zn_throw_app_calls() { return specialized_calls; }
