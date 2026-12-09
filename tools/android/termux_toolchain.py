"""Puts clang and lld for Android (Termux's builds, Apache 2.0 with LLVM exception) in the app's
library folder, so the app can compile a game's recompiled C on the phone.

They run from the app's library folder, the one place Android lets an app run its own programs
from, so every file must be named lib*.so: the programs become libkilnclang.so and libkilnlld.so, the
libraries libtx_<name>.so, and their references to each other are renamed to match (patchelf).
Package versions come from Termux's index, so the newest are used (Termux keeps only the newest .debs, so
they can't be pinned). The exact versions are written to app/toolchain-notices/toolchain_versions.txt, which
the APK includes with its licences, so each release names the source versions it contains.
Needs dpkg-deb and patchelf.
Usage: termux_toolchain.py <work dir> <jniLibs/arm64-v8a dir>
"""
import glob
import os
import shutil
import struct
import subprocess
import sys
import urllib.request

REPO = 'https://packages.termux.dev/apt/termux-main'
PACKAGES = ['clang', 'lld', 'libllvm', 'libc++', 'zlib', 'zstd', 'libxml2', 'libffi', 'liblzma',
            'libiconv', 'libandroid-glob']
ANDROID_LIBS = {'libc.so', 'libm.so', 'libdl.so', 'liblog.so'}


def index():
    text = urllib.request.urlopen(f'{REPO}/dists/stable/main/binary-aarch64/Packages').read().decode()
    out = {}
    for block in text.split('\n\n'):
        fields = dict(line.split(': ', 1) for line in block.splitlines() if ': ' in line and not line.startswith(' '))
        if 'Package' in fields:
            out[fields['Package']] = (fields['Filename'], fields.get('Version', '?'))
    return out


def misaligned_segments(path):
    """PT_LOAD segments whose (offset - address) isn't a multiple of 4096."""
    with open(path, 'rb') as f:
        d = f.read(1 << 16)
    phoff = struct.unpack_from('<Q', d, 32)[0]
    n = struct.unpack_from('<H', d, 56)[0]
    bad = []
    for i in range(n):
        kind, _, off, va = struct.unpack_from('<IIQQ', d, phoff + 56 * i)
        if kind == 1 and (off - va) % 4096:
            bad.append(f'offset {off:#x} at {va:#x}')
    return bad


def run(*a):
    return subprocess.run(a, check=True, capture_output=True, text=True).stdout


def main():
    work, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    root = os.path.join(work, 'root')
    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(os.path.join(work, 'debs'), exist_ok=True)
    files = index()
    for p in PACKAGES:
        deb = os.path.join(work, 'debs', os.path.basename(files[p][0]))
        if not os.path.exists(deb):
            urllib.request.urlretrieve(f'{REPO}/{files[p][0]}', deb)
        run('dpkg-deb', '-x', deb, root)
    # record the exact package versions for the APK's licence notices
    notices = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(out))), 'toolchain-notices')
    os.makedirs(notices, exist_ok=True)
    with open(os.path.join(notices, 'toolchain_versions.txt'), 'w') as f:
        f.write('Termux packages in this build (source: https://github.com/termux/termux-packages, '
                'packages from https://packages.termux.dev/apt/termux-main)\n\n')
        for p in PACKAGES:
            f.write(f'{p} {files[p][1]}\n')
            print(f'  {p} {files[p][1]}')
    usr = os.path.join(root, 'data/data/com.termux/files/usr')
    clang = sorted(glob.glob(f'{usr}/bin/clang-[0-9]*'))[-1]
    programs = {clang: 'libkilnclang.so', f'{usr}/bin/lld': 'libkilnlld.so'}
    # the libraries the programs need, found by following their references
    names = {}          # soname wanted -> file
    for f in glob.glob(f'{usr}/lib/*.so*'):
        if os.path.isfile(f):
            names.setdefault(os.path.basename(f), f)
    renamed = {}        # soname -> new name
    todo = list(programs)
    seen = set()
    while todo:
        f = todo.pop()
        if f in seen:
            continue
        seen.add(f)
        for n in run('patchelf', '--print-needed', f).split():
            if n in ANDROID_LIBS or n in renamed:
                continue
            if n not in names:
                sys.exit(f'error: {os.path.basename(f)} needs {n}, which none of the packages has')
            base = n.split('.so')[0].removeprefix('lib').replace('+', 'x').replace('-', '_')
            renamed[n] = f'libtx_{base}.so'
            todo.append(names[n])
    copies = dict(programs)
    for n, new in renamed.items():
        copies[os.path.realpath(names[n])] = new
    for src, new in copies.items():
        dst = os.path.join(out, new)
        shutil.copyfile(src, dst)
        os.chmod(dst, 0o755)
        run('patchelf', '--remove-rpath', dst)
        if new.startswith('libtx_'):
            run('patchelf', '--set-soname', new, dst)
        for old, n2 in renamed.items():
            run('patchelf', '--replace-needed', old, n2, dst)
    # every loadable segment's file offset must line up with its address (mod the page size), or Android
    # kills the program as it loads (exit 139, no output). Some patchelf versions break this: check.
    for new in copies.values():
        bad = misaligned_segments(os.path.join(out, new))
        if bad:
            sys.exit(f'error: {new} has segments Android can\'t load ({bad}): use patchelf 0.19 or newer')
    total = sum(os.path.getsize(os.path.join(out, n)) for n in copies.values())
    print(f'clang ({os.path.basename(clang)}) and lld ready: {len(copies)} files, {total >> 20} MB')


if __name__ == '__main__':
    main()
