"""Exercise production caller selection and linker parsing without a device."""

import argparse
import os
import subprocess
from pathlib import Path

def function(source, signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def run(command, **kwargs):
    print('+', ' '.join(map(str, command)), flush=True)
    subprocess.run(list(map(str, command)), check=True, **kwargs)


def replace_exact(text, old, new, label):
    if text.count(old) != 1:
        raise RuntimeError(f'Expected exactly 1 match for {label}, found {text.count(old)}')
    return text.replace(old, new, 1)


def generate(bionic, build):
    linker_src = (bionic / 'linker_syms.cpp').read_text()
    linker_body = linker_src[linker_src.index('namespace yukilinker::bionic::detail {'):]
    (build / 'caller_linker_under_test.inc').write_text(
        linker_body.replace('bool resolve_loader(', 'bool checked_resolve(', 1))
    anchor_src = (bionic / 'caller_anchor.cpp').read_text()
    anchor_body = anchor_src[anchor_src.index('namespace yukilinker::bionic::detail {'):]
    anchor_body = replace_exact(
        anchor_body,
        'YUKILINKER_NO_CFI_ICALL void call_api_set_16kb_appcompat(set_16kb_appcompat_fn fn,\n'
        '                                                         bool enable) noexcept {\n'
        '  fn(enable);\n'
        '}',
        'YUKILINKER_NO_CFI_ICALL void call_api_set_16kb_appcompat(set_16kb_appcompat_fn fn,\n'
        '                                                         bool enable) noexcept {\n'
        '#ifdef CALLER_ANCHOR_HOST_COMPAT_HOOK\n'
        '  (void)fn;\n'
        '  fixture_set_appcompat(enable);\n'
        '#else\n'
        '  fn(enable);\n'
        '#endif\n'
        '}',
        'call_api_set_16kb_appcompat')
    anchor_body = replace_exact(
        anchor_body,
        'bool is_16kb_appcompat_fatal_policy() noexcept {\n',
        'bool is_16kb_appcompat_fatal_policy() noexcept {\n'
        '#ifdef CALLER_ANCHOR_HOST_COMPAT_HOOK\n'
        '  if (fixture_host_compat_active) return fixture_fatal_appcompat_policy;\n'
        '#endif\n',
        'is_16kb_appcompat_fatal_policy')
    orig_lookup = (
        '  ProcMaps maps;\n'
        '  if (!scan_proc_maps(maps) || maps.empty()) return false;\n'
        '\n'
        '  LinkerSyms dynsym;\n'
        '  yukilinker_c_bionic_failure sym_failure{};\n'
        '  if (!dynsym.init_runtime(maps, sym_failure)) return false;\n'
        '  yukilinker_c_bionic_object linker_obj{};\n'
        '  if (!dynsym.runtime_object(linker_obj) ||\n'
        '      !same_identity(linker_obj.identity, result.context.api.linker.identity))\n'
        '    return false;\n'
        '  uint64_t sym_offset = 0;\n'
        '  const uintptr_t set_fn_addr =\n'
        '      dynsym.find_exact("__loader_android_set_16kb_appcompat_mode", sym_offset);\n'
        '  if (set_fn_addr == 0) return false;\n'
        '  const auto set_appcompat = reinterpret_cast<set_16kb_appcompat_fn>(set_fn_addr);\n'
        '\n'
        '  pthread_mutex_t* dl_mutex = nullptr;\n'
        '  const uint8_t* compat_flag = nullptr;\n'
        '  LinkerSyms symtab;\n'
        '  if (symtab.init()) {\n'
        '    uintptr_t mutex_addr = symtab.find("__dl__ZL10g_dl_mutex");\n'
        '    if (mutex_addr == 0) mutex_addr = symtab.find("__dl_g_dl_mutex");\n'
        '    dl_mutex = reinterpret_cast<pthread_mutex_t*>(mutex_addr);\n'
        '    compat_flag =\n'
        '        reinterpret_cast<const uint8_t*>(symtab.find("__dl__ZL24g_enable_16kb_app_compat"));\n'
        '  }\n'
    )
    hooked_lookup = (
        '  set_16kb_appcompat_fn set_appcompat = nullptr;\n'
        '  pthread_mutex_t* dl_mutex = nullptr;\n'
        '  const uint8_t* compat_flag = nullptr;\n'
        '#ifdef CALLER_ANCHOR_HOST_COMPAT_HOOK\n'
        '  if (fixture_host_compat_active) {\n'
        '    set_appcompat = reinterpret_cast<set_16kb_appcompat_fn>(fixture_set_appcompat);\n'
        '    dl_mutex = fixture_dl_mutex_ptr;\n'
        '    compat_flag = fixture_compat_flag_ptr;\n'
        '    fixture_open_compat_fn = open_with_16kb_appcompat;\n'
        '  } else\n'
        '#endif\n'
        '  {\n'
        '    ProcMaps maps;\n'
        '    if (!scan_proc_maps(maps) || maps.empty()) return false;\n'
        '\n'
        '    LinkerSyms dynsym;\n'
        '    yukilinker_c_bionic_failure sym_failure{};\n'
        '    if (!dynsym.init_runtime(maps, sym_failure)) return false;\n'
        '    yukilinker_c_bionic_object linker_obj{};\n'
        '    if (!dynsym.runtime_object(linker_obj) ||\n'
        '        !same_identity(linker_obj.identity, result.context.api.linker.identity))\n'
        '      return false;\n'
        '    uint64_t sym_offset = 0;\n'
        '    const uintptr_t set_fn_addr =\n'
        '        dynsym.find_exact("__loader_android_set_16kb_appcompat_mode", sym_offset);\n'
        '    if (set_fn_addr == 0) return false;\n'
        '    set_appcompat = reinterpret_cast<set_16kb_appcompat_fn>(set_fn_addr);\n'
        '\n'
        '    LinkerSyms symtab;\n'
        '    if (symtab.init()) {\n'
        '      uintptr_t mutex_addr = symtab.find("__dl__ZL10g_dl_mutex");\n'
        '      if (mutex_addr == 0) mutex_addr = symtab.find("__dl_g_dl_mutex");\n'
        '      dl_mutex = reinterpret_cast<pthread_mutex_t*>(mutex_addr);\n'
        '      compat_flag =\n'
        '          reinterpret_cast<const uint8_t*>(symtab.find("__dl__ZL24g_enable_16kb_app_compat"));\n'
        '    }\n'
        '  }\n'
    )
    anchor_body = replace_exact(anchor_body, orig_lookup, hooked_lookup, 'appcompat symbol lookup')
    (build / 'caller_native_under_test.inc').write_text(anchor_body)


def build_one(root, build, compiler, flags, runner=None):
    yukilinker = root / 'userspace/zygisk/third_party/yukiconnector/third_party/yukilinker'
    bionic = yukilinker / 'src/bionic'
    fixture = Path(__file__).with_name('native_bionic')
    build.mkdir(parents=True, exist_ok=True)
    generate(bionic, build)
    android = any('--target=' in flag for flag in flags)
    command = [*compiler, '-std=c++17', '-O1', '-g', '-fno-exceptions', '-fno-rtti',
               *flags,
               '-I' + str(yukilinker / 'include'), '-I' + str(yukilinker / 'src'),
               '-I' + str(bionic), '-I' + str(build)]
    if not android:
        command += ['-I' + str(fixture / 'host')]
    exe_link = ['-Wl,-z,max-page-size=16384'] if android else []
    run([*command, *exe_link, fixture / 'caller_anchor.cpp',
         bionic / 'proc_maps.cpp', '-ldl', '-o', build / 'caller_anchor_test'])
    if android:
        run([*command, '-fPIC', '-shared', '-Wl,-z,max-page-size=16384',
             fixture / 'caller_anchor_payload.cpp',
             '-o', build / 'caller_anchor_payload.so'])
        run([*command, '-fPIC', '-shared', '-Wl,-z,max-page-size=4096',
             fixture / 'caller_anchor_payload.cpp',
             '-o', build / 'caller_anchor_payload_4k.so'])
        run([*command, '-fPIC', '-shared', '-Wl,-z,max-page-size=4096',
             '-DCALLER_ANCHOR_REENTRANT_PAYLOAD',
             fixture / 'caller_anchor_payload.cpp',
             '-o', build / 'caller_anchor_payload_4k_reentrant.so'])
        run([*command, *exe_link, fixture / 'caller_anchor_bionic.cpp',
             bionic / 'proc_maps.cpp', bionic / 'linker_syms.cpp',
             bionic / 'caller_anchor.cpp', '-ldl',
             '-o', build / 'caller_anchor_bionic'])
    if runner is not None:
        run([*runner, build / 'caller_anchor_test'])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--qemu', action='store_true')
    parser.add_argument('--ndk', type=Path)
    parser.add_argument('--android-sysroot', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    out = args.build_dir.resolve()
    if out.is_relative_to(root):
        parser.error('Build outputs must be outside the checkout')
    if args.android_sysroot:
        for abi, emulator, lib in [('arm64-v8a', 'qemu-aarch64', 'lib64'),
                                  ('armeabi-v7a', 'qemu-arm', 'lib')]:
            libraries = args.android_sysroot / ('apex/com.android.runtime/' + lib + '/bionic')
            if not libraries.is_dir():
                libraries = args.android_sysroot / lib
            run([emulator, '-L', args.android_sysroot, '-E', 'LD_LIBRARY_PATH=' + str(libraries),
                 out / abi / 'caller_anchor_test'])
            run([emulator, '-L', args.android_sysroot, '-E', 'LD_LIBRARY_PATH=' + str(libraries),
                 out / abi / 'caller_anchor_bionic', out / abi / 'caller_anchor_payload.so',
                 out / abi / 'caller_anchor_payload_4k.so',
                 out / abi / 'caller_anchor_payload_4k_reentrant.so'])
    elif args.ndk:
        tag = 'windows-x86_64' if os.name == 'nt' else 'linux-x86_64'
        compiler = args.ndk / 'toolchains/llvm/prebuilt' / tag / 'bin' / ('clang++.exe' if os.name == 'nt' else 'clang++')
        for abi, target in [('arm64-v8a', 'aarch64-linux-android31'),
                            ('armeabi-v7a', 'armv7a-linux-androideabi31')]:
            build_one(root, out / abi, [compiler], ['--target=' + target, '-static-libstdc++'])
    else:
        build_one(root, out / 'host', [os.environ.get('CXX', 'clang++')],
                  ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'], [])
        if args.qemu:
            for prefix, target in [('aarch64', 'aarch64-linux-gnu'), ('arm', 'arm-linux-gnueabihf')]:
                build_one(root, out / prefix, [target + '-g++'], [],
                          ['qemu-' + prefix, '-L', '/usr/' + target])


if __name__ == '__main__':
    main()
