#ifdef CALLER_ANCHOR_REENTRANT_PAYLOAD
#include <cstdint>
#include <cstdlib>
#include <cstring>

__attribute__((constructor)) static void caller_anchor_reentrant_init() {
  const char *env = std::getenv("YZ_REENTRANT_LOAD_CB");
  if (env == nullptr || env[0] == '\0')
    return;
  const uintptr_t addr =
      static_cast<uintptr_t>(std::strtoull(env, nullptr, 16));
  if (addr == 0)
    return;
  using CbFn = void (*)();
  CbFn fn = nullptr;
  std::memcpy(&fn, &addr, sizeof(fn));
  fn();
}
#endif
extern "C" int caller_anchor_writable = 7;
extern "C" int caller_anchor_answer() { return caller_anchor_writable + 35; }
