#!/usr/bin/env python3
"""t_loader_linux's module (Makefile.linux): a synthetic main, without game files, rewritten by dm/tools/patch_nso.py with DM_TARGET=linux, as in
dm/tools/tests/test_rewrite_target.py. Writes main.patched.bin, main.fixups.tsv, main.gates.tsv (and the rewriter's other tables) to the folder given.
The functions of its text, at the offsets t_loader_linux.c calls (each a leaf the host calls as a C function, x0 in and out):
  0x08 x18_inc   mov x18, x0; add x18, x18, #1; mov x0, x18; ret   the guest's x18: thread slot K18
  0x18 tp_get    mrs x0, tpidr_el0; ret                             the guest's TLS pointer: thread slot KTLS
  0x20 tp_set    msr tpidr_el0, x0; ret
  0x28 tpro_get  mrs x0, tpidrro_el0; ret                           Horizon's read-only thread pointer: thread slot KTLR
  0x30 svc       svc #0x29; ret                                     GetInfo: a gate (entry.S dm_gate_stubs, the KGATE slot)
  0x38 spare     zeros, written by the test through the image's write alias"""
import os
from pathlib import Path
import subprocess
import sys

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'dm/tools/tests'))
from test_exefs_patch import BID, make_mod0_nso   # noqa: E402

WORDS = [0x14000002, 0,                                   # b +8 over the MOD0 offset
         0xAA0003F2, 0x91000652, 0xAA1203E0, 0xD65F03C0,  # x18_inc
         0xD53BD040, 0xD65F03C0,                          # tp_get
         0xD51BD040, 0xD65F03C0,                          # tp_set
         0xD53BD060, 0xD65F03C0,                          # tpro_get
         0xD4000521, 0xD65F03C0]                          # svc #0x29


def main():
    if len(sys.argv) != 2:
        sys.exit('usage: linux_image.py <output folder>')
    out = Path(sys.argv[1]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    src = out / 'main.nso'
    src.write_bytes(make_mod0_nso(WORDS, b'\x11\x22\x33\x44', BID))
    env = {k: v for k, v in os.environ.items() if k not in ('DM_EXEFS_PATCHES', 'DM_GAME', 'DM_GAMES_DIR', 'DM_TARGET', 'DM_PATCH_FRONT')}
    env['DM_TARGET'] = 'linux'
    r = subprocess.run([sys.executable, str(REPO / 'dm/tools/patch_nso.py'), str(src), str(out), 'main'], env=env, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'linux_image.py: patch_nso.py failed ({r.returncode}):\n{r.stdout[-2000:]}{r.stderr[-2000:]}')
    for name in ('main.patched.bin', 'main.fixups.tsv', 'main.gates.tsv'):
        if not (out / name).is_file():
            sys.exit(f'linux_image.py: patch_nso.py wrote no {name}')


if __name__ == '__main__':
    main()
