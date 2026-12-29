extern "C" int fixture_value();
extern "C" int fixture_second();

extern "C" __attribute__((weak, noinline, visibility("default"))) int
fixture_self_impl() {
  return 29;
}

extern "C" __attribute__((visibility("default"))) void *fixture_scratch =
    nullptr;

extern "C" int fixture_call() { return fixture_value(); }
extern "C" int fixture_call_second() { return fixture_second(); }
extern "C" int fixture_call_self() { return fixture_self_impl(); }
