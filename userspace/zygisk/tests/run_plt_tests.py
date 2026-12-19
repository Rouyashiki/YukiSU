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
namespace yukizygisk::hyos { bool original_output_allowed(void **) { return true; } }
constexpr int kSuccess = 0, kFailed = 1;
#define LOGI(...) ((void)0)
#define LOGE(...) ((void)0)
""" + native_source(root / 'userspace/zygisk/core/src') + """
extern "C" int fixture_plt_hook(void *base, const char *symbol, void *callback, void **original) {
  return api_plt_hook(base, symbol, callback, original);
}
extern "C" void fixture_recover_plt() { recover_native_plt(); }
extern "C" bool fixture_retire_plt() {
  yukiconnector::stealth::Operation operation(yukiconnector::stealth::Access::Recover);
  if (!operation) return false;
  bool ok = true;
  for (auto &binding : g_native_plt)
    if (binding->handle.valid()) ok &= yukiplt::unhook(binding->handle).ok();
  return ok;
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
    start = source.index('  yukizygisk::CheckedVector<std::unique_ptr<ModulePltGroup>> groups;',
                         commit)
    # Only copy the local preparation up through the final capacity check.
    prepare = source[start:source.index('  const auto captured =', start)]
    if not prepare.rstrip().endswith('if (!module->plt_groups.try_reserve_extra(groups.size()))\n'
                                     '    return false;'):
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
    links = ['-L' + str(build), '-Wl,-rpath,$ORIGIN', '-Wl,-z,relro', '-Wl,-z,now']
    subprocess.run([*common, '-shared', tests / 'plt_provider.cpp',
                    '-o', build / 'libplt_provider.so'], check=True)
    subprocess.run([*common, '-shared', tests / 'plt_target.cpp', *links,
                    '-lplt_provider', '-o', build / 'libplt_target.so'], check=True)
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
    subprocess.run([*runner, build / 'driver', library, build / 'libplt_target.so'], check=True, timeout=60)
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
