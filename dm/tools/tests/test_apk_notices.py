"""The APK's licence notices (dm/android/app/notices, README.md "Licence notices"): make_notices.py writes assets/THIRD_PARTY_NOTICES.txt from notices.tsv and the licence files in the
repository. Here, without the Android SDK or NDK: the generator runs and passes its checks, every third-party library the Android host links (dm/host/Makefile.linux) has an entry,
the Fraunhofer FDK AAC licence and the Apache-2.0 texts are in the output whole, and the checks themselves fail on an uncovered library or a missing licence file. With an NDK
present (ANDROID_NDK_HOME, else /opt/ndk/android-ndk-r27c) the NDK runtime's notices are also checked against its NOTICE files."""
from pathlib import Path
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
NOTICES = REPO / 'dm/android/app/notices'
SCRIPT = NOTICES / 'make_notices.py'
# What dm/host/Makefile.linux builds into the Android host from dm/third_party, kept by hand so that this list and the makefile check each other: the five libraries it
# archives and links (libvpx, dav1d, opus, fdk-aac, mbedtls), the decoder it includes as source (stb_vorbis) and the headers it compiles with (vulkan-headers)
ANDROID_THIRD_PARTY = {'libvpx', 'dav1d', 'opus', 'fdk-aac', 'mbedtls', 'stb_vorbis', 'vulkan-headers'}


def load():
    spec = importlib.util.spec_from_file_location('make_notices', SCRIPT)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class ApkNotices(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = load()
        cls.rows = cls.mod.read_table()
        cls.tmp = tempfile.mkdtemp()
        out = Path(cls.tmp) / 'THIRD_PARTY_NOTICES.txt'
        r = subprocess.run([sys.executable, str(SCRIPT), '--out', str(out)], cwd=REPO, capture_output=True, text=True)
        cls.run_result = r
        cls.text = out.read_text(encoding='utf-8') if out.is_file() else ''

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_generator_runs(self):
        self.assertEqual(self.run_result.returncode, 0, self.run_result.stdout + self.run_result.stderr)
        self.assertTrue(self.text.startswith('Open-source licences'))

    def test_every_android_library_has_an_entry(self):
        makefile = (REPO / 'dm/host/Makefile.linux').read_text()
        linked = set(re.findall(r'\.\./third_party/([A-Za-z0-9_.+-]+)', makefile))
        self.assertEqual(linked, ANDROID_THIRD_PARTY, 'dm/host/Makefile.linux builds other dm/third_party code than this test lists: update ANDROID_THIRD_PARTY and notices.tsv')
        # Each archive the host links names one of those folders (VPX_LIB from VPX = ../third_party/libvpx, ...)
        for var in re.findall(r'^(\w+)_LIB = ', makefile, re.M):
            m = re.search(rf'^{var} = \.\./third_party/([A-Za-z0-9_.+-]+)', makefile, re.M)
            if m is None:
                self.fail(f'Makefile.linux: {var}_LIB has no {var} = ../third_party/<folder>')
            self.assertIn(m.group(1), ANDROID_THIRD_PARTY)
        covered = {c for r in self.rows for c in r['covers']}
        self.assertLessEqual(ANDROID_THIRD_PARTY, covered, 'notices.tsv: a library the Android host links has no row')
        for r in self.rows:
            if r['covers']:
                self.assertIn(r['component'], self.text)

    def test_project_licence_and_out_of_tree_code(self):
        self.assertEqual(self.rows[0]['texts'], ['LICENSE'])
        self.assertIn((REPO / 'LICENSE').read_text(), self.text)
        self.assertIn((REPO / 'dm/third_party/deko3d/LICENSE').read_text(), self.text)
        self.assertIn('Copyright (c) 2020 h1k421', self.text)   # nvn.h's own header
        self.assertIn('deko3d', (REPO / 'dm/gfx/nvn/nvn_tex.c').read_text().split('\n', 3)[1])

    def test_fdk_licence_whole_and_source_offer(self):
        fdk = (REPO / 'dm/third_party/fdk-aac/NOTICE').read_text(encoding='utf-8')
        self.assertIn(fdk.rstrip('\n'), self.text)
        self.assertIn('dm/third_party/fdk-aac of the source repository this app was built from', self.text)
        self.assertIn('https://github.com/mstorsjo/fdk-aac', self.text)

    def test_apache_texts_whole(self):
        for f in ('dm/third_party/mbedtls/LICENSE', 'dm/third_party/vulkan-headers/LICENSES/Apache-2.0.txt', 'dm/third_party/vulkan-headers/LICENSES/MIT.txt',
                  'dm/third_party/libvpx/PATENTS'):
            self.assertIn((REPO / f).read_text(encoding='utf-8').rstrip('\n'), self.text, f)
        self.assertIn('TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION', self.text)
        self.assertIn('END OF TERMS AND CONDITIONS', self.text)

    def test_ndk_runtime_notices(self):
        self.assertIn((NOTICES / 'ndk_bionic_crt.txt').read_text().rstrip('\n'), self.text)
        self.assertIn('---- LLVM Exceptions to the Apache 2.0 License ----', self.text)
        ndk = os.environ.get('ANDROID_NDK_HOME') or '/opt/ndk/android-ndk-r27c'
        if not list((Path(ndk) / 'toolchains/llvm/prebuilt').glob('*/NOTICE')):
            self.skipTest(f'no NDK at {ndk}')
        self.assertEqual(self.mod.check_ndk(ndk), [])

    def test_check_fails_on_an_uncovered_library_or_a_missing_text(self):
        with tempfile.TemporaryDirectory() as d:
            repo = Path(d)
            for mf in self.mod.MAKEFILES:
                (repo / mf).parent.mkdir(parents=True, exist_ok=True)
                (repo / mf).write_text('X = ../third_party/newlib\n')
            (repo / 'dm/third_party/newlib').mkdir(parents=True)
            rows = [{'component': 'a', 'version': '-', 'licence': 'MIT', 'texts': ['dm/third_party/a/LICENSE'], 'source': '-', 'upstream': '-', 'covers': [], 'note': '-'}]
            problems = self.mod.check(rows, repo)
            self.assertTrue(any('dm/third_party/newlib' in p for p in problems), problems)
            self.assertTrue(any('dm/third_party/a/LICENSE is missing' in p for p in problems), problems)
            (repo / 'dm/third_party/a').mkdir()
            (repo / 'dm/third_party/a/LICENSE').write_text('text\n')
            rows[0]['covers'] = ['newlib']
            self.assertEqual(self.mod.check(rows, repo), [])


if __name__ == '__main__':
    unittest.main()
