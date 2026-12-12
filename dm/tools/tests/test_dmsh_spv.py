"""The Vulkan output of the translation chain (dm/gfx/tools/dmsh_spv.py, docs/reference/shaders.md "Vulkan output of the translation chain"): its SPIR-V rewrites, its reflection and
its version stamp. Modules come from GLSL compiled here with glslangValidator, written with the translator's resource names; the tests skip without glslangValidator or spirv-val.
With XLATE set to a build of dm/gfx/tools/dmsh_xlate for this machine, two hand-assembled Maxwell shaders also go through the translator and the whole conversion. No game files."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
TOOLS = ROOT / 'dm/gfx/tools'
sys.path.insert(0, str(TOOLS))
import dmsh_chain  # noqa: E402
import dmsh_spv  # noqa: E402
from dmsh_spv import Module  # noqa: E402

GLSLANG = shutil.which('glslangValidator')
SPIRV_VAL = os.environ.get('SPIRV_VAL') or shutil.which('spirv-val')
NEED = unittest.skipUnless(GLSLANG and SPIRV_VAL, 'glslangValidator and spirv-val (SPIRV-Tools) are needed')


def glsl(stage, text):
    with tempfile.TemporaryDirectory() as d:
        src, out = os.path.join(d, 'x.' + {'vs': 'vert', 'ps': 'frag', 'cs': 'comp', 'gs': 'geom'}[stage]), os.path.join(d, 'x.spv')
        open(src, 'w').write(text)
        assert GLSLANG   # NEED skips the tests that get here without it
        r = subprocess.run([GLSLANG, '-V', '--target-env', 'vulkan1.1', '-o', out, src], capture_output=True, text=True)
        if r.returncode: raise AssertionError(r.stdout + r.stderr)
        return open(out, 'rb').read()


# a vertex shader as the translator writes one: the support buffer, the game's constant bank c3 (slot 0) and the driver bank c0, read at row 401 (byte 0x1910)
VS = '''#version 450
layout(set = 0, binding = 0) uniform support_buffer_T { vec4 rt[8]; } support_buffer;
layout(set = 0, binding = 1) uniform vp_c3_T { vec4 data[4096]; } vp_c3;
layout(set = 0, binding = 2) uniform vp_c0_T { vec4 data[4096]; } vp_c0;
layout(location = 0) in vec4 in_attr0;
layout(location = 1) in vec4 in_attr1;
layout(location = 0) out vec4 out_attr0;
layout(location = 1) out vec4 out_attr1;
void main() {
    float b = uintBitsToFloat(floatBitsToUint(in_attr1.x) + 1u);
    gl_Position = vec4(min(in_attr0.x, vp_c3.data[0].x), max(in_attr0.y, b), clamp(in_attr0.z, 0.0, 1.0), vp_c0.data[401].x);
    out_attr0 = in_attr0;
    if (in_attr0.w > 0.0) return;
    out_attr1 = support_buffer.rt[0];
}
'''
VS_RES = {'cbufs': [{'binding': 2, 'slot': 0, 'fixed': 0}, {'binding': 1, 'slot': 3, 'fixed': 4}], 'sbufs': [], 'textures': [], 'images': [], 'notes': []}

PS = '''#version 450
layout(set = 0, binding = 0) uniform support_buffer_T { vec4 rt[8]; } support_buffer;
layout(set = 0, binding = 1) uniform sampler2DArray fp_t_tcb_8;
layout(location = 0) in vec4 in_attr0;
layout(location = 2) flat in ivec4 in_attr2;
layout(location = 0) out vec4 out_attr0;
void main() { out_attr0 = texture(fp_t_tcb_8, in_attr0.xyz) + vec4(in_attr2); }
'''
PS_RES = {'cbufs': [], 'sbufs': [], 'images': [], 'notes': [], 'frag_out_map': 15,
          'textures': [{'binding': 1, 'type': 259, 'format': 'Unknown', 'cbuf_slot': -1, 'handle': 8, 'array': 1, 'separate': False, 'flags': 0}]}


def words(data): return struct.unpack(f'<{len(data) // 4}I', data)


class Version(unittest.TestCase):
    def test_header_is_current(self):
        self.assertIn(f'"{dmsh_spv.vk_version()}"', open(dmsh_spv.VK_HEADER).read(), 'run dm/gfx/tools/dmsh_spv.py --header and commit dm/gfx/nvn/dmsh_vk_chain.h')

    def test_outside_the_metal_chain(self):
        # the Vulkan output has its own version: its files are not in DMSH_CHAIN, so a change to them does not make every Mac and iOS library stale
        for f in dmsh_spv.VK_FILES + ['nvn/dmsh_vk_chain.h']: self.assertNotIn(f, dmsh_chain.FILES)
        self.assertEqual(dmsh_spv.library_name('c', 'v'), 'v-c-v')

    def test_build_functions_lift(self):
        ns = dmsh_spv.lifted({})
        for name in dmsh_spv.LIFT: self.assertIn(name, ns)


@NEED
class Rewrites(unittest.TestCase):
    def test_ieee_minmax(self):
        m = Module(glsl('vs', VS))
        self.assertEqual(dmsh_spv.ieee_minmax(m), 3)
        g = m.glsl()
        ops = {x[4] for x in m.of(dmsh_spv.OP_EXT_INST) if x[3] == g}
        self.assertFalse(ops & {dmsh_spv.GLSL_FMIN, dmsh_spv.GLSL_FMAX, dmsh_spv.GLSL_FCLAMP})
        self.assertTrue({dmsh_spv.GLSL_NMIN, dmsh_spv.GLSL_NMAX, dmsh_spv.GLSL_NCLAMP} <= ops)
        dmsh_spv.validate(m.bytes(), 'ieee')

    def test_depth_spec(self):
        m = Module(glsl('vs', VS))
        self.assertTrue(dmsh_spv.depth_spec(m, 'vs'))
        spec = [x for x in m.of(dmsh_spv.OP_DECORATE) if x[2] == dmsh_spv.DEC_SPEC_ID]
        self.assertEqual([x[3] for x in spec], [dmsh_spv.VK['VK_SPEC_DEPTH_GL']])
        # one select of the rewritten depth before each of main's two returns
        sel = [x for x in m.of(169) if x[3] == spec[0][1]]   # OpSelect on the constant
        self.assertEqual(len(sel), 2)
        dmsh_spv.validate(m.bytes(), 'depth')

    def test_depth_spec_geometry(self):
        m = Module(glsl('gs', '#version 450\nlayout(points) in;\nlayout(points, max_vertices = 2) out;\n'
                        'void main() { gl_Position = gl_in[0].gl_Position; EmitVertex(); gl_Position.x += 1.0; EmitVertex(); }\n'))
        self.assertTrue(dmsh_spv.depth_spec(m, 'gs'))
        self.assertEqual(len([x for x in m.of(169)]), 2)   # before each of the two vertices emitted
        dmsh_spv.validate(m.bytes(), 'depth gs')

    def test_outputs(self):
        m = Module(glsl('vs', VS))
        self.assertEqual(dmsh_spv.init_outputs(m), [0, 1])
        self.assertEqual(dmsh_spv.pad_outputs(m, [1, 2, 5]), [2, 5])
        self.assertEqual(sorted(dmsh_spv.generic_outputs(m)), [0, 1, 2, 5])
        dmsh_spv.validate(m.bytes(), 'outputs')

    def test_int_inputs(self):
        self.assertEqual(dmsh_spv.int_inputs(Module(glsl('vs', VS))), {1: 'uint'})

    def test_alpha_test(self):
        m = Module(glsl('ps', PS))
        self.assertTrue(dmsh_spv.alpha_test(m))
        spec = [x for x in m.of(dmsh_spv.OP_DECORATE) if x[2] == dmsh_spv.DEC_SPEC_ID]
        self.assertEqual([x[3] for x in spec], [dmsh_spv.VK['VK_SPEC_ALPHA_FUNC']])
        self.assertEqual(len(m.of(dmsh_spv.OP_KILL)), 1)   # one test before main's one return
        self.assertEqual(len([x for x in m.of(dmsh_spv.OP_VARIABLE) if x[3] == 9]), 1)   # the PushConstant reference
        dmsh_spv.validate(m.bytes(), 'alpha')
        # no colour output 0, no test
        self.assertFalse(dmsh_spv.alpha_test(Module(glsl('ps', '#version 450\nlayout(location = 1) out vec4 o;\nvoid main() { o = vec4(1.0); }\n'))))

    def test_xfb(self):
        m = Module(glsl('vs', VS))
        # buffer 0 takes output 0 whole; buffer 1 takes components 1-2 of output 0 and component 0 of a location the shader does not write (captured as 0)
        tf = [{'stride': 16, 'outputs': [[0, 0, 4]]}, {'stride': 12, 'outputs': [[0, 1, 2], [7, 0, 1]]}, [], []]
        got = dmsh_spv.xfb(m, 'vs', tf)
        self.assertEqual([g[0] for g in got], [0, 1, 1])
        self.assertEqual([g[2:] for g in got], [[0, 4, 'whole'], [0, 2, 'copy'], [8, 1, 'copy']])
        self.assertIn(dmsh_spv.CAP_TRANSFORM_FEEDBACK, [x[1] for x in m.of(dmsh_spv.OP_CAPABILITY)])
        self.assertTrue(any(x[2] == dmsh_spv.MODE_XFB for x in m.of(dmsh_spv.OP_EXEC_MODE)))
        strides = {x[3] for x in m.of(dmsh_spv.OP_DECORATE) if x[2] == dmsh_spv.DEC_XFB_STRIDE}
        self.assertEqual(strides, {16, 12})
        dmsh_spv.validate(m.bytes(), 'xfb')
        self.assertEqual(dmsh_spv.xfb(Module(glsl('vs', VS)), 'vs', None), [])

    def test_prune_capabilities(self):
        m = Module(glsl('cs', '#version 450\nlayout(local_size_x = 64) in;\nlayout(set = 0, binding = 0) buffer B { float v[]; } b;\n'
                        'void main() { b.v[gl_GlobalInvocationID.x] *= 2.0; }\n'))
        for cap in (10, 61, 25):   # Float64, GroupNonUniform, ImageGatherExtended: declared and not used, as the translator does
            m.ins.insert(1, [dmsh_spv.OP_CAPABILITY, cap])
        pruned = dmsh_spv.prune_capabilities(m)
        self.assertEqual(sorted(pruned), sorted(['Float64', 'GroupNonUniform', 'ImageGatherExtended']))
        self.assertEqual([x[1] for x in m.of(dmsh_spv.OP_CAPABILITY)], [1])
        used = Module(glsl('cs', '#version 450\n#extension GL_ARB_gpu_shader_fp64 : require\nlayout(local_size_x = 1) in;\n'
                           'layout(set = 0, binding = 0) buffer B { double v[]; } b;\nvoid main() { b.v[0] *= 2.0; }\n'))
        self.assertNotIn('Float64', dmsh_spv.prune_capabilities(used))


@NEED
class Convert(unittest.TestCase):
    def test_vertex(self):
        data, refl = dmsh_spv.convert('00000000000000a1', 'vs', glsl('vs', VS), VS_RES, {'c1': ''}, pad=[3])
        w = words(data)
        kinds = {b['kind']: b for b in refl['bindings']}
        self.assertEqual(set(kinds), {'support', 'cbuf', 'drvcb'})
        self.assertEqual((kinds['cbuf']['reg'], kinds['cbuf']['fixed']), (0, 4))
        self.assertEqual(kinds['drvcb']['bank'], 0)
        for b in refl['bindings']:   # every resource in the vertex set, bindings dense; the patch offsets point at the set and binding literals
            vk = b['vk']
            self.assertEqual(vk['set'], dmsh_spv.VK['VK_SET_VS'])
            self.assertEqual((w[vk['patch']['set']], w[vk['patch']['binding']]), (vk['set'], vk['binding']))
        self.assertEqual(sorted(b['vk']['binding'] for b in refl['bindings']), [0, 1, 2])
        self.assertEqual(refl['drv_reads'], {'0': {'vec4_offsets': [401 * 16], 'dynamic': False}})
        self.assertEqual(refl['spec_constants'][0]['id'], dmsh_spv.VK['VK_SPEC_DEPTH_GL'])
        self.assertEqual(refl['rewrites']['pad_outputs'], [3])
        self.assertEqual([i['location'] for i in refl['vertex_inputs']], [0, 1])
        self.assertEqual(refl['key'], '00000000000000a1' + dmsh_spv.VK['VK_SUFFIX'])
        self.assertEqual((refl['chain'], refl['vk_chain']), (dmsh_chain.version(), dmsh_spv.vk_version()))

    def test_pixel(self):
        data, refl = dmsh_spv.convert('00000000000000b2', 'ps', glsl('ps', PS), PS_RES)
        kinds = {b['kind']: b for b in refl['bindings']}
        self.assertEqual(set(kinds), {'support', 'tex', 'samp_tex'})
        self.assertEqual(kinds['tex']['vk']['type'], 'combined_image_sampler')
        self.assertEqual(kinds['samp_tex']['vk']['sampler_of'], 'fp_t_tcb_8')
        self.assertEqual(kinds['tex']['vk']['binding'], kinds['samp_tex']['vk']['binding'])
        self.assertTrue(all(b['vk']['set'] == dmsh_spv.VK['VK_SET_PS'] for b in refl['bindings']))
        self.assertEqual([(i['location'], i['type'], i.get('flat', False)) for i in refl['inputs']], [(0, 'float', False), (2, 'int', True)])
        self.assertEqual(refl['frag_out_map'], 15)
        # colour output 0 carries the alpha test: its function a specialization constant (default always), its reference a push constant
        self.assertEqual(refl['spec_constants'], [{'id': dmsh_spv.VK['VK_SPEC_ALPHA_FUNC'], 'name': 'alpha_func', 'type': 'uint', 'default': 8}])
        self.assertEqual(refl['push_constants'], [{'name': 'alpha_ref', 'offset': dmsh_spv.VK['VK_PUSH_ALPHA_REF'], 'type': 'float'}])
        self.assertTrue(refl['rewrites']['alpha_test'])

    def test_wrong_stage(self):
        with self.assertRaises(ValueError): dmsh_spv.convert('k', 'ps', glsl('vs', VS), VS_RES)

    def test_write_pair(self):
        data, refl = dmsh_spv.convert('00000000000000b2', 'ps', glsl('ps', PS), PS_RES)
        with tempfile.TemporaryDirectory() as d:
            dmsh_spv.write_pair(d, '00000000000000b2', data, refl)
            self.assertEqual(sorted(os.listdir(d)), ['00000000000000b2_v.json', '00000000000000b2_v.spv'])
            self.assertEqual(json.load(open(os.path.join(d, '00000000000000b2_v.json')))['spv_sha256'], refl['spv_sha256'])


# ---- through the translator (XLATE): two Maxwell shaders assembled here ----

PT, RZ = 7, 255
NOP, SCHED = 0x50b0000000070f00, 0x001f8000fc0007e0
EXIT = 0xe30000000007000f


def pack(ws): return b''.join(struct.pack('<4Q', SCHED, *(tuple(ws[i:i + 3]) + (NOP, NOP))[:3]) for i in range(0, len(ws), 3))
def ald(rd, a): return 0xEFD8000000000000 | RZ << 39 | a << 20 | PT << 16 | RZ << 8 | rd
def ast(rv, a): return 0xEFF0000000000000 | RZ << 39 | a << 20 | PT << 16 | RZ << 8 | rv
def movc(rd, bank, word): return 0x4c98000000000000 | 0xf << 39 | bank << 34 | word << 20 | PT << 16 | rd
def ipa(rd, a): return 0xe000000000000000 | a << 28 | RZ << 20 | PT << 16 | RZ << 8 | rd
def tex(rd, ra, handle): return 0b11000 << 59 | 7 << 51 | 0xf << 31 | 1 << 28 | handle << 36 | RZ << 20 | PT << 16 | ra << 8 | rd


def maxwell_vs():   # attributes 0 → generic 0 and position from c3[0] and c0+0x644
    h = bytearray(0x50); struct.pack_into('<I', h, 0, 1 | 3 << 5 | 1 << 10)
    for a in range(0x80, 0x90, 4): b = a // 4; h[0x14 + b // 8] |= 1 << (b % 8)
    for a in range(0x70, 0x90, 4): b = a // 4; h[0x32 + b // 8] |= 1 << (b % 8)
    return bytes(h) + pack([ald(i, 0x80 + 4 * i) for i in range(4)] + [ast(i, 0x70 + 4 * i) for i in range(4)]
                           + [movc(4, 3, 0), movc(5, 0, 401), ast(4, 0x80), ast(5, 0x84), ast(4, 0x88), ast(4, 0x8c), EXIT])


def maxwell_ps():   # generic 0 → a 2D texture of handle 8
    h = bytearray(0x50); struct.pack_into('<I', h, 0, 2 | 3 << 5 | 5 << 10)
    h[0x18] = 0xaa; struct.pack_into('<I', h, 18 * 4, 0xf)
    return bytes(h) + pack([ipa(0, 0x80), ipa(1, 0x84), tex(0, 0, 8), movc(4, 3, 0), EXIT])


@NEED
@unittest.skipUnless(os.environ.get('XLATE'), 'XLATE (a build of dm/gfx/tools/dmsh_xlate for this machine) is not set')
class Translator(unittest.TestCase):
    def test_end_to_end(self):
        x = dmsh_spv.xlate_path()
        with tempfile.TemporaryDirectory() as d:
            jobs = []
            for key, stage, code, texs in (('vs', 'vs', maxwell_vs(), {}), ('ps', 'ps', maxwell_ps(), {'0': '2d'})):
                p = os.path.join(d, key + '.bin'); open(p, 'wb').write(code)
                jobs.append(dict(key=key, stage=stage, code=p, tex=texs, img={}, attr={}, fout={}, debug=False, reduced=True))
            jp = os.path.join(d, 'jobs.json'); json.dump(jobs, open(jp, 'w'))
            r = subprocess.run([x, jp, d], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            out = {}
            for key in ('vs', 'ps'):
                out[key] = dmsh_spv.convert(key, key, open(os.path.join(d, key + '.spv'), 'rb').read(), json.load(open(os.path.join(d, key + '.res.json'))), pad=[0])[1]
        vs, ps = out['vs'], out['ps']
        self.assertEqual({b['kind'] for b in vs['bindings']}, {'support', 'cbuf', 'drvcb'})
        self.assertEqual(vs["drv_reads"]["0"]["vec4_offsets"], [0x640])   # MOV word 401: byte 0x644, in the row at 0x640
        self.assertTrue(vs['rewrites']['depth_spec'])
        self.assertEqual(vs['capabilities'], ['Shader'])   # the translator's fixed set pruned
        self.assertEqual({b['kind'] for b in ps['bindings']}, {'support', 'tex', 'samp_tex'})
        self.assertEqual(ps['capabilities'], ['Shader'])


if __name__ == '__main__':
    unittest.main()
