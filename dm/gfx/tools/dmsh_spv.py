#!/usr/bin/env python3
# The translation chain's Vulkan output: the translator's SPIR-V of each shader (dm/gfx/tools/dmsh_xlate, the Ryujinx translator, the same job as the Metal build gives it), carried to
# Vulkan as SPIR-V instead of through SPIRV-Cross and Metal, with the rewrites a Vulkan replay needs and a reflection in the Metal reflection's terms (dmsh_abi.h binding kinds).
# The format (files, folder and stamp, reflection keys, descriptor sets, specialization constants) is written down in docs/reference/shaders.md, "Vulkan output of the translation chain";
# its constants are dm/gfx/nvn/dmsh_vk_abi.h. What each step of the Metal build becomes here (kept, redone on SPIR-V, left to the replay, or dropped as Metal's own) is the table there.
# The rewrites, on the SPIR-V words (no SPIR-V library; spirv-val checks every module):
#   prune_capabilities  capabilities and extensions the translator declares but the module does not use (Float64, the subgroup and interlock ones...), which a device without the feature refuses
#   ieee_minmax         GLSL.std.450 FMin / FMax / FClamp as NMin / NMax / NClamp: Maxwell's FMNMX returns the other operand of a NaN, as Metal's precise:: functions (dmsh_rewrite.precise)
#   single lane         dmsh_build.py spv_single_lane, for vertex and domain shaders, as the Metal build does (subgroups of one lane; exact)
#   init_outputs        a vertex or domain shader's generic outputs start as (0, 0, 0, 1), what an unwritten component reads on Maxwell (dmsh_entry.vs_init)
#   pad_outputs         outputs its paired pixel shaders read and it does not write, (0, 0, 0, 1) (dmsh_build.py vs_pad)
#   depth_spec          the GL depth rewrite under specialization constant DMSH_VK_SPEC_DEPTH_GL (dmsh_entry.vs_depth's two entry points as one module)
#   alpha_test          a pixel shader's alpha test: compare function DMSH_VK_SPEC_ALPHA_FUNC, reference a push constant (dmsh_alpha.py's test, which Metal adds as an entry point)
#   xfb                 transform feedback (VK_EXT_transform_feedback) from the job's layout (dmsh_build.py tf_layout): the Xfb execution mode and each captured output's buffer, stride
#                       and offset; a capture of part of an output, or of one the shader does not write, through an output of its own (dmsh_build.py vs_tf's stores)
#   renumber            every resource in its stage's descriptor set at dense bindings, with the word offsets of both literals in the reflection
# The job preparation (job_for, vertex_ab, tf_layout, early_fragment_tests, ps_omap, record_index) and spv_single_lane are dmsh_build.py's own functions, lifted from its source without
# running it (lifted): dmsh_build.py builds when imported, and it is part of DMSH_CHAIN, which the Vulkan version takes in whole.
# Version: the Vulkan libraries are in <out>/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/: DMSH_CHAIN (dmsh_chain.py: the translator, its sources and dmsh_build.py's job preparation, among the rest) and
# DMSH_VK_CHAIN, the digest of this file and dmsh_vk_abi.h (VK_FILES), which dm/gfx/nvn/dmsh_vk_chain.h holds. A change to either makes another folder; the profile's inputs stamp it
# (inputs.tsv, dmsh_chain.write_stamp) as they stamp b-<V>/. Neither file is part of DMSH_CHAIN, so this output changes no Metal library.
# Usage: dmsh_spv.py                                   print DMSH_VK_CHAIN
#        dmsh_spv.py --header                          rewrite dm/gfx/nvn/dmsh_vk_chain.h (after changing VK_FILES; dm/tools/tests/test_dmsh_spv.py fails on a stale one)
#        dmsh_spv.py convert <key> <stage> <spv> <res.json> <out dir> [job.json]   one translated shader → <out dir>/<key>_v.spv and <key>_v.json (job: its translator job, for c1 and the control facts)
#        dmsh_spv.py build <package dir> <out dir> [key...]   a game's shaders (DM_GAME), as dmsh_build.py takes them, into <out dir>/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/ and its image
# Environment (build): DM_GAME (required), XLATE = the translator (default the in-repo one; on Linux a build of dm/gfx/tools/dmsh_xlate, whose --source-sha must be the repository's),
# SPIRV_VAL = the validator (default spirv-val on PATH), J = translator processes
import ast, collections, concurrent.futures as cf, hashlib, json, mmap, os, re, shutil, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__)); GFX = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import dmsh_abi as abi, dmsh_reflect, dmsh_chain   # noqa: E402

VK_ABI_H = os.path.join(GFX, 'nvn/dmsh_vk_abi.h'); VK_HEADER = os.path.join(GFX, 'nvn/dmsh_vk_chain.h')
VK = abi.parse(open(VK_ABI_H).read(), VK_ABI_H)
VK_FILES = ['tools/dmsh_spv.py', 'nvn/dmsh_vk_abi.h']
BUILD = os.path.join(HERE, 'dmsh_build.py')
SET = {'vs': VK['VK_SET_VS'], 'ps': VK['VK_SET_PS'], 'hs': VK['VK_SET_HS'], 'ds': VK['VK_SET_DS'], 'gs': VK['VK_SET_GS'], 'cs': VK['VK_SET_CS']}
MODEL = {'vs': 0, 'hs': 1, 'ds': 2, 'gs': 3, 'ps': 4, 'cs': 5}   # SPIR-V execution models


def vk_version():
    h = hashlib.sha256()
    for f in VK_FILES: h.update(f.encode() + b'\0' + open(os.path.join(GFX, f), 'rb').read() + b'\0')
    return h.hexdigest()[:12]


def header_text(v):
    return ('// Generated file (dm/gfx/tools/dmsh_spv.py --header): the Vulkan output version of the translation chain this source tree expects; a Vulkan replay loads only\n'
            '// <library dir>/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/ (dmsh_chain.h holds DMSH_CHAIN). Run dmsh_spv.py --header after changing dmsh_spv.py or dmsh_vk_abi.h and commit this file with the change\n'
            f'#define DMSH_VK_CHAIN "{v}"\n')


def library_name(chain=None, vk=None): return f'{VK["VK_DIR"]}{chain or dmsh_chain.version()}-{vk or vk_version()}'


# ---- dmsh_build.py's own functions, without running it ----

LIFT = ('SG_OPS', 'SG_BUILTINS', 'spv_single_lane', '_ep_drop', 'vertex_ab', 'early_fragment_tests', 'ps_omap', 'unity_acescc_lut', 'tf_layout', 'job_for', 'record_index')


def lifted(facts=None):
    """A namespace with dmsh_build.py's functions and tables named in LIFT, compiled from its source (its top level runs a build, so it is not imported). facts: the answer
    table job_for reads (its FACTS). A name dmsh_build.py no longer defines stops here, rather than a Vulkan build drifting from the Metal one"""
    import dmsh_ampere, dmsh_meshstage, dmsh_tess
    tree = ast.parse(open(BUILD).read(), BUILD)
    keep, seen = [], set()
    for n in tree.body:
        if isinstance(n, ast.FunctionDef) and n.name in LIFT: keep.append(n); seen.add(n.name)
        elif isinstance(n, ast.Assign) and all(isinstance(t, ast.Name) and t.id in LIFT for t in n.targets): keep.append(n); seen.update(t.id for t in n.targets)   # pyright: ignore[reportAttributeAccessIssue]
    if set(LIFT) - seen: raise SystemExit(f'[RED] dmsh_build.py no longer defines {sorted(set(LIFT) - seen)}, which the Vulkan output takes from it (dmsh_spv.py LIFT)')
    ns = {'__name__': 'dmsh_build_lifted', 'struct': struct, 'os': os, 'sys': sys, 're': re, 'mmap': mmap, 'hashlib': hashlib, 'json': json,
          'dmsh_ampere': dmsh_ampere, 'dmsh_meshstage': dmsh_meshstage, 'dmsh_tess': dmsh_tess, 'FACTS': facts if facts is not None else {}}
    exec(compile(ast.Module(body=keep, type_ignores=[]), BUILD, 'exec'), ns)
    return ns


# ---- SPIR-V words ----

OP_NAME, OP_MEMBER_NAME, OP_EXTENSION, OP_EXT_IMPORT, OP_EXT_INST, OP_MEMORY_MODEL, OP_ENTRY, OP_EXEC_MODE, OP_CAPABILITY = 5, 6, 10, 11, 12, 14, 15, 16, 17
OP_TYPE_VOID, OP_TYPE_BOOL, OP_TYPE_INT, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_SAMPLED_IMAGE = 19, 20, 21, 22, 23, 25, 26, 27
OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY, OP_TYPE_STRUCT, OP_TYPE_POINTER, OP_TYPE_FUNCTION = 28, 29, 30, 32, 33
OP_CONSTANT_TRUE, OP_CONSTANT_FALSE, OP_CONSTANT, OP_CONSTANT_COMPOSITE, OP_SPEC_TRUE, OP_SPEC_FALSE = 41, 42, 43, 44, 48, 49
OP_FUNCTION, OP_FUNCTION_END, OP_VARIABLE, OP_TEXEL_POINTER, OP_LOAD, OP_STORE, OP_ACCESS_CHAIN, OP_IB_ACCESS_CHAIN = 54, 56, 59, 60, 61, 62, 65, 66
OP_DECORATE, OP_MEMBER_DECORATE, OP_COMPOSITE_EXTRACT, OP_COPY_OBJECT, OP_SAMPLED_IMAGE, OP_IMAGE, OP_BITCAST, OP_FMUL, OP_SELECT = 71, 72, 81, 83, 86, 100, 124, 133, 169
OP_LABEL, OP_RETURN, OP_EMIT_VERTEX, OP_EMIT_STREAM_VERTEX = 248, 253, 218, 220
OP_SPEC_CONSTANT, OP_COMPOSITE_CONSTRUCT, OP_IEQUAL, OP_LOGICAL_NOT, OP_SELECTION_MERGE, OP_BRANCH_CONDITIONAL, OP_KILL = 50, 80, 170, 168, 247, 250, 252
OP_FORD_EQUAL, OP_FUNORD_NOT_EQUAL, OP_FORD_LESS, OP_FORD_GREATER, OP_FORD_LESS_EQUAL, OP_FORD_GREATER_EQUAL = 180, 183, 184, 186, 188, 190
DEC_SPEC_ID, DEC_BLOCK, DEC_BUFFER_BLOCK, DEC_BUILTIN, DEC_LOCATION, DEC_COMPONENT, DEC_BINDING, DEC_SET = 1, 2, 3, 11, 30, 31, 33, 34
DEC_INDEX, DEC_OFFSET, DEC_XFB_BUFFER, DEC_XFB_STRIDE = 32, 35, 36, 37
CAP_TRANSFORM_FEEDBACK, MODE_XFB = 53, 11
DEC_FLAT, DEC_NOPERSPECTIVE, DEC_PATCH, DEC_CENTROID, DEC_SAMPLE = 14, 13, 15, 16, 17
SC_UNIFORM_CONSTANT, SC_INPUT, SC_UNIFORM, SC_OUTPUT, SC_FUNCTION, SC_PUSH, SC_STORAGE = 0, 1, 2, 3, 7, 9, 12
GLSL_FMIN, GLSL_FMAX, GLSL_FCLAMP, GLSL_FMA, GLSL_NMIN, GLSL_NMAX, GLSL_NCLAMP = 37, 40, 43, 50, 79, 80, 81
TYPE_OPS = {19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 322, 4472, 5341}
CONST_OPS = {41, 42, 43, 44, 45, 46, 48, 49, 50, 51, 52}
ANNOTATION_OPS = {71, 72, 73, 74, 75, 332, 5632, 5633}

BUILTINS = {0: 'Position', 1: 'PointSize', 3: 'ClipDistance', 4: 'CullDistance', 5: 'VertexId', 6: 'InstanceId', 7: 'PrimitiveId', 8: 'InvocationId', 9: 'Layer', 10: 'ViewportIndex',
            11: 'TessLevelOuter', 12: 'TessLevelInner', 13: 'TessCoord', 14: 'PatchVertices', 15: 'FragCoord', 16: 'PointCoord', 17: 'FrontFacing', 18: 'SampleId', 19: 'SamplePosition',
            20: 'SampleMask', 22: 'FragDepth', 23: 'HelperInvocation', 24: 'NumWorkgroups', 25: 'WorkgroupSize', 26: 'WorkgroupId', 27: 'LocalInvocationId', 28: 'GlobalInvocationId',
            29: 'LocalInvocationIndex', 36: 'SubgroupSize', 38: 'NumSubgroups', 40: 'SubgroupId', 41: 'SubgroupLocalInvocationId', 42: 'VertexIndex', 43: 'InstanceIndex',
            4416: 'SubgroupEqMask', 4417: 'SubgroupGeMask', 4418: 'SubgroupGtMask', 4419: 'SubgroupLeMask', 4420: 'SubgroupLtMask', 4424: 'BaseVertex', 4425: 'BaseInstance',
            4426: 'DrawIndex', 5262: 'ViewportMaskNV', 5286: 'BaryCoordKHR', 5287: 'BaryCoordNoPerspKHR'}
EXEC_MODES = {0: 'Invocations', 1: 'SpacingEqual', 2: 'SpacingFractionalEven', 3: 'SpacingFractionalOdd', 4: 'VertexOrderCw', 5: 'VertexOrderCcw', 6: 'PixelCenterInteger',
              7: 'OriginUpperLeft', 8: 'OriginLowerLeft', 9: 'EarlyFragmentTests', 10: 'PointMode', 11: 'Xfb', 12: 'DepthReplacing', 14: 'DepthGreater', 15: 'DepthLess',
              16: 'DepthUnchanged', 17: 'LocalSize', 19: 'InputPoints', 20: 'InputLines', 21: 'InputLinesAdjacency', 22: 'Triangles', 23: 'InputTrianglesAdjacency', 24: 'Quads',
              25: 'Isolines', 26: 'OutputVertices', 27: 'OutputPoints', 28: 'OutputLineStrip', 29: 'OutputTriangleStrip', 5366: 'PixelInterlockOrderedEXT',
              5367: 'PixelInterlockUnorderedEXT', 5368: 'SampleInterlockOrderedEXT', 5369: 'SampleInterlockUnorderedEXT', 5370: 'ShadingRateInterlockOrderedEXT',
              5371: 'ShadingRateInterlockUnorderedEXT'}
CAPABILITIES = {1: 'Shader', 9: 'Float16', 10: 'Float64', 11: 'Int64', 12: 'Int64Atomics', 22: 'Int16', 25: 'ImageGatherExtended', 27: 'StorageImageMultisample',
                32: 'ClipDistance', 33: 'CullDistance', 39: 'Int8', 43: 'SampleRateShading', 46: 'SampledBuffer', 47: 'ImageBuffer', 49: 'ImageMSArray', 50: 'ImageQuery',
                51: 'DerivativeControl', 52: 'InterpolationFunction', 53: 'TransformFeedback', 54: 'GeometryStreams', 55: 'StorageImageReadWithoutFormat',
                56: 'StorageImageWriteWithoutFormat', 57: 'MultiViewport', 2: 'Geometry', 3: 'Tessellation', 61: 'GroupNonUniform', 62: 'GroupNonUniformVote',
                63: 'GroupNonUniformArithmetic', 64: 'GroupNonUniformBallot', 65: 'GroupNonUniformShuffle', 66: 'GroupNonUniformShuffleRelative', 67: 'GroupNonUniformClustered',
                68: 'GroupNonUniformQuad', 4423: 'SubgroupBallotKHR', 4427: 'DrawParameters', 4431: 'SubgroupVoteKHR', 5254: 'GeometryShaderPassthroughNV',
                5255: 'ShaderViewportIndexLayerEXT', 5260: 'ShaderViewportMaskNV', 5302: 'FragmentBarycentricKHR', 5345: 'ShaderNonUniform', 5346: 'RuntimeDescriptorArray',
                5363: 'FragmentShaderSampleInterlockEXT', 5372: 'FragmentShaderShadingRateInterlockEXT', 5378: 'FragmentShaderPixelInterlockEXT', 
                5568: 'ImageGatherBiasLodAMD', 4433: 'StorageBuffer16BitAccess', 4447: 'StorageBuffer8BitAccess', 5347: 'InputAttachmentArrayDynamicIndexing'}
SUBGROUP_CAPS = {61, 62, 63, 64, 65, 66, 67, 68, 4423, 4431}
SUBGROUP_BUILTINS = {36, 38, 40, 41, 4416, 4417, 4418, 4419, 4420}
INTERLOCK_CAPS = {5363, 5372, 5378}
DRAW_PARAMETER_BUILTINS = {4424, 4425, 4426}
# Vulkan's names for the descriptor types (VkDescriptorType values)
DESC = {'sampler': 0, 'combined_image_sampler': 1, 'sampled_image': 2, 'storage_image': 3, 'uniform_texel_buffer': 4, 'storage_texel_buffer': 5, 'uniform_buffer': 6, 'storage_buffer': 7}


def string_of(words):   # a literal string's text and the words it takes
    b = struct.pack(f'<{len(words)}I', *words)
    n = b.index(b'\0')
    return b[:n].decode('utf-8', 'replace'), n // 4 + 1


def string_words(s):
    b = s.encode() + b'\0'; b += b'\0' * (-len(b) % 4)
    return list(struct.unpack(f'<{len(b) // 4}I', b))


class Module:
    """A SPIR-V module as its instructions, each a list of words whose first is the opcode (the word count is set again when written)"""

    def __init__(self, data):
        if len(data) % 4 or len(data) < 20: raise ValueError('not a SPIR-V module: its length is not a whole number of words')
        w = list(struct.unpack(f'<{len(data) // 4}I', data))
        if w[0] != 0x07230203: raise ValueError(f'not a SPIR-V module: magic {w[0]:#x}')
        self.header, self.ins, i = w[:5], [], 5
        while i < len(w):
            n = w[i] >> 16
            if n == 0 or i + n > len(w): raise ValueError(f'a damaged instruction at word {i}')
            self.ins.append([w[i] & 0xffff] + w[i + 1:i + n]); i += n

    def bytes(self):
        out = list(self.header)
        for x in self.ins: out.append(len(x) << 16 | x[0]); out += x[1:]
        return struct.pack(f'<{len(out)}I', *out)

    def new_id(self):
        self.header[3] += 1
        return self.header[3] - 1

    def of(self, *ops): return [x for x in self.ins if x[0] in ops]

    def names(self):
        return {x[1]: string_of(x[2:])[0] for x in self.of(OP_NAME)}

    def decorations(self, id_):   # [(decoration, literals)] of an id
        return [(x[2], x[3:]) for x in self.of(OP_DECORATE) if x[1] == id_]

    def decoration(self, id_, dec):
        return next((lit for d, lit in self.decorations(id_) if d == dec), None)

    def member_decorations(self, struct_id):   # {member: [(decoration, literals)]}
        out = collections.defaultdict(list)
        for x in self.of(OP_MEMBER_DECORATE):
            if x[1] == struct_id: out[x[2]].append((x[3], x[4:]))
        return out

    def defs(self):   # {result id: instruction} of the global declarations (types, constants, variables)
        return {x[1] if x[0] in TYPE_OPS else x[2]: x for x in self.ins if (x[0] in TYPE_OPS or x[0] in CONST_OPS or x[0] == OP_VARIABLE) and len(x) > 2}

    def glsl(self, add=False):
        for x in self.of(OP_EXT_IMPORT):
            if string_of(x[2:])[0] == 'GLSL.std.450': return x[1]
        if not add: return None
        i = self.new_id(); self.insert_before({OP_MEMORY_MODEL}, [OP_EXT_IMPORT, i] + string_words('GLSL.std.450')); return i

    def insert_before(self, ops, ins):   # before the first instruction of one of ops
        at = next(k for k, x in enumerate(self.ins) if x[0] in ops)
        self.ins.insert(at, ins)

    def first_global(self):   # index of the first type, constant or global variable: annotations go before it
        return next(k for k, x in enumerate(self.ins) if x[0] in TYPE_OPS or x[0] in CONST_OPS or x[0] == OP_VARIABLE)

    def annotate(self, ins): self.ins.insert(self.first_global(), ins)

    def declare(self, ins):   # a type, constant or global variable, after every other one (before the first function)
        self.insert_before({OP_FUNCTION}, ins)

    def type_(self, op, *operands):   # the id of a type, declared when the module has none (two equal non-aggregate types are invalid SPIR-V)
        for x in self.ins:
            if x[0] == op and list(x[2:]) == list(operands): return x[1]
        i = self.new_id(); self.declare([op, i, *operands]); return i

    def constant(self, ty, *value):
        for x in self.ins:
            if x[0] == OP_CONSTANT and x[1] == ty and list(x[3:]) == list(value): return x[2]
        i = self.new_id(); self.declare([OP_CONSTANT, ty, i, *value]); return i

    def entry(self):   # (execution model, function id, name, interface ids) of the one entry point
        eps = self.of(OP_ENTRY)
        if len(eps) != 1: raise ValueError(f'{len(eps)} entry points, the Vulkan output takes one')
        x = eps[0]; name, n = string_of(x[3:])
        return x[1], x[2], name, x[3 + n:]

    def functions(self):   # {function id: (start index, end index)} in self.ins
        out, start = {}, None
        for k, x in enumerate(self.ins):
            if x[0] == OP_FUNCTION: start = k
            elif x[0] == OP_FUNCTION_END and start is not None: out[self.ins[start][2]] = (start, k); start = None
        return out


def pointee(m, defs, ptr_type):
    t = defs.get(ptr_type)
    return t[3] if t and t[0] == OP_TYPE_POINTER else None


def scalar_kind(defs, t):   # ('float' | 'int' | 'uint', components, width) of a scalar or vector type
    x = defs.get(t)
    if not x: return None
    if x[0] == OP_TYPE_VECTOR:
        k = scalar_kind(defs, x[2]); return (k[0], x[3], k[2]) if k else None
    if x[0] == OP_TYPE_FLOAT: return 'float', 1, x[2]
    if x[0] == OP_TYPE_INT: return 'int' if x[3] else 'uint', 1, x[2]
    if x[0] == OP_TYPE_BOOL: return 'bool', 1, 1
    return None


# ---- the rewrites ----

def prune_capabilities(m):
    """Capabilities and extensions the module declares and does not use → the names removed. The translator declares a fixed set in every module (Float64, the subgroup capabilities,
    ImageGatherExtended, buffer images, ImageQuery, a fragment shader's pixel interlock...); Vulkan needs a device feature for each declared capability, whether or not the code uses it,
    so a module declaring shaderFloat64 or fragmentShaderPixelInterlock does not load on a device without them (most Android GPUs). SPIRV-Cross drops them on the Metal side"""
    ops = collections.Counter(x[0] for x in m.ins)
    defs = m.defs()
    builtins = {x[3] for x in m.of(OP_DECORATE) if x[2] == DEC_BUILTIN} | {x[4] for x in m.of(OP_MEMBER_DECORATE) if x[3] == DEC_BUILTIN}
    images = [x for x in m.of(OP_TYPE_IMAGE)]
    widths = {(x[0], x[2]) for x in m.ins if x[0] in (OP_TYPE_INT, OP_TYPE_FLOAT)}

    def image_operands_use(mask_bits, gathers_only=False):
        # image instructions whose operand mask (after the image and the coordinate, and a Dref / component for the gathers and Dref forms) has one of mask_bits
        for x in m.ins:
            op = x[0]
            if op in (87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 305, 306, 307, 308, 309, 310, 311, 312, 313, 314, 315, 316, 319, 320):
                if gathers_only and op not in (96, 97, 314, 315): continue
                k = 6 if op in (89, 90, 91, 92, 96, 97, 309, 310, 311, 312, 314, 315) else 5   # after the opcode: result type, result, image, coordinate (+ Dref or component), then the mask
                if len(x) > k and x[k] & mask_bits: return True
        return False
    used = {
        10: (OP_TYPE_FLOAT, 64) in widths, 9: (OP_TYPE_FLOAT, 16) in widths, 11: (OP_TYPE_INT, 64) in widths, 22: (OP_TYPE_INT, 16) in widths, 39: (OP_TYPE_INT, 8) in widths,
        4427: bool(builtins & DRAW_PARAMETER_BUILTINS),
        25: image_operands_use(0x10 | 0x20) or image_operands_use(0x08, gathers_only=True),   # Offset, ConstOffsets; ConstOffset on a gather
        50: any(ops[o] for o in (103, 104, 105, 106, 107)),
        46: any(x[3] == 5 and x[7] == 1 for x in images), 47: any(x[3] == 5 and x[7] == 2 for x in images),
    }
    subgroup = any(ops[o] for o in range(333, 367)) or any(ops[o] for o in (4421, 4422, 4428, 4429, 4430)) or bool(builtins & SUBGROUP_BUILTINS)
    for c in SUBGROUP_CAPS: used[c] = subgroup
    interlock = any(ops[o] for o in (5364, 5365)) or any(x[2] in range(5366, 5372) for x in m.of(OP_EXEC_MODE))
    for c in INTERLOCK_CAPS: used[c] = interlock
    removed = []
    for x in list(m.of(OP_CAPABILITY)):
        if x[1] in used and not used[x[1]]: m.ins.remove(x); removed.append(CAPABILITIES.get(x[1], str(x[1])))
    caps = {x[1] for x in m.of(OP_CAPABILITY)}
    ext_need = {'SPV_EXT_fragment_shader_interlock': bool(caps & INTERLOCK_CAPS), 'SPV_KHR_shader_draw_parameters': 4427 in caps,
                'SPV_KHR_shader_ballot': 4423 in caps, 'SPV_KHR_subgroup_vote': 4431 in caps}
    for x in list(m.of(OP_EXTENSION)):
        e = string_of(x[1:])[0]
        if e in ext_need and not ext_need[e]: m.ins.remove(x); removed.append(e)
    del defs
    return removed


def ieee_minmax(m):
    """FMin / FMax / FClamp → NMin / NMax / NClamp: for a NaN operand GLSL.std.450 leaves the result to the device, and Maxwell's FMNMX returns the other operand (a saturation gives 0),
    as NMin / NMax / NClamp do (the Metal chain's precise::, dmsh_rewrite.precise: Super Mario Galaxy 2's lighting on an A20 Pro). → the number rewritten"""
    g = m.glsl(); n = 0
    if g is None: return 0
    to = {GLSL_FMIN: GLSL_NMIN, GLSL_FMAX: GLSL_NMAX, GLSL_FCLAMP: GLSL_NCLAMP}
    for x in m.of(OP_EXT_INST):
        if x[3] == g and x[4] in to: x[4] = to[x[4]]; n += 1
    return n


def position_access(m):
    """(output variable, index path to the position's vec4) of the stage's Position output, or None: a member of a block (gl_PerVertex) or a variable of its own"""
    defs = m.defs()
    for v in (x for x in m.of(OP_VARIABLE) if x[3] == SC_OUTPUT):
        if m.decoration(v[2], DEC_BUILTIN) == [0]: return v[2], []
        st = pointee(m, defs, v[1]); t = defs.get(st)
        if t and t[0] == OP_TYPE_STRUCT:
            for mem, decs in m.member_decorations(st).items():
                if (DEC_BUILTIN, [0]) in decs: return v[2], [mem]
    return None


def _insert_in_functions(m, fids, before_ops, make):
    """Insert make() (a list of instructions) before each instruction of before_ops in the functions fids → how many places"""
    n, k = 0, 0
    inside = None
    while k < len(m.ins):
        x = m.ins[k]
        if x[0] == OP_FUNCTION: inside = x[2] in fids
        elif x[0] == OP_FUNCTION_END: inside = False
        elif inside and x[0] in before_ops:
            new = make(); m.ins[k:k] = new; k += len(new); n += 1
        k += 1
    return n


def depth_spec(m, stage):
    """The GL depth rewrite under the boolean specialization constant DMSH_VK_SPEC_DEPTH_GL: z' = fma(z, 0.5, w * 0.5) when it is true, z unchanged when false (default), at every return of
    the entry point (vertex, domain) or before every vertex a geometry shader emits. dmsh_entry.vs_depth's arithmetic, as two Metal entry points make it; a Vulkan pipeline sets the constant
    from the game's depth mode, or leaves it false on a device with VK_EXT_depth_clip_control (negativeOneToOne). → whether the module has it"""
    pos = position_access(m)
    if pos is None: return False
    var, path = pos
    f32 = m.type_(OP_TYPE_FLOAT, 32); i32 = m.type_(OP_TYPE_INT, 32, 1); boolean = m.type_(OP_TYPE_BOOL)
    pf = m.type_(OP_TYPE_POINTER, SC_OUTPUT, f32)
    half = m.constant(f32, 0x3f000000)
    idx = [m.constant(i32, p) for p in path]; c2, c3 = m.constant(i32, 2), m.constant(i32, 3)
    g = m.glsl(add=True)
    spec = m.new_id(); m.declare([OP_SPEC_FALSE, boolean, spec])
    m.annotate([OP_DECORATE, spec, DEC_SPEC_ID, VK['VK_SPEC_DEPTH_GL']])
    m.insert_before({OP_DECORATE, OP_MEMBER_DECORATE} | TYPE_OPS | CONST_OPS | {OP_VARIABLE}, [OP_NAME, spec] + string_words('dm_depth_gl'))

    def code():
        pz, z, pw, w, hw, f, s = (m.new_id() for _ in range(7))
        return [[OP_ACCESS_CHAIN, pf, pz, var, *idx, c2], [OP_LOAD, f32, z, pz], [OP_ACCESS_CHAIN, pf, pw, var, *idx, c3], [OP_LOAD, f32, w, pw],
                [OP_FMUL, f32, hw, w, half], [OP_EXT_INST, f32, f, g, GLSL_FMA, z, half, hw], [OP_SELECT, f32, s, spec, f, z], [OP_STORE, pz, s]]
    _, fid, _, _ = m.entry()
    if stage == 'gs': n = _insert_in_functions(m, set(m.functions()), {OP_EMIT_VERTEX, OP_EMIT_STREAM_VERTEX}, code)
    else: n = _insert_in_functions(m, {fid}, {OP_RETURN}, code)
    return n > 0


def alpha_test(m):
    """The alpha test of a pixel shader (dmsh_alpha.py's dm_alpha_pass): at every return of the entry point, colour 0's alpha (the float vec4 output at location 0, index 0) is compared
    with the reference, a float push constant at DMSH_VK_PUSH_ALPHA_REF, by the function DMSH_VK_SPEC_ALPHA_FUNC (a uint specialization constant, NVN_ALPHA_FUNC_*, default 8 =
    always: a pipeline without the test folds it away), and the fragment is killed when it fails. → whether the module has it (not when colour 0 is not a float vec4)"""
    defs = m.defs(); col = None
    for v in (x for x in m.of(OP_VARIABLE) if x[3] == SC_OUTPUT):
        if m.decoration(v[2], DEC_LOCATION) == [0] and (m.decoration(v[2], DEC_INDEX) or [0]) == [0] and scalar_kind(defs, pointee(m, defs, v[1])) == ('float', 4, 32): col = v[2]
    if col is None: return False
    f32 = m.type_(OP_TYPE_FLOAT, 32); u32 = m.type_(OP_TYPE_INT, 32, 0); i32 = m.type_(OP_TYPE_INT, 32, 1); boolean = m.type_(OP_TYPE_BOOL)
    pf_out = m.type_(OP_TYPE_POINTER, SC_OUTPUT, f32); pf_push = m.type_(OP_TYPE_POINTER, SC_PUSH, f32)
    block = m.new_id(); m.declare([OP_TYPE_STRUCT, block, f32])
    m.annotate([OP_DECORATE, block, DEC_BLOCK]); m.annotate([OP_MEMBER_DECORATE, block, 0, DEC_OFFSET, VK['VK_PUSH_ALPHA_REF']])
    pblock = m.type_(OP_TYPE_POINTER, SC_PUSH, block)
    push = m.new_id(); m.declare([OP_VARIABLE, pblock, push, SC_PUSH])
    func = m.new_id(); m.declare([OP_SPEC_CONSTANT, u32, func, 8])
    m.annotate([OP_DECORATE, func, DEC_SPEC_ID, VK['VK_SPEC_ALPHA_FUNC']])
    for i, nm in ((func, 'dm_alpha_func'), (push, 'dm_alpha'), (block, 'dm_alpha_T')):
        m.insert_before({OP_DECORATE, OP_MEMBER_DECORATE} | TYPE_OPS | CONST_OPS | {OP_VARIABLE}, [OP_NAME, i] + string_words(nm))
    c0, c3 = m.constant(i32, 0), m.constant(i32, 3)
    fn = {k: m.constant(u32, k) for k in range(1, 8)}
    true = next((x[2] for x in m.of(OP_CONSTANT_TRUE) if x[1] == boolean), None)
    if true is None: true = m.new_id(); m.declare([OP_CONSTANT_TRUE, boolean, true])
    false = next((x[2] for x in m.of(OP_CONSTANT_FALSE) if x[1] == boolean), None)
    if false is None: false = m.new_id(); m.declare([OP_CONSTANT_FALSE, boolean, false])
    cmp = {2: OP_FORD_LESS, 3: OP_FORD_EQUAL, 4: OP_FORD_LESS_EQUAL, 5: OP_FORD_GREATER, 6: OP_FUNORD_NOT_EQUAL, 7: OP_FORD_GREATER_EQUAL}

    def code():
        pa, a, pr, r, kill, merge, fail = (m.new_id() for _ in range(7))
        out = [[OP_ACCESS_CHAIN, pf_out, pa, col, c3], [OP_LOAD, f32, a, pa], [OP_ACCESS_CHAIN, pf_push, pr, push, c0], [OP_LOAD, f32, r, pr]]
        ok = true   # always, and any value that is not a function
        for k in (7, 6, 5, 4, 3, 2, 1):
            t, is_k, sel = (m.new_id() if k > 1 else None), m.new_id(), m.new_id()
            out += ([[cmp[k], boolean, t, a, r]] if k > 1 else []) + [[OP_IEQUAL, boolean, is_k, func, fn[k]], [OP_SELECT, boolean, sel, is_k, t if k > 1 else false, ok]]
            ok = sel
        return out + [[OP_LOGICAL_NOT, boolean, fail, ok], [OP_SELECTION_MERGE, merge, 0], [OP_BRANCH_CONDITIONAL, fail, kill, merge], [OP_LABEL, kill], [OP_KILL], [OP_LABEL, merge]]
    _, fid, _, _ = m.entry()
    return _insert_in_functions(m, {fid}, {OP_RETURN}, code) > 0


def xfb(m, stage, tf):
    """Transform feedback (VK_EXT_transform_feedback) of the last stage before the rasterizer, from the job's layout (dmsh_build.py tf_layout, dmsh_ampere.transform_feedback): per buffer
    its stride and the outputs it captures in order, each [location, first component, components]. An output captured whole is decorated in place (XfbBuffer, XfbStride, Offset); a part
    of one, or one the shader does not write (0, and 1.0 for w, as dmsh_build.py vs_tf stores), goes through an output of its own at a free location, written at every return (vertex,
    domain) or before every emitted vertex (geometry). → [[buffer, location, offset, components, 'whole' | 'copy']]"""
    bufs = [(b, e) for b, e in enumerate(tf or []) if e]
    if not bufs: return []
    defs = m.defs()
    outs = {}
    for v in (x for x in m.of(OP_VARIABLE) if x[3] == SC_OUTPUT):
        loc = m.decoration(v[2], DEC_LOCATION); k = scalar_kind(defs, pointee(m, defs, v[1]))
        if loc is not None and k and k[0] == 'float' and k[2] == 32 and (m.decoration(v[2], DEC_COMPONENT) or [0]) == [0]: outs[loc[0]] = (v[2], k[1])
    used = {m.decoration(v[2], DEC_LOCATION)[0] for v in m.of(OP_VARIABLE) if v[3] == SC_OUTPUT and m.decoration(v[2], DEC_LOCATION) is not None}
    f32 = m.type_(OP_TYPE_FLOAT, 32); i32 = m.type_(OP_TYPE_INT, 32, 1)
    taken, copies, report = set(), [], []
    for b, e in bufs:
        off = 0
        for loc, start, n in e['outputs']:
            have = outs.get(loc)
            if have and start == 0 and n == have[1] and have[0] not in taken:
                taken.add(have[0])
                for d, lit in ((DEC_XFB_BUFFER, b), (DEC_XFB_STRIDE, e['stride']), (DEC_OFFSET, off)): m.annotate([OP_DECORATE, have[0], d, lit])
                report.append([b, loc, off, n, 'whole'])
            else:
                free = next((x for x in range(32) if x not in used), None)
                if free is None: raise ValueError(f'transform feedback: no free output location for a capture of location {loc} (buffer {b})')
                used.add(free)
                ty = f32 if n == 1 else m.type_(OP_TYPE_VECTOR, f32, n)
                v = m.new_id(); m.declare([OP_VARIABLE, m.type_(OP_TYPE_POINTER, SC_OUTPUT, ty), v, SC_OUTPUT])
                for d, lit in ((DEC_LOCATION, free), (DEC_XFB_BUFFER, b), (DEC_XFB_STRIDE, e['stride']), (DEC_OFFSET, off)): m.annotate([OP_DECORATE, v, d, lit])
                m.of(OP_ENTRY)[0].append(v)
                copies.append((v, ty, have if have else None, start, n))
                report.append([b, loc, off, n, 'copy'])
            off += 4 * n
    pf = m.type_(OP_TYPE_POINTER, SC_OUTPUT, f32)
    zero, one = m.constant(f32, 0), m.constant(f32, 0x3f800000)
    comp = {c: m.constant(i32, c) for c in range(4)}

    def code():
        out = []
        for v, ty, have, start, n in copies:
            parts = []
            for c in range(start, start + n):
                if have and c < have[1]:
                    p, x = m.new_id(), m.new_id(); out += [[OP_ACCESS_CHAIN, pf, p, have[0], comp[c]], [OP_LOAD, f32, x, p]]; parts.append(x)
                else: parts.append(one if c == 3 else zero)
            if n == 1: out.append([OP_STORE, v, parts[0]])
            else: x = m.new_id(); out += [[OP_COMPOSITE_CONSTRUCT, ty, x, *parts], [OP_STORE, v, x]]
        return out
    if copies:
        _, fid, _, _ = m.entry()
        if stage == 'gs': _insert_in_functions(m, set(m.functions()), {OP_EMIT_VERTEX, OP_EMIT_STREAM_VERTEX}, code)
        else: _insert_in_functions(m, {fid}, {OP_RETURN}, code)
    if CAP_TRANSFORM_FEEDBACK not in {x[1] for x in m.of(OP_CAPABILITY)}: m.insert_before({OP_CAPABILITY}, [OP_CAPABILITY, CAP_TRANSFORM_FEEDBACK])
    _, fid, _, _ = m.entry()
    if not any(x[1] == fid and x[2] == MODE_XFB for x in m.of(OP_EXEC_MODE)):   # right after the entry point (the execution modes come next, before any debug instruction)
        at = next(k for k, x in enumerate(m.ins) if x[0] == OP_ENTRY); m.ins.insert(at + 1, [OP_EXEC_MODE, fid, MODE_XFB])
    return report


def generic_outputs(m):   # {location: variable id} of the stage's vec4 outputs with a location
    defs = m.defs(); out = {}
    for v in (x for x in m.of(OP_VARIABLE) if x[3] == SC_OUTPUT):
        loc = m.decoration(v[2], DEC_LOCATION)
        k = scalar_kind(defs, pointee(m, defs, v[1]))
        if loc is not None and k and k[1] == 4: out[loc[0]] = v[2]
    return out


def _entry_store(m, stores):
    """Put stores (a list of instructions) at the start of the entry point, after its first block's variables"""
    _, fid, _, _ = m.entry(); start, end = m.functions()[fid]
    k = next(i for i in range(start, end) if m.ins[i][0] == OP_LABEL) + 1
    while m.ins[k][0] == OP_VARIABLE: k += 1
    m.ins[k:k] = stores


def _vec0001(m):
    f32 = m.type_(OP_TYPE_FLOAT, 32); v4 = m.type_(OP_TYPE_VECTOR, f32, 4)
    z, o = m.constant(f32, 0), m.constant(f32, 0x3f800000)
    for x in m.of(OP_CONSTANT_COMPOSITE):
        if x[1] == v4 and x[3:] == [z, z, z, o]: return x[2]
    i = m.new_id(); m.declare([OP_CONSTANT_COMPOSITE, v4, i, z, z, z, o]); return i


def init_outputs(m):
    """Every generic output of a vertex or domain shader starts as (0, 0, 0, 1) before the body runs: what an unwritten component reads on Maxwell (dmsh_entry.vs_init; the translator
    initializes the position and point size itself). → the locations"""
    outs = generic_outputs(m)
    if not outs: return []
    c = _vec0001(m)
    _entry_store(m, [[OP_STORE, outs[loc], c] for loc in sorted(outs)])
    return sorted(outs)


def pad_outputs(m, locations):
    """Outputs at the given locations, (0, 0, 0, 1), for those of them the shader does not write: what its paired pixel shaders read (dmsh_build.py vs_pad). Vulkan leaves an input
    no output matches undefined, Maxwell reads (0, 0, 0, 1). → the locations added"""
    have = generic_outputs(m)
    miss = sorted(set(locations) - set(have))
    if not miss: return []
    f32 = m.type_(OP_TYPE_FLOAT, 32); v4 = m.type_(OP_TYPE_VECTOR, f32, 4); pv = m.type_(OP_TYPE_POINTER, SC_OUTPUT, v4)
    c = _vec0001(m); ids = []
    for loc in miss:
        v = m.new_id(); ids.append(v)
        m.declare([OP_VARIABLE, pv, v, SC_OUTPUT]); m.annotate([OP_DECORATE, v, DEC_LOCATION, loc])
    ep = m.of(OP_ENTRY)[0]; ep += ids
    _entry_store(m, [[OP_STORE, v, c] for v in ids])
    return miss


def int_inputs(m):
    """Vertex inputs whose every use is a bit cast to an integer → {location: 'uint'}, the answer dmsh_entry.int_inputs gives from the MSL for the translator's second pass. Values are followed
    through stores to function variables and loads from them (the translator keeps registers there), component extracts and copies"""
    defs = m.defs()
    ints = {t for t, x in defs.items() if (x[0] == OP_TYPE_INT) or (x[0] == OP_TYPE_VECTOR and defs.get(x[2], [0])[0] == OP_TYPE_INT)}
    users = collections.defaultdict(list)   # id → instructions that take it
    for x in m.ins:
        if x[0] in (OP_NAME, OP_MEMBER_NAME, OP_ENTRY) or x[0] in ANNOTATION_OPS: continue   # names, decorations and the entry point's interface list are no uses
        if x[0] in (OP_LOAD, OP_ACCESS_CHAIN, OP_IB_ACCESS_CHAIN, OP_BITCAST, OP_COMPOSITE_EXTRACT, OP_COPY_OBJECT): users[x[3]].append(x)
        elif x[0] == OP_STORE: users[x[2]].append(x); users[x[1]].append(x)
        else:
            for w in x[1:]: users[w].append(x)
    fvars = {x[2] for x in m.of(OP_VARIABLE) if x[3] == SC_FUNCTION}
    out = {}
    for v in (x for x in m.of(OP_VARIABLE) if x[3] == SC_INPUT):
        loc = m.decoration(v[2], DEC_LOCATION)
        k = scalar_kind(defs, pointee(m, defs, v[1]))
        if loc is None or not k or k[0] != 'float': continue
        todo, seen, ok, casts = [v[2]], set(), True, 0
        while todo and ok:
            i = todo.pop()
            if i in seen: continue
            seen.add(i)
            for x in users.get(i, ()):
                if x[0] in (OP_ACCESS_CHAIN, OP_IB_ACCESS_CHAIN) and x[3] == i: todo.append(x[2])
                elif x[0] == OP_LOAD and x[3] == i: todo.append(x[2])
                elif x[0] in (OP_COMPOSITE_EXTRACT, OP_COPY_OBJECT) and x[3] == i: todo.append(x[2])
                elif x[0] == OP_BITCAST and x[3] == i and x[1] in ints: casts += 1
                elif x[0] == OP_STORE and x[2] == i and x[1] in fvars:   # into a function variable: every value stored there must be one of these, and its loads are followed
                    if any(s[1] == x[1] and s[2] not in seen and s[2] != i for s in m.of(OP_STORE)): ok = False
                    else: todo.append(x[1])
                elif x[0] == OP_STORE and x[1] == i: pass   # a store into a followed variable
                elif x[0] != OP_STORE and len(x) > 2 and x[2] == i: pass   # its own definition (the variable, the load or chain that made it)
                else: ok = False
        if ok and casts: out[loc[0]] = 'uint'
    return out


def renumber(m, stage):
    """Every resource into its stage's descriptor set (DMSH_VK_SET_*), at bindings 0..n-1 in the translator's order (its binding numbers run on past every array: a texture pool of
    2^20 handles takes 2^20 of them). → {variable id: (set, binding)}"""
    vs = sorted(((m.decoration(x[1], DEC_SET) or [0])[0], (m.decoration(x[1], DEC_BINDING) or [0])[0], x[1]) for x in m.of(OP_DECORATE) if x[2] == DEC_BINDING)
    new = {v: (SET[stage], b) for b, (_, _, v) in enumerate(vs)}
    for x in m.of(OP_DECORATE):
        if x[1] in new and x[2] == DEC_SET: x[3] = new[x[1]][0]
        if x[1] in new and x[2] == DEC_BINDING: x[3] = new[x[1]][1]
    for v in new:
        if m.decoration(v, DEC_SET) is None: m.annotate([OP_DECORATE, v, DEC_SET, new[v][0]])
    return new


def patch_offsets(m):
    """{variable id: {'set': word, 'binding': word}}: where each literal is in the written module (in 32-bit words from its start)"""
    out = collections.defaultdict(dict); pos = 5
    for x in m.ins:
        if x[0] == OP_DECORATE and x[2] in (DEC_SET, DEC_BINDING): out[x[1]]['set' if x[2] == DEC_SET else 'binding'] = pos + 3
        pos += len(x)
    return out


# ---- reflection ----

def _image_spelling(defs, t):
    """SPIRV-Cross's MSL spelling of an image type, which dmsh_reflect.reflect reads (texture2d<float>, depth2d_array<float>, texture_buffer<uint, access::read_write>...)"""
    x = defs[t]; comp = scalar_kind(defs, x[2]); ty = comp[0] if comp else 'float'
    dim, depth, arrayed, ms, sampled = x[3], x[4], x[5], x[6], x[7]
    if dim == 5: base = f'texture_buffer<{ty}'
    else:
        d = {0: '1d', 1: '2d', 2: '3d', 3: 'cube', 4: '2d'}.get(dim, '2d')
        base = ('depth' if depth == 1 else 'texture') + d + ('_ms' if ms else '') + ('_array' if arrayed else '') + f'<{"float" if depth == 1 else ty}'
    return base + (', access::read_write>' if sampled == 2 else '>')


def resources(m):
    """[{id, name, storage, desc, count, spelling (element), combined, block}] of the module's descriptor-bound variables, in binding order"""
    defs = m.defs(); names = m.names(); out = []
    for x in m.of(OP_VARIABLE):
        if m.decoration(x[2], DEC_BINDING) is None: continue
        t = pointee(m, defs, x[1]); count = 1
        while defs.get(t, [0])[0] in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY):
            a = defs[t]
            if a[0] == OP_TYPE_ARRAY: count *= defs[a[3]][3]
            else: count = 0
            t = a[2]
        k = defs[t][0]; e = {'id': x[2], 'name': names.get(x[2], f'_{x[2]}'), 'count': count, 'set_binding': (m.decoration(x[2], DEC_SET) or [0])[0], 'binding': m.decoration(x[2], DEC_BINDING)[0]}
        if k == OP_TYPE_STRUCT:
            block = m.decoration(t, DEC_BLOCK) is not None
            e.update(desc='storage_buffer' if x[3] == SC_STORAGE or m.decoration(t, DEC_BUFFER_BLOCK) is not None else 'uniform_buffer' if block else 'uniform_buffer')
        elif k == OP_TYPE_SAMPLED_IMAGE:
            img = defs[t][2]; e.update(desc='uniform_texel_buffer' if defs[img][3] == 5 else 'combined_image_sampler', spelling=_image_spelling(defs, img), combined=defs[img][3] != 5)
        elif k == OP_TYPE_IMAGE:
            buf = defs[t][3] == 5; storage = defs[t][7] == 2
            e.update(desc=('storage_texel_buffer' if buf else 'storage_image') if storage else ('uniform_texel_buffer' if buf else 'sampled_image'), spelling=_image_spelling(defs, t))
        elif k == OP_TYPE_SAMPLER: e.update(desc='sampler', spelling='sampler')
        else: raise ValueError(f'resource {e["name"]} of a type the Vulkan reflection does not know (opcode {k})')
        out.append(e)
    return sorted(out, key=lambda e: (e['set_binding'], e['binding']))


def _uses(m, var_ids):
    """{variable id: set of uses}: 'atomic' (an image texel pointer), 'size' (a size query), from the loads of each variable and what is made of them"""
    origin, out = {v: v for v in var_ids}, collections.defaultdict(set)
    for x in m.ins:
        if x[0] in (OP_LOAD, OP_ACCESS_CHAIN, OP_IB_ACCESS_CHAIN, OP_IMAGE, OP_COPY_OBJECT) and len(x) > 3 and x[3] in origin: origin[x[2]] = origin[x[3]]
        elif x[0] == OP_SAMPLED_IMAGE and x[3] in origin: origin[x[2]] = origin[x[3]]
        elif x[0] == OP_TEXEL_POINTER and x[3] in origin: out[origin[x[3]]].add('atomic')
        elif x[0] in (103, 104) and x[3] in origin: out[origin[x[3]]].add('size')
    return out


def msl_view(stage, res_list, uses):
    """The argument buffer SPIRV-Cross would write for these resources, as text dmsh_reflect.reflect reads: one member per resource, its sampler beside a combined one (<name>Smplr),
    storage buffers named <p>_s<n> by their order (dmsh_build.py: the MSL s<n> number indexes the buffers in binding order), and the uses reflect looks for (.atomic_, .get_width()"""
    lines, extra, s, aid = [], [], 0, 0
    for e in res_list:
        nm = e['name']
        if e['desc'] in ('uniform_buffer',): ty = f'constant {nm}_T*'
        elif e['desc'] == 'storage_buffer': nm = e['msl_name'] = f'{stage[0]}p_s{s}'; s += 1; ty = 'device void*'
        else: ty = e['spelling']
        if e['count'] != 1: ty = f'array<{ty}, {e["count"]}>'
        lines.append(f'    {ty} {nm} [[id({aid})]];'); aid += 1
        if e.get('combined'): lines.append(f'    {"array<sampler, %d>" % e["count"] if e["count"] != 1 else "sampler"} {nm}Smplr [[id({aid})]];'); aid += 1
        if 'atomic' in uses.get(e['id'], ()): extra.append(f'{nm}.atomic_fetch_add(')
        if 'size' in uses.get(e['id'], ()): extra.append(f'{nm}.get_width(')
    return 'struct spvDescriptorSetBuffer0\n{\n' + '\n'.join(lines) + '\n};\n' + '\n'.join(extra) + '\n'


def drv_reads(m):
    """Reads of the driver segments c0 / c2 (dmsh_reflect.drv_reads' form): a constant row index → its byte offset, any other → dynamic"""
    names = m.names(); consts = {x[2]: x[3] for x in m.of(OP_CONSTANT) if len(x) == 4}
    banks = {v: int(n.rsplit('_c', 1)[1]) for v, n in names.items() if re.fullmatch(r'[a-z]+_c[02]', n)}
    out = {}
    for x in m.of(OP_ACCESS_CHAIN, OP_IB_ACCESS_CHAIN):
        if x[3] not in banks: continue
        d = out.setdefault(str(banks[x[3]]), {'vec4_offsets': set(), 'dynamic': False})
        if len(x) > 5 and x[5] in consts: d['vec4_offsets'].add(consts[x[5]] * 16)
        else: d['dynamic'] = True
    return {b: {'vec4_offsets': sorted(d['vec4_offsets']), 'dynamic': d['dynamic']} for b, d in out.items()}


def interface(m):
    """(inputs, outputs, builtins read, builtins written) of the entry point"""
    defs = m.defs(); _, _, _, iface = m.entry(); ins, outs, bin_, bout = [], [], set(), set()
    for v in (x for x in m.of(OP_VARIABLE) if x[2] in iface):
        t = pointee(m, defs, v[1]); dst = (ins, bin_) if v[3] == SC_INPUT else (outs, bout)
        b = m.decoration(v[2], DEC_BUILTIN)
        if b is not None: dst[1].add(BUILTINS.get(b[0], str(b[0]))); continue
        base = t
        while defs.get(base, [0])[0] == OP_TYPE_ARRAY: base = defs[base][2]
        if defs.get(base, [0])[0] == OP_TYPE_STRUCT:
            for mem, decs in m.member_decorations(base).items():
                for d, lit in decs:
                    if d == DEC_BUILTIN: dst[1].add(BUILTINS.get(lit[0], str(lit[0])))
            continue
        loc = m.decoration(v[2], DEC_LOCATION)
        k = scalar_kind(defs, base)
        e = {'location': loc[0] if loc else None, 'type': k[0] if k else '?', 'components': k[1] if k else 0}
        comp = m.decoration(v[2], DEC_COMPONENT)
        if comp: e['component'] = comp[0]
        for d, nm in ((DEC_FLAT, 'flat'), (DEC_NOPERSPECTIVE, 'noperspective'), (DEC_CENTROID, 'centroid'), (DEC_SAMPLE, 'sample'), (DEC_PATCH, 'patch')):
            if m.decoration(v[2], d) is not None: e[nm] = True
        if base != t: e['array'] = True
        dst[0].append(e)
    key = lambda e: (e['location'] is None, e['location'] or 0, e.get('component', 0))
    return sorted(ins, key=key), sorted(outs, key=key), sorted(bin_), sorted(bout)


def execution_modes(m):
    out = {}
    for x in m.of(OP_EXEC_MODE): out[EXEC_MODES.get(x[2], str(x[2]))] = x[3:] or True
    return out


def reflect(key, stage, m, res, uses):
    """The bindings in the Metal reflection's terms (dmsh_reflect.reflect over msl_view: kind, slot, offsets...), each with its Vulkan descriptor ("vk": set, binding, type, count).
    A pool array (a handle traced to no slot: a texture, sampler or image array as long as the whole ID range) gets its pool kind here, a descriptor array the replay keeps"""
    res_list = resources(m)
    pools = [e for e in res_list if dmsh_reflect.pool_fallback(e['name']) and e['count'] > 32]
    plain = [e for e in res_list if e not in pools]
    binds = dmsh_reflect.reflect(key, stage, msl_view(stage, plain, uses), res)
    by_name = {}
    for e in plain: by_name[e.get('msl_name', e['name'])] = e
    for b in binds:
        nm = b['msl_name']; base = nm[:-5] if nm.endswith('Smplr') and nm not in by_name else nm
        r = by_name[base]
        b['vk'] = {'id': r['id'], 'set': r['set_binding'], 'binding': r['binding'], 'type': r['desc'], 'vk_type': DESC[r['desc']], 'count': r['count']}
        if base != nm: b['vk']['sampler_of'] = base   # the sampler half of a combined image sampler: the same descriptor as its texture's binding
        b.pop('arg_id', None)
    for r in pools:
        img = r.get('spelling', '').endswith('read_write>')
        kind = abi.KIND_SAMP_POOL if r['desc'] == 'sampler' else abi.KIND_IMG_POOL if img else abi.KIND_TEX_POOL
        binds.append({'msl_name': r['name'], 'msl_type': f'array<{r.get("spelling", "?")}, {r["count"]}>', 'kind': kind, 'elem': r.get('spelling', ''),
                      **({'combined': True} if r.get('combined') else {}),
                      'vk': {'id': r['id'], 'set': r['set_binding'], 'binding': r['binding'], 'type': r['desc'], 'vk_type': DESC[r['desc']], 'count': r['count']}})
    return binds


def validate(data, what):
    tool = os.environ.get('SPIRV_VAL') or shutil.which('spirv-val')
    if not tool: raise SystemExit('[RED] spirv-val is not installed (SPIRV-Tools): the Vulkan output validates every module, and writes none it has not validated')
    with tempfile.NamedTemporaryFile(suffix='.spv') as f:
        f.write(data); f.flush()
        r = subprocess.run([tool, '--target-env', VK['VK_TARGET_ENV'], f.name], capture_output=True, text=True)
    if r.returncode: raise ValueError(f'{what}: spirv-val: ' + (r.stderr.strip() or r.stdout.strip()).splitlines()[0][:300])


def convert(key, stage, spv, res, job=None, pad=(), ns=None):
    """One translated shader (its SPIR-V bytes and the translator's res.json) → (the Vulkan module's bytes, its reflection). job: the translator job (c1, the control section facts);
    pad: locations the paired pixel shaders read (vertex shaders). Raises ValueError for a module the Vulkan output cannot take"""
    job = job or {}; ns = ns or lifted()
    if stage not in MODEL: raise ValueError(f'{key}: stage {stage} has no Vulkan output (task, mesh and ray tracing shaders are not translated for Vulkan)')
    single = False
    if stage in ('vs', 'ds'):   # one-lane subgroups, as the Metal build (dmsh_build.py spv_single_lane, on a file)
        with tempfile.NamedTemporaryFile(suffix='.spv', delete=False) as f: f.write(spv); p = f.name
        try:
            single = ns['spv_single_lane'](p); spv = open(p, 'rb').read()
        finally: os.unlink(p)
    m = Module(spv)
    model, _, entry, _ = m.entry()
    if model != MODEL[stage]: raise ValueError(f'{key}: execution model {model} is not stage {stage}')
    rew = {'single_lane': bool(single), 'ieee_minmax': ieee_minmax(m)}
    if stage in ('vs', 'ds'): rew['init_outputs'] = init_outputs(m)
    if stage == 'vs' and pad: rew['pad_outputs'] = pad_outputs(m, pad)
    rew['depth_spec'] = depth_spec(m, stage) if stage in ('vs', 'ds', 'gs') else False
    rew['alpha_test'] = alpha_test(m) if stage == 'ps' else False
    rew['xfb'] = xfb(m, stage, job.get('tf')) if stage in ('vs', 'ds', 'gs') else []
    rew['pruned'] = prune_capabilities(m)
    renumber(m, stage)
    uses = _uses(m, {x[2] for x in m.of(OP_VARIABLE)})
    binds = reflect(key, stage, m, res, uses)
    data = m.bytes(); validate(data, key)
    patch = patch_offsets(m)
    for b in binds: b['vk']['patch'] = patch[b['vk'].pop('id')]
    ins, outs, bin_, bout = interface(m)
    dr = drv_reads(m)
    modes = execution_modes(m)
    c1 = job.get('c1', '')
    refl = {'key': key + VK['VK_SUFFIX'], 'vk_format': VK['VK_FORMAT'], 'chain': dmsh_chain.version(), 'vk_chain': vk_version(), 'dm_ctl': key, 'stage': stage,
            'entry': entry, 'execution_model': model, 'execution_modes': modes,
            'spec_constants': ([{'id': VK['VK_SPEC_DEPTH_GL'], 'name': 'depth_gl', 'type': 'bool', 'default': False}] if rew['depth_spec'] else []) +
                              ([{'id': VK['VK_SPEC_ALPHA_FUNC'], 'name': 'alpha_func', 'type': 'uint', 'default': 8}] if rew['alpha_test'] else []),
            'push_constants': [{'name': 'alpha_ref', 'offset': VK['VK_PUSH_ALPHA_REF'], 'type': 'float'}] if rew['alpha_test'] else [],
            'threadgroup_size': modes.get('LocalSize') or job.get('local'), 'c1': c1, 'notes': res.get('notes', []) + (['not in the answer table, queries use defaults'] if job.get('no_facts') else []),
            'drv_reads': dr, 'drv_unfillable': dmsh_reflect.unfillable(dr, stage), 'bindings': binds,
            'inputs': ins, 'outputs': outs, 'builtins_in': bin_, 'builtins_out': bout,
            'capabilities': sorted(CAPABILITIES.get(x[1], str(x[1])) for x in m.of(OP_CAPABILITY)), 'extensions': sorted(string_of(x[1:])[0] for x in m.of(OP_EXTENSION)),
            'rewrites': rew, 'uses_frag_coord': res.get('uses_frag_coord', False), 'spv_sha256': hashlib.sha256(data).hexdigest()}
    if stage == 'vs': refl['vertex_inputs'] = [e for e in ins if e['location'] is not None]
    if stage == 'ps':
        refl['frag_out_map'] = res.get('frag_out_map', 0)
        code = job.get('code_bytes')
        refl['raster'] = {'early_fragment_tests': 'EarlyFragmentTests' in modes, **({'omap': ns['ps_omap'](code)} if code else {})}
    for k in ('fetch1d', 'first_store'):
        if res.get(k): refl[k] = res[k]
    for k in ('tf', 'tess_mode'):
        if job.get(k) is not None: refl[k] = job[k]   # transform feedback layout (dmsh_build.py tf_layout) and tessellation mode (dmsh_tess.control_mode): native on Vulkan, by the replay
    if any(b['kind'] == abi.KIND_UNKNOWN for b in binds): refl['notes'] = refl['notes'] + ['[RED] a binding whose slot was not decoded']
    return data, refl


def write_pair(out_dir, key, data, refl):
    os.makedirs(out_dir, exist_ok=True)
    for suffix, payload in ((VK['VK_SPV'], data), (VK['VK_JSON'], json.dumps(refl, indent=1, sort_keys=True).encode())):
        p = os.path.join(out_dir, key + VK['VK_SUFFIX'] + suffix); tmp = p + '.tmp'
        with open(tmp, 'wb') as f: f.write(payload)
        os.replace(tmp, p)


# ---- a game's build ----

def xlate_path():
    x = os.environ.get('XLATE', os.path.join(dmsh_chain.XLATE_DIR, 'dmsh_xlate'))
    try: r = subprocess.run([x, '--source-sha'], capture_output=True, text=True, timeout=120)
    except OSError as e: raise SystemExit(f'[RED] the translator {x} does not run ({e}): set XLATE to a build of dm/gfx/tools/dmsh_xlate for this machine (dotnet publish, docs/reference/shaders.md)') from e
    if r.returncode or r.stdout.strip() != dmsh_chain.xlate_source_sha():
        raise SystemExit(f'[RED] the translator {x} was not built from the sources in this repository (embedded {r.stdout.strip() or r.stderr.strip()[:80]} / in repo {dmsh_chain.xlate_source_sha()})')
    return x


def build(package, out_root, want):
    import dmsh_facts
    sys.path.insert(0, os.path.join(GFX, '../tools')); import shader_lib
    chain = dmsh_chain.version()
    if f'"{chain}"' not in open(dmsh_chain.HEADER).read(): raise SystemExit(f'[RED] {dmsh_chain.HEADER} does not hold the current translation chain version {chain}: run dmsh_chain.py --header first')
    if f'"{vk_version()}"' not in open(VK_HEADER).read(): raise SystemExit(f'[RED] {VK_HEADER} does not hold the current Vulkan output version {vk_version()}: run dmsh_spv.py --header first')
    xl = xlate_path()
    game = dmsh_chain.load_game(); facts = dmsh_facts.load(); ns = lifted(facts)
    out = os.path.join(out_root, library_name(chain))
    old = shader_lib.read_stamp(out).get('game')
    if old and old != game.id: raise SystemExit(f'[RED] {out} holds the Vulkan shaders of game {old}, not {game.id}: give each game its own output directory')
    loc, rt = {}, set()
    for ln in open(game.table('shader_map.tsv')):
        c = ln.rstrip('\n').split('\t')
        if len(c) > 4 and c[0].endswith('.bin'):
            loc.setdefault(c[3], (c[0], int(c[1])))
            if c[2] in ('rt', 'raytracing'): rt.add(c[3])
    pairs = collections.defaultdict(set)
    for table in ('shader_pairs.tsv', 'pso_pairs.tsv'):
        p = str(game.table(table))
        if not os.path.isfile(p): p = os.path.join(os.path.dirname(os.path.abspath(package)), table)
        if os.path.isfile(p):
            for ln in open(p):
                if ln.strip() and not ln.startswith('#'): v, q = ln.split()[:2]; pairs[v].add(q)
    keys = sorted(k for k in (want or loc) if k not in rt)
    keys.sort(key=lambda k: loc[k][0][:2] == 'vs')   # pixel shaders first: a vertex shader's padding reads their inputs
    if not want: shutil.rmtree(out, ignore_errors=True); shader_lib.remove_image(out)
    os.makedirs(out, exist_ok=True)
    packs, report, census = {}, {}, collections.Counter()
    ps_inputs = {}
    work = tempfile.mkdtemp(prefix='dmsh_spv_', dir=os.environ.get('WORK') or None)
    try:
        def rec_of(key):
            name = loc[key][0]
            if name not in packs: packs[name] = ns['record_index'](os.path.join(package, name))
            fd, recs = packs[name]
            if key not in recs: raise SystemExit(f'[RED] {name} holds no record of shader {key}, which the shader map names: split the shaders again')
            o, e = recs[key]
            return name, os.pread(fd, e - o, o)
        jobs = {}
        for key in keys:
            name, rec = rec_of(key)
            try: j, c1 = ns['job_for'](key, name, rec, work)
            except (ValueError, SystemExit) as e: report[key] = f'job failed: {e}'; continue
            if j.get('mesh_stage'): report[key] = 'no Vulkan output: an NVN2 task or mesh shader'; continue
            j['c1'] = c1.hex(); jobs[key] = j
        nj = max(1, int(os.environ.get('J', '8')))
        def xl_run(chunk):
            jp = os.path.join(work, f'job_{abs(hash(chunk[0]))}.json'); json.dump([jobs[k] for k in chunk], open(jp, 'w'))
            return subprocess.run([xl, jp, work], capture_output=True, text=True)
        ks = list(jobs)
        with cf.ThreadPoolExecutor(nj) as ex:
            for r in ex.map(xl_run, [c for c in (ks[i::nj] for i in range(nj)) if c]):
                for ln in r.stderr.splitlines():
                    mm = re.match(r'\[RED\] (\w+): (.*)', ln)
                    if mm: report[mm.group(1)] = 'translation failed: ' + mm.group(2)[:160]
        for key in ks:
            if key in report: continue
            j = jobs[key]; stage = j['stage']
            spv_p, res_p = os.path.join(work, key + '.spv'), os.path.join(work, key + '.res.json')
            if not os.path.exists(spv_p): report[key] = 'translation failed: no output'; continue
            if stage == 'vs':   # second pass with the inputs only used as integers, as the Metal build (dmsh_build.py finish, dmsh_entry.int_inputs)
                extra = {str(l): t for l, t in int_inputs(Module(open(spv_p, 'rb').read())).items() if str(l) not in j['attr']}
                if extra:
                    j['attr'].update(extra); jp = os.path.join(work, f'job1_{key}.json'); json.dump([j], open(jp, 'w'))
                    r = subprocess.run([xl, jp, work], capture_output=True, text=True)
                    if r.returncode: report[key] = 'translation failed: integer-input retranslation: ' + r.stderr.strip()[:160]; continue
            j['code_bytes'] = open(j['code'], 'rb').read()
            pad = sorted({i['location'] for p in pairs.get(key, ()) for i in ps_inputs.get(p, ()) if i.get('location') is not None}) if stage == 'vs' else ()
            try: data, refl = convert(key, stage, open(spv_p, 'rb').read(), json.load(open(res_p)), j, pad, ns)
            except ValueError as e: report[key] = f'Vulkan output failed: {str(e)[:200]}'; print(f'[RED] {key}: {str(e)[:200]}', flush=True); continue
            refl['source'] = f'{loc[key][0]}#{loc[key][1]}'
            if stage == 'ps': ps_inputs[key] = refl['inputs']
            write_pair(out, key, data, refl); report[key] = 'ok'
            census.update(refl['capabilities'] + refl['extensions'])
        if not want: dmsh_chain.write_stamp(out, game.id, dmsh_chain.inputs(game))
        json.dump(report, open(os.path.join(out, VK['VK_SUFFIX'] + '_build.json'), 'w'), indent=1, sort_keys=True)
        files = {n: os.path.join(out, n) for n in sorted(os.listdir(out)) if not n.startswith('.')}
        shader_lib.write(files, shader_lib.image_of(out))
    finally:
        shutil.rmtree(work, ignore_errors=True)
        for fd, _ in packs.values(): os.close(fd)
    reasons = collections.Counter(v if v == 'ok' else v.split(':')[0] for v in report.values())
    print(f'Vulkan output {library_name(chain)}: ' + ', '.join(f'{n} {k}' for k, n in reasons.most_common()))
    print('capabilities and extensions the modules need: ' + ', '.join(f'{k} {n}' for k, n in sorted(census.items())))
    return 0 if reasons.get('ok', 0) == len(report) else 1


def main(a):
    if not a: print(vk_version()); return 0
    if a == ['--header']:
        open(VK_HEADER, 'w').write(header_text(vk_version())); print(vk_version()); return 0
    if a[0] == 'convert' and len(a) in (6, 7):
        key, stage, spv, resp, out = a[1:6]
        job = json.load(open(a[6])) if len(a) == 7 else {}
        if isinstance(job, list): job = next(j for j in job if j.get('key') == key)
        if job.get('code') and os.path.exists(job['code']): job['code_bytes'] = open(job['code'], 'rb').read()
        try: data, refl = convert(key, stage, open(spv, 'rb').read(), json.load(open(resp)), job)
        except ValueError as e: print(f'[RED] {key}: {e}'); return 1
        write_pair(out, key, data, refl); return 0
    if a[0] == 'build' and len(a) >= 3: return build(a[1], a[2], set(a[3:]))
    sys.exit('usage: see the file header')


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
