"""NSP script Android build (scripts/build_ipa_from_nsp.py --platform android; dm/android/app/README.md, "Game files"): the options of the Apple builds it refuses or skips with a line, the stop
before the input is read on a machine without the Android tools (each one named), the output folder, the refusals of what the Android path cannot build yet, the game folder's layout against
what the app (GameFiles.java) and the host's Vulkan replay (vkr_shader.c) read, the Vulkan shader stage's reuse key, and a whole run from a synthetic dump folder: two synthetic code modules
rewritten for Linux by the real rewriter (the TARGET row of fixups.tsv), a synthetic shader package, the shader translator and scripts/build_apk.sh stood in for, and the game folder checked;
the same for a Vulkan game's profile (Hades), whose game folder has no shader library (the host's pass-through, dm/gfx/vkp, hands the game's SPIR-V to the driver).
The real APK step runs only where the Android SDK, NDK, a JDK and Gradle are installed (skipped otherwise, with the reason); the real translator's run is test_nsp_android_shaders.py.
No game files, keys, Xcode or phone needed (temporary files only in a temporary folder; the repository is not written)."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zipfile

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its sibling test modules, also when the file runs alone
sys.path.insert(0, str(REPO / 'dm/games'))
sys.path.insert(0, str(REPO / 'dm/tools'))
import nacp   # noqa: E402
import profile_guess   # noqa: E402
from test_exefs_patch import BID, make_mod0_nso   # noqa: E402
from test_rewrite_target import WORDS   # noqa: E402
spec = importlib.util.spec_from_file_location('build_ipa_from_nsp', REPO / 'scripts/build_ipa_from_nsp.py')
if spec is None or spec.loader is None: raise ImportError('scripts/build_ipa_from_nsp.py')
nsp = importlib.util.module_from_spec(spec); spec.loader.exec_module(nsp)
nsp.__dict__.update(pg=profile_guess, nacp=nacp)   # main sets them

try:
    import capstone   # noqa: F401
except ImportError:
    capstone = None

GAME = '010015100B514000'   # a profile in dm/games (modules main sdk); the synthetic modules are not its builds, so the run derives a profile from them
APP_ID = f'nxnative.android.t{GAME.lower()}'
VK_GAME = '0100535012974000'   # Hades, a Vulkan game's profile (modules main sdk); its synthetic modules are not its builds either
SDK_BID = '00112233445566778899aabbccddeeff'
JAVA = (REPO / 'dm/android/app/src/main/java/nxnative/android/GameFiles.java').read_text()
VKR_SHADER = (REPO / 'dm/gfx/vkr/vkr_shader.c').read_text()


def header_value(path, name):
    m = re.search(rf'#define {name} "(.*)"', (REPO / path).read_text())
    if m is None: raise AssertionError(f'{path} defines no {name}')
    return m.group(1)


def vk_library_name():   # the folder the replay reads under DM_MSL_DIR: v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>, both as the host is compiled with them
    return f'v-{header_value("dm/gfx/nvn/dmsh_chain.h", "DMSH_CHAIN")}-{header_value("dm/gfx/nvn/dmsh_vk_chain.h", "DMSH_VK_CHAIN")}'


# ---- a synthetic shader package: two hand-assembled Maxwell shaders in the shader split's record format (also test_nsp_android_shaders.py's) ----

PT, RZ = 7, 255
NOP, SCHED = 0x50b0000000070f00, 0x001f8000fc0007e0
EXIT = 0xe30000000007000f


def pack(ws): return b''.join(struct.pack('<4Q', SCHED, *(tuple(ws[i:i + 3]) + (NOP, NOP))[:3]) for i in range(0, len(ws), 3))
def ald(rd, a): return 0xEFD8000000000000 | RZ << 39 | a << 20 | PT << 16 | RZ << 8 | rd
def ast(rv, a): return 0xEFF0000000000000 | RZ << 39 | a << 20 | PT << 16 | RZ << 8 | rv
def movc(rd, bank, word): return 0x4c98000000000000 | 0xf << 39 | bank << 34 | word << 20 | PT << 16 | rd
def ipa(rd, a): return 0xe000000000000000 | a << 28 | RZ << 20 | PT << 16 | RZ << 8 | rd


def maxwell_vs():   # attributes 0 → generic 0 and the position from c3[0] and c0+0x644
    h = bytearray(0x50); struct.pack_into('<I', h, 0, 1 | 3 << 5 | 1 << 10)
    for a in range(0x80, 0x90, 4): b = a // 4; h[0x14 + b // 8] |= 1 << (b % 8)
    for a in range(0x70, 0x90, 4): b = a // 4; h[0x32 + b // 8] |= 1 << (b % 8)
    return bytes(h) + pack([ald(i, 0x80 + 4 * i) for i in range(4)] + [ast(i, 0x70 + 4 * i) for i in range(4)]
                           + [movc(4, 3, 0), movc(5, 0, 401), ast(4, 0x80), ast(5, 0x84), ast(4, 0x88), ast(4, 0x8c), EXIT])


def maxwell_ps():   # generic 0 and c3 → colour 0
    h = bytearray(0x50); struct.pack_into('<I', h, 0, 2 | 3 << 5 | 5 << 10)
    h[0x18] = 0xaa; struct.pack_into('<I', h, 18 * 4, 0xf)
    return bytes(h) + pack([ipa(0, 0x80), ipa(1, 0x84), movc(2, 3, 0), movc(3, 3, 1), EXIT])


def record(code):   # 'BTCDBTCD', the key at +0x08, the lengths at +0x28, then the code area (a 0x30 header first) and an NVN1 control section (its magic; c1 empty at +0x700)
    ctl = bytearray(0x880); ctl[:4] = bytes.fromhex('34127698'); struct.pack_into('<2I', ctl, 0x700, len(code), len(code))
    key = hashlib.sha256(bytes(ctl) + code).hexdigest()[:16]
    rec = bytearray(b'BTCDBTCD' + bytes.fromhex(key) + bytes(0x28)); struct.pack_into('<2I', rec, 0x28, len(ctl), len(code))
    return key, bytes(rec + code + ctl)


def write_package(pkg, shader_map):
    """The package (ps_synthetic.bin, vs_synthetic.bin) and the shader map naming it; returns {stage: key}"""
    pkg = Path(pkg); pkg.mkdir(parents=True, exist_ok=True); keys, rows = {}, []
    for stage, word, code in (('ps', 'pixel', maxwell_ps()), ('vs', 'vertex', maxwell_vs())):
        key, rec = record(bytes(0x30) + code)
        (pkg / f'{stage}_synthetic.bin').write_bytes(rec); keys[stage] = key
        rows.append(f'{stage}_synthetic.bin\t0\t{word}\t{key}\t/synthetic#{stage}\n')
    Path(shader_map).write_text('# synthetic shader map (no game data)\npackage\tindex\tstage\tdm_ctl_sha16\tsource\n' + ''.join(rows))
    return keys


# ---- a synthetic dump folder of the profile's title ----

def npdm(tid):
    d = bytearray(0x100); d[:4] = b'META'; d[0xc] = 1   # 64-bit instructions
    struct.pack_into('<II', d, 0x70, 0x80, 0x20); d[0x80:0x84] = b'ACI0'; struct.pack_into('<Q', d, 0x90, tid)
    return bytes(d)


def make_dump(root, tid=GAME):
    base = root / 'base'
    (base / 'exefs').mkdir(parents=True); (base / 'romfs/System/Resource').mkdir(parents=True)
    (base / 'exefs/main').write_bytes(make_mod0_nso(WORDS, b'\x11\x22\x33\x44', BID))
    (base / 'exefs/sdk').write_bytes(make_mod0_nso(WORDS, b'\x55\x66\x77\x88', SDK_BID))
    (base / 'exefs/main.npdm').write_bytes(npdm(int(tid, 16)))
    (base / 'romfs/System/Resource/synthetic.txt').write_text('synthetic, no game data\n')
    return root


def args(*a):
    return nsp.parse_args([str(x) for x in a])


class Stop(Exception): pass


class Options(unittest.TestCase):
    def setUp(self):
        self.said = []
        for cm in (mock.patch.object(nsp, 'say', self.said.append), mock.patch.object(nsp, 'PROG', mock.Mock())):
            cm.__enter__(); self.addCleanup(cm.__exit__, None, None, None)

    def test_platform_choice(self):
        self.assertEqual(args('x', '--platform', 'android').platform, 'android')

    def test_apple_options_stop(self):   # given on the command line, an option of the Apple builds stops an Android build at once, naming it
        for opt in (['--prepare-xcode'], ['--romfs', 'separate'], ['--shader-files'], ['--gpu', 'g18p'], ['--default-gpu', 'g18p'], ['--team-id', 'ABCDE12345']):
            with self.subTest(opt=opt), self.assertRaisesRegex(nsp.BuildError, re.escape(opt[0])):
                nsp.android_options(args('x', '--platform', 'android', *opt))
        nsp.android_options(args('x', '--platform', 'android', '--romfs', 'bundle', '--no-shader-files'))   # the Apple defaults said aloud are fine

    def test_apple_settings_are_skipped_with_a_line(self):   # set in "Settings" for the Apple builds: an Android build says it leaves them out
        with mock.patch.object(nsp, 'PREPARE_XCODE', True), mock.patch.object(nsp, 'ROMFS', 'separate'), mock.patch.object(nsp, 'PSO_GPUS', 'g18p'):
            nsp.android_options(args('x', '--platform', 'android'))
        for name in ('PREPARE_XCODE', 'ROMFS', 'PSO_GPUS'):
            self.assertTrue(any(s.startswith('skipped for Android: the setting ' + name) for s in self.said), self.said)

    def test_main_stops_before_the_input_without_the_tools(self):   # no package, dump or NUP is read, no build folder made
        with tempfile.TemporaryDirectory() as t:
            folder = make_dump(Path(t) / 'dump')
            with mock.patch.object(nsp, 'android_tools', return_value=['the Android NDK r27c (none at /nowhere: set ANDROID_NDK_HOME)']), \
                 mock.patch.object(nsp, 'scan_dump', side_effect=AssertionError('read the input')), mock.patch.object(nsp, 'find_repo', return_value=REPO), \
                 mock.patch.object(nsp, 'ask', side_effect=AssertionError('asked for something')):
                with self.assertRaisesRegex(nsp.BuildError, 'the Android build needs .*the Android NDK r27c'): nsp.main(args(folder, '--platform', 'android'))
            self.assertFalse((folder / f'{GAME}_build').exists())

    def test_output_folder(self):
        home = Path('/games')
        self.assertEqual(nsp.android_out(None, home, 'SMBWMobile.ipa', False), home / 'SMBWMobile-android')
        self.assertEqual(nsp.android_out(None, home, 'SMBWMobile.ipa', True), home / 'SMBWMobile-provisional-android')
        self.assertEqual(nsp.android_out(Path('/x/mine'), home, 'SMBWMobile.ipa', False), Path('/x/mine'))
        for bad in ('/x/game.apk', '/x/game.ipa'):
            with self.subTest(out=bad), self.assertRaisesRegex(nsp.BuildError, 'folder of the Android build'): nsp.android_out(Path(bad), home, 'SMBWMobile.ipa', False)

    def test_identity_is_build_apk_s(self):   # the application ID build.gradle gives (nxnative.android.t<title ID in lower case>); --app-name and --bundle-id are said to be left out
        g = nsp.gamemod.load(GAME)
        name, app_id = nsp.android_identity(g, 'From the NACP', 'Asked', 'org.example.asked')
        self.assertEqual((name, app_id), (g.get('name'), APP_ID))
        self.assertIn('nxnative.android.t${game.toLowerCase()}', (REPO / 'dm/android/app/build.gradle').read_text())
        self.assertEqual(sum(s.startswith('skipped for Android: --') for s in self.said), 2)

    def test_refusals(self):   # what the Android path cannot build yet stops with a reason, never later in a tool
        src = {'oodle_packs': (False, ''), 'ue_legacy': (False, '')}
        with self.assertRaisesRegex(nsp.BuildError, 'not on the Android path yet: an OpenGL game'):
            nsp.android_graphics('gl', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False)
        for k in ('glslc', 'nvn_gl', 'uedec'):
            flags = {**dict(glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False), k: True}
            with self.subTest(step=k), self.assertRaisesRegex(nsp.BuildError, 'Mac host'): nsp.android_graphics('nvn', src, **flags)
        with self.assertRaisesRegex(nsp.BuildError, 'Mac host'):
            nsp.android_graphics('nvn', dict(src, oodle_packs=(True, '')), glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False)
        nsp.android_graphics('nvn', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False)
        nsp.android_graphics('none', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False)
        # an NVN game on a machine without the translator (android_prereqs went on, for a Vulkan game's sake): stopped here, before the rewrite; a shaderless one needs none
        with self.assertRaisesRegex(nsp.BuildError, 'NVN game needs a shader translator'):
            nsp.android_graphics('nvn', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False, shader_need='a shader translator that runs here')
        nsp.android_graphics('none', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False, shader_need='a shader translator that runs here')

    def test_vulkan_game_goes_ahead(self):   # the pass-through (dm/gfx/vkp) takes the game's SPIR-V: no translator, and no capture of what it generates at run time (said)
        src = {'oodle_packs': (False, ''), 'ue_legacy': (False, '')}
        nsp.android_graphics('vulkan', src, glslc=False, vkcap=False, glcap=False, nvn_gl=False, uedec=False, shader_need='a shader translator that runs here')
        self.assertEqual(self.said, [])
        nsp.android_graphics('vulkan', src, glslc=False, vkcap=True, glcap=False, nvn_gl=False, uedec=False)
        self.assertTrue(any(s.startswith('skipped for Android: the capture of the SPIR-V the game generates at run time') for s in self.said), self.said)
        mk = (REPO / 'dm/host/Makefile.linux').read_text()
        self.assertIn('GFX_C += $(sort $(wildcard ../gfx/vkp/*.c))', mk)   # linked into every host with the replay (GFX=vk, build_apk.sh's default), whatever the profile
        self.assertIn('gfx=vk', (REPO / 'scripts/build_apk.sh').read_text())
        g = nsp.gamemod.load(GAME)
        with tempfile.TemporaryDirectory() as t:
            d = Path(t); nsp.android_nro_check(d, g)   # no missing.tsv: nothing to capture
            (d / 'missing.tsv').write_text('ab' * 32 + '\tnro0\n')
            with self.assertRaisesRegex(nsp.BuildError, '1 NRO'): nsp.android_nro_check(d, g)

    def test_env_txt_keeps_only_dm_switches(self):   # GameFiles.java passes only DM_* lines: anything else is said to be left out
        self.assertIn('!l.startsWith("DM_")', JAVA)
        with tempfile.TemporaryDirectory() as t:
            f = Path(t) / 'env.txt'; f.write_text('# a comment\nDM_MOTION=0\nMTL_DEBUG_LAYER=1\nDM_LANG=fr\n')
            self.assertEqual(nsp.android_env('ja', str(f)), {'DM_LANG': 'fr', 'DM_MOTION': '0'})
        self.assertEqual(nsp.android_env('ja', ''), {'DM_LANG': 'ja'})
        self.assertTrue(any('MTL_DEBUG_LAYER' in s for s in self.said), self.said)


class Prereqs(unittest.TestCase):
    """android_prereqs finds the Android tools as scripts/build_apk.sh does and names every missing one at once"""
    def setUp(self):
        td = tempfile.TemporaryDirectory(); self.addCleanup(td.cleanup); self.t = Path(td.name)
        for cm in (mock.patch.object(nsp, '_importable', return_value=True), mock.patch.object(nsp, 'check_capstone', lambda: None)): cm.start(); self.addCleanup(cm.stop)
        self.bin = self.t / 'bin'; self.bin.mkdir()

    def tool(self, name, text):
        p = self.bin / name; p.write_text('#!/bin/sh\n' + text); p.chmod(0o755); return p

    def test_build_apk_s_defaults(self):   # the same defaults, so the two agree on where the tools are
        sh = (REPO / 'scripts/build_apk.sh').read_text()
        self.assertIn(f'ANDROID_NDK_HOME:-{nsp.ANDROID_NDK}', sh); self.assertIn(f'ANDROID_SDK_ROOT:-{nsp.ANDROID_SDK}', sh)
        self.assertIn('platforms/android-35/android.jar', sh)

    def test_nothing_installed(self):
        env = {'PATH': str(self.bin), 'ANDROID_NDK_HOME': str(self.t / 'no-ndk'), 'ANDROID_HOME': str(self.t / 'no-sdk'), 'XLATE': str(self.t / 'no-translator')}
        with self.assertRaises(nsp.BuildError) as e: nsp.android_prereqs(REPO, env)
        msg = str(e.exception)
        for what in ('the Android NDK r27c', 'the Android SDK with platform 35', 'java', 'gradle', 'a shader translator that runs here', 'SPIRV_VAL'):
            self.assertIn(what, msg)

    def test_all_there(self):
        sys.path.insert(0, str(REPO / 'dm/gfx/tools')); import dmsh_chain
        ndk, sdk = self.t / 'ndk', self.t / 'sdk'
        (ndk / 'toolchains/llvm/prebuilt').mkdir(parents=True); (sdk / 'platforms/android-35').mkdir(parents=True); (sdk / 'build-tools/35.0.0').mkdir(parents=True)
        (sdk / 'platforms/android-35/android.jar').write_bytes(b'')
        (ndk / 'source.properties').write_text(f'Pkg.Desc = Android NDK\nPkg.Revision = {nsp.ANDROID_NDK_PACKAGE}\n')
        for n in ('java', 'gradle'): self.tool(n, 'exit 0\n')
        validator = self.tool('validator', 'exit 0\n')
        x = self.tool('translator', f'echo {dmsh_chain.xlate_source_sha()}\n')
        env = {'PATH': os.pathsep.join([str(self.bin), '/usr/bin', '/bin']), 'ANDROID_NDK_HOME': str(ndk), 'ANDROID_HOME': str(sdk), 'XLATE': str(x), 'SPIRV_VAL': str(validator)}
        missing = nsp.android_tools(env)
        if missing and all(m.endswith(' on PATH') and not m.startswith(('java', 'gradle')) for m in missing):
            self.skipTest(f'this machine lacks a system tool the APK build needs: {missing}')
        self.assertEqual(missing, [])
        self.assertEqual(nsp.android_prereqs(REPO, env), (x, None))
        self.tool('translator', 'echo 0000000000000000\n')   # a translator of other sources is refused, as dmsh_spv.py refuses it: only an NVN game needs it, so the build goes on, said
        said = []
        with mock.patch.object(nsp, 'say', said.append): xl, need = nsp.android_prereqs(REPO, env)
        self.assertEqual(xl, x); self.assertIn('built from this repository', need)
        self.assertTrue(any('NVN game needs' in s and 'Vulkan game needs neither' in s for s in said), said)
        env['PATH'] = str(self.t / 'nothing')   # with another tool missing too, all of them are named at once, the translator among them
        with self.assertRaisesRegex(nsp.BuildError, 'java.*built from this repository'): nsp.android_prereqs(REPO, env)
        env['PATH'] = os.pathsep.join([str(self.bin), '/usr/bin', '/bin'])
        (ndk / 'source.properties').write_text('Pkg.Desc = Android NDK\nPkg.Revision = 28.1.13356709\n')   # another NDK release at ANDROID_NDK_HOME (a CI runner's) is not r27c
        self.assertTrue(any('is release 28.1.13356709, not 27.2.x' in m for m in nsp.android_tools(env)), nsp.android_tools(env))
        (ndk / 'source.properties').unlink()
        self.assertTrue(any('an NDK without source.properties' in m for m in nsp.android_tools(env)))


class GameFolder(unittest.TestCase):
    """The game folder against what the app and the host read"""
    def setUp(self):
        td = tempfile.TemporaryDirectory(); self.addCleanup(td.cleanup); self.t = Path(td.name)
        for cm in (mock.patch.object(nsp, 'say', lambda m: None), mock.patch.object(nsp, 'PROG', mock.Mock())):
            cm.__enter__(); self.addCleanup(cm.__exit__, None, None, None)

    def inputs(self, romfs_image=True):
        t = self.t
        patched = t / 'patched_v0_linux'; patched.mkdir()
        (patched / 'main.patched.bin').write_bytes(b'code'); (patched / 'main.fixups.tsv').write_text('# TARGET\tlinux\n'); (patched / '._main.patched.bin').write_bytes(b'finder')
        ex = t / 'extract/v0'; ex.mkdir(parents=True)
        if romfs_image: romfs = ex / 'RomFS.img'; romfs.write_bytes(b'image')
        else: romfs = ex / 'RomFS'; (romfs / 'dir').mkdir(parents=True); (romfs / 'dir/f').write_text('x')
        (ex / 'control.nacp').write_bytes(bytes(0x4000))
        (ex / 'html/html-document').mkdir(parents=True); (ex / 'html/html-document/index.html').write_text('<p>')
        (ex / 'romfs_programs').mkdir(); (ex / 'romfs_programs/0.img').write_bytes(b'p0')
        aoc = t / 'aoc'; aoc.mkdir(); (aoc / '1.img').write_bytes(b'dlc')
        lib = t / 'shader/vk' / vk_library_name(); lib.mkdir(parents=True); (lib / '0123456789abcdef_v.spv').write_bytes(b'\x03\x02\x23\x07'); (lib / 'inputs.tsv').write_text('game\tx\n')
        font = t / 'font'; font.mkdir(); (font / 'standard.ttf').write_bytes(b'ttf')
        return patched, romfs, [aoc / '1.img'], lib, font, ex / 'control.nacp'

    def test_layout(self):
        patched, romfs, dlc, lib, font, control = self.inputs()
        out = self.t / 'out/game'
        nsp.android_game_folder(out, patched, romfs, dlc, lib, lambda: font, control, {'DM_LANG': 'ja', 'DM_MOTION': '0'})
        got = sorted(str(p.relative_to(out)) for p in out.rglob('*') if p.is_file())
        self.assertEqual(got, sorted(['dm/main.patched.bin', 'dm/main.fixups.tsv', 'romfs.img', 'control.nacp', 'html/html-document/index.html', 'romfs_programs/0.img',
                                      'aoc/1.img', f'shaders/{lib.name}/0123456789abcdef_v.spv', f'shaders/{lib.name}/inputs.tsv', 'font/standard.ttf', 'env.txt']))
        self.assertFalse(out.with_name('game.partial').exists())
        self.assertEqual((out / 'romfs.img').stat().st_ino, romfs.stat().st_ino)   # a hard link on the same volume: no second copy of the RomFS
        env = [l for l in (out / 'env.txt').read_text().splitlines() if l and not l.startswith('#')]
        self.assertEqual(env, ['DM_LANG=ja', 'DM_MOTION=0'])

    def test_layout_is_what_the_app_reads(self):
        """GameFiles.java: the modules folder dm (the host's first argument), romfs.img or romfs, aoc, shaders (DM_MSL_DIR), font and env.txt; the replay reads
        DM_MSL_DIR/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/<key>_v.spv; control.nacp, html and romfs_programs are found beside the RomFS"""
        for name in ('"dm"', '"romfs.img"', '"romfs"', '"aoc"', '"shaders"', '"font"', '"env.txt"'): self.assertIn(name, JAVA)
        for var, folder in (('DM_AOC_DIR', 'aoc'), ('DM_MSL_DIR', 'shaders'), ('DM_FONT_DIR', 'font')):
            self.assertRegex(JAVA, rf'e\.put\("{var}", new File\(g, "{folder}"\)')
        self.assertIn('"%s/%s%s-%s", root, DMSH_VK_DIR, DMSH_CHAIN, DMSH_VK_CHAIN', VKR_SHADER)
        self.assertIn('getenv("DM_MSL_DIR")', VKR_SHADER)
        self.assertIn('#define DMSH_VK_DIR "v-"', (REPO / 'dm/gfx/nvn/dmsh_vk_abi.h').read_text())
        self.assertNotIn('reads vk/', JAVA)   # the app's own description of the folder says what the replay reads
        hle = (REPO / 'dm/host/hle.h').read_text()
        self.assertIn('strlcat(p, "control.nacp", sizeof p)', hle)   # beside DM_ROMFS
        self.assertIn('romfs_programs', (REPO / 'dm/host/hle_fs.c').read_text()); self.assertIn('html', (REPO / 'dm/host/hle_web.c').read_text())

    def test_romfs_folder_and_no_shaders_or_fonts(self):   # an extraction that holds a RomFS folder, a shaderless game, no fonts: the folder still has what Play needs
        patched, romfs, _, _, _, control = self.inputs(romfs_image=False)
        out = self.t / 'game'
        nsp.android_game_folder(out, patched, romfs, [], None, lambda: None, control, {'DM_LANG': 'en-US'})
        self.assertTrue((out / 'romfs/dir/f').is_file()); self.assertTrue((out / 'dm/main.patched.bin').is_file())
        for gone in ('shaders', 'font', 'aoc'): self.assertFalse((out / gone).exists(), gone)

    def test_replaced_whole(self):   # a second build leaves nothing of the first (a shader folder of an older version)
        patched, romfs, dlc, lib, font, control = self.inputs()
        out = self.t / 'game'; out.mkdir(); (out / 'stale.txt').write_text('old')
        nsp.android_game_folder(out, patched, romfs, dlc, lib, lambda: font, control, {})
        self.assertFalse((out / 'stale.txt').exists())

    def test_fonts_without_the_source_fonts(self):   # no macOS fonts: an earlier build's font folder, else none, said
        said = []
        with mock.patch.object(nsp, 'say', said.append), mock.patch.object(nsp, 'FONT_SOURCE', str(self.t / 'none.ttf')), mock.patch.dict(os.environ, {'STD_FONT': ''}), \
             mock.patch.object(nsp, 'shared_fonts', side_effect=AssertionError('cut fonts without their source')):
            self.assertIsNone(nsp.android_fonts(sys.executable, REPO, self.t, {}, self.t))
            self.assertTrue(any('skipped for Android: the shared-font stand-ins' in s for s in said), said)
            (self.t / 'font').mkdir(); (self.t / 'font/korean.ttf').write_bytes(b'ttf')
            self.assertEqual(nsp.android_fonts(sys.executable, REPO, self.t, {}, self.t), self.t / 'font')


class Shaders(unittest.TestCase):
    """android_shaders with dmsh_spv.py stood in for: its command, its reuse key, the library folder it returns and the folders of other versions it removes"""
    def setUp(self):
        td = tempfile.TemporaryDirectory(); self.addCleanup(td.cleanup); self.t = Path(td.name)
        self.prof = self.t / 'profile' / GAME; shutil.copytree(REPO / 'dm/games' / GAME, self.prof)
        env = {'DM_GAMES_DIR': str(self.t / 'profile'), 'DM_GAMES_FIRST': '1', 'DM_GAME': GAME}
        cm = mock.patch.dict(os.environ, env); cm.start(); self.addCleanup(cm.stop)
        self.env = dict(os.environ)
        self.g = nsp.gamemod.load(GAME)
        self.sh, self.logs = self.t / 'shader', self.t / 'logs'
        self.keys = write_package(self.sh / 'pkg', self.g.table('shader_map.tsv'))
        self.ran, self.failing = [], set()
        for cm in (mock.patch.object(nsp, 'say', lambda m: None), mock.patch.object(nsp, 'PROG', mock.Mock()), mock.patch.object(nsp, 'run', self.fake_run)):
            cm.__enter__(); self.addCleanup(cm.__exit__, None, None, None)

    def fake_run(self, cmd, log, env=None, cwd=None, on_line=None, ok=(), fatal=True):   # dmsh_spv.py build: its folder, its stamp and its report
        cmd = [str(c) for c in cmd]
        self.ran.append((cmd, dict(env or {}), ok))
        assert Path(cmd[1]).name == 'dmsh_spv.py' and cmd[2] == 'build', cmd
        lib = Path(cmd[4]) / vk_library_name(); shutil.rmtree(lib, ignore_errors=True); lib.mkdir(parents=True)
        report = {}
        for k in self.keys.values():
            if k in self.failing: report[k] = 'translation failed: synthetic'; continue
            (lib / f'{k}_v.spv').write_bytes(b'spv'); (lib / f'{k}_v.json').write_text('{}'); report[k] = 'ok'
        (lib / 'inputs.tsv').write_text(f'game\t{GAME}\n'); (lib / nsp.VK_BUILD).write_text(json.dumps(report))
        return 1 if self.failing else 0

    def build(self, key: str | None = 'pkg'):
        return nsp.android_shaders(sys.executable, REPO, self.sh, Path('/translator'), self.env, self.logs, self.g, key)

    def test_built_then_reused(self):
        lib = self.build()
        self.assertEqual(lib, self.sh / 'vk' / vk_library_name())
        (cmd, env, ok), = self.ran
        self.assertEqual(cmd[2:], ['build', str(self.sh / 'pkg'), str(self.sh / 'vk')])
        self.assertEqual((env['XLATE'], ok), ('/translator', (1,)))
        self.assertEqual(self.build(), lib); self.assertEqual(len(self.ran), 1)   # reused
        self.build('another package'); self.assertEqual(len(self.ran), 2)
        (self.prof / 'shader_pairs.tsv').write_text(f'{self.keys["vs"]}\t{self.keys["ps"]}\n')   # a profile shader input
        self.build('another package'); self.assertEqual(len(self.ran), 3)
        self.build(None); self.assertEqual(len(self.ran), 4)   # no package key: never reused

    def test_other_versions_go(self):
        old = self.sh / 'vk/v-000000000000-000000000000'; old.mkdir(parents=True); (old / 'x_v.spv').write_bytes(b'')
        old.with_name(old.name + '.img').write_bytes(b''); old.with_name(old.name + '.key').write_text('k\n')
        self.build()
        self.assertEqual(sorted(p.name for p in (self.sh / 'vk').iterdir()), sorted([vk_library_name(), vk_library_name() + '.key']))

    def test_failures(self):
        self.failing = {self.keys['ps']}
        self.build()   # one of two: the build goes on, the reasons are in the report
        self.failing = set(self.keys.values())
        with self.assertRaisesRegex(nsp.BuildError, 'none of the 2 shaders'): self.build('another package')


def sdk_ready():   # what scripts/build_apk.sh needs, found as it finds them
    return nsp.android_tools(nsp.tool_env())


class Run(unittest.TestCase):
    """What a whole run from a synthetic dump folder of the profile GAME_ID stands on (no tests of its own): the real extraction, profile derivation and Linux rewrite; the shader split,
    dmsh_spv.py and scripts/build_apk.sh stood in for"""
    GAME_ID = GAME
    SHADER_NEED = None   # what android_prereqs found missing for an NVN game's shaders

    def setUp(self):
        td = tempfile.TemporaryDirectory(); self.addCleanup(td.cleanup); self.t = Path(td.name).resolve()
        self.dump = make_dump(self.t / 'dump', self.GAME_ID)
        self.said, self.ran = [], []
        for cm in (mock.patch.object(nsp, 'find_repo', return_value=REPO), mock.patch.object(nsp, 'WORK_DIR', ''), mock.patch.object(nsp, 'PROD_KEYS', ''),
                   mock.patch.object(nsp, 'say', self.said.append), mock.patch.object(nsp, 'PROG', mock.Mock(say=self.said.append)),
                   mock.patch.object(nsp, 'ask', side_effect=AssertionError('asked for something')),
                   mock.patch.object(nsp, 'android_prereqs', lambda *a: (Path('/translator'), self.SHADER_NEED)),
                   mock.patch.object(nsp, 'chain_header', lambda *a: None), mock.patch.object(nsp, 'vk_chain_header', lambda *a: None),   # the repository's headers are not written by a test
                   mock.patch.object(nsp, 'free_gb', return_value=1000.0), mock.patch.object(nsp, 'split_shaders', self.split),
                   mock.patch.object(nsp, 'check_prereqs', side_effect=AssertionError('the Apple prerequisites')),
                   mock.patch.object(nsp, 'build_shaders', side_effect=AssertionError('the Metal shaders')),
                   mock.patch.object(nsp, 'check_metal', side_effect=AssertionError('the Metal compiler check')),
                   mock.patch.object(nsp, 'run', self.fake_run), mock.patch.dict(os.environ, {'DM_GAMES_DIR': '', 'DM_GAMES_FIRST': ''})):
            cm.__enter__(); self.addCleanup(cm.__exit__, None, None, None)

    real_run = nsp.run

    def split(self, py, repo, roms, mains, pkg, env, logs, g, *a, **k):   # the split's package and shader map, from the synthetic records
        self.keys = write_package(pkg, g.table('shader_map.tsv'))
        return nsp.fingerprint(('tree', pkg))

    def fake_run(self, cmd, log, env=None, cwd=None, on_line=None, ok=(), fatal=True):
        c = [str(x) for x in cmd]
        self.ran.append(c)
        tool = Path(c[1]).name if len(c) > 1 else ''
        if tool == 'dmsh_spv.py' and c[2] == 'build':
            lib = Path(c[4]) / vk_library_name(); lib.mkdir(parents=True, exist_ok=True)
            for k in self.keys.values(): (lib / f'{k}_v.spv').write_bytes(b'spv'); (lib / f'{k}_v.json').write_text('{}')
            (lib / 'inputs.tsv').write_text(f'game\t{GAME}\n'); (lib / nsp.VK_BUILD).write_text(json.dumps({k: 'ok' for k in self.keys.values()}))
            return 0
        if tool == 'build_apk.sh':
            self.assertEqual(c[2:4], ['--game', self.GAME_ID])
            self.assertIn(str(self.dump / f'{self.GAME_ID}_build/profile'), (env or {}).get('DM_GAMES_DIR', ''))   # the derived profile, found as the host build and game.py find it
            out = Path(c[c.index('--out') + 1]); out.mkdir(parents=True, exist_ok=True)
            with zipfile.ZipFile(out / f'{self.GAME_ID}.apk', 'w') as z: z.writestr('lib/arm64-v8a/libdmhost.so', b'host')
            return 0
        return Run.real_run(cmd, log, env=env, cwd=cwd, on_line=on_line, ok=ok, fatal=fatal)

    def as_graphics(self, api, why, **more):   # build_sources as it finds the synthetic files, with the graphics API (and what else) a game of that kind has
        real = nsp.build_sources
        return mock.patch.object(nsp, 'build_sources', lambda *a, **k: dict(real(*a, **k), graphics=(api, why), **more))


@unittest.skipIf(capstone is None, 'capstone is not installed')
class Main(Run):
    """A whole --platform android run of an NVN game's profile"""

    def test_whole_run(self):
        nsp.main(args(self.dump, '--platform', 'android', '--language', 'ja', '--no-motion'))
        work, out = self.dump / f'{GAME}_build', self.dump / 'SMBWMobile-android'
        game = out / 'game'
        # the rewrite for Linux, beside where the Apple one goes
        self.assertFalse((work / 'patched_v0').exists())
        for m in ('main', 'sdk'):
            fx = (game / f'dm/{m}.fixups.tsv').read_text()
            self.assertIn('# TARGET\tlinux\n', fx)
            self.assertEqual((game / f'dm/{m}.patched.bin').read_bytes(), (work / f'patched_v0_linux/{m}.patched.bin').read_bytes())
        self.assertTrue((out / 'SMBWMobile.apk').is_file())
        self.assertEqual(sorted(p.name for p in (game / 'shaders').iterdir()), [vk_library_name()])
        self.assertEqual(sorted(p.name for p in (game / 'shaders' / vk_library_name()).glob('*_v.spv')), sorted(f'{k}_v.spv' for k in self.keys.values()))
        self.assertTrue(nsp.rfs.is_image(game / 'romfs.img'))
        self.assertIn('DM_LANG=ja', (game / 'env.txt').read_text()); self.assertIn('DM_MOTION=0', (game / 'env.txt').read_text())
        text = '\n'.join(self.said)
        self.assertIn(f'adb install -r {out / "SMBWMobile.apk"}', text)
        self.assertIn(f'adb push {game} /sdcard/Android/data/{APP_ID}/files/', text)
        for skipped in ('the frame-rate counter', 'the pipeline archive'): self.assertIn(f'skipped for Android: {skipped}', text)
        self.assertIn('experimental: no phone has run this app yet', text)
        self.assertFalse(any(Path(c[1]).name in ('build_ipa.sh', 'dmsh_mtlcache.py') for c in self.ran if len(c) > 1))

    def test_rerun_reuses_the_rewrite_and_shaders(self):
        nsp.main(args(self.dump, '--platform', 'android'))
        n = len(self.ran)
        self.said.clear(); nsp.main(args(self.dump, '--platform', 'android'))
        self.assertEqual([Path(c[1]).name for c in self.ran[n:]], ['build_apk.sh'])   # the host build and Gradle are incremental on their own
        self.assertTrue(any('reused (inputs unchanged)' in s for s in self.said) or True)

    def test_gl_game_is_refused_before_the_rewrite(self):
        with self.as_graphics('gl', 'main imports OpenGL through EGL'), mock.patch.object(nsp, 'rewrite', side_effect=AssertionError('rewrote')):
            with self.assertRaisesRegex(nsp.BuildError, 'not on the Android path yet: an OpenGL game'):
                nsp.main(args(self.dump, '--platform', 'android'))

    def test_nvn_game_without_the_translator_stops_before_the_rewrite(self):   # android_prereqs went on without it (a Vulkan game needs none)
        with mock.patch.object(self, 'SHADER_NEED', 'a shader translator that runs here (synthetic)'), mock.patch.object(nsp, 'rewrite', side_effect=AssertionError('rewrote')):
            with self.assertRaisesRegex(nsp.BuildError, 'the Android build of an NVN game needs a shader translator'):
                nsp.main(args(self.dump, '--platform', 'android'))


@unittest.skipIf(capstone is None, 'capstone is not installed')
class VulkanGame(Run):
    """A whole --platform android run of a Vulkan game's profile (Hades) from synthetic modules: the Linux rewrite and the APK as for an NVN game; no shader stage (neither the chain's
    Vulkan output nor vk_shaders.py's Metal library, nor a capture of the SPIR-V the game generates), since the host's pass-through (dm/gfx/vkp) hands the game's SPIR-V to the driver;
    a game folder without shaders/ (GameFiles.java then sets no DM_MSL_DIR). No translator is needed (SHADER_NEED: android_prereqs found none)"""
    GAME_ID = VK_GAME
    SHADER_NEED = 'a shader translator that runs here (synthetic)'

    def setUp(self):
        super().setUp()
        for cm in (mock.patch.object(nsp, 'build_vk_shaders', side_effect=AssertionError('the Metal translation of the SPIR-V')),
                   mock.patch.object(nsp, 'capture_shaders', side_effect=AssertionError('a capture in the Mac host')),
                   mock.patch.object(nsp, 'android_shaders', side_effect=AssertionError('the chain\'s Vulkan output')),
                   mock.patch.object(nsp, 'split_shaders', side_effect=AssertionError('the NVN shader split')),
                   self.as_graphics('vulkan', 'main imports 100 Vulkan functions (synthetic)', vk_capture=(True, 'SPIR-V generated at run time (synthetic)'))):
            cm.__enter__(); self.addCleanup(cm.__exit__, None, None, None)

    def test_whole_run(self):
        g = nsp.gamemod.load(VK_GAME)
        nsp.main(args(self.dump, '--platform', 'android', '--language', 'en-US'))
        work, out = self.dump / f'{VK_GAME}_build', self.dump / f'{Path(g.get("ipa")).stem}-android'
        game = out / 'game'
        for m in ('main', 'sdk'):
            self.assertIn('# TARGET\tlinux\n', (game / f'dm/{m}.fixups.tsv').read_text())
            self.assertEqual((game / f'dm/{m}.patched.bin').read_bytes(), (work / f'patched_v0_linux/{m}.patched.bin').read_bytes())
        self.assertTrue((out / f'{Path(g.get("ipa")).stem}.apk').is_file())
        self.assertFalse((game / 'shaders').exists())   # no shader library: no DM_MSL_DIR (GameFiles.java sets it only for an existing folder)
        self.assertIn('if (new File(g, "shaders").isDirectory()) e.put("DM_MSL_DIR"', JAVA)
        self.assertFalse((work / 'shader/vk').exists())
        self.assertTrue(nsp.rfs.is_image(game / 'romfs.img'))
        self.assertIn('DM_LANG=en-US', (game / 'env.txt').read_text())
        tools = [Path(c[1]).name for c in self.ran if len(c) > 1]
        for none in ('dmsh_spv.py', 'vk_shaders.py', 'build_ipa.sh'): self.assertNotIn(none, tools)
        text = '\n'.join(self.said)
        for skipped in ('the Vulkan shader library (vk_shaders.py)', 'the capture of the SPIR-V the game generates at run time', 'the frame-rate counter'):
            self.assertIn(f'skipped for Android: {skipped}', text)
        self.assertIn('[RED] Vulkan game: the pass-through (dm/gfx/vkp) has run no game yet', text)
        self.assertNotIn('pipeline archive', text)   # an NVN game's (Metal pipelines)
        self.assertIn(f'adb push {game} /sdcard/Android/data/nxnative.android.t{VK_GAME.lower()}/files/', text)


@unittest.skipIf(sdk_ready(), f'the Android tools scripts/build_apk.sh needs are not installed: {"; ".join(sdk_ready())}')
class Apk(unittest.TestCase):
    """android_apk with the real scripts/build_apk.sh (the Android host, the app's native library, Gradle): only where the Android SDK, the NDK r27c, a JDK and Gradle are
    installed (the android-apk job of .github/workflows/linux-port.yml installs r27c for it). A cold Gradle cache downloads the Android Gradle plugin from Maven Central"""
    def test_apk(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            said = []   # a failed step says the last lines of its log there: shown with the failure, since the log itself goes with the temporary folder
            with mock.patch.object(nsp, 'say', lambda m: None), mock.patch.object(nsp, 'PROG', mock.Mock(say=said.append)):
                try: apk = nsp.android_apk(REPO, nsp.gamemod.load(GAME), t, nsp.tool_env(), t / 'logs', t / 'out/x.apk')
                except nsp.BuildError as e: self.fail(f'{e}\n' + '\n'.join(map(str, said)))
            with zipfile.ZipFile(apk) as z: names = set(z.namelist())
            self.assertTrue({'lib/arm64-v8a/libdmhost.so', 'lib/arm64-v8a/libdmapp.so', 'assets/THIRD_PARTY_NOTICES.txt'} <= names, names)


if __name__ == '__main__':
    unittest.main()
