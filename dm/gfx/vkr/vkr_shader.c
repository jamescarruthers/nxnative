// Shaders and programs on Vulkan. A program stage's shader key (hle_nvn.c prog_key) names a module of the translation chain's Vulkan output (dm/gfx/tools/dmsh_spv.py; the format
// is docs/reference/shaders.md, "Vulkan output of the translation chain"): <library>/<key>_v.spv and its reflection <key>_v.json, in the library folder
// DM_MSL_DIR/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/. The reflection's bindings carry the Metal reflection's kinds (dmsh_abi.h) and each one's Vulkan descriptor: every stage's resources are
// in its own set (vertex 0, pixel 1, hull 2, domain 3, geometry 4), which this layer keeps as written; a program whose sets go past maxBoundDescriptorSets is refused for now (the
// reflection's "patch" offsets let a replay move them by rewriting two words: not written yet).
// Also here: the immutable host copies of program descriptors the record layer keeps by serial (own_prog_record / own_prog_find, nvn_owner.m on Apple platforms).
#include "vkr.h"
static int view_type_of(const char *t);
#include "vkr_json.h"
#include "../nvn/dmsh_chain.h"
#include "../nvn/dmsh_vk_chain.h"
#include "../nvn/dmsh_vk_abi.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// ---------- program descriptors by serial ----------
static pthread_mutex_t g_own_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct own_node { prog_t p; struct own_node *next; } own_node;
static own_node *g_own[1024];
static const prog_t k_prog_empty = {.magic = MAGIC('P', 'R', 'O', 'G')};
static const prog_t k_prog_zero;
static int prog_equal(const prog_t *a, const prog_t *b) {
    if (a->magic != b->magic || a->nstage != b->nstage || a->depth != b->depth || a->serial != b->serial) return 0;
    for (size_t i = 0; i < sizeof a->sd / sizeof a->sd[0]; i++) if (a->sd[i].data != b->sd[i].data || a->sd[i].control != b->sd[i].control) return 0;
    return 1;
}
const prog_t *own_prog_record(const prog_t *p) {
    if (!p) return NULL;
    if (!p->serial && prog_equal(p, &k_prog_empty)) return &k_prog_empty;
    if (!p->serial && prog_equal(p, &k_prog_zero)) return &k_prog_zero;
    pthread_mutex_lock(&g_own_mu);
    own_node **b = &g_own[p->serial % 1024];
    if (p->serial) for (own_node *n = *b; n; n = n->next) if (n->p.serial == p->serial && prog_equal(&n->p, p)) { pthread_mutex_unlock(&g_own_mu); return &n->p; }
    own_node *n = calloc(1, sizeof *n); n->p = *p;
    if (p->serial) { n->next = *b; *b = n; }   // a copy without a serial is the caller's alone (kept for the process: small, and records may point at it)
    pthread_mutex_unlock(&g_own_mu);
    return &n->p;
}
const prog_t *own_prog_find(uint64_t serial) {
    if (!serial) return NULL;
    pthread_mutex_lock(&g_own_mu);
    own_node *n = g_own[serial % 1024]; while (n && n->p.serial != serial) n = n->next;
    pthread_mutex_unlock(&g_own_mu);
    return n ? &n->p : NULL;
}

// ---------- the library ----------
static char g_dir[1024];
void vkr_shader_set_dir(const char *dir) { snprintf(g_dir, sizeof g_dir, "%s", dir ? dir : ""); }
const char *vkr_shader_dir(void) {
    if (!g_dir[0]) {
        const char *root = getenv("DM_MSL_DIR");
        if (root && *root) snprintf(g_dir, sizeof g_dir, "%s/%s%s-%s", root, DMSH_VK_DIR, DMSH_CHAIN, DMSH_VK_CHAIN);
    }
    return g_dir;
}
static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = len > 0 ? malloc((size_t)len + 1) : NULL;
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f); if (b) { b[len] = 0; *n = (size_t)len; }
    return b;
}
static const struct { const char *name; int kind; } k_kinds[] = {
    {DMSH_KIND_CBUF, VKR_BIND_CBUF}, {DMSH_KIND_C1, VKR_BIND_C1}, {DMSH_KIND_DRVCB, VKR_BIND_DRVCB}, {DMSH_KIND_SUPPORT, VKR_BIND_SUPPORT},
    {DMSH_KIND_TEX, VKR_BIND_TEX}, {DMSH_KIND_SAMP_TEX, VKR_BIND_SAMP_TEX}, {DMSH_KIND_SAMP, VKR_BIND_SAMP}, {DMSH_KIND_SBUF, VKR_BIND_SBUF}, {DMSH_KIND_IMG, VKR_BIND_IMG},
    {DMSH_KIND_TBUF, VKR_BIND_TBUF}, {DMSH_KIND_TBIAS, VKR_BIND_TBIAS}, {DMSH_KIND_SBUF_PUSH, VKR_BIND_SBUF_PUSH},
};
static int stage_index(const char *s) {   // the reflection's stage name → NVN's stage order
    static const char *n[] = {"vs", "ps", "gs", "hs", "ds", "cs"};
    for (int i = 0; s && i < 6; i++) if (!strcmp(s, n[i])) return i;
    return -1;
}
static const VkShaderStageFlagBits k_vk_stage[6] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
    VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_COMPUTE_BIT};

typedef struct shader_node { vkr_shader s; int bad; struct shader_node *next; } shader_node;
static shader_node *g_shaders;   // by key (the replay thread only)
static vkr_shader *shader_load(const char *key) {
    for (shader_node *n = g_shaders; n; n = n->next) if (!strcmp(n->s.key, key)) return n->bad ? NULL : &n->s;
    shader_node *n = calloc(1, sizeof *n); snprintf(n->s.key, sizeof n->s.key, "%s", key); n->bad = 1;
    n->next = g_shaders; g_shaders = n;
    const char *dir = vkr_shader_dir();
    char p[1200]; size_t ns = 0, nj = 0;
    snprintf(p, sizeof p, "%s/%s%s%s", dir, key, DMSH_VK_SUFFIX, DMSH_VK_SPV); char *spv = dir[0] ? slurp(p, &ns) : NULL;
    snprintf(p, sizeof p, "%s/%s%s%s", dir, key, DMSH_VK_SUFFIX, DMSH_VK_JSON); char *js = dir[0] ? slurp(p, &nj) : NULL;
    vkr_json *j = js ? vkr_json_parse(js, nj) : NULL;
    if (!spv || !j || ns % 4) {
        struct stat st; char img[1200]; snprintf(img, sizeof img, "%s.img", dir);
        VKR_LOG("[RED] [vk] shader %s: %s%s", key, !dir[0] ? "no shader library (DM_MSL_DIR is not set)" : !spv ? "not in the library " : !j ? "its reflection is not readable JSON, in " : "a module of odd length, in ",
                dir[0] && !stat(img, &st) ? " (the packed library .img is not read yet: unpack it)" : dir);
        free(spv); free(js); vkr_json_free(j); return NULL;
    }
    free(js);
    int ok = 1;
    if ((int)vkr_json_num(j, "vk_format", -1) != DMSH_VK_FORMAT) { VKR_LOG("[RED] [vk] shader %s: reflection format %g, the replay reads %d", key, vkr_json_num(j, "vk_format", -1), DMSH_VK_FORMAT); ok = 0; }
    vkr_shader *s = &n->s;
    s->stage = stage_index(vkr_json_str(j, "stage"));
    if (s->stage < 0 || s->stage > VKR_CS) { VKR_LOG("[RED] [vk] shader %s: stage %s is not a stage this replay runs", key, vkr_json_str(j, "stage") ? vkr_json_str(j, "stage") : "?"); ok = 0; }
    s->vk_stage = s->stage >= 0 ? k_vk_stage[s->stage] : VK_SHADER_STAGE_VERTEX_BIT;
    const vkr_json *sc = vkr_json_get(j, "spec_constants");
    for (const vkr_json *c = sc ? sc->child : NULL; c; c = c->next) {
        int id = (int)vkr_json_num(c, "id", -1);
        if (id == DMSH_VK_SPEC_DEPTH_GL) s->depth_spec = 1;
        else if (id == DMSH_VK_SPEC_ALPHA_FUNC) s->alpha_spec = 1;
        else VKR_LOG("[RED] [vk] shader %s: specialization constant %d (%s) is not one this replay sets", key, id, vkr_json_str(c, "name") ? vkr_json_str(c, "name") : "?");
    }
    for (const vkr_json *c = vkr_json_get(j, "push_constants") ? vkr_json_get(j, "push_constants")->child : NULL; c; c = c->next) {
        int off = (int)vkr_json_num(c, "offset", -1);
        if (off == DMSH_VK_PUSH_ALPHA_REF) s->push_size = DMSH_VK_PUSH_SIZE;
        else VKR_LOG("[RED] [vk] shader %s: push constant at %d is not one this replay sets", key, off);
    }
    // transform feedback: the layout the module captures (dmsh_spv.py xfb), its buffers' strides
    const vkr_json *tf = vkr_json_get(j, "tf"); int bi = 0;
    for (const vkr_json *b = tf && tf->type == VKR_J_ARR ? tf->child : NULL; b && bi < 4; b = b->next, bi++)
        if (b->type == VKR_J_OBJ) { s->tf[bi].stride = (uint32_t)vkr_json_num(b, "stride", 0); s->tf_any |= s->tf[bi].stride != 0; }
    // tessellation: what the hull's or domain's control section declares (dmsh_tess.control_mode); -1 = not declared
    for (int k = 0; k < 4; k++) s->tess_mode[k] = -1;
    const vkr_json *tm = vkr_json_get(j, "tess_mode");
    if (tm && tm->type == VKR_J_OBJ) {
        const char *md = vkr_json_str(tm, "mode"), *sp = vkr_json_str(tm, "spacing"), *wd = vkr_json_str(tm, "winding");
        if (md) s->tess_mode[0] = !strcmp(md, "quads") ? 24 : !strcmp(md, "isolines") ? 25 : 22;                         // SPIR-V Quads, Isolines, Triangles
        if (sp) s->tess_mode[1] = !strcmp(sp, "fractional_even") ? 2 : !strcmp(sp, "fractional_odd") ? 3 : 1;          // SpacingFractionalEven, SpacingFractionalOdd, SpacingEqual
        if (vkr_json_get(tm, "point_mode")) s->tess_mode[2] = vkr_json_num(tm, "point_mode", 0) != 0;
        if (wd) s->tess_mode[3] = !strcmp(wd, "cw") ? 4 : 5;                                                              // VertexOrderCw, VertexOrderCcw
    }
    const vkr_json *bl = vkr_json_get(j, "bindings");
    s->b = calloc(bl && bl->n ? (size_t)bl->n : 1, sizeof *s->b);
    for (const vkr_json *b = bl ? bl->child : NULL; b && ok; b = b->next) {
        vkr_binding *o = &s->b[s->nb];
        const char *kind = vkr_json_str(b, "kind"); const vkr_json *vk = vkr_json_get(b, "vk");
        if (!kind || !vk) { ok = 0; break; }
        snprintf(o->kind_name, sizeof o->kind_name, "%s", kind);
        o->kind = VKR_BIND_OTHER;
        for (unsigned k = 0; k < sizeof k_kinds / sizeof *k_kinds; k++) if (!strcmp(kind, k_kinds[k].name)) o->kind = k_kinds[k].kind;
        o->reg = (int)vkr_json_num(b, "reg", o->kind == VKR_BIND_DRVCB ? vkr_json_num(b, "bank", -1) : -1);
        o->set = (int)vkr_json_num(vk, "set", -1); o->binding = (int)vkr_json_num(vk, "binding", -1);
        o->type = (VkDescriptorType)(int)vkr_json_num(vk, "vk_type", -1); o->count = (int)vkr_json_num(vk, "count", 1);
        o->view_type = view_type_of(vkr_json_str(b, "msl_type"));
        o->samp = -1; o->rw = vkr_json_get(b, "rw") && vkr_json_num(b, "rw", 0) != 0;
        o->off = (int)vkr_json_num(b, "off", -1);
        if (o->kind == VKR_BIND_SBUF && !vkr_json_get(b, "reg")) o->reg = -1;   // a storage buffer the reflection placed in no slot
        if (vkr_json_str(vk, "sampler_of")) {   // the sampler half of a combined image sampler: the texture's binding is the descriptor, this one says where its sampler comes from
            int sep = o->kind == VKR_BIND_SAMP ? o->reg : -1;
            for (int t = 0; t < s->nb; t++) if (s->b[t].set == o->set && s->b[t].binding == o->binding && s->b[t].kind != VKR_BIND_SAMP_TEX) s->b[t].samp = sep;
            if (o->kind != VKR_BIND_SAMP && o->kind != VKR_BIND_SAMP_TEX) VKR_LOG("[RED] [vk] shader %s: the sampler of a combined texture is of kind %s: taken from the texture's handle", key, kind);
            o->kind = VKR_BIND_SAMP_TEX;
        }
        if (o->set < 0 || o->binding < 0 || (int)o->type < 0) { ok = 0; break; }
        if (o->count != 1) VKR_LOG("[RED] [vk] shader %s: binding %s (%s) is an array of %d: descriptor arrays (texture pools) are not bound yet", key, vkr_json_str(b, "msl_name") ? vkr_json_str(b, "msl_name") : "?", kind, o->count);
        if (o->count == 0) { ok = 0; break; }
        s->nb++;
    }
    if (s->stage == 0) for (const vkr_json *v = vkr_json_get(j, "vertex_inputs") ? vkr_json_get(j, "vertex_inputs")->child : NULL; v; v = v->next) {
        int loc = (int)vkr_json_num(v, "location", -1);
        if (loc >= 0 && loc < 32) s->vin_mask |= 1u << loc;
    }
    const char *c1 = vkr_json_str(j, "c1");
    if (ok && c1 && *c1) {   // the shader's own constant segment c[1], hex: a uniform buffer of its bytes, 64 KiB as the translator declares the bank
        size_t n1 = strlen(c1) / 2;
        if (vkr_buffer_make(&s->c1, 65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            memset(s->c1.map, 0, 65536);
            for (size_t i = 0; i < n1 && i < 65536; i++) { unsigned v; sscanf(c1 + 2 * i, "%2x", &v); ((uint8_t *)s->c1.map)[i] = (uint8_t)v; }
            s->has_c1 = 1;
        }
    }
    vkr_json_free(j);
    if (ok) {
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ns, (const uint32_t *)spv};
        VkResult r = vkCreateShaderModule(g_vk.dev, &ci, NULL, &s->mod);
        if (r) { VKR_LOG("[RED] [vk] shader %s: vkCreateShaderModule %d", key, r); ok = 0; }
    } else VKR_LOG("[RED] [vk] shader %s: its reflection is not one this replay reads", key);
    if (ok && s->stage == 4) { s->spv = (uint32_t *)spv; s->nspv = ns / 4; spv = NULL; }   // the domain's words: each program sets its execution modes (prog_tess)
    free(spv);
    n->bad = !ok;
    return ok ? s : NULL;
}

// The image view type a binding's declaration needs, from the reflection's msl_type ("texture2d_array<float>", "depthcube<float>", ...); -1 = not an image
static int view_type_of(const char *t) {
    if (!t) return -1;
    static const struct { const char *p; int vt; } k[] = {   // the longer names first
        {"texture1d_array", VK_IMAGE_VIEW_TYPE_1D_ARRAY}, {"texture2d_ms_array", VK_IMAGE_VIEW_TYPE_2D_ARRAY}, {"texture2d_array", VK_IMAGE_VIEW_TYPE_2D_ARRAY},
        {"texturecube_array", VK_IMAGE_VIEW_TYPE_CUBE_ARRAY}, {"depth2d_ms_array", VK_IMAGE_VIEW_TYPE_2D_ARRAY}, {"depth2d_array", VK_IMAGE_VIEW_TYPE_2D_ARRAY},
        {"depthcube_array", VK_IMAGE_VIEW_TYPE_CUBE_ARRAY}, {"texture1d", VK_IMAGE_VIEW_TYPE_1D}, {"texture2d_ms", VK_IMAGE_VIEW_TYPE_2D}, {"texture2d", VK_IMAGE_VIEW_TYPE_2D},
        {"texture3d", VK_IMAGE_VIEW_TYPE_3D}, {"texturecube", VK_IMAGE_VIEW_TYPE_CUBE}, {"depth2d_ms", VK_IMAGE_VIEW_TYPE_2D}, {"depth2d", VK_IMAGE_VIEW_TYPE_2D},
        {"depthcube", VK_IMAGE_VIEW_TYPE_CUBE},
    };
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) if (!strncmp(t, k[i].p, strlen(k[i].p))) return k[i].vt;
    return -1;
}

// ---------- tessellation ----------
// NVN keeps the tessellation fields (domain, spacing, winding, point mode) in the hull's and the domain's control sections; a field the domain declares wins, then the hull's, then
// the default (triangles, equal spacing, counter-clockwise, no points: dmsh_tess.control_mode, as the SDK resolves them). The translator writes fixed ones into the domain module, so
// each program gets its own domain module with the resolved fields as its execution modes. Windings are as GL has them: the pipeline takes the lower-left domain origin
static int is_tess_mode(uint32_t m) { return m == 22 || m == 24 || m == 25 || (m >= 1 && m <= 5) || m == 10; }
static VkShaderModule prog_tess(vkr_prog *p) {
    const vkr_shader *hs = p->sh[3], *ds = p->sh[4];
    int f[4] = {22, 1, 0, 5};
    for (int k = 0; k < 4; k++) { if (hs && hs->tess_mode[k] >= 0) f[k] = hs->tess_mode[k]; if (ds->tess_mode[k] >= 0) f[k] = ds->tess_mode[k]; }
    p->tess_domain = f[0]; p->tess_spacing = f[1]; p->tess_point = f[2]; p->tess_cw = f[3] == 4;
    if (!ds->spv || ds->nspv < 5) return VK_NULL_HANDLE;
    uint32_t *w = malloc((ds->nspv + 16) * 4), n = 5, entry = 0; size_t at = 0;
    memcpy(w, ds->spv, 20);
    for (size_t i = 5; i < ds->nspv; ) {
        uint32_t wc = ds->spv[i] >> 16, op = ds->spv[i] & 0xffff;
        if (!wc || i + wc > ds->nspv) { free(w); return VK_NULL_HANDLE; }
        if (op == 15 && !entry) entry = ds->spv[i + 2];                                                     // OpEntryPoint
        if (op == 16 && wc >= 3 && is_tess_mode(ds->spv[i + 2])) { i += wc; continue; }                    // OpExecutionMode of a tessellation field: replaced
        memcpy(w + n, ds->spv + i, wc * 4); n += wc;
        if (op == 15) at = n;                                                                               // the new modes go right after the entry point
        i += wc;
    }
    if (!at || !entry) { free(w); return VK_NULL_HANDLE; }
    uint32_t modes[4] = {(uint32_t)f[0], (uint32_t)f[1], (uint32_t)f[3], 10}, nm = f[2] ? 4 : 3;
    memmove(w + at + 3 * nm, w + at, (n - at) * 4);
    for (uint32_t k = 0; k < nm; k++) { w[at + 3 * k] = 3u << 16 | 16; w[at + 3 * k + 1] = entry; w[at + 3 * k + 2] = modes[k]; }
    n += 3 * nm;
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)n * 4, w};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
    free(w);
    return m;
}

// ---------- programs ----------
typedef struct prog_node { vkr_prog p; struct prog_node *next; } prog_node;
static prog_node *g_progs[256];
static VkDescriptorSetLayout g_empty_layout;
vkr_prog *vkr_prog_get(const prog_t *pt) {
    if (!pt || !pt->serial || !vkr_init()) return NULL;
    prog_node **b = &g_progs[pt->serial % 256];
    for (prog_node *n = *b; n; n = n->next) if (n->p.serial == pt->serial) return n->p.ok ? &n->p : NULL;
    prog_node *n = calloc(1, sizeof *n); n->p.serial = pt->serial; n->next = *b; *b = n;
    vkr_prog *p = &n->p;
    int ok = 1;
    for (unsigned st = 0; st < pt->nstage && st < 6; st++) {
        uint8_t key[8];
        if (!prog_key(pt, st, key)) { VKR_LOG("[RED] [vk] program %llu: stage %u has no shader key (its control section is gone)", (unsigned long long)pt->serial, st); ok = 0; continue; }
        char hex[17]; for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
        vkr_shader *s = shader_load(hex);
        if (!s) { ok = 0; continue; }
        if (p->sh[s->stage]) { VKR_LOG("[RED] [vk] program %llu: two shaders of stage %d", (unsigned long long)pt->serial, s->stage); ok = 0; continue; }
        p->sh[s->stage] = s;
    }
    int gfx = p->sh[0] || p->sh[1] || p->sh[2] || p->sh[3] || p->sh[4];
    if (ok && p->sh[VKR_CS] && gfx) { VKR_LOG("[RED] [vk] program %llu holds a compute shader and graphics stages: not replayed", (unsigned long long)pt->serial); ok = 0; }
    if (ok && !p->sh[VKR_CS] && !p->sh[0]) { VKR_LOG("[RED] [vk] program %llu has no vertex shader: mesh programs are not replayed yet", (unsigned long long)pt->serial); ok = 0; }
    if (ok && (p->sh[3] || p->sh[4]) && !g_vk.tess) { VKR_LOG("[RED] [vk] program %llu has tessellation stages and the device no tessellationShader feature: not drawn", (unsigned long long)pt->serial); ok = 0; }
    // A domain shader with no hull: NVN then tessellates with the levels of SetInner/OuterTessellationLevels, which the record layer does not record (hle_nvn.c has no such entry),
    // and Vulkan needs a hull stage to give them. The Metal replay skips these draws too (nvn_tess.inc); a pass-through hull waits for the levels to be recorded
    if (ok && p->sh[4] && !p->sh[3]) { VKR_LOG("[RED] [vk] program %llu: a domain shader with no hull shader (the default tessellation levels are not recorded): not drawn", (unsigned long long)pt->serial); ok = 0; }
    if (ok && p->sh[3] && !p->sh[4]) { VKR_LOG("[RED] [vk] program %llu: a hull shader with no domain shader: not drawn", (unsigned long long)pt->serial); ok = 0; }
    if (ok && p->sh[4] && !(p->ds_mod = prog_tess(p))) { VKR_LOG("[RED] [vk] program %llu: its domain shader's execution modes could not be set", (unsigned long long)pt->serial); ok = 0; }
    {   // transform feedback is captured by the last stage before the rasterizer
        const vkr_shader *last = p->sh[2] ? p->sh[2] : p->sh[4] ? p->sh[4] : p->sh[0];
        if (last && last->tf_any) { p->tf_any = 1; for (int b = 0; b < 4; b++) p->tf_stride[b] = last->tf[b].stride; }
    }
    if (ok && p->sh[2] && !g_vk.geometry) { VKR_LOG("[RED] [vk] program %llu has a geometry shader and the device no geometryShader feature: not drawn", (unsigned long long)pt->serial); ok = 0; }
    if (!ok) return NULL;
    // one set layout per stage set; the sets between hold the empty layout
    if (!g_empty_layout) { VkDescriptorSetLayoutCreateInfo e = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; vkCreateDescriptorSetLayout(g_vk.dev, &e, NULL, &g_empty_layout); }
    int nset = 0;
    VkDescriptorSetLayout layouts[VKR_STAGES];
    for (int st = 0; st < VKR_STAGES; st++) layouts[st] = g_empty_layout;
    for (int st = 0; st < VKR_STAGES; st++) {
        vkr_shader *s = p->sh[st]; if (!s) continue;
        VkDescriptorSetLayoutBinding *lb = calloc(s->nb ? (size_t)s->nb : 1, sizeof *lb); uint32_t nl = 0; int set = -1;
        for (int i = 0; i < s->nb; i++) {
            const vkr_binding *b = &s->b[i];
            if (b->kind == VKR_BIND_SAMP_TEX) continue;
            if (set >= 0 && b->set != set) { VKR_LOG("[RED] [vk] shader %s spreads its bindings over sets %d and %d", s->key, set, b->set); ok = 0; }
            set = b->set;
            lb[nl++] = (VkDescriptorSetLayoutBinding){(uint32_t)b->binding, b->type, (uint32_t)b->count, s->vk_stage, NULL};
        }
        if (set < 0) set = st == 0 ? DMSH_VK_SET_VS : st == 1 ? DMSH_VK_SET_PS : st == 2 ? DMSH_VK_SET_GS : st == 3 ? DMSH_VK_SET_HS : st == 4 ? DMSH_VK_SET_DS : DMSH_VK_SET_CS;
        if (set >= (int)g_vk.props.limits.maxBoundDescriptorSets || set >= VKR_STAGES) { VKR_LOG("[RED] [vk] shader %s: set %d past the device's %u (repacking by the reflection's patch offsets is not written)", s->key, set, g_vk.props.limits.maxBoundDescriptorSets); ok = 0; }
        else {
            VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, nl, lb};
            if (vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &p->set_layout[st])) ok = 0;
            else { layouts[set] = p->set_layout[st]; if (set + 1 > nset) nset = set + 1; }
        }
        free(lb);
    }
    if (ok) {
        // the push constant block: the pixel shader's alpha test reference (DMSH_VK_PUSH_ALPHA_REF)
        VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, DMSH_VK_PUSH_SIZE};
        int push = p->sh[1] && p->sh[1]->push_size;
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, (uint32_t)nset, layouts, push ? 1u : 0u, push ? &pr : NULL};
        if (vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &p->layout)) ok = 0;
    }
    p->ok = ok;
    return ok ? p : NULL;
}
// the set a stage's descriptors go in (as the program's layout made it)
int vkr_prog_set_of(const vkr_prog *p, int st) {
    const vkr_shader *s = p->sh[st];
    for (int i = 0; s && i < s->nb; i++) if (s->b[i].kind != VKR_BIND_SAMP_TEX) return s->b[i].set;
    return -1;
}

// The program table holds compiled programs by serial for the process; the record layer's pin / release calls need no work while nothing is freed (a growing cost: open)
void mtl_prog_release(prog_t *p) { (void)p; VKR_NOOP("mtl_prog_release", "programs stay compiled by serial"); }
void mtl_prog_unpin(prog_t *p) { (void)p; VKR_NOOP("mtl_prog_unpin", "as mtl_prog_release"); }
// The queue's submit-time copy of a bound program (nvn_queue.inc nq_snapshot_object): the records it replays point at the copy, so the copy is the program. Nothing is pinned:
// compiled programs stay by serial (above)
void mtl_prog_snapshot_pin(prog_t *copy, const prog_t *source) { *copy = *source; }
void mtl_prog_snapshot(prog_t *copy, const prog_t *source) { *copy = *source; }
void mtl_prog_prefetch(const prog_t *p) { (void)p; VKR_PARTIAL("mtl_prog_prefetch", "modules load at first bind, not in the background"); }
void mtl_prog_forget(const prog_t *p) { (void)p; VKR_NOOP("mtl_prog_forget", "queue bindings hold the program by serial"); }
