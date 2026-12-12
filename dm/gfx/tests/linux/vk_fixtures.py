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

# Pixel, a separate texture with a separate sampler and a storage buffer: handle type 2 (0x2057005A: separate texture 0 at c2 word 0x5A, separate sampler 1 at word 0x15C);
# storage slot 2 of the pixel stage (its address at c0 0x510 + 0x10 * 2): data[0] is added to the texel, data[1] is written with the interpolated attribute
PS_SEP = '''#version 450
layout(set = 0, binding = 0) uniform sampler2D fp_t_tcb_2057005A;
layout(set = 0, binding = 1, std430) buffer fp_s0_T { vec4 data[]; } fp_s0;
layout(location = 0) in vec4 in_attr0;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = texture(fp_t_tcb_2057005A, in_attr0.xy) + fp_s0.data[0]; fp_s0.data[1] = in_attr0; }
'''
PS_SEP_RES = {'cbufs': [], 'images': [], 'notes': [], 'frag_out_map': 15,
              'sbufs': [{'binding': 1, 'slot': 0, 'cb_slot': 0, 'cb_offset': (0x510 + 0x10 * 2) // 4, 'flags': 1}],
              'textures': [{'binding': 0, 'type': 3, 'format': 'Unknown', 'cbuf_slot': -1, 'handle': 0x2057005A, 'array': 0, 'separate': True, 'flags': 0}]}

# Compute, 8x8 groups: image slot 0 (handle word 0x48: c2 + 0x120) written, the left half (x < 32) with data[0] of storage slot 1 (its address at c0 0x310 + 0x10), the right half
# green; the first invocation writes data[1] = (the group counts, 1)
CS = '''#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0, std430) buffer cp_s0_T { vec4 data[]; } cp_s0;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D cp_i_tcb_48;
void main() {
    ivec2 g = ivec2(gl_GlobalInvocationID.xy);
    imageStore(cp_i_tcb_48, g, g.x < 32 ? cp_s0.data[0] : vec4(0.0, 1.0, 0.0, 1.0));
    if (g == ivec2(0)) cp_s0.data[1] = vec4(vec3(gl_NumWorkGroups), 1.0);
}
'''
CS_RES = {'cbufs': [], 'textures': [], 'notes': [],
          'sbufs': [{'binding': 0, 'slot': 0, 'cb_slot': 0, 'cb_offset': (0x310 + 0x10 * 1) // 4, 'flags': 1}],
          'images': [{'binding': 1, 'type': 3, 'format': 'R8G8B8A8Unorm', 'cbuf_slot': -1, 'handle': 0x48, 'array': 0, 'separate': False, 'flags': 2}]}

# Geometry: each triangle drawn as it is and mirrored in x (x -> -x), its attribute passed on
GS = '''#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 6) out;
layout(location = 0) in vec4 in_attr0[];
layout(location = 0) out vec4 out_attr0;
void main() {
    for (int m = 0; m < 2; m++) {
        for (int i = 0; i < 3; i++) {
            vec4 p = gl_in[i].gl_Position;
            gl_Position = vec4(m == 0 ? p.x : -p.x, p.yzw);
            out_attr0 = in_attr0[i];
            EmitVertex();
        }
        EndPrimitive();
    }
}
'''
GS_RES = {'cbufs': [], 'sbufs': [], 'textures': [], 'images': [], 'notes': []}

# Geometry: each triangle as it is, into viewport 1 (gl_ViewportIndex: multiViewport)
GS_VP = '''#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 in_attr0[];
layout(location = 0) out vec4 out_attr0;
void main() {
    for (int i = 0; i < 3; i++) {
        gl_Position = gl_in[i].gl_Position;
        gl_ViewportIndex = 1;
        out_attr0 = in_attr0[i];
        EmitVertex();
    }
    EndPrimitive();
}
'''

# Vertex, capturing transform feedback: the vertex shader above with its position also as output 1; buffer 0 takes output 1's xyz and output 0 (the colour), 28 bytes a vertex:
# the layout of the quads' own vertices, so DrawTransformFeedback can draw them again (the "tf" of the translator job, dmsh_build.py tf_layout)
VS_TF = VS.replace('layout(location = 0) out vec4 out_attr0;', 'layout(location = 0) out vec4 out_attr0;\nlayout(location = 1) out vec4 out_attr1;').replace(
    'out_attr0 = in_attr1;', 'out_attr0 = in_attr1;\n    out_attr1 = in_attr0;')
VS_TF_JOB = {'c1': '', 'tf': [{'stride': 28, 'outputs': [[1, 0, 3], [0, 0, 4]]}, [], [], []]}

# Pixel: the colour from the graphics push constants (c[24] row 1: block 0, byte 16)
PS_PUSH = '''#version 450
layout(set = 0, binding = 0) uniform fp_c24_T { vec4 data[4096]; } fp_c24;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = fp_c24.data[1]; }
'''
PS_PUSH_RES = {'cbufs': [], 'sbufs': [], 'textures': [], 'images': [], 'notes': [], 'frag_out_map': 15}

# Pixel: a buffer texture in combined slot 0 (handle word 8), element 0 on the left half of the target, element 1 on the right
PS_TBUF = '''#version 450
layout(set = 0, binding = 0) uniform samplerBuffer fp_t_tcb_8;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = texelFetch(fp_t_tcb_8, gl_FragCoord.x < 32.0 ? 0 : 1); }
'''
PS_TBUF_RES = {'cbufs': [], 'sbufs': [], 'images': [], 'notes': [], 'frag_out_map': 15,
               'textures': [{'binding': 0, 'type': 2, 'format': 'Unknown', 'cbuf_slot': -1, 'handle': 8, 'array': 0, 'separate': False, 'flags': 0}]}

# Hull (tessellation control): a patch of three control points passed on, every level 1
HS = '''#version 450
layout(vertices = 3) out;
layout(location = 0) in vec4 in_attr0[];
layout(location = 0) out vec4 out_attr0[];
void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    out_attr0[gl_InvocationID] = in_attr0[gl_InvocationID];
    gl_TessLevelInner[0] = 1.0; gl_TessLevelInner[1] = 1.0;
    gl_TessLevelOuter[0] = 1.0; gl_TessLevelOuter[1] = 1.0; gl_TessLevelOuter[2] = 1.0; gl_TessLevelOuter[3] = 1.0;
}
'''
HS_RES = {'cbufs': [], 'sbufs': [], 'textures': [], 'images': [], 'notes': []}
HS_JOB = {'c1': '', 'tess_mode': {'spacing': 'equal'}}
# Domain (tessellation evaluation): the patch's triangle by barycentric weights. The module is written for quads with a clockwise winding, as the translator writes fixed modes; the
# control section declares triangles and counter-clockwise ("tess_mode"), which the replay must give it: as quads the patch would cover another shape
DS = '''#version 450
layout(quads, equal_spacing, cw) in;
layout(location = 0) in vec4 in_attr0[];
layout(location = 0) out vec4 out_attr0;
void main() {
    vec3 w = gl_TessCoord;
    gl_Position = w.x * gl_in[0].gl_Position + w.y * gl_in[1].gl_Position + w.z * gl_in[2].gl_Position;
    out_attr0 = in_attr0[0];
}
'''
DS_RES = {'cbufs': [], 'sbufs': [], 'textures': [], 'images': [], 'notes': []}
DS_JOB = {'c1': '', 'tess_mode': {'mode': 'triangles', 'winding': 'ccw'}}

FIXTURES = [('vs', 'vs', VS, VS_RES), ('ps_tex', 'ps', PS_TEX, PS_TEX_RES), ('ps_color', 'ps', PS_COLOR, PS_COLOR_RES), ('ps_sep', 'ps', PS_SEP, PS_SEP_RES),
            ('cs_img', 'cs', CS, CS_RES), ('gs_mirror', 'gs', GS, GS_RES), ('gs_vp1', 'gs', GS_VP, GS_RES), ('vs_tf', 'vs', VS_TF, VS_RES, VS_TF_JOB), ('ps_push', 'ps', PS_PUSH, PS_PUSH_RES),
            ('ps_tbuf', 'ps', PS_TBUF, PS_TBUF_RES), ('hs_pass', 'hs', HS, HS_RES, HS_JOB), ('ds_tri', 'ds', DS, DS_RES, DS_JOB)]


def glsl(stage, text, glslang):
    with tempfile.TemporaryDirectory() as d:
        src, out = os.path.join(d, 'x.' + {'vs': 'vert', 'ps': 'frag', 'cs': 'comp', 'gs': 'geom', 'hs': 'tesc', 'ds': 'tese'}[stage]), os.path.join(d, 'x.spv')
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
    for name, stage, text, res, *job in FIXTURES:
        data, refl = dmsh_spv.convert(name, stage, glsl(stage, text, glslang), res, job[0] if job else {'c1': ''}, pad=[1] if stage == 'vs' else ())
        open(os.path.join(out, name + '_v.spv'), 'wb').write(data)
        open(os.path.join(out, name + '_v.json'), 'w').write(json.dumps(refl, indent=1) + '\n')


if __name__ == '__main__':
    main()
