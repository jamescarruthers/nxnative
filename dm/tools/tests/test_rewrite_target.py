"""patch_nso.py's target switch (DM_TARGET, nso_asm.MRS_TP; docs/reference/rewriter.md "Targets"), on a synthetic module, without game files: apple (the default) reaches the thread
slots from tpidrro_el0 as it always has, linux from tpidr_el0, and the two rewrites differ in nothing else but the TARGET row of fixups.tsv."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its sibling test module, also when the file runs alone
from test_exefs_patch import BID, make_mod0_nso   # noqa: E402

try:
    from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
except ImportError:
    Cs = None

REPO = Path(__file__).resolve().parents[3]
TOOLS = REPO / 'dm/tools'
MRS_TPIDR, MSR_TPIDR, MRS_TPIDRRO = 0xD53BD040, 0xD51BD040, 0xD53BD060
# One of every site kind that reads a thread slot (and some that do not): mrs xN, tpidr_el0 / msr tpidr_el0, xN / mrs xN, tpidrro_el0, the same three with x18, x18 reads and
# writes, svc, mrs cntpct_el0 / cntvct_el0, mrs ctr_el0 (in place and into x18), sub sp, sp, xN, cbz x18, an exclusive load and store of x18, blr x18
WORDS = [0x14000002, 0,   # b +8 over the MOD0 offset
         MRS_TPIDR | 0, MSR_TPIDR | 1, MRS_TPIDRRO | 2, MRS_TPIDR | 18, MSR_TPIDR | 18, MRS_TPIDRRO | 18,
         0x91000652, 0xAA1203E3, 0xD40004C1, 0xD53BE024, 0xD53B0025, 0xD53B0032,
         0xCB2663FF, 0x8B2663FF, 0xB4000052, 0xD503201F, 0xD53BE047,
         0xC85F7C12, 0x91000652, 0xC8017C12, 0x35FFFFA1,
         0xD63F0240, 0xD65F03C0]


def rewrite(tmp, target):
    """(exit status, stdout, stderr, {output file: bytes}) of patch_nso.py on the synthetic main, with DM_TARGET unset (target None) or set"""
    src = tmp / 'main.nso'
    if not src.exists(): src.write_bytes(make_mod0_nso(WORDS, b'\x11\x22\x33\x44', BID))
    out = tmp / f'out_{target}'
    env = {k: v for k, v in os.environ.items() if k not in ('DM_EXEFS_PATCHES', 'DM_GAME', 'DM_GAMES_DIR', 'DM_TARGET', 'DM_PATCH_FRONT')}
    if target is not None: env['DM_TARGET'] = target
    r = subprocess.run([sys.executable, str(TOOLS / 'patch_nso.py'), str(src), str(out), 'main'], env=env, capture_output=True, text=True)
    files = {p.name: p.read_bytes() for p in sorted(out.iterdir())} if out.is_dir() else {}
    return r.returncode, r.stdout, r.stderr, files


def header(fixups):
    return dict(l[2:].split('\t', 1) for l in fixups.decode().splitlines() if l.startswith('# '))


@unittest.skipIf(Cs is None, 'capstone is not installed')
class RewriteTarget(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._td = tempfile.TemporaryDirectory()
        tmp = Path(cls._td.name)
        cls.runs = {t: rewrite(tmp, t) for t in (None, 'apple', 'linux')}
        for t, (code, _, err, _) in cls.runs.items(): assert code == 0, f'DM_TARGET={t}: {err}'

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    def words(self, target):
        files = self.runs[target][3]
        h = header(files['main.fixups.tsv'])
        img = files['main.patched.bin']
        return img, int(h['TEXT_END'], 16), int(h['PATCH_OFF'], 16), int(h['KEY_PAGE_OFF'], 16)

    def slot_refs(self, target):
        m = re.search(r"slot_refs (\d+)", self.runs[target][1])
        assert m, self.runs[target][1]
        return int(m.group(1))

    def test_default_is_apple(self):   # unset and apple give the same files, byte for byte, with no TARGET row (the Apple loader takes the table as before)
        self.assertEqual(self.runs[None][3], self.runs['apple'][3])
        self.assertNotIn('TARGET', header(self.runs['apple'][3]['main.fixups.tsv']))

    def test_apple_reads_tpidrro(self):   # each slot access starts with mrs xT, tpidrro_el0, then adrp xK, <key page>: the encoding the rewriter always had
        img, text_end, patch_off, key_page = self.words('apple')
        assert Cs   # the class is skipped without capstone
        md = Cs(CS_ARCH_ARM64, CS_MODE_ARM); md.detail = True
        patch = [(o, struct.unpack_from('<I', img, o)[0]) for o in range(patch_off, len(img), 4)]
        tp = [(o, w) for o, w in patch if w & ~31 == MRS_TPIDRRO]
        self.assertEqual(len(tp), self.slot_refs('apple'))
        self.assertFalse([o for o, w in patch if w & ~31 in (MRS_TPIDR, MSR_TPIDR)])
        for o, w in tp:
            nxt = next(md.disasm(img[o + 4:o + 8], o + 4))
            self.assertEqual((nxt.mnemonic, nxt.operands[1].imm), ('adrp', key_page), f'{o:#x}')

    def test_linux_differs_only_in_the_thread_pointer(self):
        apple, linux = self.runs['apple'][3], self.runs['linux'][3]
        self.assertEqual(set(apple), set(linux))
        for name in apple:
            if name not in ('main.patched.bin', 'main.fixups.tsv'): self.assertEqual(apple[name], linux[name], name)
        self.assertEqual(linux['main.fixups.tsv'], b'# TARGET\tlinux\n' + apple['main.fixups.tsv'])
        a, b = apple['main.patched.bin'], linux['main.patched.bin']
        self.assertEqual(len(a), len(b))
        _, _, patch_off, _ = self.words('apple')
        diff = [o for o in range(0, len(a), 4) if a[o:o + 4] != b[o:o + 4]]
        self.assertEqual(len(diff), self.slot_refs('apple'))
        for o in diff:
            wa, wb = struct.unpack_from('<I', a, o)[0], struct.unpack_from('<I', b, o)[0]
            self.assertGreaterEqual(o, patch_off)   # patch code only: the rewritten text is the same
            self.assertEqual((wa & ~31, wb), (MRS_TPIDRRO, MRS_TPIDR | wa & 31), f'{o:#x}: {wa:08x} {wb:08x}')

    def test_linux_text_keeps_no_guest_thread_register_access(self):   # the guest's own accesses are rewritten; the only tpidr_el0 reads left are the stubs' own, each followed by its key page load
        img, text_end, patch_off, key_page = self.words('linux')
        assert Cs   # the class is skipped without capstone
        md = Cs(CS_ARCH_ARM64, CS_MODE_ARM); md.detail = True
        text = [(o, struct.unpack_from('<I', img, o)[0]) for o in range(0, text_end, 4)]
        self.assertFalse([f'{o:#x}' for o, w in text if w & ~31 in (MRS_TPIDR, MSR_TPIDR, MRS_TPIDRRO) or w & 0xFFE0001F == 0xD4000001])
        patch = [(o, struct.unpack_from('<I', img, o)[0]) for o in range(patch_off, len(img), 4)]
        self.assertFalse([f'{o:#x}' for o, w in patch if w & ~31 in (MSR_TPIDR, MRS_TPIDRRO) or w & 0xFFE0001F == 0xD4000001])
        tp = [o for o, w in patch if w & ~31 == MRS_TPIDR]
        self.assertEqual(len(tp), self.slot_refs('linux'))
        for o in tp:
            nxt = next(md.disasm(img[o + 4:o + 8], o + 4))
            self.assertEqual((nxt.mnemonic, nxt.operands[1].imm), ('adrp', key_page), f'{o:#x}')


class TargetSwitch(unittest.TestCase):
    def test_unknown_target_stops(self):
        with tempfile.TemporaryDirectory() as td:
            code, _, err, files = rewrite(Path(td), 'macos')
        self.assertNotEqual(code, 0)
        self.assertIn('[RED] DM_TARGET=macos is unknown', err)
        self.assertNotIn('Traceback', err)
        self.assertEqual(files, {})

    def test_mrs_tp_encodings(self):   # the one place that picks the register
        sys.path.insert(0, str(TOOLS))
        import nso_asm
        saved = nso_asm.TARGET
        try:
            for target, word, name in (('apple', 0xD53BD065, 'tpidrro_el0'), ('linux', 0xD53BD045, 'tpidr_el0')):
                nso_asm.TARGET = target
                self.assertEqual(nso_asm.MRS_TP(5), word)
                if Cs is not None:
                    ins = next(Cs(CS_ARCH_ARM64, CS_MODE_ARM).disasm(struct.pack('<I', word), 0))
                    self.assertEqual((ins.mnemonic, ins.op_str), ('mrs', f'x5, {name}'))
        finally:
            nso_asm.TARGET = saved

    def test_no_hand_assembled_thread_pointer_reads(self):   # patch code reaches the thread slots only through MRS_TP: the rewriter's own scan for guest sites is the only other place with the encodings
        files = [TOOLS / 'patch_nso.py', TOOLS / 'sdk_patches.py', TOOLS / 'engine_patches.py', *sorted((REPO / 'dm/games').glob('*/patches.py'))]
        found = []
        for p in files:
            for n, line in enumerate(p.read_text(encoding='utf-8').splitlines(), 1):
                if re.search(r'MRS_TPIDRRO|0x[dD]53[bB][dD]0[46]|0x[dD]51[bB][dD]04', line) and not (p.name == 'patch_nso.py' and 'kinds[o] = (' in line):
                    found.append(f'{p.relative_to(REPO)}:{n}')
        self.assertEqual(found, [])


if __name__ == '__main__':
    unittest.main()
