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
    s->depth_spec = sc && sc->n > 0;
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
    if (ok && (p->sh[3] || p->sh[4])) { VKR_LOG("[RED] [vk] program %llu: tessellation stages are not replayed yet", (unsigned long long)pt->serial); ok = 0; }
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
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, (uint32_t)nset, layouts, 0, NULL};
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
