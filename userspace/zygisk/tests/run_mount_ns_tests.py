#!/usr/bin/env python3
"""Host unit tests for clean mount namespace mountinfo parsing and ordering."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


root = Path(__file__).resolve().parents[3]
cxx = os.environ.get('CXX') or shutil.which('clang++') or shutil.which('g++')
if not cxx:
    raise SystemExit('No C++ compiler found (set CXX or install clang++/g++)')

with tempfile.TemporaryDirectory(prefix='yz-mount-ns-') as temporary:
    build = Path(temporary)
    suffix = '.exe' if os.name == 'nt' else ''
    binary = build / f'mount_ns_test{suffix}'
    subprocess.run([
        cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-I' + str(root),
        str(root / 'userspace/zygisk/daemon/mount_ns.cpp'),
        str(Path(__file__).with_name('mount_ns_test.cpp')),
        '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True, timeout=30)
