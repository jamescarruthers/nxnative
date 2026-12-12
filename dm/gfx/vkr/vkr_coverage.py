#!/usr/bin/env python3
# Coverage of the Vulkan replay (dm/gfx/vkr), read from the code so it cannot drift: every record opcode (OP_* in dm/gfx/nvn/nvn_obj.h) with what vkr_exec.c's table
# vkr_op_status says of it, every replay interface function (each mtl_* declared in nvn_mtl.h or nvn_obj.h) with the marker in its body in dm/gfx/vkr (VKR_TODO = not yet,
# VKR_PARTIAL = partial, VKR_NOOP = nothing to do on Vulkan, none = implemented), and the device features the layer asks for (vkr_device.c vkr_features), each checked
# against the keys the phone probe prints (dm/android/probes/vk_features.c).
#   vkr_coverage.py            prints the tables
#   vkr_coverage.py --write    rewrites the generated part of VULKAN.md
#   vkr_coverage.py --check    exits 1 when an op has no status, an interface function has no definition, a feature key is not one the probe prints, or VULKAN.md is stale
#   vkr_coverage.py --probe <vk_features output>   the features table with the device's values beside it
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
GFX = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(GFX))
OBJ_H = os.path.join(GFX, 'nvn', 'nvn_obj.h')
MTL_H = os.path.join(GFX, 'nvn', 'nvn_mtl.h')
PROBE = os.path.join(ROOT, 'dm', 'android', 'probes', 'vk_features.c')
DOC = os.path.join(HERE, 'VULKAN.md')
BEGIN, END = '<!-- vkr_coverage.py: generated from here -->', '<!-- vkr_coverage.py: generated to here -->'


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), s, flags=re.S)
    s = re.sub(r'//[^\n]*', '', s)
    # Objective-C only declarations (#ifdef __OBJC__ ... #endif, not nested here): not part of the C interface
    return re.sub(r'^#ifdef __OBJC__\n.*?^#endif', '', s, flags=re.S | re.M)


def ops():
    s = strip_comments(open(OBJ_H).read())
    m = re.search(r'enum\s*\{\s*(OP_END\b.*?OP_COUNT_)', s, re.S)
    if not m:
        sys.exit('vkr_coverage.py: no OP_ enum in nvn_obj.h')
    return [n for n in re.findall(r'\b(OP_\w+)', m.group(1)) if n != 'OP_COUNT_']


def op_status():
    s = strip_comments(open(os.path.join(HERE, 'vkr_exec.c')).read())
    m = re.search(r'vkr_op_status\[OP_COUNT_\]\s*=\s*\{(.*?)\};', s, re.S)
    if not m:
        sys.exit('vkr_coverage.py: no vkr_op_status table in vkr_exec.c')
    return dict(re.findall(r'\[(OP_\w+)\]\s*=\s*VKR_OP_(\w+)', m.group(1)))


def interface():
    names = []
    for path in (MTL_H, OBJ_H):
        s = strip_comments(open(path).read())
        # declarations: a return type, the name, its parameters, a semicolon (not calls inside inline functions: those have no type before the name)
        for m in re.finditer(r'(?:^|[;}\n])\s*(?:extern\s+)?(?:const\s+)?[A-Za-z_][\w\s\*]*?[\s\*](mtl_\w+)\s*\([^;{]*?\)\s*;', s):
            if m.group(1) not in names:
                names.append(m.group(1))
    return names


def definitions():
    out = {}
    for f in sorted(os.listdir(HERE)):
        if not f.endswith('.c'):
            continue
        s = strip_comments(open(os.path.join(HERE, f)).read())
        for m in re.finditer(r'^[A-Za-z_][\w \t\*]*?[\s\*](mtl_\w+)\s*\([^;{]*?\)\s*\{', s, re.M):
            i, depth = m.end(), 1
            while depth and i < len(s):
                depth += {'{': 1, '}': -1}.get(s[i], 0)
                i += 1
            body = s[m.end():i]
            mk = re.search(r'\bVKR_(TODO|PARTIAL|NOOP)\s*\(\s*"[^"]*"\s*(?:,\s*"((?:[^"\\]|\\.)*)")?', body)
            kind = {'TODO': 'not yet', 'PARTIAL': 'partial', 'NOOP': 'nothing to do'}[mk.group(1)] if mk else 'implemented'
            out[m.group(1)] = (kind, f, (mk.group(2) or '') if mk else '')
    return out


def features():
    s = strip_comments(open(os.path.join(HERE, 'vkr_device.c')).read())
    m = re.search(r'vkr_features\[\]\s*=\s*\{(.*?)\};', s, re.S)
    if not m:
        sys.exit('vkr_coverage.py: no vkr_features table in vkr_device.c')
    lvl = {'VKR_REQUIRED': 'required', 'VKR_WANTED': 'wanted', 'VKR_OPTIONAL': 'optional'}
    return [(k, lvl[l], u) for k, l, u in re.findall(r'\{\s*"([^"]+)"\s*,\s*(VKR_\w+)\s*,\s*"((?:[^"\\]|\\.)*)"\s*\}', m.group(1))]


def probe_keys():
    s = strip_comments(open(PROBE).read())
    keys = set(re.findall(r'printf\(\s*"([\w.]+)\\t', s))
    keys |= {'api_version'} if re.search(r'ver\(\s*"api_version"', s) else set()
    keys |= {'feature.' + f for f in re.findall(r'\bF\(\s*\w+\s*,\s*(\w+)\s*\)', s)}
    keys |= {'limit.' + f for f in re.findall(r'\bL[ULF]\(\s*(\w+)\s*\)', s)}
    keys |= {f'{p}.{f}' for p, f in re.findall(r'\bF2\(\s*"(\w+)"\s*,\s*\w+\s*,\s*(\w+)\s*\)', s)}
    prefix = None  # F2(p, ...) with p set by `p = "vk12";` or `const char *p = "vk13";` before it
    for m in re.finditer(r'(?:\bp\s*=\s*"(\w+)")|(?:\bF2\(\s*p\s*,\s*\w+\s*,\s*(\w+)\s*\))', s):
        if m.group(1):
            prefix = m.group(1)
        elif prefix:
            keys.add(f'{prefix}.{m.group(2)}')
    ext = re.search(r'exts\[\]\s*=\s*\{(.*?)\};', s, re.S)
    if ext:
        keys |= {'ext.' + e for e in re.findall(r'"(VK_\w+)"', ext.group(1))}
    return keys


def tables(probe_values=None):
    o = ops()
    st = op_status()
    iface = interface()
    defs = definitions()
    feats = features()
    pk = probe_keys()
    problems = []
    for n in o:
        if n not in st:
            problems.append(f'{n} has no entry in vkr_exec.c vkr_op_status')
    for n in iface:
        if n not in defs:
            problems.append(f'{n} (declared in nvn_mtl.h / nvn_obj.h) has no definition in dm/gfx/vkr')
    for k, _, _ in feats:
        if k not in pk:
            problems.append(f'feature key {k} is not one dm/android/probes/vk_features.c prints')
    opname = {'DONE': 'implemented', 'PARTIAL': 'partial', 'TODO': 'not yet', 'QUEUE': 'handled by the queue'}
    count = lambda xs: {k: sum(1 for x in xs if x == k) for k in sorted(set(xs))}
    op_counts = count([opname.get(st.get(n), 'missing') for n in o])
    fn_counts = count([defs[n][0] if n in defs else 'missing' for n in iface])
    L = [BEGIN, '', f'### Summary', '',
         f'- Record opcodes ({len(o)}): ' + ', '.join(f'{v} {k}' for k, v in op_counts.items()),
         f'- Interface functions ({len(iface)}): ' + ', '.join(f'{v} {k}' for k, v in fn_counts.items()),
         f'- Device features asked for ({len(feats)}): ' + ', '.join(f'{v} {k}' for k, v in count([f[1] for f in feats]).items()), '',
         '### Record opcodes', '', '| Opcode | Vulkan replay |', '|---|---|']
    L += [f'| `{n}` | {opname.get(st.get(n), "missing")} |' for n in o]
    L += ['', '### Interface functions', '', '| Function | Vulkan replay | File | Note |', '|---|---|---|---|']
    for n in iface:
        k, f, why = defs.get(n, ('missing', '', ''))
        L.append(f'| `{n}` | {k} | {f} | {why.replace("|", "/")} |')
    hdr = '| Probe key | Need | Use |' + (' Device |' if probe_values is not None else '')
    L += ['', '### Device features', '', hdr, '|---|---|---|' + ('---|' if probe_values is not None else '')]
    for k, lvl, use in feats:
        row = f'| `{k}` | {lvl} | {use.replace("|", "/")} |'
        if probe_values is not None:
            row += f' {probe_values.get(k, "absent")} |'
        L.append(row)
    L += ['', END]
    return '\n'.join(L) + '\n', problems


def main():
    args = sys.argv[1:]
    pv = None
    if '--probe' in args:
        i = args.index('--probe')
        pv = dict(line.rstrip('\n').split('\t', 1) for line in open(args[i + 1]) if '\t' in line)
    text, problems = tables(pv)
    if '--write' in args or '--check' in args:
        doc = open(DOC).read()
        a, b = doc.find(BEGIN), doc.find(END)
        if a < 0 or b < 0:
            sys.exit(f'vkr_coverage.py: {DOC} has no generated part')
        new = doc[:a] + text + doc[b + len(END) + 1:]
        if '--write' in args:
            if new != doc:
                open(DOC, 'w').write(new)
        elif new != doc:
            problems.append('VULKAN.md is stale: run python3 dm/gfx/vkr/vkr_coverage.py --write')
        for p in problems:
            print('vkr_coverage.py: ' + p, file=sys.stderr)
        if '--check' in args:
            print('vkr_coverage.py: ' + ('ok' if not problems else f'{len(problems)} problem(s)'))
        return 1 if problems else 0
    sys.stdout.write(text)
    for p in problems:
        print('vkr_coverage.py: ' + p, file=sys.stderr)
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
