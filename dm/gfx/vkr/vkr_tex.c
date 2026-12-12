// Textures and samplers on Vulkan. A texture is known by its initialization serial (tex_t.serial: the game may copy its NVNtexture object by value); its VkImage is made at first use.
// Content: a texture the CPU wrote (WriteTexels, packaged data: mtl_tex_cpu_written) is uploaded from its guest storage before its next use, deswizzled on the CPU
// (dm/gfx/tex nvn_deswizzle); a texture the GPU wrote (a render target, a copy destination) is never re-uploaded until the CPU writes it again. Every subresource of an image is
// kept in one layout, moved as a whole by a barrier (vkr_tex_use).
// Descriptor pools: NVN's texture and sampler IDs are slots of the host's tables (hle_nvn.c dpool_slot); mtl_reg_tex / mtl_reg_samp keep a copy of what is registered at each.
#include "vkr.h"
#include "../tex/nvn_deswizzle.h"
#include <stdlib.h>
#include <string.h>

VkComponentMapping vkr_fmt_mapping(int f, VkFormat vf);
int vkr_fmt_has_depth(VkFormat f);
static pthread_mutex_t g_tex_mu = PTHREAD_MUTEX_INITIALIZER;
enum { NB = 4096 };
typedef struct tex_node { vkr_tex x; struct tex_node *next; struct view_node *views; } tex_node;
typedef struct view_node { view_t v; int has, attach, vtype; VkImageView iv; struct view_node *next; } view_node;
static tex_node *g_bucket[NB];
static tex_node *g_dead;   // released, waiting for their last submission

static tex_node *find_locked(uint64_t serial) {
    for (tex_node *n = g_bucket[serial % NB]; n; n = n->next) if (n->x.serial == serial) return n;
    return NULL;
}
static tex_node *add_locked(const tex_t *t) {
    tex_node *n = calloc(1, sizeof *n);
    n->x.serial = t->serial; n->x.t = *t; n->x.live = 1;
    n->next = g_bucket[t->serial % NB]; g_bucket[t->serial % NB] = n;
    return n;
}
static void destroy_node(tex_node *n) {
    for (view_node *v = n->views, *nx; v; v = nx) { nx = v->next; vkDestroyImageView(g_vk.dev, v->iv, NULL); free(v); }
    if (n->x.img) vkDestroyImage(g_vk.dev, n->x.img, NULL);
    if (n->x.mem) vkFreeMemory(g_vk.dev, n->x.mem, NULL);
    free(n);
}

void mtl_tex_init(const tex_t *t) {
    if (!t || !t->serial) return;
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = find_locked(t->serial);
    if (!n) n = add_locked(t); else { n->x.t = *t; n->x.live = 1; }
    pthread_mutex_unlock(&g_tex_mu);
}
static void unlink_locked(tex_node *n) {
    tex_node **p = &g_bucket[n->x.serial % NB];
    while (*p && *p != n) p = &(*p)->next;
    if (*p) *p = n->next;
}
int mtl_tex_release(tex_t *t) {
    if (!t || !t->serial) return 1;
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = find_locked(t->serial);
    if (n) {
        n->x.live = 0;
        if (!n->x.pins) { unlink_locked(n); n->next = g_dead; g_dead = n; }
    }
    pthread_mutex_unlock(&g_tex_mu);
    return 1;
}
void mtl_tex_pin(uint64_t serial) {
    pthread_mutex_lock(&g_tex_mu); tex_node *n = find_locked(serial); if (n) n->x.pins++; pthread_mutex_unlock(&g_tex_mu);
}
void mtl_tex_unpin(uint64_t serial) {
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = find_locked(serial);
    if (n && n->x.pins > 0 && !--n->x.pins && !n->x.live) { unlink_locked(n); n->next = g_dead; g_dead = n; }
    pthread_mutex_unlock(&g_tex_mu);
}
void vkr_tex_collect(uint64_t completed) {
    pthread_mutex_lock(&g_tex_mu);
    for (tex_node **p = &g_dead; *p; ) {
        tex_node *n = *p;
        if (n->x.last_fence <= completed) { *p = n->next; destroy_node(n); } else p = &n->next;
    }
    pthread_mutex_unlock(&g_tex_mu);
}
static void mark(const tex_t *t, int cpu) {
    if (!t || !t->serial) return;
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = find_locked(t->serial);
    if (n) { if (cpu) n->x.cpu_dirty = 1; else n->x.gpu_written = 1; }
    pthread_mutex_unlock(&g_tex_mu);
}
void mtl_tex_cpu_written(const tex_t *t) { mark(t, 1); }
void mtl_tex_linear_cpu_written(const tex_t *t) { mark(t, 1); }
void mtl_tex_storage_cpu_written(const tex_t *t) { (void)t; VKR_NOOP("mtl_tex_storage_cpu_written", "storage ownership is mtl_tex_cpu_written's mark: the next use uploads"); }
void mtl_tex_gpu_written(const tex_t *t) { mark(t, 0); }
int mtl_tex_gpu_owned(uint64_t serial) {
    pthread_mutex_lock(&g_tex_mu); tex_node *n = find_locked(serial); int r = n && n->x.gpu_written; pthread_mutex_unlock(&g_tex_mu); return r;
}
int mtl_tex_cpu_rewritten(const tex_t *t) { (void)t; return MTL_REWRITE_UPLOADED; }
int mtl_tex_write_subregion(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img, int bw, int bh, int bpb) {
    (void)t; (void)level; (void)layer0; (void)r; (void)src; (void)row; (void)img; (void)bw; (void)bh; (void)bpb;
    VKR_NOOP("mtl_tex_write_subregion", "WriteTexels writes the guest storage (hle_nvn.c write_region_bl) and marks the texture; the next use uploads it");
    return 0;
}
int mtl_tex_movie_write(const tex_t *t, const void *src, int w, int h, size_t row) { (void)t; (void)src; (void)w; (void)h; (void)row; VKR_NOOP("mtl_tex_movie_write", "movies take WriteTexels' path"); return 0; }
int mtl_tex_movie_active(const tex_t *t) { (void)t; VKR_NOOP("mtl_tex_movie_active", "as mtl_tex_movie_write: no movie textures of their own"); return 0; }
void mtl_tex_movie_drop(const tex_t *t) { (void)t; VKR_NOOP("mtl_tex_movie_drop", "as mtl_tex_movie_write"); }
int mtl_tex_init_gl(tex_t *t, uint32_t name) { (void)t; (void)name; VKR_TODO("mtl_tex_init_gl (NVN textures over the GL layer's textures)"); return 0; }

vkr_tex *vkr_tex_by_serial(uint64_t serial) {
    pthread_mutex_lock(&g_tex_mu); tex_node *n = find_locked(serial); pthread_mutex_unlock(&g_tex_mu); return n ? &n->x : NULL;
}

// ---------- the image ----------
static int make_image(vkr_tex *x) {
    const nvn_texdesc *d = &x->t.d;
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkFormat f = vkr_fmt_tex(d->format, need);
    if (!f) return 0;
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
    VkFormatFeatureFlags ff = fp.optimalTilingFeatures;
    VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) use |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) use |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) use |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((d->flags & NVN_TEXTURE_FLAGS_IMAGE) && (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) use |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageType type = VK_IMAGE_TYPE_2D; uint32_t layers = 1, depth = 1; VkImageCreateFlags cf = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    switch (d->target) {
        case NVN_TEXTURE_TARGET_1D: type = VK_IMAGE_TYPE_1D; break;
        case NVN_TEXTURE_TARGET_1D_ARRAY: type = VK_IMAGE_TYPE_1D; layers = d->height ? d->height : 1; break;
        case NVN_TEXTURE_TARGET_2D: case NVN_TEXTURE_TARGET_RECTANGLE: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE: break;
        case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: layers = d->depth ? d->depth : 1; break;
        case NVN_TEXTURE_TARGET_CUBEMAP: layers = 6; cf |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT; break;
        case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: layers = d->depth ? d->depth : 6; cf |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT; break;
        case NVN_TEXTURE_TARGET_3D: type = VK_IMAGE_TYPE_3D; depth = d->depth ? d->depth : 1; cf |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT; break;
        default: VKR_RED_ONCE("texture target %d (buffer textures) has no image on Vulkan yet", d->target); return 0;
    }
    uint32_t samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, cf, type, f, {d->width ? d->width : 1, type == VK_IMAGE_TYPE_1D ? 1 : (d->height ? d->height : 1), depth},
                            d->levels ? d->levels : 1, layers, (VkSampleCountFlagBits)samples, VK_IMAGE_TILING_OPTIMAL, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = vkCreateImage(g_vk.dev, &ci, NULL, &x->img);
    if (r) { VKR_LOG("[RED] [vk] texture %llu (%ux%ux%u format %#x target %d): vkCreateImage %d", (unsigned long long)x->serial, d->width, d->height, d->depth, d->format, d->target, r); x->img = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g_vk.dev, x->img, &mr);
    uint32_t mt = vkr_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = vkr_mem_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &x->mem)) { vkDestroyImage(g_vk.dev, x->img, NULL); x->img = VK_NULL_HANDLE; VKR_LOG("[RED] [vk] texture %llu: no memory (%llu bytes)", (unsigned long long)x->serial, (unsigned long long)mr.size); return 0; }
    vkBindImageMemory(g_vk.dev, x->img, x->mem, 0);
    x->fmt = f; x->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    x->aspect = vkr_fmt_is_depth(f) ? ((vkr_fmt_has_depth(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (vkr_fmt_has_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    // NVN leaves a new texture's content to its storage: one the CPU never wrote reads what its storage holds, so it is uploaded once (zeros or what the game put there)
    if (!x->gpu_written && x->t.mem) x->cpu_dirty = 1;
    return 1;
}
vkr_tex *vkr_tex_get(const tex_t *t) {
    if (!t || !t->serial || !vkr_init()) return NULL;
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = find_locked(t->serial);
    if (!n) n = add_locked(t);   // a texture the replay was not told of (a copy made before mtl_tex_init): its snapshot serves
    if (!n->x.img && !n->x.upload_red && !make_image(&n->x)) n->x.upload_red = 1;
    pthread_mutex_unlock(&g_tex_mu);
    return n->x.img ? &n->x : NULL;
}

// ---------- upload from guest storage ----------
static void upload(VkCommandBuffer cb, vkr_tex *x) {
    const nvn_texdesc *d = &x->t.d;
    const vkr_format *e = vkr_fmt(d->format);
    x->cpu_dirty = 0;
    if (!x->t.mem) return;
    if (e && e->upload && x->fmt == e->tex) { VKR_LOG("[RED] [vk] texture format %s: %s, not written; texture %llu left undefined", e->name, e->note, (unsigned long long)x->serial); return; }
    VkFormat bct = g_vk.bc_off ? vkr_bc_target(d->format) : VK_FORMAT_UNDEFINED;
    int bcdec = bct && x->fmt == bct;   // BC blocks decoded on the CPU into texels (vkr_bc.c)
    if (!bcdec && x->fmt != (e ? e->tex : 0) && x->fmt != (e ? e->alt : 0)) return;
    if (d->samples > 1) { VKR_RED_ONCE("multisampled textures are not uploaded from storage"); return; }
    if (vkr_fmt_is_depth(x->fmt) && x->fmt != e->tex) { VKR_RED_ONCE("depth format %s on its alternative: stored depth is not converted on upload", e->name); return; }
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb) return;
    int tpb = bct == VK_FORMAT_R8_UNORM || bct == VK_FORMAT_R8_SNORM ? 1 : bct == VK_FORMAT_R8G8_UNORM || bct == VK_FORMAT_R8G8_SNORM ? 2 : 4;   // a decoded texel's bytes
    int linear = (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    uint32_t layers = x->t.L.layers ? x->t.L.layers : 1, levels = d->levels ? d->levels : 1;
    if (linear) levels = 1;
    // the whole texture in one staging block: each level and layer deswizzled into tight block rows
    VkDeviceSize total = 0;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t w = d->width >> l ? d->width >> l : 1, h = d->height >> l ? d->height >> l : 1, z = is3d ? (d->depth >> l ? d->depth >> l : 1) : 1;
        if (d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY) h = 1;
        total += (VkDeviceSize)((w + bw - 1) / bw) * (bcdec ? (size_t)tpb * 16 : (size_t)bpb) * ((h + bh - 1) / bh) * z * (is3d ? 1 : layers);
    }
    VkBuffer sb; VkDeviceSize so; void *map;
    if (!vkr_scratch(total, 16, &sb, &so, &map)) { VKR_RED_ONCE("no staging memory for a texture upload (%llu bytes)", (unsigned long long)total); return; }
    VkBufferImageCopy *rg = calloc((size_t)levels * (is3d ? 1 : layers), sizeof *rg); uint32_t nr = 0;
    VkDeviceSize at = 0;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t w = d->width >> l ? d->width >> l : 1, h = d->height >> l ? d->height >> l : 1, z = is3d ? (d->depth >> l ? d->depth >> l : 1) : 1;
        if (d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY) h = 1;
        size_t pitch = (size_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
        for (uint32_t layer = 0; layer < (is3d ? 1 : layers); layer++) {
            uint8_t *dst = (uint8_t *)map + at, *blocks = NULL;
            int bad = 0;
            if (bcdec) { blocks = malloc(pitch * rows * z); if (!blocks) continue; dst = blocks; }
            if (linear) {   // one level of rows of the texture's stride (tex_linear_row)
                size_t srow = tex_linear_row(&x->t);
                for (size_t y = 0; y < rows; y++) memcpy(dst + y * pitch, x->t.mem + y * srow, pitch);
            } else bad = nvn_deswizzle(d, l, layer, x->t.mem, dst, pitch) != 0;
            if (bad) { free(blocks); VKR_LOG("[RED] [vk] texture %llu (format %#x target %d): level %u layer %u cannot be deswizzled", (unsigned long long)x->serial, d->format, d->target, l, layer); continue; }
            size_t upitch = pitch;
            if (bcdec) {   // each 4x4 block into its texels: rows of whole blocks, 4 * blocks wide
                size_t nbx = pitch / bpb; upitch = nbx * 4 * tpb; uint8_t px[64];
                for (size_t zz = 0; zz < z; zz++) for (size_t by = 0; by < rows; by++) for (size_t bx = 0; bx < nbx; bx++) {
                    vkr_bc_decode(d->format, blocks + zz * pitch * rows + by * pitch + bx * bpb, px);
                    for (int ty = 0; ty < 4; ty++) memcpy((uint8_t *)map + at + zz * upitch * rows * 4 + (by * 4 + ty) * upitch + bx * 4 * tpb, px + ty * 4 * tpb, 4 * (size_t)tpb);
                }
                free(blocks);
            }
            VkImageAspectFlags asp = x->aspect & VK_IMAGE_ASPECT_STENCIL_BIT && !(x->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT : x->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            if (x->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) VKR_RED_ONCE("a depth-stencil texture's stored bytes are uploaded to the depth aspect only (packed depth-stencil storage is not split)");
            rg[nr++] = (VkBufferImageCopy){so + at, (uint32_t)((pitch / bpb) * bw), (uint32_t)(rows * bh), {asp, l, is3d ? 0 : layer, 1}, {0, 0, 0}, {w, h, z}};
            at += (bcdec ? upitch * 4 : pitch) * rows * z;
        }
    }
    if (nr) {
        vkr_image_barrier(cb, x->img, x->aspect, x->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        x->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        vkCmdCopyBufferToImage(cb, sb, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nr, rg);
        x->uploaded = 1;
    }
    free(rg);
}
void vkr_tex_use(VkCommandBuffer cb, vkr_tex *x, VkImageLayout layout) {
    if (x->cpu_dirty) upload(cb, x);
    if (x->layout != layout) { vkr_image_barrier(cb, x->img, x->aspect, x->layout, layout); x->layout = layout; }
    vkr_sub_hold_tex(x);
}

// ---------- buffer textures (NVN_TEXTURE_TARGET_BUFFER): texel buffer views over their storage, by serial ----------
typedef struct bview { uint64_t serial; int storage; uint64_t addr, size; int fmt; VkBufferView v; struct bview *next; } bview;
static bview *g_bviews;
VkBufferView vkr_tex_buffer_view(const tex_t *t, int storage) {
    if (!t || t->d.target != NVN_TEXTURE_TARGET_BUFFER || !t->mem) return VK_NULL_HANDLE;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    uint64_t addr = (uint64_t)(uintptr_t)t->mem, size = (uint64_t)t->d.width * (uint64_t)(bpb > 0 ? bpb : 0);
    pthread_mutex_lock(&g_tex_mu);
    for (bview *b = g_bviews; b; b = b->next)
        if (b->serial == t->serial && b->storage == storage && b->addr == addr && b->size == size && b->fmt == t->d.format) { pthread_mutex_unlock(&g_tex_mu); return b->v; }
    pthread_mutex_unlock(&g_tex_mu);
    const vkr_format *e = vkr_fmt(t->d.format);
    VkFormatProperties fp = {0}; if (e && e->tex) vkGetPhysicalDeviceFormatProperties(g_vk.phys, e->tex, &fp);
    VkFormatFeatureFlags need = storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    if (!e || !e->tex || e->upload || !(fp.bufferFeatures & need) || !size) { VKR_RED_ONCE("buffer texture of format %#x (%s): the device has no %s texel buffer of it", t->d.format, e ? e->name : "?", storage ? "storage" : "uniform"); return VK_NULL_HANDLE; }
    void *buf; uint64_t off;
    if (!mtl_addr(addr, size, &buf, &off)) { VKR_RED_ONCE("a buffer texture at %#llx is in no memory pool", (unsigned long long)addr); return VK_NULL_HANDLE; }
    VkDeviceSize al = g_vk.props.limits.minTexelBufferOffsetAlignment ? g_vk.props.limits.minTexelBufferOffsetAlignment : 1;
    if (off % al) { VKR_RED_ONCE("a buffer texture at %#llx is not aligned to the device's %llu bytes (its element offset is not given to the shader): not bound", (unsigned long long)addr, (unsigned long long)al); return VK_NULL_HANDLE; }
    uint64_t maxb = (uint64_t)g_vk.props.limits.maxTexelBufferElements * (uint64_t)bpb;
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, (VkBuffer)buf, e->tex, off, size < maxb ? size : maxb};
    VkBufferView v;
    if (vkCreateBufferView(g_vk.dev, &ci, NULL, &v)) { VKR_RED_ONCE("vkCreateBufferView failed (format %s)", e->name); return VK_NULL_HANDLE; }
    bview *b = calloc(1, sizeof *b); *b = (bview){t->serial, storage, addr, size, t->d.format, v, NULL};
    pthread_mutex_lock(&g_tex_mu); b->next = g_bviews; g_bviews = b; pthread_mutex_unlock(&g_tex_mu);
    return v;   // kept for the process, as the pool's buffer is (a buffer texture's storage moves rarely)
}

// ---------- views ----------
static VkComponentSwizzle nvn_swz(unsigned s, const VkComponentMapping *base) {
    switch (s) {
        case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
        case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
        case NVN_TEXTURE_SWIZZLE_R: return base->r == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_R : base->r;
        case NVN_TEXTURE_SWIZZLE_G: return base->g == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_G : base->g;
        case NVN_TEXTURE_SWIZZLE_B: return base->b == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_B : base->b;
        default: return base->a == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_A : base->a;
    }
}
// attach: 1 a render-target view (one level, identity mapping); 2 a storage image view (one level, identity mapping, the view type the shader declares, an sRGB format as its
// UNORM twin, which storage needs); 0 a view for sampling
VkImageView vkr_tex_view2(vkr_tex *x, const view_t *v, int attach) { return vkr_tex_view3(x, v, attach, -1); }
VkImageView vkr_tex_view3(vkr_tex *x, const view_t *v, int attach, int want) {
    pthread_mutex_lock(&g_tex_mu);
    tex_node *n = (tex_node *)((char *)x - offsetof(tex_node, x));
    view_t key; memset(&key, 0, sizeof key); if (v) key = *v;
    for (view_node *w = n->views; w; w = w->next)
        if (w->attach == attach && w->vtype == want && w->has == (v != NULL) && !memcmp(&w->v, &key, sizeof key)) { pthread_mutex_unlock(&g_tex_mu); return w->iv; }
    const nvn_texdesc *d = &x->t.d;
    int target = v && v->set_target ? v->target : d->target;
    uint32_t base_level = v && v->set_levels ? v->base_level : 0, nlevels = v && v->set_levels && v->nlevels ? v->nlevels : (d->levels ? d->levels : 1) - base_level;
    uint32_t total_layers = d->target == NVN_TEXTURE_TARGET_3D ? 1 : (x->t.L.layers ? x->t.L.layers : 1);
    if (d->target == NVN_TEXTURE_TARGET_CUBEMAP) total_layers = 6;
    uint32_t base_layer = v && v->set_layers ? v->min_layer : 0, nlayers = v && v->set_layers && v->nlayers ? v->nlayers : total_layers - base_layer;
    if (v && v->set_format && v->format != d->format) VKR_RED_ONCE("a texture view with another format (%#x on %#x) uses the texture's format", v->format, d->format);
    int storage = attach == 2;
    if (storage) attach = 0;
    if (attach || storage) nlevels = 1;
    VkImageViewType vt;
    switch (target) {
        case NVN_TEXTURE_TARGET_1D: vt = VK_IMAGE_VIEW_TYPE_1D; break;
        case NVN_TEXTURE_TARGET_1D_ARRAY: vt = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case NVN_TEXTURE_TARGET_CUBEMAP: vt = attach ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE; break;
        case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: vt = attach ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; break;
        case NVN_TEXTURE_TARGET_3D: vt = attach ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_3D; break;
        default: vt = nlayers > 1 && attach ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; nlayers = attach ? nlayers : 1; break;
    }
    if (attach && target == NVN_TEXTURE_TARGET_3D) { VKR_RED_ONCE("rendering into a 3D texture's slices is not written"); }
    if (!attach && want >= 0 && (int)vt != want) {   // the shader's declaration decides: the image's layers as an array, one layer as a plain 2D view, a cube's faces as an array
        int img3d = d->target == NVN_TEXTURE_TARGET_3D, cube_ok = (total_layers % 6) == 0 && (d->target == NVN_TEXTURE_TARGET_CUBEMAP || d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY);
        int ok = 1;
        switch (want) {
            case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_1D: ok = !img3d; nlayers = 1; break;
            case VK_IMAGE_VIEW_TYPE_2D_ARRAY: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = !img3d; break;
            case VK_IMAGE_VIEW_TYPE_CUBE: ok = cube_ok; nlayers = 6; break;
            case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: ok = cube_ok && nlayers % 6 == 0; break;
            default: ok = img3d; break;
        }
        if ((want == VK_IMAGE_VIEW_TYPE_1D || want == VK_IMAGE_VIEW_TYPE_1D_ARRAY) != (d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY)) ok = 0;
        if (!ok) { VKR_LOG("[RED] [vk] texture %llu (target %d) cannot be viewed as the shader's image type %d", (unsigned long long)x->serial, d->target, want); pthread_mutex_unlock(&g_tex_mu); return VK_NULL_HANDLE; }
        vt = (VkImageViewType)want;
    }
    VkComponentMapping m = {0};
    if (!attach && !storage) {
        VkComponentMapping base = vkr_fmt_mapping(d->format, x->fmt);
        m = base;
        if (x->t.set_swz) { m.r = nvn_swz(x->t.swz & 7, &base); m.g = nvn_swz(x->t.swz >> 3 & 7, &base); m.b = nvn_swz(x->t.swz >> 6 & 7, &base); m.a = nvn_swz(x->t.swz >> 9 & 7, &base); }
        if (v && v->set_swizzle) { VkComponentMapping b2 = m; m.r = nvn_swz(v->swz[0], &b2); m.g = nvn_swz(v->swz[1], &b2); m.b = nvn_swz(v->swz[2], &b2); m.a = nvn_swz(v->swz[3], &b2); }
    }
    VkImageAspectFlags asp = x->aspect;
    if (!attach && asp == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) asp = (x->t.stencil || (v && v->set_dsmode && v->dsmode == 1)) ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    VkFormat vf = x->fmt;
    if (storage) vf = vf == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : vf == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : vf == VK_FORMAT_A8B8G8R8_SRGB_PACK32 ? VK_FORMAT_A8B8G8R8_UNORM_PACK32 : vf;
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, x->img, vt, vf, m, {asp, base_level, nlevels, base_layer, nlayers}};
    VkImageView iv = VK_NULL_HANDLE;
    VkResult r = vkCreateImageView(g_vk.dev, &ci, NULL, &iv);
    if (r) VKR_LOG("[RED] [vk] texture %llu: vkCreateImageView %d (target %d levels %u+%u layers %u+%u)", (unsigned long long)x->serial, r, target, base_level, nlevels, base_layer, nlayers);
    else { view_node *w = calloc(1, sizeof *w); w->v = key; w->has = v != NULL; w->attach = storage ? 2 : attach; w->vtype = want; w->iv = iv; w->next = n->views; n->views = w; }
    pthread_mutex_unlock(&g_tex_mu);
    return iv;
}
VkImageView vkr_tex_view(vkr_tex *x, const view_t *v) { return vkr_tex_view2(x, v, 0); }

// ---------- the registered descriptor slots ----------
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static vkr_reg_tex *g_rtex; static int g_nrtex;
typedef struct { int live; samp_par p; VkSampler s; } reg_samp;
static reg_samp *g_rsamp; static int g_nrsamp;
static int grow(void **a, int *n, int want, size_t sz) {
    if (want < *n) return 1;
    int m = *n ? *n : 1024; while (m <= want) m *= 2;
    void *b = realloc(*a, (size_t)m * sz); if (!b) return 0;
    memset((char *)b + (size_t)*n * sz, 0, (size_t)(m - *n) * sz); *a = b; *n = m; return 1;
}
void mtl_set_tex_pool_n(int n) { pthread_mutex_lock(&g_reg_mu); if (n > 0) grow((void **)&g_rtex, &g_nrtex, n - 1, sizeof *g_rtex); pthread_mutex_unlock(&g_reg_mu); }
void mtl_set_samp_pool_n(int n) { pthread_mutex_lock(&g_reg_mu); if (n > 0) grow((void **)&g_rsamp, &g_nrsamp, n - 1, sizeof *g_rsamp); pthread_mutex_unlock(&g_reg_mu); }
void mtl_reg_tex(int id, const tex_t *t, const view_t *v) {
    if (id < 0) return;
    pthread_mutex_lock(&g_reg_mu);
    if (grow((void **)&g_rtex, &g_nrtex, id, sizeof *g_rtex)) {
        vkr_reg_tex *r = &g_rtex[id];
        if (!t) r->live = 0;
        else { r->live = 1; r->copy = *t; r->t = t; r->has_view = v != NULL; if (v) r->view = *v; }
    }
    pthread_mutex_unlock(&g_reg_mu);
}
void mtl_reg_image(int id, const tex_t *t, const view_t *v) { mtl_reg_tex(id, t, v); }   // images share the texture pool's slots; a storage bind takes its own view (vkr_tex_view3, 2)
void mtl_reg_tex_gone(int id) { (void)id; VKR_NOOP("mtl_reg_tex_gone", "capture replay only (nvn_replay.m)"); }
int vkr_reg_tex_get(int slot, vkr_reg_tex *out) {
    pthread_mutex_lock(&g_reg_mu);
    int ok = slot >= 0 && slot < g_nrtex && g_rtex[slot].live;
    if (ok) *out = g_rtex[slot];   // a copy: the table may grow (realloc) on another thread
    pthread_mutex_unlock(&g_reg_mu);
    return ok;
}
// DM_CTL "texlist <target>" (hle_hid.c): the textures registered in the texture pool with that NVN target, in nvn_mtl.m's line format
void dm_gfx_texlist(int target) {
    pthread_mutex_lock(&g_reg_mu);
    for (int i = 0; i < g_nrtex; i++) {
        const tex_t *t = &g_rtex[i].copy;
        if (!g_rtex[i].live || t->d.target != target) continue;
        VKR_LOG("[texlist] tid=%d ser=%llu target %d %ux%ux%u format %#x levels %u flags %#x storage %p size %#llx block height/depth log2 %u/%u", i, (unsigned long long)t->serial,
                t->d.target, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.levels, t->d.flags, (void *)t->mem, (unsigned long long)t->L.size, t->L.tileH, t->L.tileD);
    }
    pthread_mutex_unlock(&g_reg_mu);
}
void mtl_reg_samp(int id, const samp_par *p) {
    if (id < 0) return;
    pthread_mutex_lock(&g_reg_mu);
    if (grow((void **)&g_rsamp, &g_nrsamp, id, sizeof *g_rsamp)) {
        reg_samp *r = &g_rsamp[id];
        if (!p) r->live = 0;
        else { if (!r->live || memcmp(&r->p, p, sizeof *p)) r->s = VK_NULL_HANDLE; r->live = 1; r->p = *p; }
    }
    pthread_mutex_unlock(&g_reg_mu);
}

// samplers by content: a slot keeps the handle of its parameters; equal parameters share one VkSampler
typedef struct samp_cache { samp_par p; VkSampler s; struct samp_cache *next; } samp_cache;
static samp_cache *g_samps;
static uint32_t g_cbc_used;   // samplers made with a custom border color (maxCustomBorderColorSamplers)
static VkSamplerAddressMode wrap(int w) {
    switch (w) {
        case NVN_WRAP_MODE_REPEAT: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case NVN_WRAP_MODE_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case NVN_WRAP_MODE_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case NVN_WRAP_MODE_CLAMP: VKR_RED_ONCE("wrap mode CLAMP (GL's half-border clamp) is taken as CLAMP_TO_EDGE"); return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            if (!g_vk.mirror_clamp) { VKR_RED_ONCE("wrap mode %d without samplerMirrorClampToEdge: taken as MIRRORED_REPEAT", w); return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; }
            return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        default: VKR_RED_ONCE("wrap mode %d (MIRROR_CLAMP_TO_BORDER) is taken as MIRROR_CLAMP_TO_EDGE", w); return g_vk.mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    }
}
static VkSampler sampler_of(const samp_par *p) {
    for (samp_cache *c = g_samps; c; c = c->next) if (!memcmp(&c->p, p, sizeof *p)) return c->s;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = p->magf == NVN_MAG_FILTER_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    int mf = p->minf;
    ci.minFilter = (mf == NVN_MIN_FILTER_LINEAR || mf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || mf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = (mf == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || mf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap(p->ws); ci.addressModeV = wrap(p->wt); ci.addressModeW = wrap(p->wr);
    ci.mipLodBias = p->lod_bias;
    float lim = g_vk.props.limits.maxSamplerLodBias; if (ci.mipLodBias > lim) ci.mipLodBias = lim; if (ci.mipLodBias < -lim) ci.mipLodBias = -lim;
    if (p->aniso > 1.f && g_vk.aniso) { ci.anisotropyEnable = 1; ci.maxAnisotropy = p->aniso < g_vk.props.limits.maxSamplerAnisotropy ? p->aniso : g_vk.props.limits.maxSamplerAnisotropy; }
    ci.compareEnable = p->cmp_mode != 0; ci.compareOp = (VkCompareOp)(p->cmp_func >= 1 && p->cmp_func <= 8 ? p->cmp_func - 1 : VK_COMPARE_OP_LESS);
    ci.minLod = p->lod_min; ci.maxLod = p->lod_max;
    if (mf == NVN_MIN_FILTER_NEAREST || mf == NVN_MIN_FILTER_LINEAR) { ci.minLod = 0; ci.maxLod = 0.25f; }   // no mip filtering: the base level only (the Vulkan spec's GL equivalent)
    VkSamplerReductionModeCreateInfo red = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, NULL, (VkSamplerReductionMode)p->reduction};   // NVN's MIN / MAX are Vulkan's values
    if (p->reduction == NVN_SAMPLER_REDUCTION_MIN || p->reduction == NVN_SAMPLER_REDUCTION_MAX) {
        if (g_vk.minmax) { red.pNext = ci.pNext; ci.pNext = &red; }
        else VKR_RED_ONCE("sampler reduction mode %d (min / max filtering) without samplerFilterMinmax: averaged", p->reduction);
    } else if (p->reduction) VKR_RED_ONCE("sampler reduction mode %d is not one of NVN's three: averaged", p->reduction);
    // border: the standard colors cover transparent black, opaque black and opaque white; another needs VK_EXT_custom_border_color without a format (the sampler does not
    // know the texture's), as many custom samplers as the device allows
    const float *b = p->border;
    ci.borderColor = b[3] == 0.f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : (b[0] >= 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
    VkSamplerCustomBorderColorCreateInfoEXT cb = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    int custom = 0;
    if (ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || ci.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
        int std = (b[0] == b[1] && b[1] == b[2] && (b[0] == 0.f || b[0] == 1.f) && (b[3] == 0.f || b[3] == 1.f) && !(b[3] == 0.f && b[0] != 0.f));
        if (!std && g_vk.cbc && g_vk.cbc_nofmt && g_cbc_used < g_vk.cbc_max) {
            memcpy(cb.customBorderColor.float32, b, 16); cb.format = VK_FORMAT_UNDEFINED; cb.pNext = ci.pNext; ci.pNext = &cb;
            ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT; custom = 1;
        } else if (!std) VKR_RED_ONCE("sampler border color (%g, %g, %g, %g) is taken as the nearest of Vulkan's three (%s)", b[0], b[1], b[2], b[3],
                                   !g_vk.cbc || !g_vk.cbc_nofmt ? "no VK_EXT_custom_border_color without a format" : "the device's custom border color samplers are used up");
    }
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(g_vk.dev, &ci, NULL, &s)) { VKR_RED_ONCE("vkCreateSampler failed"); return VK_NULL_HANDLE; }
    g_cbc_used += (uint32_t)custom;
    samp_cache *c = calloc(1, sizeof *c); c->p = *p; c->s = s; c->next = g_samps; g_samps = c;
    return s;
}
VkSampler vkr_sampler_at(int slot) {
    pthread_mutex_lock(&g_reg_mu);
    VkSampler s = VK_NULL_HANDLE;
    if (slot >= 0 && slot < g_nrsamp && g_rsamp[slot].live) { if (!g_rsamp[slot].s) g_rsamp[slot].s = sampler_of(&g_rsamp[slot].p); s = g_rsamp[slot].s; }
    pthread_mutex_unlock(&g_reg_mu);
    return s;
}
int vkr_sampler_linear(int slot) {
    pthread_mutex_lock(&g_reg_mu);
    int lin = slot >= 0 && slot < g_nrsamp && g_rsamp[slot].live && g_rsamp[slot].p.magf == NVN_MAG_FILTER_LINEAR;
    pthread_mutex_unlock(&g_reg_mu);
    return lin;
}
VkSampler vkr_default_sampler(void) {
    samp_par p = {0}; p.minf = NVN_MIN_FILTER_NEAREST; p.magf = NVN_MAG_FILTER_NEAREST; p.ws = p.wt = p.wr = NVN_WRAP_MODE_CLAMP_TO_EDGE; p.lod_max = 1000.f; p.aniso = 1.f;
    pthread_mutex_lock(&g_reg_mu); VkSampler s = sampler_of(&p); pthread_mutex_unlock(&g_reg_mu); return s;
}

// ---------- CPU reads ----------
uint64_t vkr_readback_image(vkr_tex *x, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img);
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    vkr_tex *x = t && t->serial ? vkr_tex_by_serial(t->serial) : NULL;
    if (x && x->img && x->gpu_written && !x->cpu_dirty) { vkr_readback_image(x, level, layer0, r, dst, row, img); return; }
    // the storage holds the content: deswizzled on the CPU
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || !t->mem) return;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t lw = t->d.width >> level ? t->d.width >> level : 1, lh = t->d.height >> level ? t->d.height >> level : 1, lz = is3d ? (t->d.depth >> level ? t->d.depth >> level : 1) : 1;
    size_t lp = (size_t)((lw + bw - 1) / bw) * bpb, lr = (lh + bh - 1) / bh;
    size_t wb = (size_t)((r->width + bw - 1) / bw) * bpb, hb = (size_t)((r->height + bh - 1) / bh);
    if (!row) row = wb;
    if (!img) img = row * hb;
    int nz = r->depth ? r->depth : 1;
    uint8_t *lin = malloc(lp * lr * lz);
    if (!lin) return;
    int linear = (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0;
    for (int z = 0; z < nz; z++) {
        unsigned layer = is3d ? 0 : layer0 + (unsigned)(r->zoffset + z);
        if (!is3d || z == 0) {
            if (linear) { size_t srow = tex_linear_row(t); for (size_t y = 0; y < lr; y++) memcpy(lin + y * lp, t->mem + y * srow, lp); }
            else if (nvn_deswizzle(&t->d, level, layer, t->mem, lin, lp)) { VKR_RED_ONCE("ReadTexels: format %#x target %d cannot be deswizzled", t->d.format, t->d.target); break; }
        }
        const uint8_t *src = lin + (is3d ? (size_t)(r->zoffset + z) * lp * lr : 0) + (size_t)(r->yoffset / bh) * lp + (size_t)(r->xoffset / bw) * bpb;
        for (size_t y = 0; y < hb; y++) memcpy(dst + (size_t)z * img + y * row, src + y * lp, wb);
    }
    free(lin);
}
int vkr_test_bc_decoded(void) { return vkr_init() && g_vk.bc_off; }   // tests: BC textures are decoded on the CPU (vkr_bc.c)
