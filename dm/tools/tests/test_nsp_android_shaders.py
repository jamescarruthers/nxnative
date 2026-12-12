"""NSP script Android build, its shader stage with the real tools (scripts/build_ipa_from_nsp.py android_shaders): the synthetic shader package of test_nsp_android.py (two hand-assembled Maxwell
shaders, no game data) translated by the real dmsh_spv.py, the shader translator (XLATE, built from this repository's sources: on Linux a dotnet publish of dm/gfx/tools/dmsh_xlate) and spirv-val,
into the folder the Vulkan replay reads (vkr_shader.c: DM_MSL_DIR/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/), stamped with the profile's inputs, then reused. Skipped without a translator that runs here,
spirv-val, or with a chain header that does not hold the version the source tree gives (the stage stops on one; the NSP script writes it again before this stage, which a test does not)."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_nsp_android import GAME, REPO, nsp, vk_library_name, write_package   # noqa: E402


def why_not():
    env = nsp.tool_env()
    if not (env.get('SPIRV_VAL') or shutil.which('spirv-val')): return 'spirv-val is not installed'
    _, why = nsp.android_translator(REPO, env)
    if why: return why
    for cmd, header in (([sys.executable, str(REPO / 'dm/gfx/tools/dmsh_chain.py')], 'dm/gfx/nvn/dmsh_chain.h'), ([sys.executable, str(REPO / 'dm/gfx/tools/dmsh_spv.py')], nsp.VK_CHAIN_H)):
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        want = r.stdout.split()[-1] if r.stdout.split() else None
        if r.returncode or not want or want not in (REPO / header).read_text(): return f'{header} does not hold the version the source tree gives ({want}): dmsh_spv.py build would stop'
    return None


WHY = why_not()


@unittest.skipIf(WHY, WHY or '')
class AndroidShaders(unittest.TestCase):
    def test_translate_then_reuse(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            prof = t / 'profile' / GAME; shutil.copytree(REPO / 'dm/games' / GAME, prof)
            with mock.patch.dict(os.environ, {'DM_GAMES_DIR': str(t / 'profile'), 'DM_GAMES_FIRST': '1', 'DM_GAME': GAME}), \
                 mock.patch.object(nsp, 'say', lambda m: None), mock.patch.object(nsp, 'PROG', mock.Mock()):
                env = nsp.tool_env(); g = nsp.gamemod.load(GAME)
                sh, logs = t / 'shader', t / 'logs'; logs.mkdir()
                keys = write_package(sh / 'pkg', g.table('shader_map.tsv'))
                xlate, _ = nsp.android_translator(REPO, env)
                lib = nsp.android_shaders(sys.executable, REPO, sh, xlate, env, logs, g, 'synthetic package')
                self.assertEqual(lib, sh / 'vk' / vk_library_name())
                report = json.loads((lib / nsp.VK_BUILD).read_text())
                self.assertEqual(report, {k: 'ok' for k in keys.values()}, (logs / 'dmsh_spv.log').read_text()[-3000:])
                for k in keys.values():
                    self.assertEqual((lib / f'{k}_v.spv').read_bytes()[:4], bytes.fromhex('03022307'))   # the SPIR-V magic
                    json.loads((lib / f'{k}_v.json').read_text())
                self.assertIn(f'game\t{GAME}', (lib / 'inputs.tsv').read_text())
                stamp = (lib / nsp.VK_BUILD).stat().st_mtime_ns
                with mock.patch.object(nsp, 'run', side_effect=AssertionError('translated again')):
                    self.assertEqual(nsp.android_shaders(sys.executable, REPO, sh, xlate, env, logs, g, 'synthetic package'), lib)
                self.assertEqual((lib / nsp.VK_BUILD).stat().st_mtime_ns, stamp)


if __name__ == '__main__':
    unittest.main()
