#!/usr/bin/env python3
"""Cross-builds xreal_filemanager for XREAL One Pro (aarch64, glibc 2.17+/2.25)
using zig cc, and optionally builds/runs host unit tests.

Usage:
  python3 build.py          # build aarch64 binary -> dist/xreal_filemanager
  python3 build.py --test   # build and run host tests for fs, nfs, probe
"""
import argparse
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC = ROOT / 'src'
OUT = ROOT / 'dist'

APP_SOURCES = [
    SRC / 'main.c',
    SRC / 'ui.c',
    SRC / 'fs.c',
    SRC / 'nfs.c',
    SRC / 'pos.c',
    SRC / 'probe.c',
    SRC / 'osd.c',
    SRC / 'keys.c',
]


def build_device(output: Path):
    output.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        'zig', 'cc',
        '-target', 'aarch64-linux-gnu.2.17',
        '-std=gnu17', '-O2', '-mcpu=cortex_a53',
        '-Wall', '-Wextra', '-Werror',
        f'-I{SRC}',
        *map(str, APP_SOURCES),
        '-ldl', '-s',
        '-o', str(output),
    ]
    print(' '.join(cmd))
    subprocess.run(cmd, check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


def run_host_tests():
    OUT.mkdir(parents=True, exist_ok=True)
    test_bin = OUT / 'test_fm'
    cmd = [
        'cc', '-std=gnu17', '-O2',
        '-Wall', '-Wextra', '-Werror',
        f'-I{SRC}',
        str(ROOT / 'tests' / 'test_fm.c'),
        str(SRC / 'fs.c'),
        str(SRC / 'nfs.c'),
        str(SRC / 'pos.c'),
        str(SRC / 'probe.c'),
        '-ldl',
        '-o', str(test_bin),
    ]
    print(' '.join(cmd))
    subprocess.run(cmd, check=True)
    subprocess.run([str(test_bin)], check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--test', action='store_true', help='build and run host unit tests')
    p.add_argument('--output', type=Path, default=OUT / 'xreal_filemanager')
    args = p.parse_args()

    if args.test:
        run_host_tests()
    else:
        build_device(args.output)


if __name__ == '__main__':
    main()
