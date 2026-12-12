"""Exercise exception-enabled module DSOs from a no-EH, LTO host DSO."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def run(command):
    subprocess.run([str(arg) for arg in command], check=True)


def function(source, signature):
    start = source.index(signature)
    body = source.index('{', start)
    depth = 1
    end = body + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + '\n'


def build(root, output, compiler, flags, runner):
    output.mkdir(parents=True, exist_ok=True)
    tests = root / 'userspace/zygisk/tests'
    core = root / 'userspace/zygisk/core/src'
    common = [compiler, '-std=c++17', '-O2', '-g', '-fPIC', '-fno-rtti',
              '-fvisibility=hidden', '-fno-stack-protector', '-I' + str(root), *flags]
    link = ['-Wl,-Bsymbolic-functions', '-Wl,--exclude-libs,ALL',
            '-Wl,-z,now', '-Wl,-z,relro', '-static-libstdc++']
    run([*common, '-fexceptions', '-fno-lto', '-c', core / 'module_exceptions.cpp',
         '-o', output / 'boundary.o'])
    run([*common, '-fno-exceptions', '-fno-lto', '-c',
         tests / 'module_exception_lookup.cpp', '-o', output / 'lookup.o'])
    run([*common, '-fexceptions', '-fno-lto', '-shared',
         tests / 'module_exception_fixture.cpp', output / 'lookup.o',
         '-Wl,--wrap=dl_iterate_phdr', '-Wl,--wrap=dl_unwind_find_exidx',
         *link, '-ldl', '-o', output / 'fixture.so'])
    run([*common, '-fno-exceptions', '-flto', '-c', tests / 'module_exception_test.cpp',
         '-o', output / 'host.o'])
    bindings = (core / 'core_bindings.cpp').read_text()
    wrappers = '''#include <climits>
#include <cstdint>
#include <cstring>
#include <elf.h>
#include <link.h>
#include <unwind.h>
#include "userspace/zygisk/core/src/no_exceptions.hpp"
extern "C" __attribute__((visibility("hidden"))) const ElfW(Ehdr) __ehdr_start;
'''
    wrappers += function(bindings, 'bool own_headers(')
    wrappers += 'extern "C" ' + function(bindings, 'int\n__wrap_dl_iterate_phdr(')
    wrappers += '#if defined(__arm__)\nextern "C" ' + function(
        bindings, '_Unwind_Ptr __wrap_dl_unwind_find_exidx(') + '#endif\n'
    wrapper_source = output / 'core_unwind_under_test.cpp'
    wrapper_source.write_text(wrappers)
    run([*common, '-fno-exceptions', '-flto', '-c', wrapper_source,
         '-o', output / 'core_unwind.o'])
    run([*common, '-flto', '-shared', output / 'host.o', output / 'boundary.o',
         output / 'core_unwind.o', '-Wl,--wrap=dl_iterate_phdr',
         '-Wl,--wrap=dl_unwind_find_exidx',
         *link, '-o', output / 'host.so'])
    run([*common, '-fno-exceptions', '-flto', '-DMODULE_EXCEPTION_DRIVER=1',
         tests / 'module_exception_test.cpp', '-static-libstdc++', '-ldl', '-o', output / 'driver'])
    if runner is not None:
        run([*runner, output / 'driver', output / 'fixture.so', output / 'host.so'])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--ndk', type=Path)
    parser.add_argument('--android-sysroot', type=Path)
    parser.add_argument('--bridge64', type=Path)
    parser.add_argument('--bridge32', type=Path)
    args = parser.parse_args()
    if args.android_sysroot and not args.build_dir:
        parser.error('--android-sysroot requires an existing --build-dir')
    root = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='module-exceptions-') as temporary:
        output = args.build_dir.resolve() if args.build_dir else Path(temporary)
        if output.is_relative_to(root):
            parser.error('Build outputs must be outside the checkout')
        if args.android_sysroot:
            for abi, emulator, libraries in [('arm64-v8a', 'qemu-aarch64', 'lib64'),
                                             ('armeabi-v7a', 'qemu-arm', 'lib')]:
                abi_output = output / abi
                run([emulator, '-L', args.android_sysroot, '-E',
                     'LD_LIBRARY_PATH=' + str(args.android_sysroot / libraries),
                     abi_output / 'driver', abi_output / 'fixture.so',
                     abi_output / 'host.so'])
                bridge = args.bridge64 if abi == 'arm64-v8a' else args.bridge32
                if bridge:
                    control = subprocess.run([
                        emulator, '-L', str(args.android_sysroot), '-E',
                        'LD_LIBRARY_PATH=' + str(args.android_sysroot / libraries),
                        str(abi_output / 'driver'), str(abi_output / 'fixture.so'),
                        str(abi_output / 'host.so'), '-'], capture_output=True, text=True)
                    if control.returncode == 0 or 'uncaught exception' not in control.stderr:
                        raise RuntimeError('Invisible Core control did not reproduce unwind failure: '
                                           + control.stderr)
                    print('PASS: invisible Core control reproduces uncaught exception', flush=True)
                    run([emulator, '-L', args.android_sysroot, '-E',
                         'LD_LIBRARY_PATH=' + str(args.android_sysroot / libraries),
                         abi_output / 'driver', abi_output / 'fixture.so',
                         abi_output / 'host.so', bridge])
        elif args.ndk:
            tag = 'windows-x86_64' if os.name == 'nt' else 'linux-x86_64'
            compiler = args.ndk / 'toolchains/llvm/prebuilt' / tag / 'bin' / (
                'clang++.exe' if os.name == 'nt' else 'clang++')
            for abi, target in [('arm64-v8a', 'aarch64-linux-android31'),
                                ('armeabi-v7a', 'armv7a-linux-androideabi31')]:
                build(root, output / abi, compiler, ['--target=' + target], None)
        else:
            build(root, output, os.environ.get('CXX', 'g++'), [], [])


if __name__ == '__main__':
    main()
