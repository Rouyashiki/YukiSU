"""Exercise native host ownership with private static YukiPLT copies."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

EMBEDDED_FLAGS = ('-fno-exceptions', '-fno-rtti', '-DYUKIPLT_EMBEDDED=1')


def embedded_plt_sources(vendor):
    return sorted((vendor / 'src').glob('*.cpp'))


def native_source(core):
    source = (core / 'yukizncore.cpp').read_text()
    return source[source.index('struct NativePltBinding {'):source.index('int api_inline_hook(')]


def build_companion_test(root, build, compiler, flags, runner):
    build.mkdir(parents=True, exist_ok=True)
    core = root / 'userspace/zygisk/core/src'
    source = (core / 'yukizncore.cpp').read_text()
    (build / 'native_companion_types.inc').write_text(
        source[source.index('struct ModuleHandle {'):source.index('struct InlineHookRecord {')])
    methods = ''.join(source[source.index(begin):source.index(end)] for begin, end in [
        ('bool has_pending_early_report()', 'bool map_from_base('),
        ('int api_connect_companion(', 'const ZygiskNextRuntime *api_get_runtime()'),
        ('bool sync_early_native_reports_once()', 'void *deferred_native_sync_main(')])
    (build / 'native_companion_methods.inc').write_text(methods)
    connector = core.parent.parent / 'third_party/yukiconnector'
    binary = build / 'native_companion_test'
    subprocess.run([*compiler, '-std=c++17', '-O1', '-g', '-pthread',
                    '-DYUKICONNECTOR_STATIC=1', '-DYUKICONNECTOR_HAS_LINKER=1',
                    *flags, *EMBEDDED_FLAGS,
                    '-I' + str(core), '-I' + str(build),
                    '-I' + str(connector / 'include'),
                    '-I' + str(connector / 'third_party/yukiihook/include'),
                    '-I' + str(connector / 'third_party/yukilinker/include'),
                    '-I' + str(connector / 'third_party/yukiplt/include'),
                    root / 'userspace/zygisk/tests/native_companion_test.cpp',
                    '-o', binary], check=True)
    subprocess.run([*runner, binary], check=True, timeout=15)


def build_archive(root, build, compiler, flags, export_lifecycle=False):
    core = root / 'userspace/zygisk/core/src'
    connector = root / 'userspace/zygisk/third_party/yukiconnector'
    vendor = connector / 'third_party/yukiplt'
    adapter = (core / 'linker_runtime.cpp').read_text()
    (build / 'plt_batch.inc').write_text(
        adapter[adapter.index('yukiplt::HookResult hook_batch('):
                adapter.rindex('} // namespace yukizygisk::linker')])
    common = [*compiler, '-std=c++17', '-O1', '-g', '-fPIC', *flags, *EMBEDDED_FLAGS,
              '-fno-builtin-malloc', '-DYUKIZYGISK_REQUIRE_NO_EXCEPTIONS=1',
              '-DYUKIZYGISK_HAS_CORE_BINDINGS=1',
              '-DYUKICONNECTOR_SYSTEM_PHDR_ITERATOR=yukilinker_c_core_system_iterate_phdr',
              '-pthread', '-DYUKICONNECTOR_STATIC=1', '-DYUKICONNECTOR_HAS_LINKER=0',
              '-DYUKICONNECTOR_HAS_PLT=1', '-DYUKICONNECTOR_HAS_IHOOK=0',
              '-DYUKICONNECTOR_ENABLE_RAW_ATFORK=0', '-DYUKIPLT_STATIC=1',
              '-I' + str(root), '-I' + str(core), '-I' + str(build), '-I' + str(connector / 'include'),
              '-I' + str(connector / 'src'), '-I' + str(vendor / 'include'),
              '-I' + str(connector / 'third_party/yukiihook/include'),
              '-I' + str(connector / 'third_party/yukilinker/include')]
    yukilinker = connector / 'third_party/yukilinker'
    connector_sources = sorted((connector / 'src').glob('*.cpp'))
    sources = [*embedded_plt_sources(vendor), *connector_sources,
               core / 'connector_runtime.cpp',
               core / 'process_maps.cpp', yukilinker / 'src/core/core_bindings.cpp',
               root / 'userspace/zygisk/tests/linker_runtime_stub.cpp']
    objects = [build / (('yc_' if source.parent == connector / 'src' else '') + source.stem + '.o')
               for source in sources]
    def compile_one(pair):
        source, output = pair
        visibility = 'default' if export_lifecycle and source.name == 'stealth_session.cpp' else 'hidden'
        subprocess.run([*common, '-fvisibility=' + visibility, '-fvisibility-inlines-hidden',
                        '-c', source, '-o', output], check=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(compile_one, zip(sources, objects)))
    return common, objects


def build_backend(root, build, compiler, flags):
    common, objects = build_archive(root, build, compiler, flags, export_lifecycle=True)
    source = """#include <yukiconnector.hpp>
#include <algorithm>
#include <memory>
#include "connector_runtime.hpp"
#include "linker_runtime.hpp"
namespace yukizygisk::hyos {
bool original_output_allowed(void **);
}
constexpr int kSuccess = 0, kFailed = 1;
uintptr_t g_loader_base = 0;
#define LOGI(...) ((void)0)
#define LOGE(...) ((void)0)
""" + native_source(root / 'userspace/zygisk/core/src') + """
namespace yukizygisk::hyos {
bool original_output_allowed(void **) {
  if (g_native_plt.empty() || !g_native_plt[0]->handle.valid())
    return true;
  yukiplt::SlotReport slot{};
  size_t count = 0;
  return yukiplt::query_cached(yukiconnector::stealth::maps_cache(),
                               g_native_plt[0]->handle, &slot, 1, &count)
      .ok();
}
}
extern "C" void fixture_invalidate_maps_cache() {
  (void)yukiconnector::stealth::maps_cache().invalidate();
}
extern "C" int fixture_plt_hook(void *base, const char *symbol, void *callback, void **original) {
  return api_plt_hook(base, symbol, callback, original);
}
extern "C" void fixture_recover_plt() { recover_native_plt(); }
extern "C" uintptr_t fixture_first_slot() {
  if (g_native_plt.empty() || !g_native_plt[0]->handle.valid()) return 0;
  yukiplt::SlotReport slot{};
  size_t count = 0;
  return yukiplt::query(g_native_plt[0]->handle, &slot, 1, &count).ok() && count > 0
             ? slot.address
             : 0;
}
extern "C" bool fixture_retire_plt() {
  {
    yukiconnector::stealth::Operation operation(yukiconnector::stealth::Access::Recover);
    if (!operation) return false;
    bool ok = true;
    for (auto &binding : g_native_plt)
      if (binding->handle.valid()) ok &= yukiplt::unhook(binding->handle).ok();
    if (!ok) return false;
  }
  yukiconnector::stealth::Operation retire(yukiconnector::stealth::Access::Retire);
  if (!retire || !yukizygisk::connector::shutdown_stealth()) return false;
  retire.seal();
  yukizygisk::CheckedVector<std::unique_ptr<NativePltBinding>>().swap(g_native_plt);
  yukiconnector::unwind_bridge::trim_idle_storage();
  return yukizygisk::connector::trim_idle_storage();
}
"""
    (build / 'native_host.cpp').write_text(source)
    subprocess.run([*common, '-shared', build / 'native_host.cpp', *objects, '-ldl',
                    '-Wl,--wrap=pthread_key_create', '-Wl,--wrap=pthread_key_delete',
                    '-Wl,-z,now', '-Wl,-Bsymbolic-functions',
                    '-o', build / 'libyz_plt_backend.so'], check=True)


def callback_barrier_arch(compiler, flags):
    joined = ' '.join(map(str, [*compiler, *flags]))
    if 'aarch64' in joined:
        return 'arm64'
    if 'arm-linux' in joined or 'armv7' in joined:
        return 'arm32'
    return 'x86'


def build_callback_objects(root, build, compiler, flags):
    yukilinker = root / 'userspace/zygisk/third_party/yukiconnector/third_party/yukilinker'
    objects = []
    for source in (
            yukilinker / 'src/runtime/module_exception_bridge.cpp',
            root / 'userspace/zygisk/tests/zn_callback_throwing_fixture.cpp'):
        output = build / (source.stem + '.o')
        subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags,
                        '-fexceptions', '-fno-rtti', '-fno-lto',
                        '-I' + str(yukilinker / 'include'),
                        '-c', source, '-o', output], check=True)
        objects.append(output)
    barrier = build / 'call_barrier.o'
    subprocess.run([*compiler, '-fPIC', *flags, '-c',
                    yukilinker / 'src/arch' / callback_barrier_arch(compiler, flags) / 'call_barrier.S',
                    '-o', barrier], check=True)
    objects.append(barrier)
    return objects


def build_symbol_table_test(root, build, compiler, flags, runner):
    connector = root / 'userspace/zygisk/third_party/yukiconnector'
    test = build / 'zn_symbol_table_test'
    objects = build_callback_objects(root, build, compiler, flags)
    subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags, '-fno-exceptions',
                    '-fno-rtti', '-UNDEBUG', '-DYUKICONNECTOR_HAS_LINKER=0',
                    '-DYUKICONNECTOR_HAS_PLT=0', '-DYUKICONNECTOR_HAS_IHOOK=1',
                    '-I' + str(root), '-I' + str(connector / 'include'),
                    '-I' + str(connector / 'third_party/yukiihook/include'),
                    '-I' + str(connector / 'third_party/yukilinker/include'),
                    root / 'userspace/zygisk/tests/zn_symbol_table_test.cpp',
                    *objects, '-o', test], check=True)
    subprocess.run([*runner, test], check=True, timeout=15)


def build_hyos_callback_test(root, build, compiler, flags, runner):
    connector = root / 'userspace/zygisk/third_party/yukiconnector'
    test = build / 'hyos_callback_test'
    objects = build_callback_objects(root, build, compiler, flags)
    subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags,
                    '-fno-exceptions', '-fno-rtti', '-ffunction-sections',
                    '-fdata-sections', '-Wl,--gc-sections', '-UNDEBUG',
                    '-DYUKIZYGISK_REQUIRE_NO_EXCEPTIONS=1',
                    '-DYUKICONNECTOR_HAS_LINKER=0', '-DYUKICONNECTOR_HAS_PLT=1',
                    '-DYUKICONNECTOR_HAS_IHOOK=0', '-DYUKIPLT_STATIC=1',
                    '-DYUKIPLT_EMBEDDED=1', '-I' + str(root),
                    '-I' + str(root / 'userspace/zygisk/include'),
                    '-I' + str(connector / 'include'),
                    '-I' + str(connector / 'third_party/yukiplt/include'),
                    '-I' + str(connector / 'third_party/yukilinker/include'),
                    root / 'userspace/zygisk/tests/hyos_callback_test.cpp',
                    *objects, '-o', test], check=True)
    subprocess.run([*runner, test], check=True, timeout=15)


def build_plt_results_test(root, build, compiler, flags, runner):
    core = root / 'userspace/zygisk/core/src'
    plt_include = root / 'userspace/zygisk/third_party/yukiconnector/third_party/yukiplt/include'
    for mode, options in (
            ('embedded', EMBEDDED_FLAGS),
            ('sdk', ['-fno-exceptions', '-fno-rtti']),
            ('host_exceptions', ['-fexceptions'])):
        plt_results = build / ('plt_results_' + mode)
        subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags, *options,
                        '-UNDEBUG', '-DYUKIPLT_STATIC=1', '-I' + str(root),
                        '-I' + str(core), '-I' + str(plt_include),
                        root / 'userspace/zygisk/tests/plt_results_test.cpp',
                        '-o', plt_results], check=True)
        subprocess.run([*runner, plt_results], check=True, timeout=15)


def build_request_storage_test(root, build, compiler, flags, runner):
    build.mkdir(parents=True, exist_ok=True)
    zygisk = root / 'userspace/zygisk'
    source = (zygisk / 'core/src/core.cpp').read_text()
    types = source[source.index('struct ModulePltRequest {'):source.index('struct Module {')]
    same = source.index('bool same_module_image(')
    (build / 'request_storage_types.inc').write_text(
        types + source[same:source.index('\n}', same) + 2] + '\n')
    commit = source.index('bool api_plt_hook_commit()')
    start = source.index('  struct StagedChain {', commit)
    # Only copy the local preparation up through the final capacity check.
    prepare = source[start:source.index('  const auto captured =', start)]
    if not prepare.rstrip().endswith('g_zygisk_plt[item.index]->chain.swap(item.nodes);'):
        raise ValueError('Unexpected end of request storage preparation')
    (build / 'request_storage_prepare.inc').write_text(prepare)
    binary = build / 'request_storage_test'
    subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags, *EMBEDDED_FLAGS,
                    '-DYUKIPLT_STATIC=1', '-DYUKIZYGISK_REQUIRE_NO_EXCEPTIONS=1',
                    '-fno-builtin-malloc', '-fno-builtin-free',
                    '-Wl,--wrap=malloc', '-Wl,--wrap=free',
                    '-I' + str(root), '-I' + str(build),
                    '-I' + str(zygisk / 'third_party/yukiconnector/third_party/yukiplt/include'),
                    zygisk / 'tests/request_storage_test.cpp', '-o', binary], check=True)
    subprocess.run([*runner, binary], check=True, timeout=15)


def build_storage_tests(root, build, compiler, flags, runner):
    build.mkdir(parents=True, exist_ok=True)
    core = root / 'userspace/zygisk/core/src'
    storage_flags = ['-std=c++17', '-O1', '-g', *flags, '-fno-exceptions',
                     '-fno-rtti', '-UNDEBUG', '-fno-builtin-malloc', '-Wl,--wrap=malloc']
    phdr_test = build / 'core_phdr_test'
    subprocess.run([*compiler, '-std=c++17', '-O1', '-g', *flags,
                    '-fno-exceptions', '-fno-rtti', '-UNDEBUG',
                    root / 'userspace/zygisk/tests/core_phdr_test.cpp',
                    '-o', phdr_test], check=True)
    subprocess.run([*runner, phdr_test], check=True, timeout=15)
    storage_test = build / 'checked_storage_test'
    subprocess.run([*compiler, *storage_flags, '-I' + str(root), '-pthread',
                    '-fno-builtin-posix_memalign', '-Wl,--wrap=posix_memalign',
                    root / 'userspace/zygisk/tests/checked_storage_test.cpp',
                    '-o', storage_test], check=True)
    subprocess.run([*runner, storage_test], check=True, timeout=15)
    bitmap_test = build / 'checked_bitmap_test'
    subprocess.run([*compiler, *storage_flags, '-I' + str(root),
                    root / 'userspace/zygisk/tests/checked_bitmap_test.cpp',
                    '-o', bitmap_test], check=True)
    subprocess.run([*runner, bitmap_test], check=True, timeout=15)
    batch_test = build / 'batch_storage_test'
    subprocess.run([*compiler, *storage_flags, '-I' + str(root),
                    root / 'userspace/zygisk/tests/batch_storage_test.cpp',
                    '-o', batch_test], check=True)
    subprocess.run([*runner, batch_test], check=True, timeout=15)
    owners_test = build / 'checked_owners_test'
    plt_include = root / 'userspace/zygisk/third_party/yukiconnector/third_party/yukiplt/include'
    subprocess.run([*compiler, *storage_flags, '-I' + str(root), '-I' + str(plt_include),
                    root / 'userspace/zygisk/tests/checked_owners_test.cpp',
                    '-o', owners_test], check=True)
    subprocess.run([*runner, owners_test], check=True, timeout=15)
    build_request_storage_test(root, build, compiler, flags, runner)
    build_plt_results_test(root, build, compiler, flags, runner)
    build_symbol_table_test(root, build, compiler, flags, runner)
    build_hyos_callback_test(root, build, compiler, flags, runner)
    maps_test = build / 'process_maps_test'
    subprocess.run([*compiler, *storage_flags,
                    '-I' + str(core), root / 'userspace/zygisk/tests/process_maps_test.cpp',
                    core / 'process_maps.cpp', '-Wl,--wrap=fopen',
                    '-Wl,--wrap=fopen64', '-o', maps_test], check=True)
    subprocess.run([*runner, maps_test], check=True, timeout=15)
    build_companion_test(root, build, compiler, flags, runner)


def build_tests(root, build, compiler, flags, runner):
    build_storage_tests(root, build, compiler, flags, runner)
    core = root / 'userspace/zygisk/core/src'
    tests = Path(__file__).parent
    module = (core / 'core.cpp').read_text()
    declarations = module[module.index('struct ModulePltRequest {'):module.index('struct Module {')]
    methods = module[module.index('bool same_module_image('):module.index('void quarantine_module(')]
    (build / 'module_plt_types.inc').write_text(declarations)
    (build / 'module_plt_methods.inc').write_text(methods)
    common, objects = build_archive(root, build, compiler, flags)
    links = ['-L' + str(build), '-Wl,-rpath,$ORIGIN', '-Wl,-z,relro', '-Wl,-z,now',
             '-Wl,-z,max-page-size=16384']
    subprocess.run([*common, '-shared', tests / 'plt_provider.cpp',
                    '-o', build / 'libplt_provider.so'], check=True)
    subprocess.run([*common, '-shared', tests / 'plt_target.cpp', *links,
                    '-lplt_provider', '-o', build / 'libplt_target.so'], check=True)
    subprocess.run([*common, '-shared', tests / 'plt_target.cpp', *links,
                    '-lplt_provider', '-o', build / 'libplt_target_ephemeral.so'], check=True)
    (build / 'entry.cpp').write_text('int fixture_main(int, char **); extern "C" int run_test(int n, char **v) { return fixture_main(n,v); }')
    (build / 'driver.cpp').write_text('''#include <dlfcn.h>
#include <cassert>
#include <pthread.h>
#include <unistd.h>
void external_handler() {
  pthread_key_t key;
  if (pthread_key_create(&key, nullptr) || pthread_key_delete(key)) _exit(91);
}
int main(int n, char **v) {
  assert(pthread_atfork(external_handler, external_handler, external_handler) == 0);
  auto h = dlopen(v[1], RTLD_NOW);
  assert(h);
  auto f = (int(*)(int, char **))dlsym(h, "run_test");
  assert(f);
  return f(n-1, v+1);
}
''')
    subprocess.run([*common, build / 'driver.cpp', '-ldl', '-o', build / 'driver'], check=True)
    library = build / 'plt_state_test.so'
    wrapping = ['-Wl,--wrap=mprotect', '-Wl,--wrap=open', '-Wl,--wrap=open64',
                '-Wl,--wrap=getpid', '-Wl,--wrap=clock_gettime',
                '-Wl,--wrap=__clock_gettime64',
                '-Wl,--wrap=pthread_key_create', '-Wl,--wrap=pthread_key_delete',
                '-Wl,--wrap=malloc']
    subprocess.run([*common, *wrapping, '-shared', '-Dmain=fixture_main', '-I' + str(build),
                    tests / 'plt_state_test.cpp', build / 'entry.cpp', *objects, *links,
                    '-Wl,-Bsymbolic-functions', '-ldl', '-o', library], check=True)
    subprocess.run([*runner, build / 'driver', library, build / 'libplt_target.so',
                    build / 'libplt_target_ephemeral.so'], check=True, timeout=60)
    build_backend(root, build, compiler, flags)
    (build / 'native_plt_test.cpp').write_text('''#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
int (*g_orig)() = nullptr;
int (*g_prev)() = nullptr;
int hook_one() { return g_orig() + 25; }
int hook_two() { return g_prev() + 100; }
} // namespace

int main(int argc, char **argv) {
  assert(argc == 4);
  void *backend = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  assert(backend != nullptr);
  auto plt_hook = reinterpret_cast<int (*)(void *, const char *, void *, void **)>(
      dlsym(backend, "fixture_plt_hook"));
  auto first_slot = reinterpret_cast<uintptr_t (*)()>(dlsym(backend, "fixture_first_slot"));
  auto invalidate_cache = reinterpret_cast<void (*)()>(dlsym(backend, "fixture_invalidate_maps_cache"));
  auto retire_plt = reinterpret_cast<bool (*)()>(dlsym(backend, "fixture_retire_plt"));
  assert(plt_hook != nullptr && first_slot != nullptr && invalidate_cache != nullptr &&
         retire_plt != nullptr);

  // Hook an ephemeral system DSO, dlclose it without unhooking, and ensure
  // subsequent hooks on live DSOs succeed without bricking capture_maps().
  {
    void *ephemeral = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
    assert(ephemeral != nullptr);
    auto eph_call = reinterpret_cast<int (*)()>(dlsym(ephemeral, "fixture_call"));
    assert(eph_call != nullptr && eph_call() == 17);
    Dl_info eph_info{};
    assert(dladdr(reinterpret_cast<void *>(eph_call), &eph_info) != 0 && eph_info.dli_fbase != nullptr);
    assert(plt_hook(eph_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_orig)) == 0);
    assert(g_orig != nullptr && eph_call() == 42);
    g_orig = nullptr;
    const uintptr_t eph_bias = reinterpret_cast<uintptr_t>(eph_info.dli_fbase);
    assert(dlclose(ephemeral) == 0);
    struct EphScan { uintptr_t bias; bool found; } scan{eph_bias, false};
    dl_iterate_phdr([](dl_phdr_info *info, size_t, void *data) {
      auto *s = static_cast<EphScan *>(data);
      if (static_cast<uintptr_t>(info->dlpi_addr) == s->bias) s->found = true;
      return 0;
    }, &scan);
    assert(!scan.found);
    // Reloading at the same VMA (ABA) must retire the stale binding and allow
    // re-hooking on the freshly loaded instance.
    ephemeral = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
    assert(ephemeral != nullptr);
    eph_call = reinterpret_cast<int (*)()>(dlsym(ephemeral, "fixture_call"));
    assert(eph_call != nullptr && eph_call() == 17);
    assert(dladdr(reinterpret_cast<void *>(eph_call), &eph_info) != 0 &&
           eph_info.dli_fbase != nullptr);
    assert(plt_hook(eph_info.dli_fbase, "fixture_value",
                    reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_orig)) == 0);
    assert(g_orig != nullptr && eph_call() == 42);
    g_orig = nullptr;
    assert(dlclose(ephemeral) == 0);
  }

  void *target = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
  assert(target != nullptr);
  auto call = reinterpret_cast<int (*)()>(dlsym(target, "fixture_call"));
  assert(call != nullptr && call() == 17);
  Dl_info info{};
  assert(dladdr(reinterpret_cast<void *>(call), &info) != 0 && info.dli_fbase != nullptr);

  // Missing symbol fails cleanly on single-ELF ZN pltHook.
  assert(plt_hook(info.dli_fbase, "fixture_missing", reinterpret_cast<void *>(hook_one), nullptr) != 0);
  assert(call() == 17);

  // Initial hook + idempotent re-hook with reused output pointer.
  void *reused_out = nullptr;
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                  reinterpret_cast<void **>(&g_orig)) == 0);
  assert(g_orig != nullptr && call() == 42);
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                  &reused_out) == 0);
  assert(reused_out == reinterpret_cast<void *>(g_orig) && call() == 42);
  // Chaining with an output pointer recorded during an idempotent re-call must
  // be rejected so hook_one's original pointer cannot be overwritten.
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_two),
                  &reused_out) != 0);
  assert(reused_out == reinterpret_cast<void *>(g_orig) && call() == 42);

  // Chain second hook on top after invalidating maps cache (verifies capture_maps runs before
  // hyos::original_output_allowed).
  invalidate_cache();
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_two),
                  reinterpret_cast<void **>(&g_prev)) == 0);
  assert(g_prev == hook_one && call() == 142);

  // Intermediate rollback to hook_one must reject overwriting hook_one's
  // recorded original slot (&reused_out), and succeed with a fresh output slot.
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(g_prev),
                  &reused_out) != 0);
  assert(reused_out == reinterpret_cast<void *>(g_orig) && call() == 142);
  void *rollback_out = nullptr;
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(g_prev),
                  &rollback_out) == 0);
  assert(rollback_out == reinterpret_cast<void *>(hook_two) && call() == 42);

  // Aliasing a live GOT slot as original must fail on idempotent and baseline unhook paths.
  const uintptr_t live_slot = first_slot();
  assert(live_slot != 0);
  auto **aliased_out = reinterpret_cast<void **>(live_slot);
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                  aliased_out) != 0);
  assert(call() == 42);
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(g_orig),
                  aliased_out) != 0);
  assert(call() == 42);

  // Drifted baseline unhook must fail cleanly without wedging g_pending_recoveries.
  {
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void *slot_page = reinterpret_cast<void *>(live_slot & ~(ps - 1));
    assert(mprotect(slot_page, ps, PROT_READ | PROT_WRITE) == 0);
    __atomic_store_n(reinterpret_cast<void **>(live_slot),
                     reinterpret_cast<void *>(hook_two), __ATOMIC_RELEASE);
    assert(mprotect(slot_page, ps, PROT_READ) == 0);
    assert(plt_hook(info.dli_fbase, "fixture_value",
                    reinterpret_cast<void *>(g_orig), &reused_out) != 0);
    void *second_orig = nullptr;
    assert(plt_hook(info.dli_fbase, "fixture_second",
                    reinterpret_cast<void *>(hook_one), &second_orig) == 0);
    assert(second_orig != nullptr);
    assert(plt_hook(info.dli_fbase, "fixture_second", second_orig, nullptr) == 0);
    assert(mprotect(slot_page, ps, PROT_READ | PROT_WRITE) == 0);
    __atomic_store_n(reinterpret_cast<void **>(live_slot),
                     reinterpret_cast<void *>(hook_one), __ATOMIC_RELEASE);
    assert(mprotect(slot_page, ps, PROT_READ) == 0);
  }

  // Baseline unhook back to original symbol target.
  assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(g_orig),
                  &reused_out) == 0);
  assert(reused_out == reinterpret_cast<void *>(hook_one) && call() == 17);

  // Cross-binding shared original slot protection in native ZN pltHook:
  // hooking two DSOs sharing &g_orig must reject unhooking or chaining one
  // when passing &g_orig as output while the sibling binding stays active.
  {
    void *peer = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
    assert(peer != nullptr);
    auto peer_call = reinterpret_cast<int (*)()>(dlsym(peer, "fixture_call"));
    assert(peer_call != nullptr && peer_call() == 17);
    Dl_info peer_info{};
    assert(dladdr(reinterpret_cast<void *>(peer_call), &peer_info) != 0 &&
           peer_info.dli_fbase != nullptr);
    g_orig = nullptr;
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_orig)) == 0);
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_orig)) == 0);
    assert(g_orig != nullptr && call() == 42 && peer_call() == 42);
    auto *const saved_orig = g_orig;
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(saved_orig),
                    reinterpret_cast<void **>(&g_orig)) != 0);
    assert(g_orig == saved_orig && call() == 42 && peer_call() == 42);
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_two),
                    reinterpret_cast<void **>(&g_orig)) != 0);
    assert(g_orig == saved_orig && call() == 42 && peer_call() == 42);
    // Cross-symbol fresh hook reusing &g_orig must be rejected without clobbering.
    assert(plt_hook(info.dli_fbase, "fixture_second", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_orig)) != 0);
    assert(g_orig == saved_orig && call() == 42 && peer_call() == 42);
    // Fresh hook on peer reusing info's chained &g_prev (both cross-symbol and
    // same-symbol after peer unhooks) must be rejected without clobbering.
    g_prev = nullptr;
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_two),
                    reinterpret_cast<void **>(&g_prev)) == 0);
    assert(g_prev == hook_one && call() == 142);
    assert(plt_hook(peer_info.dli_fbase, "fixture_second", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_prev)) != 0);
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(saved_orig),
                    nullptr) == 0);
    assert(peer_call() == 17);
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    reinterpret_cast<void **>(&g_prev)) != 0);
    assert(g_prev == hook_one && call() == 142 && peer_call() == 17);
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(saved_orig),
                    nullptr) == 0);
    assert(call() == 17 && peer_call() == 17);

    // Shared original output aliasing a writable target slot in a second DSO
    // must be rejected upfront via kOutputAlias without mutating that slot.
    void *probe_orig = nullptr;
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    &probe_orig) == 0);
    const uintptr_t peer_slot = first_slot();
    assert(peer_slot != 0 && probe_orig != nullptr);
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", probe_orig, nullptr) == 0);
    assert(peer_call() == 17);
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void *peer_slot_page = reinterpret_cast<void *>(peer_slot & ~(ps - 1));
    assert(mprotect(peer_slot_page, ps, PROT_READ | PROT_WRITE) == 0);
    auto **peer_slot_out = reinterpret_cast<void **>(peer_slot);
    assert(plt_hook(info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_one),
                    peer_slot_out) == 0);
    assert(call() == 42 && peer_call() == 17);
    assert(plt_hook(peer_info.dli_fbase, "fixture_value", reinterpret_cast<void *>(hook_two),
                    peer_slot_out) != 0);
    assert(call() == 42 && peer_call() == 17);
    assert(mprotect(peer_slot_page, ps, PROT_READ) == 0);
    assert(plt_hook(info.dli_fbase, "fixture_value", probe_orig, nullptr) == 0);
    assert(call() == 17 && peer_call() == 17);
    assert(dlclose(peer) == 0);
  }

  // Re-hook via page-rounded executable VMA start from /proc/self/maps, then retire.
  uintptr_t rx_vma_start = 0;
  if (FILE *fp = std::fopen("/proc/self/maps", "re")) {
    char line[1024];
    const auto call_addr = reinterpret_cast<uintptr_t>(call);
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
      unsigned long start = 0, end = 0;
      char perms[8]{};
      if (std::sscanf(line, "%lx-%lx %4s", &start, &end, perms) == 3 &&
          std::strchr(perms, 'x') != nullptr && call_addr >= start && call_addr < end) {
        rx_vma_start = static_cast<uintptr_t>(start);
        break;
      }
    }
    std::fclose(fp);
  }
  assert(rx_vma_start != 0);
  assert(plt_hook(reinterpret_cast<void *>(rx_vma_start), "fixture_value",
                  reinterpret_cast<void *>(hook_one), &reused_out) == 0);
  assert(call() == 42);
  assert(retire_plt() && call() == 17);
  assert(dlclose(target) == 0);
  assert(dlclose(backend) == 0);
  return 0;
}
''')
    native_plt_bin = build / 'native_plt_test'
    subprocess.run([*common, build / 'native_plt_test.cpp', '-ldl', '-o', native_plt_bin], check=True)
    subprocess.run([*runner, native_plt_bin, build / 'libyz_plt_backend.so', build / 'libplt_target.so',
                    build / 'libplt_target_ephemeral.so'],
                   check=True, timeout=30)
    if not runner:
        connector = root / 'userspace/zygisk/third_party/yukiconnector'
        relro_flags = [f for f in flags if not f.startswith('-fsanitize')]
        relro_base = [*compiler, '-std=c++17', '-O1', '-g', '-fPIC', *relro_flags]
        subprocess.run([*relro_base, '-shared', tests / 'plt_provider.cpp',
                        '-Wl,-z,relro', '-Wl,-z,now',
                        '-o', build / 'librelro_cow_provider.so'], check=True)
        subprocess.run([*relro_base, '-shared', tests / 'plt_target.cpp',
                        '-L' + str(build), '-Wl,-rpath,$ORIGIN',
                        '-Wl,-z,relro', '-Wl,-z,now',
                        '-lrelro_cow_provider',
                        '-o', build / 'librelro_cow_fixture.so'], check=True)
        for dso in ('librelro_cow_provider.so', 'librelro_cow_fixture.so'):
            fd = os.open(build / dso, os.O_RDONLY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        plt_objects = [build / (source.stem + '.o')
                       for source in embedded_plt_sources(connector / 'third_party/yukiplt')]
        plt_objects.append(build / 'process_maps.o')
        ihook = connector / 'third_party/yukiihook'
        ihook_defs = [
            '-DYUKIIHOOK_STATIC=1', '-DYUKIIHOOK_BUILDING=1', '-DYUKIIHOOK_PROFILE_LITE=1',
            '-DYUKIIHOOK_ENABLE_SYMBOL_HOOK=0',
            '-DYUKIIHOOK_ENABLE_SYMBOL_RESOLVER=1',
            '-DYUKIIHOOK_ENABLE_DEBUGDATA_XZ=1',
            '-DYUKIIHOOK_ENABLE_BACKTRACER=0', '-DYUKIIHOOK_ENABLE_PATTERN_SCAN=0',
            '-DYUKIIHOOK_ENABLE_LISTENER=0', '-DYUKIIHOOK_ENABLE_INSTRUMENT=0',
            '-DYUKIIHOOK_ENABLE_SLOT_INTERCEPTOR=0', '-DYUKIIHOOK_ENABLE_TRAP_FALLBACK=0',
            '-DYUKIIHOOK_ENABLE_SVE_PRESERVE=0', '-DYUKIIHOOK_ENABLE_RECORDER=0',
            '-DYUKIIHOOK_ENABLE_DWARF_SHADOW_UNWIND=0', '-DYUKIIHOOK_ENABLE_SIG_GUARD=0',
            '-DYUKIIHOOK_ENABLE_PTHREAD_TSD=0', '-DYUKIIHOOK_ENABLE_RAW_ATFORK=0',
            '-DYUKIIHOOK_ENABLE_VMA_NAMING=0',
        ]
        ihook_sources = [s for s in sorted((ihook / 'src').rglob('*.cpp'))
                         if s.parent.name != 'symbol']
        ihook_objects = [build / ('yh_' + s.stem + '.o') for s in ihook_sources]
        ihook_cmd = [*compiler, '-std=c++17', '-O1', '-g', '-fPIC', '-fno-exceptions',
                     '-fno-rtti', '-pthread', *relro_flags, *ihook_defs,
                     '-I' + str(ihook / 'include'), '-I' + str(ihook / 'src')]
        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(
                lambda pair: subprocess.run([*ihook_cmd, '-c', pair[0], '-o', pair[1]], check=True),
                zip(ihook_sources, ihook_objects)))
        relro_test = build / 'relro_cow_test'
        subprocess.run([*common, '-DYUKIIHOOK_STATIC=1',
                        '-I' + str(root), '-I' + str(root / 'kernel'),
                        tests / 'relro_cow_test.cpp',
                        root / 'userspace/zygisk/endpoint.cpp',
                        *plt_objects, *ihook_objects, '-Wl,-rpath,$ORIGIN', '-ldl',
                        '-o', relro_test], check=True)
        subprocess.run([str(relro_test), str(build / 'librelro_cow_fixture.so')],
                       check=True, timeout=30)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--qemu', action='store_true')
    parser.add_argument('--storage-only', action='store_true',
                        help='Run the standalone storage, result and symbol table checks only.')
    args = parser.parse_args()
    suite = build_storage_tests if args.storage_only else build_tests
    root = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='yz-yukiplt-') as temporary:
        suite(root, Path(temporary) / 'host', [os.environ.get('CXX', 'clang++')],
              ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'], [])
        if args.qemu:
            for arch, target in [('aarch64', 'aarch64-linux-gnu'), ('arm', 'arm-linux-gnueabihf')]:
                namespace = []
                if arch == 'arm' and not args.storage_only:
                    namespace = ['unshare', '-Urpf', '--mount-proc']
                suite(root, Path(temporary) / arch, [target + '-g++'], [],
                      [*namespace, 'qemu-' + arch, '-L', '/usr/' + target])


if __name__ == '__main__':
    main()
