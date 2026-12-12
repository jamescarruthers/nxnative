#!/usr/bin/env python3
# Shader fixtures of the Vulkan replay tests (dm/gfx/tests/Makefile.linux, t_vk_nvn.c): GLSL written as the translator writes its shaders (its resource names and the res.json
# it gives beside each module), compiled with glslangValidator and passed through the chain's own Vulkan output step, dmsh_spv.convert (dm/gfx/tools/dmsh_spv.py), so the
# replay reads the same module form and reflection as a game's library. No game shader is involved. Each fixture is written as <out>/<name>_v.spv and <out>/<name>_v.json;
# the test copies them under the shader keys its programs get (hle_nvn.c prog_key), which depend on control sections it makes itself.
# Usage: vk_fixtures.py <out dir>   (needs glslangValidator and spirv-val on PATH, as test_dmsh_spv.py does)
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))))
sys.path.insert(0, os.path.join(ROOT, 'dm', 'gfx', 'tools'))
import dmsh_spv  # noqa: E402

# Vertex: position from attribute 0, scaled and offset by c[3][0] (uniform buffer slot 0); attribute 1 passed on (texture coordinates or a color)
VS = '''#version 450
layout(set = 0, binding = 0) uniform vp_c3_T { vec4 data[4096]; } vp_c3;
layout(location = 0) in vec4 in_attr0;
layout(location = 1) in vec4 in_attr1;
layout(location = 0) out vec4 out_attr0;
void main() {
    gl_Position = vec4(in_attr0.xy * vp_c3.data[0].xy + vp_c3.data[0].zw, in_attr0.z, 1.0);
    out_attr0 = in_attr1;
}
'''
VS_RES = {'cbufs': [{'binding': 0, 'slot': 3, 'fixed': 4}], 'sbufs': [], 'textures': [], 'images': [], 'notes': []}

# Pixel, textured: the 2D texture of combined slot 0 (handle word 8: c2 + 0x20)
PS_TEX = '''#version 450
layout(set = 0, binding = 0) uniform sampler2D fp_t_tcb_8;
layout(location = 0) in vec4 in_attr0;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = texture(fp_t_tcb_8, in_attr0.xy); }
'''
PS_TEX_RES = {'cbufs': [], 'sbufs': [], 'images': [], 'notes': [], 'frag_out_map': 15,
              'textures': [{'binding': 0, 'type': 3, 'format': 'Unknown', 'cbuf_slot': -1, 'handle': 8, 'array': 0, 'separate': False, 'flags': 0}]}

# Pixel, flat: the interpolated attribute as the color
PS_COLOR = '''#version 450
layout(location = 0) in vec4 in_attr0;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = in_attr0; }
'''
PS_COLOR_RES = {'cbufs': [], 'sbufs': [], 'textures': [], 'images': [], 'notes': [], 'frag_out_map': 15}

FIXTURES = [('vs', 'vs', VS, VS_RES), ('ps_tex', 'ps', PS_TEX, PS_TEX_RES), ('ps_color', 'ps', PS_COLOR, PS_COLOR_RES)]


def glsl(stage, text, glslang):
    with tempfile.TemporaryDirectory() as d:
        src, out = os.path.join(d, 'x.' + {'vs': 'vert', 'ps': 'frag'}[stage]), os.path.join(d, 'x.spv')
        open(src, 'w').write(text)
        r = subprocess.run([glslang, '-V', '--target-env', 'vulkan1.1', '-o', out, src], capture_output=True, text=True)
        if r.returncode:
            sys.exit(r.stdout + r.stderr)
        return open(out, 'rb').read()


def main():
    if len(sys.argv) != 2:
        sys.exit('usage: vk_fixtures.py <out dir>')
    glslang = shutil.which('glslangValidator')
    if not glslang:
        sys.exit('[RED] glslangValidator is not installed: the Vulkan replay tests compile their shader fixtures with it')
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, stage, text, res in FIXTURES:
        data, refl = dmsh_spv.convert(name, stage, glsl(stage, text, glslang), res, {'c1': ''}, pad=[1] if stage == 'vs' else ())
        open(os.path.join(out, name + '_v.spv'), 'wb').write(data)
        open(os.path.join(out, name + '_v.json'), 'w').write(json.dumps(refl, indent=1) + '\n')


if __name__ == '__main__':
    main()
