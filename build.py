#!/usr/bin/env python3
"""Cross-builds xreal_filemanager for XREAL One Pro (aarch64, glibc 2.17+/2.25)
using zig cc, with bundled libsmb2 (SMB2/SMB3 over kernel /dev/fuse).

Usage:
  python3 build.py          # build aarch64 binary -> dist/xreal_filemanager
  python3 build.py --test   # build and run host tests for fs, nfs, pos, probe
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC = ROOT / 'src'
OUT = ROOT / 'dist'
SMB2 = ROOT / 'third_party' / 'libsmb2'
SMB2_CFG = ROOT / 'third_party' / 'libsmb2_cfg'

APP_SOURCES = [
    SRC / 'main.c',
    SRC / 'ui.c',
    SRC / 'fs.c',
    SRC / 'nfs.c',
    SRC / 'smb_fuse.c',
    SRC / 'discover.c',
    SRC / 'pos.c',
    SRC / 'probe.c',
    SRC / 'osd.c',
    SRC / 'keys.c',
    ROOT / 'third_party' / 'xreal-kbd' / 'kbd.c',   # the shared keyboard (git submodule davnozdu/xreal-kbd)
]

SMB2_SOURCES = [
    'aes.c', 'aes_reference.c', 'aes128ccm.c', 'aes-armv8.c', 'alloc.c', 'asn1-ber.c',
    'compat.c', 'errors.c', 'hmac.c', 'hmac-md5.c', 'init.c',
    'krb5-wrapper.c', 'libsmb2.c', 'md4c.c', 'md5.c', 'ntlmssp.c',
    'pdu.c', 'sha1.c', 'sha224-256.c', 'sha384-512.c',
    'smb2-cmd-cancel.c', 'smb2-cmd-close.c', 'smb2-cmd-create.c',
    'smb2-cmd-echo.c', 'smb2-cmd-error.c', 'smb2-cmd-flush.c',
    'smb2-cmd-ioctl.c', 'smb2-cmd-lock.c', 'smb2-cmd-logoff.c',
    'smb2-cmd-negotiate.c', 'smb2-cmd-notify-change.c',
    'smb2-cmd-oplock-break.c', 'smb2-cmd-query-directory.c',
    'smb2-cmd-query-info.c', 'smb2-cmd-read.c', 'smb2-cmd-session-setup.c',
    'smb2-cmd-set-info.c', 'smb2-cmd-tree-connect.c',
    'smb2-cmd-tree-disconnect.c', 'smb2-cmd-write.c',
    'smb2-data-file-info.c', 'smb2-data-filesystem-info.c',
    'smb2-data-security-descriptor.c', 'smb2-data-reparse-point.c',
    'smb2-share-enum.c', 'smb3-seal.c', 'smb2-signing.c',
    'socket.c', 'spnego-wrapper.c', 'sync.c', 'timestamps.c',
    'unicode.c', 'usha.c',
]


def build_device(output: Path):
    output.parent.mkdir(parents=True, exist_ok=True)
    cc = ['zig', 'cc', '-target', 'aarch64-linux-gnu.2.17', '-std=gnu17', '-O2', '-mcpu=cortex_a53']
    inc_smb = [f'-I{SMB2_CFG}', f'-I{SMB2}/include', f'-I{SMB2}/include/smb2', '-DHAVE_CONFIG_H', '-D_U_=']

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        objs = []
        jobs = []
        for s in APP_SOURCES:
            obj = td / f'app_{s.stem}.o'
            objs.append(obj)
            jobs.append((s, obj, ['-Wall', '-Wextra', '-Werror', f'-I{SRC}', f'-I{ROOT}/third_party/xreal-kbd', *inc_smb]))
        for name in SMB2_SOURCES:
            s = SMB2 / 'lib' / name
            obj = td / f'smb_{s.stem}.o'
            objs.append(obj)
            jobs.append((s, obj, ['-w', *inc_smb]))

        procs = []
        for s, obj, flags in jobs:
            procs.append(subprocess.Popen([*cc, *flags, '-c', str(s), '-o', str(obj)]))
            if len(procs) >= 8:
                if procs.pop(0).wait() != 0:
                    raise SystemExit(f'compile failed: {s}')
        for proc in procs:
            if proc.wait() != 0:
                raise SystemExit('compile failed')

        link_cmd = [*cc, *map(str, objs), '-ldl', '-lpthread', '-s',
                    '-Wl,--disable-new-dtags,-rpath,/usrdata/opt/ffmpeg60/lib:/usrdata/pilot/bin:/lib:/usr/lib',
                    '-o', str(output)]
        subprocess.run(link_cmd, check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


def run_host_tests():
    OUT.mkdir(parents=True, exist_ok=True)
    test_bin = OUT / 'test_fm'
    inc_smb = [f'-I{SMB2_CFG}', f'-I{SMB2}/include', f'-I{SMB2}/include/smb2', '-DHAVE_CONFIG_H', '-D_U_=']
    with tempfile.TemporaryDirectory() as td:
        # smb_fuse.c needs the bundled libsmb2, as in the device build
        smb_objs = []
        for name in SMB2_SOURCES:
            s = SMB2 / 'lib' / name
            obj = Path(td) / f'smb_{s.stem}.o'
            subprocess.run(['cc', '-std=gnu17', '-O2', '-w', *inc_smb, '-c', str(s), '-o', str(obj)], check=True)
            smb_objs.append(str(obj))
        cmd = [
            'cc', '-std=gnu17', '-O2', '-DFM_TEST',
            '-Wall', '-Wextra', '-Werror',
            # gcc warns about the tests' path buffers; clang has no such flag
            '-Wno-unknown-warning-option', '-Wno-format-truncation',
            f'-I{SRC}', *inc_smb,
            str(ROOT / 'tests' / 'test_fm.c'),
            str(SRC / 'fs.c'),
            str(SRC / 'nfs.c'),
            str(SRC / 'smb_fuse.c'),
            str(SRC / 'pos.c'),
            str(SRC / 'probe.c'),
            *smb_objs,
            '-ldl', '-lpthread',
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
