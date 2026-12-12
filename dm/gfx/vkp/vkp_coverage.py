#!/usr/bin/env python3
"""Coverage of guest Vulkan's pass-through layer (dm/gfx/vkp), read from the code so it cannot drift.

Every entry point dm/gfx/vk/hle_vk.m hooks on Apple platforms (its VK / VKB lines) against what the pass-through registers (its VKP / VKPB lines and VKP_CREATE pairs in
dm/gfx/vkp/*.c) and the state each one is given there: PASS (straight to the driver), OWN (answered by the layer), PARTIAL (with a gap its VKP_WHY line names), TODO (not done:
vkp_todo gives one red line and an error). And the device features the guest is told of (vkp_dev.c k_feats) against those dm/gfx/vkr/vkr_device.c enables on the shared
device (its `on.<feature> =` lines).
  vkp_coverage.py            prints the tables
  vkp_coverage.py --write    rewrites the generated part of VKPASS.md
  vkp_coverage.py --check    exits 1 when an entry point hle_vk.m hooks is not registered (or is registered twice, or is not one hle_vk.m hooks), a PARTIAL or TODO has no
                             reason, k_feats says the shared device enables a feature vkr_device.c does not enable, or VKPASS.md is stale
"""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
GFX = os.path.dirname(HERE)
HLE_VK = os.path.join(GFX, 'vk', 'hle_vk.m')
VKR_DEVICE = os.path.join(GFX, 'vkr', 'vkr_device.c')
DOC = os.path.join(HERE, 'VKPASS.md')
BEGIN, END = '<!-- vkp_coverage.py: generated from here -->', '<!-- vkp_coverage.py: generated to here -->'
STATES = ('PASS', 'OWN', 'PARTIAL', 'TODO')
GROUPS = {
    'vkp_dev.c': 'Instance, physical device, device',
    'vkp_mem.c': 'Memory, buffers, images',
    'vkp_obj.c': 'Views, samplers, descriptors, render passes, shaders, pipelines',
    'vkp_cmd.c': 'Command pools and command buffers',
    'vkp_queue.c': 'Queue, fences, semaphores, events, queries',
    'vkp_wsi.c': 'Window system (VK_NN_vi_surface, VK_KHR_swapchain)',
}


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), s, flags=re.S)
    return re.sub(r'//[^\n]*', '', s)


def hooked():
    """The names hle_vk.m registers, in its order."""
    s = strip_comments(open(HLE_VK, encoding='utf-8').read())
    return re.findall(r'^VKB?\((vk\w+),', s, re.M)


def registered():
    """(name, state, file) for every entry point of the pass-through; the reasons by name."""
    ents, why, errors = [], {}, []
    for path in sorted(glob.glob(os.path.join(HERE, '*.c'))):
        raw = open(path, encoding='utf-8').read()
        s = strip_comments(raw)
        base = os.path.basename(path)
        for name, state in re.findall(r'^VKPB?\((vk\w+),\s*(\w+),', s, re.M):
            if state not in STATES:
                errors.append('%s: %s has state %s (not one of %s)' % (base, name, state, ', '.join(STATES)))
            ents.append((name, state, base))
        for obj in re.findall(r'^VKP_CREATE\((\w+),', s, re.M):
            ents += [('vkCreate' + obj, 'PASS', base), ('vkDestroy' + obj, 'PASS', base)]
        for name, text in re.findall(r'^VKP_WHY\((vk\w+),\s*"((?:[^"\\]|\\.)*)"\)', s, re.M):
            why[name] = text
        for name, text in re.findall(r'vkp_todo\("(vk\w+)",\s*"((?:[^"\\]|\\.)*)"\)', s):
            why.setdefault(name, text)
    return ents, why, errors


def features():
    """k_feats rows (name, console, shared) and the features vkr_device.c enables."""
    s = strip_comments(open(os.path.join(HERE, 'vkp_dev.c'), encoding='utf-8').read())
    rows = [(n, int(c), int(sh)) for n, c, sh in re.findall(r'^\s*VKP_FEAT\((\w+),\s*([01]),\s*([01])\),', s, re.M)]
    vkr = set(re.findall(r'\bon\.(\w+)\s*=', strip_comments(open(VKR_DEVICE, encoding='utf-8').read())))
    return rows, vkr


def analyse():
    hook = hooked()
    ents, why, errors = registered()
    names = [e[0] for e in ents]
    seen = set()
    for n in names:
        if n in seen:
            errors.append('%s is registered twice' % n)
        seen.add(n)
    hs = set(hook)
    errors += ['%s: hooked by hle_vk.m, not registered by the pass-through' % n for n in hook if n not in seen]
    errors += ['%s: registered by the pass-through, not hooked by hle_vk.m' % n for n in names if n not in hs]
    errors += ['%s is %s with no reason (VKP_WHY or vkp_todo)' % (n, st) for n, st, _ in ents if st in ('PARTIAL', 'TODO') and n not in why]
    rows, vkr = features()
    if not rows:
        errors.append('no VKP_FEAT rows in vkp_dev.c')
    errors += ['k_feats says the shared device enables %s; vkr_device.c does not' % n for n, _, sh in rows if sh and n not in vkr]
    return hook, ents, why, rows, vkr, errors


def esc(t):
    return t.replace('|', '\\|').replace('\\"', '"')


def render(hook, ents, why, rows, vkr):
    out = []
    count = {st: sum(1 for e in ents if e[1] == st) for st in STATES}
    out.append('%d entry points hooked by hle_vk.m; on the pass-through: %d PASS, %d OWN, %d PARTIAL, %d TODO.' %
               (len(hook), count['PASS'], count['OWN'], count['PARTIAL'], count['TODO']))
    out.append('')
    by_file = {}
    for e in ents:
        by_file.setdefault(e[2], []).append(e)
    for f in sorted(by_file, key=lambda k: list(GROUPS).index(k) if k in GROUPS else len(GROUPS)):
        out.append('#### %s (`%s`)' % (GROUPS.get(f, f), f))
        out.append('')
        out.append('| Entry point | State | Gap |')
        out.append('|---|---|---|')
        for n, st, _ in by_file[f]:
            out.append('| `%s` | %s | %s |' % (n, st, esc(why.get(n, '')) if st in ('PARTIAL', 'TODO') else ''))
        out.append('')
    out.append('#### Core features the guest is told of')
    out.append('')
    out.append('A feature is reported when the console reports it, the shared device (vkr_device.c) enables it, and the device offers it.')
    out.append('')
    out.append('| Feature | Console | Enabled by vkr |')
    out.append('|---|---|---|')
    for n, c, sh in rows:
        out.append('| `%s` | %s | %s |' % (n, 'yes' if c else 'no', 'yes' if n in vkr else 'no'))
    extra = sorted(vkr - {n for n, _, sh in rows if sh})
    if extra:
        out.append('')
        out.append('Enabled by vkr_device.c and not reported yet (k_feats shared = 0): %s.' % ', '.join('`%s`' % n for n in extra))
    return '\n'.join(out) + '\n'


def doc_with(table):
    d = open(DOC, encoding='utf-8').read()
    if BEGIN not in d or END not in d:
        sys.exit('vkp_coverage.py: VKPASS.md has no generated section (%s ... %s)' % (BEGIN, END))
    head, rest = d.split(BEGIN, 1)
    _, tail = rest.split(END, 1)
    return head + BEGIN + '\n' + table + END + tail


def main(argv):
    hook, ents, why, rows, vkr, errors = analyse()
    table = render(hook, ents, why, rows, vkr)
    if '--write' in argv:
        new = doc_with(table)
        open(DOC, 'w', encoding='utf-8').write(new)
        print('vkp_coverage.py: VKPASS.md written')
    elif '--check' in argv:
        if doc_with(table) != open(DOC, encoding='utf-8').read():
            errors.append('VKPASS.md is stale: run dm/gfx/vkp/vkp_coverage.py --write')
        if errors:
            for e in errors:
                print('vkp_coverage.py: ' + e)
            return 1
        print('vkp_coverage.py: ok (%d entry points, all registered)' % len(hook))
    else:
        print(table)
        for e in errors:
            print('vkp_coverage.py: ' + e)
    return 1 if errors and '--check' in argv else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
