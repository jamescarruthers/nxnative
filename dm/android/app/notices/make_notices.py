#!/usr/bin/env python3
# The APK's licence notices (dm/android/app/README.md, "Licence notices"): writes THIRD_PARTY_NOTICES.txt, which build.gradle packs as an asset and the launcher shows, from
# notices.tsv beside this file and the licence files it names, copied whole (no licence text is typed here). Before writing, it checks the table against the build:
#   - every dm/third_party folder that dm/host/Makefile.linux (the Android host) or the app's native/Makefile names has a row (its "covers" column)
#   - every licence file, covered folder and source path of a row exists, and a path#header source has a /* */ comment to take
#   - with --ndk <NDK>: ndk_bionic_crt.txt and ndk_llvm.txt, the NDK runtime's notices copied from the NDK's own NOTICE files, are still in that NDK's files
# Usage: make_notices.py [--out <file>] [--ndk <NDK folder>] [--check]
#   --check   only the checks; nothing is written
# Exit status non-zero, with a line per problem, when a check fails.
import argparse
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]
TABLE = HERE / 'notices.tsv'
# The makefiles whose dm/third_party folders end up in the APK's libraries: the Android host (TARGET=android) and the JNI library
MAKEFILES = ('dm/host/Makefile.linux', 'dm/android/app/native/Makefile')
NDK_SEP = '-------------------------------------------------------------------\n'   # between the entries of the NDK sysroot's NOTICE
RULE = '=' * 80
FIELDS = ('component', 'version', 'licence', 'texts', 'source', 'upstream', 'covers', 'note')


def read_table(path=TABLE):
    rows = []
    for n, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        cols = line.split('\t')
        if len(cols) != len(FIELDS):
            raise SystemExit(f'make_notices: {path.name}:{n}: {len(cols)} columns, not {len(FIELDS)}')
        row = dict(zip(FIELDS, (c.strip() for c in cols)))
        row['texts'] = [t for t in row['texts'].split(',') if t]
        row['covers'] = [] if row['covers'] == '-' else [c for c in row['covers'].split(',') if c]
        rows.append(row)
    return rows


def third_party_in_makefiles(repo=REPO):
    """The dm/third_party folders the Android build's makefiles name (relative paths ../third_party/<name> or dm/third_party/<name>)."""
    names = set()
    for mf in MAKEFILES:
        text = (repo / mf).read_text(encoding='utf-8')
        names.update(re.findall(r'third_party/([A-Za-z0-9_.+-]+)', text))
    return names


def header_comment(path):
    """The first /* */ comment of a source file, without its leading ' * ' column: the licence header a path#header row takes."""
    m = re.search(r'/\*(.*?)\*/', path.read_text(encoding='utf-8'), re.S)
    if not m:
        return None
    lines = [re.sub(r'^\s?\*( |$)', '', ln.rstrip()) for ln in m.group(1).split('\n')]
    return '\n'.join(lines).strip('\n') + '\n'


def licence_text(spec, repo=REPO):
    path, _, part = spec.partition('#')
    p = repo / path
    if not p.is_file():
        raise FileNotFoundError(f'licence file {path} is missing')
    if part == 'header':
        t = header_comment(p)
        if not t:
            raise FileNotFoundError(f'{path} has no /* */ licence header')
        return t
    if part:
        raise FileNotFoundError(f'{spec}: unknown part #{part} (only #header)')
    return p.read_text(encoding='utf-8')


def check(rows, repo=REPO):
    problems = []
    covered = {c for r in rows for c in r['covers']}
    for name in sorted(third_party_in_makefiles(repo) - covered):
        problems.append(f'dm/third_party/{name} is in the Android build ({" or ".join(MAKEFILES)}) but no row of {TABLE.name} covers it')
    for r in rows:
        if not r['texts']:
            problems.append(f'{r["component"]}: no licence file')
        for spec in r['texts']:
            try:
                licence_text(spec, repo)
            except FileNotFoundError as e:
                problems.append(f'{r["component"]}: {e}')
        for c in r['covers']:
            if not (repo / 'dm/third_party' / c).is_dir():
                problems.append(f'{r["component"]}: covers dm/third_party/{c}, which does not exist')
        src = r['source']
        if src.startswith('dm/') and not (repo / src).exists():
            problems.append(f'{r["component"]}: source {src} does not exist')
    return problems


def check_ndk(ndk, repo=REPO):
    """The NDK runtime's notices in this folder are copies of entries of the NDK's own NOTICE files: say so when that NDK's files no longer hold them."""
    problems = []
    tc = sorted((pathlib.Path(ndk) / 'toolchains/llvm/prebuilt').glob('*/NOTICE'))
    if not tc:
        return [f'no toolchains/llvm/prebuilt/*/NOTICE under {ndk}']
    prebuilt = tc[0].parent
    sysroot = (prebuilt / 'sysroot/NOTICE').read_text(encoding='utf-8')
    entries = {e.strip('\n') for e in sysroot.split(NDK_SEP)}
    ours = (HERE / 'ndk_bionic_crt.txt').read_text(encoding='utf-8')
    for e in ours.split(NDK_SEP):
        e = e.strip('\n')
        if e and e not in entries:
            problems.append(f'ndk_bionic_crt.txt: an entry ({e.splitlines()[0]}) is not in {prebuilt}/sysroot/NOTICE; copy the entries of the crt sources from that NDK')
    llvm = (HERE / 'ndk_llvm.txt').read_text(encoding='utf-8')
    if llvm not in (prebuilt / 'NOTICE').read_text(encoding='utf-8'):
        problems.append(f'ndk_llvm.txt is not in {prebuilt}/NOTICE; copy its first section from that NDK')
    return problems


def render(rows, repo=REPO):
    out = ['Open-source licences', '', 'The native libraries of this app (lib/arm64-v8a/libdmhost.so, the host, and libdmapp.so) contain the code of nxnative and of the components',
           'listed below. Each entry gives the component, its version, its licence, where its source is, and then the complete licence text it is distributed under.',
           'Source paths are relative to the root of the source repository this app was built from.', '']
    for i, r in enumerate(rows, 1):
        out.append(f'{i:2}. {r["component"]}')
    for r in rows:
        out += ['', RULE, r['component'], RULE]
        if r['version'] != '-':
            out.append(f'Version: {r["version"]}')
        out.append(f'Licence: {r["licence"]}')
        if r['source'] != '-':
            out.append(f'Source: {r["source"]}' + ('' if r['source'].startswith('the ') else ', in the source repository this app was built from'))
        if r['upstream'] != '-':
            out.append(f'Upstream: {r["upstream"]}')
        if r['note'] != '-':
            out.append(r['note'])
        for spec in r['texts']:
            path, _, part = spec.partition('#')
            out += ['', f'--- {path}{", its licence header" if part else ""} ---', '', licence_text(spec, repo).rstrip('\n')]
    return '\n'.join(out) + '\n'


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=pathlib.Path, help='the notices file to write (its folder is made)')
    ap.add_argument('--ndk', help='an NDK folder: check the NDK runtime notices against its NOTICE files')
    ap.add_argument('--check', action='store_true', help='only check; write nothing')
    a = ap.parse_args(argv)
    if not a.check and not a.out:
        ap.error('--out <file> or --check')
    rows = read_table()
    problems = check(rows) + (check_ndk(a.ndk) if a.ndk else [])
    if problems:
        for p in problems:
            print(f'make_notices: {p}', file=sys.stderr)
        return 1
    if a.check:
        print(f'make_notices: {len(rows)} components, every Android third-party folder covered')
        return 0
    text = render(rows)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    if not a.out.is_file() or a.out.read_text(encoding='utf-8') != text:
        a.out.write_text(text, encoding='utf-8')
    print(f'make_notices: {a.out} ({len(rows)} components, {len(text.encode())} bytes)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
