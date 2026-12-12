// The Vulkan replay (dm/gfx/vkr) driven through the real NVN API of the record layer (hle_nvn.c, #included as t_nvn.c does), on whatever Vulkan driver the machine has (Mesa's
// lavapipe on a Linux machine with no phone). Expected values are worked out by hand from the scene, not by calling the code under test.
//   1. a frame: clear, a textured triangle (texture written with WriteTexels, sampled with a nearest sampler through the texture and sampler pools), CopyTextureToBuffer,
//      FenceSync + SyncWait, then the bytes compared; then the frame presented and the offscreen screen compared (rows flipped: lower-left origin)
//   2. depth: an indexed quad nearer than a later full-screen quad, depth test LESS, for D24S8 and D32F: the near quad's z is -0.5, which a missing NVN depth mode would clip
//   3. completion order: with the GPU held at a gate (vkr_test_gate), a submitted copy, event and fence are all still pending (the sync not ready, the event value and the
//      copy's destination unchanged); once the gate opens all of them complete
// Run once per pool backing (Makefile.linux check: DM_VK_POOL=import, then copy); the test checks the backing its pools got.
//   4. presentation: a swapchain on a headless surface (VK_EXT_headless_surface) as the front end's window: the picture's place (letterbox, shape, crop, flip) read back from
//      the swapchain image, a resize, the surface lost (presents offscreen again)
//   5. the pipeline cache written to DM_PSO_ARCHIVE; with --cache-read, the file of an earlier run (the import run) was read at the start
//   6. a separate texture with a separate sampler, and a storage buffer a pixel shader reads and writes
//   7. indirect-count multi-draws (small: a record per draw, joined; large: one record), occlusion counters (samples passed across reports and resets), the render
//      condition from landed reports and from reports still in flight
//   8. compute: a dispatch writing a storage image and a storage buffer, then an indirect dispatch over the image's left half
//   9. a geometry shader (native) that draws each triangle twice, the second mirrored
// And the host's other calls into the replay, which the Linux and Android hosts link from dm/gfx/vkr (Makefile.linux GFX=vk): the present progress hle_vi.c reads, DM_CTL "shot"
// (offscreen, then from a swapchain image that only the shot asks to read back), the picture's shape reported to the front end (front_picture_shape), the prebuild tool's answer
// Usage: t_vk_nvn <fixture dir (vk_fixtures.py)> <output dir> [--cache-read]
#include "game_profile.h"
#include "../../nvn/hle_nvn.c"
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>

// the replay's test hooks (dm/gfx/vkr/vkr.h; not included here: this translation unit is the record layer's)
void vkr_shader_set_dir(const char *dir);
void vkr_test_gate(uint64_t value);
void vkr_test_depth_clip_control(int on);
void vkr_test_gate_open(uint64_t value);
int vkr_screen(uint8_t **rgba, uint32_t *w, uint32_t *h, uint64_t *frame, uint64_t *count);
const char *vkr_pool_backing_of(uint64_t addr);
const char *vkr_pool_mode(void);
int vkr_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row);
int vkr_test_surface_headless(int width, int height);
void vkr_test_present_readback(int on);
void vkr_test_pipe_cache(uint64_t *loaded, uint64_t *saved, uint64_t *unsaved);
void vkr_test_swapchain(uint32_t *w, uint32_t *h, uint64_t *presents, uint64_t *made, uint64_t *dropped);
// what the host calls outside the replay interface headers (vkr.h)
void mtl_present_progress(uint64_t *queued, uint64_t *done);
int mtl_pso_prebuild_tool(void);
void dm_gfx_shot_at(long k, const char *path);
void dm_gfx_texlist(int target);
extern int g_shape_w, g_shape_h;   // t_host_stubs.c: the last shape the present reported to the front end
// The header of an image file DM_CTL "shot" wrote, once it is there (the present's completion writes it): PNG width and height from IHDR, PPM from its text header. 0 = none
static int shot_size(const char *path, int *w, int *h) {
    unsigned char b[32] = {0}; size_t n = 0;
    for (int t = 0; t < 500 && n < 24; t++) { FILE *f = fopen(path, "rb"); if (f) { n = fread(b, 1, sizeof b - 1, f); fclose(f); } if (n < 24) usleep(10000); }
    if (n >= 24 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) { *w = b[16] << 24 | b[17] << 16 | b[18] << 8 | b[19]; *h = b[20] << 24 | b[21] << 16 | b[22] << 8 | b[23]; return 1; }
    if (n >= 8 && b[0] == 'P' && b[1] == '6') return sscanf((const char *)b + 2, "%d %d", w, h) == 2;
    return 0;
}
#include "../../vkr/vkr_front.h"

static int g_fail, g_n;
#define EXPECT(name, want, got) do { long long w_ = (long long)(want), g_ = (long long)(got); g_n++;                 \
    printf("%-58s expected %-12lld got %-12lld %s\n", name, w_, g_, w_ == g_ ? "ok" : "FAIL"); if (w_ != g_) g_fail++; } while (0)
#define EXPECT_RGBA(name, want, got) do { uint32_t w_ = (want), g_ = (got); g_n++;                                     \
    printf("%-58s expected %08x     got %08x     %s\n", name, w_, g_, w_ == g_ ? "ok" : "FAIL"); if (w_ != g_) g_fail++; } while (0)

#define P(name) ((NVNT_##name)proc(#name))
static PFNNVNDEVICEGETPROCADDRESSPROC gpa; static NVNdevice dev;
static void *proc(const char *n) { void *p = (void *)gpa(&dev, n); if (!p) { printf("address lookup failed %s\n", n); exit(1); } return p; }

enum { W = 64, H = 64, POOL = 8 << 20, NTEX = 512, NSAMP = 512 };
static uint8_t *pool_mem; static NVNmemoryPool pool; static NVNbufferAddress pool_gpu;
static size_t tex_at = 0x400000;   // textures from here, bump-allocated
// pool layout (offsets)
enum { O_TRI = 0x0, O_QUAD = 0x1000, O_IDX = 0x2000, O_UBO = 0x3000, O_EVENT = 0x4000, O_SSBO = 0x6000, O_READ = 0x8000, O_CODE = 0x10000, O_TPOOL = 0x20000, O_SPOOL = 0x30000,
       O_CMD = 0x100000, O_MDI = 0x140000, O_CNT = 0x150000, O_REP = 0x151000, O_SRC = 0x200000, O_DST = 0x201000 };
static NVNbufferAddress ga(size_t off) { return pool_gpu + off; }
static uint8_t g_ctl_mem[3][64 * 1024];

static void tex_make(NVNtexture *t, int fmt, int w, int h, int flags) {
    NVNtextureBuilder b; P(nvnTextureBuilderSetDevice)(&b, &dev); P(nvnTextureBuilderSetDefaults)(&b);
    P(nvnTextureBuilderSetTarget)(&b, NVN_TEXTURE_TARGET_2D); P(nvnTextureBuilderSetFormat)(&b, (NVNformat)fmt); P(nvnTextureBuilderSetSize2D)(&b, w, h);
    P(nvnTextureBuilderSetFlags)(&b, flags);
    size_t al = P(nvnTextureBuilderGetStorageAlignment)(&b), sz = P(nvnTextureBuilderGetStorageSize)(&b);
    tex_at = (tex_at + al - 1) & ~(al - 1);
    P(nvnTextureBuilderSetStorage)(&b, &pool, (ptrdiff_t)tex_at); tex_at += sz;
    if (tex_at > POOL) { printf("texture storage past the pool\n"); exit(1); }
    if (!P(nvnTextureInitialize)(t, &b)) { printf("TextureInitialize failed (format %#x)\n", fmt); exit(1); }
}
static void cmd_init(NVNcommandBuffer *c, int k) {
    P(nvnCommandBufferInitialize)(c, &dev);
    P(nvnCommandBufferAddCommandMemory)(c, &pool, O_CMD + k * 0x10000, 0x10000);
    P(nvnCommandBufferAddControlMemory)(c, g_ctl_mem[k], sizeof g_ctl_mem[k]);
}

// A program of n shaders (vertex and fragment; vertex, geometry and fragment; compute alone). Its control sections are made here (NVN's 0x880-byte form: +0x704 the code
// length) and its code is bytes in the pool, so the record layer keys it as a game's (hle_nvn.c prog_key); the fixture modules are then copied into the shader library under
// those keys (the replay takes each one's stage from its reflection)
static uint8_t g_ctl[16][0x880];
static void program_make_n(NVNprogram *p, int n, const int *ctl, const char *const *fx, const char *fxdir, const char *libdir) {
    NVNshaderData sd[6];
    for (int i = 0; i < n; i++) {
        uint8_t *c = g_ctl[ctl[i]]; uint32_t ncode = 0x100;
        memset(c, 0, sizeof g_ctl[0]); memcpy(c + 0x704, &ncode, 4); c[0x10] = (uint8_t)(0xa0 + ctl[i]);
        uint8_t *code = pool_mem + O_CODE + ctl[i] * 0x100;
        for (int k = 0; k < 0x100; k++) code[k] = (uint8_t)(k * 7 + ctl[i] * 31 + 1);
        sd[i] = (NVNshaderData){ga(O_CODE + ctl[i] * 0x100), c};
    }
    P(nvnProgramInitialize)(p, &dev);
    if (!P(nvnProgramSetShaders)(p, n, sd)) { printf("ProgramSetShaders failed\n"); exit(1); }
    for (int i = 0; i < n; i++) {
        uint8_t key[8];
        if (!prog_key((const prog_t *)p, (unsigned)i, key)) { printf("no shader key for stage %d\n", i); exit(1); }
        char hex[17]; for (int k = 0; k < 8; k++) snprintf(hex + 2 * k, 3, "%02x", key[k]);
        for (int e = 0; e < 2; e++) {
            char src[1200], dst[1200]; const char *ext = e ? "json" : "spv";
            snprintf(src, sizeof src, "%s/%s_v.%s", fxdir, fx[i], ext); snprintf(dst, sizeof dst, "%s/%s_v.%s", libdir, hex, ext);
            FILE *in = fopen(src, "rb"), *out = fopen(dst, "wb");
            if (!in || !out) { printf("cannot copy %s to %s\n", src, dst); exit(1); }
            char buf[65536]; size_t nr; while ((nr = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, nr, out);
            fclose(in); fclose(out);
        }
    }
}
static void program_make(NVNprogram *p, int vs_ctl, int ps_ctl, const char *vs_fx, const char *ps_fx, const char *fxdir, const char *libdir) {
    const int ctl[2] = {vs_ctl, ps_ctl}; const char *const fx[2] = {vs_fx, ps_fx};
    program_make_n(p, 2, ctl, fx, fxdir, libdir);
}

static void submit_wait(NVNqueue *q, NVNcommandHandle h, const char *what) {
    P(nvnQueueSubmitCommands)(q, 1, &h);
    NVNsync s; P(nvnSyncInitialize)(&s, &dev); P(nvnQueueFenceSync)(q, &s, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
    int r = P(nvnSyncWait)(&s, 10000000000ull);
    char name[128]; snprintf(name, sizeof name, "%s: SyncWait satisfied", what);
    EXPECT(name, 1, r == NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED || r == NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED);
    P(nvnSyncFinalize)(&s);
}
static uint32_t pxw(const uint8_t *img, int w, int x, int y) { const uint8_t *p = img + ((size_t)y * w + x) * 4; return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t px(const uint8_t *img, int x, int y) { return pxw(img, W, x, y); }
// how many pixels of each half of the readback (pool_mem + O_READ) have the color
#define HALVES_CS(what, lw, rw) do { const uint8_t *im_ = pool_mem + O_READ; int l_ = 0, r_ = 0;                                       \
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { uint32_t v = px(im_, x, y); if (x < 32) l_ += v == (lw); else r_ += v == (rw); } \
    char n_[128]; snprintf(n_, sizeof n_, "%s: left half %08x", what, (uint32_t)(lw)); EXPECT(n_, 32 * 64, l_);                              \
    snprintf(n_, sizeof n_, "%s: right half %08x", what, (uint32_t)(rw)); EXPECT(n_, 32 * 64, r_); } while (0)
// Acquire the window's next texture, present it, and return the screen it made (the swapchain image with vkr_test_present_readback, else the offscreen copy); NULL = none came
static uint8_t *present_grab(NVNqueue *q, NVNwindow *win, uint32_t *w, uint32_t *h) {
    NVNsync acq; P(nvnSyncInitialize)(&acq, &dev); int i = -1;
    P(nvnWindowAcquireTexture)(win, &acq, &i);
    P(nvnSyncWait)(&acq, 10000000000ull);
    P(nvnSyncFinalize)(&acq);
    uint64_t c0 = 0, c1 = 0; vkr_screen(NULL, NULL, NULL, NULL, &c0);
    P(nvnQueuePresentTexture)(q, win, i);
    P(nvnQueueFinish)(q);
    for (int t = 0; t < 500 && !(vkr_screen(NULL, NULL, NULL, NULL, &c1) && c1 > c0); t++) usleep(10000);
    uint8_t *s = NULL;
    if (!(vkr_screen(&s, w, h, NULL, &c1) && c1 > c0)) { free(s); printf("no screen came from the present\n"); *w = *h = 0; return NULL; }
    return s;
}

// vertex states: stream 0, attribute 0 = position (RGB32F at 0), attribute 1 = RG32F texture coordinate or RGBA32F color at 12
static void bind_vertex_layout(NVNcommandBuffer *c, int fmt1, int stride) {
    NVNvertexAttribState a[2]; NVNvertexStreamState s;
    for (int i = 0; i < 2; i++) { P(nvnVertexAttribStateSetDefaults)(&a[i]); P(nvnVertexAttribStateSetStreamIndex)(&a[i], 0); }
    P(nvnVertexAttribStateSetFormat)(&a[0], NVN_FORMAT_RGB32F, 0); P(nvnVertexAttribStateSetFormat)(&a[1], (NVNformat)fmt1, 12);
    P(nvnVertexStreamStateSetDefaults)(&s); P(nvnVertexStreamStateSetStride)(&s, stride);
    P(nvnCommandBufferBindVertexAttribState)(c, 2, a); P(nvnCommandBufferBindVertexStreamState)(c, 1, &s);
}
static void bind_fixed_state(NVNcommandBuffer *c, int depth_test) {
    NVNblendState bs; NVNcolorState cs; NVNchannelMaskState cm; NVNdepthStencilState ds; NVNpolygonState ps; NVNmultisampleState ms;
    P(nvnBlendStateSetDefaults)(&bs); P(nvnColorStateSetDefaults)(&cs); P(nvnChannelMaskStateSetDefaults)(&cm); P(nvnPolygonStateSetDefaults)(&ps);
    P(nvnMultisampleStateSetDefaults)(&ms);
    P(nvnDepthStencilStateSetDefaults)(&ds);
    P(nvnDepthStencilStateSetDepthTestEnable)(&ds, depth_test); P(nvnDepthStencilStateSetDepthWriteEnable)(&ds, depth_test);
    P(nvnDepthStencilStateSetDepthFunc)(&ds, NVN_DEPTH_FUNC_LESS);
    P(nvnCommandBufferBindBlendState)(c, &bs); P(nvnCommandBufferBindColorState)(c, &cs); P(nvnCommandBufferBindChannelMaskState)(c, &cm);
    P(nvnCommandBufferBindDepthStencilState)(c, &ds); P(nvnCommandBufferBindPolygonState)(c, &ps); P(nvnCommandBufferBindMultisampleState)(c, &ms);
    P(nvnCommandBufferSetViewport)(c, 0, 0, W, H); P(nvnCommandBufferSetScissor)(c, 0, 0, W, H); P(nvnCommandBufferSetDepthRange)(c, 0.f, 1.f);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) { fprintf(stderr, "usage: %s <fixture dir> <output dir>\n", argv[0]); return 2; }
    const char *fxdir = argv[1], *outdir = argv[2];
    int cache_read = argc > 3 && !strcmp(argv[3], "--cache-read");
    mkdir(outdir, 0755);
    char libdir[1024]; snprintf(libdir, sizeof libdir, "%s/shaders", outdir); mkdir(libdir, 0755);
    vkr_shader_set_dir(libdir);
    const char *mode = getenv("DM_VK_POOL");
    printf("pool backing asked for: %s\n", mode && *mode ? mode : "auto");

    PFNNVNBOOTSTRAPLOADERPROC boot = (PFNNVNBOOTSTRAPLOADERPROC)h_nvnBootstrapLoader;
    gpa = (PFNNVNDEVICEGETPROCADDRESSPROC)boot("nvnDeviceGetProcAddress");
    NVNdeviceBuilder db; P(nvnDeviceBuilderSetDefaults)(&db); EXPECT("DeviceInitialize", 1, P(nvnDeviceInitialize)(&dev, &db));

    pool_mem = aligned_alloc(65536, POOL); memset(pool_mem, 0, POOL);
    NVNmemoryPoolBuilder pb; P(nvnMemoryPoolBuilderSetDevice)(&pb, &dev); P(nvnMemoryPoolBuilderSetDefaults)(&pb);
    P(nvnMemoryPoolBuilderSetStorage)(&pb, pool_mem, POOL);
    EXPECT("MemoryPoolInitialize", 1, P(nvnMemoryPoolInitialize)(&pool, &pb));
    pool_gpu = P(nvnMemoryPoolGetBufferAddress)(&pool);
    const char *got = vkr_pool_backing_of(pool_gpu);
    printf("pool backing: %s\n", got ? got : "(none)");
    if (mode && (!strcmp(mode, "import") || !strcmp(mode, "copy"))) EXPECT("the pool has the backing DM_VK_POOL asks for", 1, got && !strcmp(got, mode));
    else EXPECT("the pool has a backing", 1, got != NULL);

    NVNqueueBuilder qb; NVNqueue q; static uint8_t qmem[1 << 19];
    P(nvnQueueBuilderSetDevice)(&qb, &dev); P(nvnQueueBuilderSetDefaults)(&qb);
    P(nvnQueueBuilderSetQueueMemory)(&qb, qmem, P(nvnQueueBuilderGetQueueMemorySize)(&qb));
    EXPECT("QueueInitialize", 1, P(nvnQueueInitialize)(&q, &qb));

    NVNtexturePool tp; NVNsamplerPool sp;
    EXPECT("TexturePoolInitialize", 1, P(nvnTexturePoolInitialize)(&tp, &pool, O_TPOOL, NTEX));
    EXPECT("SamplerPoolInitialize", 1, P(nvnSamplerPoolInitialize)(&sp, &pool, O_SPOOL, NSAMP));

    // ---------- resources ----------
    // a 2x2 RGBA8 texture: (0,0) red, (1,0) green, (0,1) blue, (1,1) white; rows from y = 0
    NVNtexture tex; tex_make(&tex, NVN_FORMAT_RGBA8, 2, 2, 0);
    static const uint8_t texels[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    NVNcopyRegion all2 = {0, 0, 0, 2, 2, 1};
    P(nvnTextureWriteTexels)(&tex, NULL, &all2, texels);
    NVNsamplerBuilder sb; NVNsampler samp;
    P(nvnSamplerBuilderSetDevice)(&sb, &dev); P(nvnSamplerBuilderSetDefaults)(&sb);
    P(nvnSamplerBuilderSetMinMagFilter)(&sb, NVN_MIN_FILTER_NEAREST, NVN_MAG_FILTER_NEAREST);
    P(nvnSamplerBuilderSetWrapMode)(&sb, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE);
    EXPECT("SamplerInitialize", 1, P(nvnSamplerInitialize)(&samp, &sb));
    P(nvnTexturePoolRegisterTexture)(&tp, 300, &tex, NULL);
    P(nvnSamplerPoolRegisterSampler)(&sp, 301, &samp);
    NVNtextureHandle th = P(nvnDeviceGetTextureHandle)(&dev, 300, 301);

    // two window textures (the frame renders into the one acquired), and depth targets of both formats
    NVNtexture win_tex[2], *win_ptr[2] = {&win_tex[0], &win_tex[1]};
    for (int i = 0; i < 2; i++) tex_make(&win_tex[i], NVN_FORMAT_RGBA8, W, H, NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    NVNtexture rt; tex_make(&rt, NVN_FORMAT_RGBA8, W, H, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    NVNtexture zt[2]; static const int zfmt[2] = {NVN_FORMAT_DEPTH24_STENCIL8, NVN_FORMAT_DEPTH32F};
    for (int i = 0; i < 2; i++) tex_make(&zt[i], zfmt[i], W, H, NVN_TEXTURE_FLAGS_COMPRESSIBLE);

    // geometry. The triangle covers the lower-left half: (-1,-1), (1,-1), (-1,1), texture coordinates = (position + 1) / 2
    static const float tri[3][5] = {{-1, -1, 0, 0, 0}, {1, -1, 0, 1, 0}, {-1, 1, 0, 0, 1}};
    memcpy(pool_mem + O_TRI, tri, sizeof tri);
    // two quads of position + RGBA32F color: A the left half at z -0.5, yellow; B the whole target at z 0.5, magenta
    static const float quad[8][7] = {
        {-1, -1, -0.5f, 1, 1, 0, 1}, {0, -1, -0.5f, 1, 1, 0, 1}, {0, 1, -0.5f, 1, 1, 0, 1}, {-1, 1, -0.5f, 1, 1, 0, 1},
        {-1, -1, 0.5f, 1, 0, 1, 1}, {1, -1, 0.5f, 1, 0, 1, 1}, {1, 1, 0.5f, 1, 0, 1, 1}, {-1, 1, 0.5f, 1, 0, 1, 1}};
    memcpy(pool_mem + O_QUAD, quad, sizeof quad);
    static const uint16_t idx[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    memcpy(pool_mem + O_IDX, idx, sizeof idx);
    static const float ubo[4] = {1, 1, 0, 0};   // c[3][0]: scale (1, 1), offset (0, 0)
    memcpy(pool_mem + O_UBO, ubo, sizeof ubo);

    NVNprogram prog_tex, prog_col;
    program_make(&prog_tex, 0, 1, "vs", "ps_tex", fxdir, libdir);
    program_make(&prog_col, 0, 2, "vs", "ps_color", fxdir, libdir);

    // ---------- 1. a textured frame into the acquired window texture, presented ----------
    NVNwindowBuilder wb; NVNwindow win;
    P(nvnWindowBuilderSetDevice)(&wb, &dev); P(nvnWindowBuilderSetDefaults)(&wb); P(nvnWindowBuilderSetTextures)(&wb, 2, win_ptr);
    EXPECT("WindowInitialize", 1, P(nvnWindowInitialize)(&win, &wb));
    NVNsync acq; P(nvnSyncInitialize)(&acq, &dev); int wi = -1;
    EXPECT("WindowAcquireTexture", NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS, P(nvnWindowAcquireTexture)(&win, &acq, &wi));
    P(nvnSyncWait)(&acq, 10000000000ull);
    NVNtexture *target = &win_tex[wi < 0 ? 0 : wi];

    NVNcommandBuffer cb; cmd_init(&cb, 0);
    P(nvnCommandBufferBeginRecording)(&cb);
    P(nvnCommandBufferSetTexturePool)(&cb, &tp); P(nvnCommandBufferSetSamplerPool)(&cb, &sp);
    const NVNtexture *colors[1] = {target};
    P(nvnCommandBufferSetRenderTargets)(&cb, 1, colors, NULL, NULL, NULL);
    bind_fixed_state(&cb, 0);
    static const float clear[4] = {0.f, 0.f, 0.25f, 1.f};
    P(nvnCommandBufferClearColor)(&cb, 0, clear, NVN_CLEAR_COLOR_MASK_RGBA);
    P(nvnCommandBufferBindProgram)(&cb, &prog_tex, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    bind_vertex_layout(&cb, NVN_FORMAT_RG32F, 20);
    P(nvnCommandBufferBindVertexBuffer)(&cb, 0, ga(O_TRI), sizeof tri);
    P(nvnCommandBufferBindUniformBuffer)(&cb, NVN_SHADER_STAGE_VERTEX, 0, ga(O_UBO), 256);
    P(nvnCommandBufferBindTexture)(&cb, NVN_SHADER_STAGE_FRAGMENT, 0, th);
    P(nvnCommandBufferDrawArrays)(&cb, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    NVNcopyRegion full = {0, 0, 0, W, H, 1};
    memset(pool_mem + O_READ, 0xcd, W * H * 4);
    P(nvnCommandBufferCopyTextureToBuffer)(&cb, target, NULL, &full, ga(O_READ), 0);
    NVNcommandHandle h1 = P(nvnCommandBufferEndRecording)(&cb);
    submit_wait(&q, h1, "textured frame");
    const uint8_t *img = pool_mem + O_READ;
    // pixel (x, y) is row y of the copy, y = 0 at NDC y = -1 (lower-left origin): inside the triangle when x + y < 63
    EXPECT_RGBA("pixel (8, 8): texel (0, 0) red", 0xff0000ff, px(img, 8, 8));
    EXPECT_RGBA("pixel (40, 8): texel (1, 0) green", 0x00ff00ff, px(img, 40, 8));
    EXPECT_RGBA("pixel (8, 40): texel (0, 1) blue", 0x0000ffff, px(img, 8, 40));
    EXPECT_RGBA("pixel (56, 56): outside, the clear color", 0x000040ff, px(img, 56, 56));
    EXPECT_RGBA("pixel (63, 63): outside, the clear color", 0x000040ff, px(img, 63, 63));
    int inside = 0, outside = 0, bad = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t v = px(img, x, y);
        if (x + y <= 62) inside += v != 0x000040ff; else if (x + y >= 64) outside += v == 0x000040ff;   // x + y = 63: centres on the edge
        if (v != 0x000040ff && v != 0xff0000ff && v != 0x00ff00ff && v != 0x0000ffff && v != 0xffffffff) bad++;
    }
    // pixel centres (x + 0.5, y + 0.5); the hypotenuse is x + y + 1 = 64: 63 * 64 / 2 pixels inside, as many outside, 64 on it
    EXPECT("pixels inside the triangle that are drawn", 63 * 64 / 2, inside);
    EXPECT("pixels outside that keep the clear color", 63 * 64 / 2, outside);
    EXPECT("pixels that are neither the clear color nor a texel", 0, bad);
    char path[1200]; snprintf(path, sizeof path, "%s/frame_readback.png", outdir);
    vkr_write_png(path, img, W, H, W * 4);

    uint64_t count0 = 0; vkr_screen(NULL, NULL, NULL, NULL, &count0);
    char shot1[1200]; snprintf(shot1, sizeof shot1, "%s/ctl_shot.png", outdir); remove(shot1);
    dm_gfx_shot_at(1, shot1);   // DM_CTL "shot": the next present
    P(nvnQueuePresentTexture)(&q, &win, wi);
    P(nvnQueueFinish)(&q);
    uint8_t *scr = NULL; uint32_t sw = 0, sh = 0; uint64_t count1 = 0;
    for (int t = 0; t < 500 && !(vkr_screen(NULL, NULL, NULL, NULL, &count1) && count1 > count0); t++) usleep(10000);
    EXPECT("the present reached the offscreen screen", 1, vkr_screen(&scr, &sw, &sh, NULL, &count1) && count1 > count0);
    {
        int pw = 0, ph = 0;
        EXPECT("DM_CTL shot: a PNG written at the next present", 1, shot_size(shot1, &pw, &ph));
        EXPECT("DM_CTL shot: its width (the texture's)", W, pw); EXPECT("DM_CTL shot: its height", H, ph);
        mtl_finish();
        uint64_t pq = 0, pd = 0; mtl_present_progress(&pq, &pd);
        EXPECT("present progress: a present made", 1, pq > 0);
        EXPECT("present progress: every present handed on after a finish", (long long)pq, pd);
        EXPECT("picture shape to the front end: the default 1920 wide", 1920, g_shape_w);
        EXPECT("picture shape to the front end: 1080 high", 1080, g_shape_h);
        dm_gfx_texlist(NVN_TEXTURE_TARGET_2D);   // DM_CTL "texlist": lines in the log only
        EXPECT("prebuild tool: not asked, a game run", 0, mtl_pso_prebuild_tool());
        setenv("DM_PSO_PREBUILD", "tool", 1);
        EXPECT("prebuild tool: asked, refused with a failure (no Vulkan prebuild)", 2, mtl_pso_prebuild_tool());
        unsetenv("DM_PSO_PREBUILD");
    }
    if (scr) {
        EXPECT("screen width", W, sw); EXPECT("screen height", H, sh);
        // the screen is top row first: screen row r shows y = 63 - r of a lower-left target
        EXPECT_RGBA("screen (8, 55) = pixel (8, 8): red", 0xff0000ff, px(scr, 8, 55));
        EXPECT_RGBA("screen (8, 23) = pixel (8, 40): blue", 0x0000ffff, px(scr, 8, 23));
        EXPECT_RGBA("screen (56, 7) = pixel (56, 56): the clear color", 0x000040ff, px(scr, 56, 7));
        snprintf(path, sizeof path, "%s/frame_screen.png", outdir);
        vkr_write_png(path, scr, sw, sh, sw * 4);
        free(scr);
    }

    // ---------- 2. depth test, D24S8 and D32F, indexed draws ----------
    // each depth format by both routes to NVN's GL depth: depth clip control (negativeOneToOne) where the device has it, and the shaders' DMSH_VK_SPEC_DEPTH_GL constant
    for (int run = 0; run < 4; run++) {
        int z = run & 1, dcc = run < 2;
        vkr_test_depth_clip_control(dcc);
        NVNcommandBuffer c2; cmd_init(&c2, 1);
        P(nvnCommandBufferBeginRecording)(&c2);
        const NVNtexture *col[1] = {&rt};
        P(nvnCommandBufferSetRenderTargets)(&c2, 1, col, NULL, &zt[z], NULL);
        bind_fixed_state(&c2, 1);
        static const float black[4] = {0, 0, 0, 1};
        P(nvnCommandBufferClearColor)(&c2, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        P(nvnCommandBufferClearDepthStencil)(&c2, 1.f, 1, 0, 0xff);
        P(nvnCommandBufferBindProgram)(&c2, &prog_col, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_vertex_layout(&c2, NVN_FORMAT_RGBA32F, 28);
        P(nvnCommandBufferBindVertexBuffer)(&c2, 0, ga(O_QUAD), sizeof quad);
        P(nvnCommandBufferBindUniformBuffer)(&c2, NVN_SHADER_STAGE_VERTEX, 0, ga(O_UBO), 256);
        P(nvnCommandBufferDrawElements)(&c2, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX));        // A: near, left half
        P(nvnCommandBufferDrawElements)(&c2, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX + 12));   // B: far, everywhere
        memset(pool_mem + O_READ, 0xcd, W * H * 4);
        P(nvnCommandBufferCopyTextureToBuffer)(&c2, &rt, NULL, &full, ga(O_READ), 0);
        NVNcommandHandle h2 = P(nvnCommandBufferEndRecording)(&c2);
        char what[96]; snprintf(what, sizeof what, "depth %s %s", z ? "D32F" : "D24S8", dcc ? "(clip control)" : "(spec constant)");
        submit_wait(&q, h2, what);
        char name[128];
        snprintf(name, sizeof name, "%s: (10, 30) the near quad (yellow)", what); EXPECT_RGBA(name, 0xffff00ff, px(img, 10, 30));
        snprintf(name, sizeof name, "%s: (50, 30) only the far quad (magenta)", what); EXPECT_RGBA(name, 0xff00ffff, px(img, 50, 30));
        int left = 0, right = 0;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { uint32_t v = px(img, x, y); if (x < 32) left += v == 0xffff00ff; else right += v == 0xff00ffff; }
        snprintf(name, sizeof name, "%s: left half all near", what); EXPECT(name, 32 * 64, left);
        snprintf(name, sizeof name, "%s: right half all far", what); EXPECT(name, 32 * 64, right);
        if (run == 0) { snprintf(path, sizeof path, "%s/depth.png", outdir); vkr_write_png(path, img, W, H, W * 4); }
        P(nvnCommandBufferFinalize)(&c2);
    }
    vkr_test_depth_clip_control(1);

    // ---------- 3. completion order ----------
    {
        NVNeventBuilder eb; NVNevent ev; P(nvnEventBuilderSetDefaults)(&eb); P(nvnEventBuilderSetStorage)(&eb, &pool, O_EVENT);
        P(nvnEventInitialize)(&ev, &eb);
        for (int i = 0; i < 256; i++) pool_mem[O_SRC + i] = (uint8_t)(i ^ 0x5a);
        memset(pool_mem + O_DST, 0, 256);
        NVNcommandBuffer c3; cmd_init(&c3, 2);
        P(nvnCommandBufferBeginRecording)(&c3);
        P(nvnCommandBufferCopyBufferToBuffer)(&c3, ga(O_SRC), ga(O_DST), 256, 0);
        P(nvnCommandBufferSignalEvent)(&c3, &ev, NVN_EVENT_SIGNAL_MODE_WRITE, NVN_EVENT_SIGNAL_LOCATION_BOTTOM, 0, 42);
        NVNcommandHandle h3 = P(nvnCommandBufferEndRecording)(&c3);
        vkr_test_gate(1);   // the submissions committed from now on wait for the gate's value 1
        P(nvnQueueSubmitCommands)(&q, 1, &h3);
        NVNsync s; P(nvnSyncInitialize)(&s, &dev); P(nvnQueueFenceSync)(&q, &s, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
        EXPECT("gate closed: SyncWait(0) times out", NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED, P(nvnSyncWait)(&s, 0));
        EXPECT("gate closed: SyncWait(200 ms) times out", NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED, P(nvnSyncWait)(&s, 200000000ull));
        EXPECT("gate closed: the event is not written", 0, P(nvnEventGetValue)(&ev));
        uint8_t want[256]; for (int i = 0; i < 256; i++) want[i] = (uint8_t)(i ^ 0x5a);
        EXPECT("gate closed: the copy's destination is unchanged", 0, pool_mem[O_DST + 1] | pool_mem[O_DST + 255]);
        vkr_test_gate_open(1);
        vkr_test_gate(0);
        int r = P(nvnSyncWait)(&s, 10000000000ull);
        EXPECT("gate open: SyncWait satisfied", NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED, r);
        EXPECT("gate open: the event is written when the sync is ready", 42, P(nvnEventGetValue)(&ev));
        EXPECT("gate open: the copy reached guest memory when the sync is ready", 0, memcmp(pool_mem + O_DST, want, 256));
        P(nvnSyncFinalize)(&s);
    }

    // ---------- 4. presentation through a swapchain (a headless surface stands for the front end's window) ----------
    {
        // both window textures hold the frame of part 1 (the acquire may return either)
        NVNcommandBuffer c4; cmd_init(&c4, 2);
        P(nvnCommandBufferBeginRecording)(&c4);
        P(nvnCommandBufferCopyTextureToTexture)(&c4, &win_tex[wi < 0 ? 0 : wi], NULL, &full, &win_tex[wi < 0 ? 1 : 1 - wi], NULL, &full, 0);
        submit_wait(&q, P(nvnCommandBufferEndRecording)(&c4), "window texture copy");
#ifndef __ANDROID__
        EXPECT("vkr_front_surface_android: no Android window on Linux", 0, vkr_front_surface_android((void *)&q, 100, 100));
#endif
        EXPECT("no window before a surface", 0, mtl_has_window());
        int have = vkr_test_surface_headless(96, 80);
#ifdef __ANDROID__
        if (!have) printf("presentation: skipped, the device has no VK_EXT_headless_surface (the swapchain is tested on Linux; on a phone the app's window tests it)\n");
#else
        EXPECT("a headless surface (VK_EXT_headless_surface)", 1, have);
#endif
        if (have) {
            EXPECT("a window once the surface is set", 1, mtl_has_window());
            vkr_test_present_readback(1);
            uint32_t sw4, sh4; uint64_t np, made, dropped;
            // A: the default picture shape, 16:9 (1920x1080): 96x54 at y = 13 on the 96x80 image, black above and below; rows flipped (lower-left origin)
            uint8_t *s4 = present_grab(&q, &win, &sw4, &sh4);
            vkr_test_swapchain(&sw4, &sh4, &np, &made, &dropped);
            EXPECT("swapchain width", 96, sw4); EXPECT("swapchain height", 80, sh4); EXPECT("swapchains made", 1, made); EXPECT("presents", 1, np);
            if (s4) {
                EXPECT_RGBA("16:9: (8, 5) above the picture is black", 0x000000ff, pxw(s4, 96, 8, 5));
                EXPECT_RGBA("16:9: (8, 75) below the picture is black", 0x000000ff, pxw(s4, 96, 8, 75));
                EXPECT_RGBA("16:9: (8, 60) = texel (0, 0) red", 0xff0000ff, pxw(s4, 96, 8, 60));
                EXPECT_RGBA("16:9: (88, 20) = the clear color", 0x000040ff, pxw(s4, 96, 88, 20));
                snprintf(path, sizeof path, "%s/swap_16x9.png", outdir); vkr_write_png(path, s4, 96, 80, 96 * 4);
                free(s4);
            }
            // B: a square layer (mtl_present_layer): 80x80 at x = 8
            mtl_present_layer(64, 64);
            s4 = present_grab(&q, &win, &sw4, &sh4);
            EXPECT("square: the shape reported to the front end, width", 64, g_shape_w); EXPECT("square: the shape reported, height", 64, g_shape_h);
            if (s4) {
                EXPECT_RGBA("square: (4, 40) left of the picture is black", 0x000000ff, pxw(s4, 96, 4, 40));
                EXPECT_RGBA("square: (20, 70) = texel (0, 0) red", 0xff0000ff, pxw(s4, 96, 20, 70));
                EXPECT_RGBA("square: (20, 20) = texel (0, 1) blue", 0x0000ffff, pxw(s4, 96, 20, 20));
                EXPECT_RGBA("square: (60, 20) = the clear color", 0x000040ff, pxw(s4, 96, 60, 20));
                free(s4);
            }
            // C: a crop (32, 0) 32x32 of the texture fills the square picture: the lower-right quarter of the frame
            P(nvnWindowSetCrop)(&win, 32, 0, 32, 32);
            s4 = present_grab(&q, &win, &sw4, &sh4);
            if (s4) {
                EXPECT_RGBA("crop: (18, 70) = texel (1, 0) green", 0x00ff00ff, pxw(s4, 96, 18, 70));
                EXPECT_RGBA("crop: (80, 5) = the clear color", 0x000040ff, pxw(s4, 96, 80, 5));
                snprintf(path, sizeof path, "%s/swap_crop.png", outdir); vkr_write_png(path, s4, 96, 80, 96 * 4);
                free(s4);
            }
            P(nvnWindowSetCrop)(&win, 0, 0, 0, 0);
            // D: the window resized: the next present makes a swapchain of the new size (48x48 at y = 26)
            vkr_front_resize(48, 100);
            s4 = present_grab(&q, &win, &sw4, &sh4);
            vkr_test_swapchain(&sw4, &sh4, &np, &made, &dropped);
            EXPECT("resized: swapchain width", 48, sw4); EXPECT("resized: swapchain height", 100, sh4); EXPECT("resized: swapchains made", 2, made);
            if (s4) {
                EXPECT_RGBA("resized: (24, 10) above the picture is black", 0x000000ff, pxw(s4, 48, 24, 10));
                EXPECT_RGBA("resized: (6, 66) = texel (0, 0) red", 0xff0000ff, pxw(s4, 48, 6, 66));
                free(s4);
            }
            EXPECT("frames dropped", 0, dropped);
            // DM_CTL shot with a surface and no test readback: the shot alone has the swapchain image read back (the picture as the window shows it)
            vkr_test_present_readback(0);
            char shot2[1200]; snprintf(shot2, sizeof shot2, "%s/ctl_shot_swap.ppm", outdir); remove(shot2);
            dm_gfx_shot_at(1, shot2);
            s4 = present_grab(&q, &win, &sw4, &sh4);
            free(s4);
            { int pw = 0, ph = 0;
              EXPECT("DM_CTL shot from the swapchain: a PPM written", 1, shot_size(shot2, &pw, &ph));
              EXPECT("DM_CTL shot from the swapchain: the image's width", 48, pw); EXPECT("DM_CTL shot from the swapchain: its height", 100, ph); }
            vkr_test_present_readback(1);
            // E: the surface lost: no swapchain, presents go offscreen again
            vkr_front_surface_lost();
            EXPECT("surface lost: no window", 0, mtl_has_window());
            vkr_test_swapchain(&sw4, &sh4, &np, &made, &dropped);
            EXPECT("surface lost: no swapchain", 0, sw4);
            mtl_present_layer(0, 0);
            s4 = present_grab(&q, &win, &sw4, &sh4);
            EXPECT("surface lost: the offscreen screen is the texture's size", W, sw4);
            EXPECT("the default shape reported again, width", 1920, g_shape_w); EXPECT("the default shape reported again, height", 1080, g_shape_h);
            if (s4) { EXPECT_RGBA("surface lost: offscreen (8, 55) = red", 0xff0000ff, px(s4, 8, 55)); free(s4); }
            vkr_test_present_readback(0);
        }
    }

    // ---------- 6. a separate texture with a separate sampler, and a storage buffer read and written by a pixel shader ----------
    {
        NVNprogram prog_sep; program_make(&prog_sep, 0, 3, "vs", "ps_sep", fxdir, libdir);
        NVNsamplerBuilder lb; NVNsampler lin;
        P(nvnSamplerBuilderSetDevice)(&lb, &dev); P(nvnSamplerBuilderSetDefaults)(&lb);
        P(nvnSamplerBuilderSetMinMagFilter)(&lb, NVN_MIN_FILTER_LINEAR, NVN_MAG_FILTER_LINEAR);
        P(nvnSamplerBuilderSetWrapMode)(&lb, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE, NVN_WRAP_MODE_CLAMP_TO_EDGE);
        P(nvnSamplerInitialize)(&lin, &lb);
        P(nvnSamplerPoolRegisterSampler)(&sp, 302, &lin);
        static const float sb0[8] = {0, 0, 0.25f, 0, -1, -1, -1, -1};   // data[0] added to every texel; data[1] overwritten by the shader
        memcpy(pool_mem + O_SSBO, sb0, sizeof sb0);
        NVNcommandBuffer c6; cmd_init(&c6, 1);
        P(nvnCommandBufferBeginRecording)(&c6);
        P(nvnCommandBufferSetTexturePool)(&c6, &tp); P(nvnCommandBufferSetSamplerPool)(&c6, &sp);
        const NVNtexture *col[1] = {&rt};
        P(nvnCommandBufferSetRenderTargets)(&c6, 1, col, NULL, NULL, NULL);
        bind_fixed_state(&c6, 0);
        static const float black[4] = {0, 0, 0, 1};
        P(nvnCommandBufferClearColor)(&c6, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        P(nvnCommandBufferBindProgram)(&c6, &prog_sep, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_vertex_layout(&c6, NVN_FORMAT_RG32F, 20);
        P(nvnCommandBufferBindVertexBuffer)(&c6, 0, ga(O_TRI), sizeof tri);
        P(nvnCommandBufferBindUniformBuffer)(&c6, NVN_SHADER_STAGE_VERTEX, 0, ga(O_UBO), 256);
        P(nvnCommandBufferBindSeparateTexture)(&c6, NVN_SHADER_STAGE_FRAGMENT, 0, P(nvnDeviceGetSeparateTextureHandle)(&dev, 300));
        P(nvnCommandBufferBindSeparateSampler)(&c6, NVN_SHADER_STAGE_FRAGMENT, 1, P(nvnDeviceGetSeparateSamplerHandle)(&dev, 302));
        P(nvnCommandBufferBindStorageBuffer)(&c6, NVN_SHADER_STAGE_FRAGMENT, 2, ga(O_SSBO), 256);
        P(nvnCommandBufferDrawArrays)(&c6, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        memset(pool_mem + O_READ, 0xcd, W * H * 4);
        P(nvnCommandBufferCopyTextureToBuffer)(&c6, &rt, NULL, &full, ga(O_READ), 0);
        submit_wait(&q, P(nvnCommandBufferEndRecording)(&c6), "separate texture and sampler, storage buffer");
        // (8, 8): texel (0, 0) red plus data[0]'s blue 0.25; (31, 8): the linear separate sampler blends red and green (the default sampler is nearest)
        EXPECT_RGBA("separate: (8, 8) = red + the storage buffer's blue", 0xff0040ff, px(img, 8, 8));
        uint32_t v = px(img, 31, 8); int rr = v >> 24, gg = v >> 16 & 0xff;
        printf("separate: (31, 8) = %08x\n", v);
        EXPECT("separate: (31, 8) blends red and green (the linear separate sampler)", 1, rr > 110 && rr < 150 && gg > 105 && gg < 145 && rr + gg >= 250 && rr + gg <= 258);
        EXPECT_RGBA("separate: (56, 56) outside: the clear color", 0x000000ff, px(img, 56, 56));
        float wrote[4]; memcpy(wrote, pool_mem + O_SSBO + 16, 16);
        EXPECT("storage buffer: the shader's write reached guest memory (z = 0)", 1, wrote[2] == 0.f);
        EXPECT("storage buffer: the shader's write reached guest memory (w = 1)", 1, wrote[3] == 1.f);
        EXPECT("storage buffer: data[1].x is a texture coordinate in [0, 1]", 1, wrote[0] >= 0.f && wrote[0] <= 1.f);
        P(nvnCommandBufferFinalize)(&c6);
    }

    // ---------- 7. indirect-count multi-draws, occlusion counters, the render condition ----------
    // quad A (indices 0-5, vertices 0-3) is the left half, yellow; quad B (indices 6-11, vertices 4-7) the whole target, magenta. No depth test: the later draw wins
    {
        static const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
        uint8_t *mdi = pool_mem + O_MDI; uint32_t *cnt = (uint32_t *)(pool_mem + O_CNT);
        // a scene of one submission: clear to black, then what rec records; returns the readback
        #define SCENE(k, what, rec) do { NVNcommandBuffer c7; cmd_init(&c7, k); P(nvnCommandBufferBeginRecording)(&c7);                                    \
            const NVNtexture *col[1] = {&rt}; P(nvnCommandBufferSetRenderTargets)(&c7, 1, col, NULL, NULL, NULL); bind_fixed_state(&c7, 0);        \
            P(nvnCommandBufferClearColor)(&c7, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);                                                                 \
            P(nvnCommandBufferBindProgram)(&c7, &prog_col, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);                              \
            bind_vertex_layout(&c7, NVN_FORMAT_RGBA32F, 28); P(nvnCommandBufferBindVertexBuffer)(&c7, 0, ga(O_QUAD), sizeof quad);                    \
            P(nvnCommandBufferBindUniformBuffer)(&c7, NVN_SHADER_STAGE_VERTEX, 0, ga(O_UBO), 256);                                                     \
            rec                                                                                                                                         \
            memset(pool_mem + O_READ, 0xcd, W * H * 4); P(nvnCommandBufferCopyTextureToBuffer)(&c7, &rt, NULL, &full, ga(O_READ), 0);                \
            submit_wait(&q, P(nvnCommandBufferEndRecording)(&c7), what); P(nvnCommandBufferFinalize)(&c7); } while (0)
        // the halves: how many pixels of each have the color
        #define HALVES(what, lw, rw) do { int l_ = 0, r_ = 0; for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { uint32_t v = px(img, x, y);      \
                if (x < 32) l_ += v == (lw); else r_ += v == (rw); }                                                                                    \
            char n_[128]; snprintf(n_, sizeof n_, "%s: left half %08x", what, (uint32_t)(lw)); EXPECT(n_, 32 * 64, l_);                                \
            snprintf(n_, sizeof n_, "%s: right half %08x", what, (uint32_t)(rw)); EXPECT(n_, 32 * 64, r_); } while (0)

        // indexed, stride 32 (not the records' 20 bytes): records B, A, B; up to 3 draws, the count 2 then 1
        static const uint32_t el[3][5] = {{6, 1, 6, 0, 0}, {6, 1, 0, 0, 0}, {6, 1, 6, 0, 0}};
        memset(mdi, 0xee, 0x100);
        for (int i = 0; i < 3; i++) memcpy(mdi + 32 * i, el[i], 20);
        *cnt = 2;
        SCENE(1, "multi-draw elements, count 2 of 3", P(nvnCommandBufferMultiDrawElementsIndirectCount)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT,
            ga(O_IDX), ga(O_MDI), ga(O_CNT), 3, 32););
        HALVES("multi-draw elements, count 2 of 3", 0xffff00ff, 0xff00ffff);
        *cnt = 1;
        SCENE(1, "multi-draw elements, count 1 of 3", P(nvnCommandBufferMultiDrawElementsIndirectCount)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT,
            ga(O_IDX), ga(O_MDI), ga(O_CNT), 3, 32););
        HALVES("multi-draw elements, count 1 of 3", 0xff00ffff, 0xff00ffff);
        // arrays, more than hle_nvn.c's MDI_INLINE draws (one OP_MULTI_DRAW record): fans of 4 vertices, records B, A, then B to the end; the count 2
        enum { NBIG = 1100 };
        static const uint32_t ar[2][4] = {{4, 1, 4, 0}, {4, 1, 0, 0}};
        for (int i = 0; i < NBIG; i++) memcpy(mdi + 16 * i, ar[i == 1], 16);
        *cnt = 2;
        SCENE(1, "multi-draw arrays (1100 at most), count 2", P(nvnCommandBufferMultiDrawArraysIndirectCount)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLE_FAN, ga(O_MDI), ga(O_CNT), NBIG, 16););
        HALVES("multi-draw arrays (1100 at most), count 2", 0xffff00ff, 0xff00ffff);

        // occlusion: reset, A (32 x 64 samples), report, B (64 x 64), report (cumulative), reset, report; a timestamp report's counter field is 0
        uint64_t *rep = (uint64_t *)(pool_mem + O_REP);
        memset(rep, 0xab, 0x100);
        SCENE(1, "occlusion counters",
            P(nvnCommandBufferResetCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED);
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX));
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED, ga(O_REP));
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX + 12));
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED, ga(O_REP + 16));
            P(nvnCommandBufferResetCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED);
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED, ga(O_REP + 32));
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_TIMESTAMP, ga(O_REP + 48)););
        EXPECT("samples passed: after quad A", 32 * 64, rep[0]);
        EXPECT("samples passed: after quad B (the count goes on)", 32 * 64 + 64 * 64, rep[2]);
        EXPECT("samples passed: after a reset", 0, rep[4]);
        EXPECT("a timestamp report: counter field 0", 0, rep[6]);
        EXPECT("reports carry a timestamp", 1, rep[1] != 0xababababababababull && rep[1] != 0 && rep[3] >= rep[1]);

        // the render condition from the landed reports (rep[0] = 2048, rep[2] = 6144): EQUAL is false (B not drawn), NOT_EQUAL true (A drawn), a disabled block drops a clear
        SCENE(1, "render condition from landed reports",
            P(nvnCommandBufferSetRenderEnableConditional)(&c7, NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_EQUAL, ga(O_REP));
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX + 12));
            P(nvnCommandBufferSetRenderEnableConditional)(&c7, NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_NOT_EQUAL, ga(O_REP));
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX));
            P(nvnCommandBufferSetRenderEnable)(&c7, 0);
            P(nvnCommandBufferClearColor)(&c7, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
            P(nvnCommandBufferSetRenderEnable)(&c7, 1););
        HALVES("render condition from landed reports", 0xffff00ff, 0x000000ff);
        // reports still in flight in the same submission: a timestamp's counter is known (0: equal to rep[11] = 0, so B is drawn, though memory still holds 7);
        // a samples-passed result is unknown, so A is drawn (memory holds 1 and 2, which would compare not equal)
        rep[8] = 1; rep[10] = 2; rep[12] = 7; rep[14] = 0;
        SCENE(1, "render condition on reports in flight",
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_TIMESTAMP, ga(O_REP + 96));
            P(nvnCommandBufferSetRenderEnableConditional)(&c7, NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_EQUAL, ga(O_REP + 96));
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX + 12));
            P(nvnCommandBufferReportCounter)(&c7, NVN_COUNTER_TYPE_SAMPLES_PASSED, ga(O_REP + 64));
            P(nvnCommandBufferSetRenderEnableConditional)(&c7, NVN_CONDITIONAL_RENDER_MODE_RENDER_IF_EQUAL, ga(O_REP + 64));
            P(nvnCommandBufferDrawElements)(&c7, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX));
            P(nvnCommandBufferSetRenderEnable)(&c7, 1););
        HALVES("render condition on reports in flight", 0xffff00ff, 0xff00ffff);
        #undef SCENE
        #undef HALVES
    }

    // ---------- 8. compute: a dispatch writing an image and a storage buffer, then an indirect dispatch over part of the image ----------
    {
        NVNprogram prog_cs; { const int ctl[1] = {4}; const char *const fx[1] = {"cs_img"}; program_make_n(&prog_cs, 1, ctl, fx, fxdir, libdir); }
        NVNtexture itex; tex_make(&itex, NVN_FORMAT_RGBA8, W, H, NVN_TEXTURE_FLAGS_IMAGE);
        P(nvnTexturePoolRegisterImage)(&tp, 310, &itex, NULL);
        NVNimageHandle ih = P(nvnDeviceGetImageHandle)(&dev, 310);
        float *sb = (float *)(pool_mem + O_SSBO + 0x100);
        static const float c0[8] = {0.25f, 0.5f, 0.75f, 1, -1, -1, -1, -1};
        memcpy(sb, c0, sizeof c0);
        for (int run = 0; run < 2; run++) {
            NVNcommandBuffer c8; cmd_init(&c8, 1);
            P(nvnCommandBufferBeginRecording)(&c8);
            P(nvnCommandBufferSetTexturePool)(&c8, &tp); P(nvnCommandBufferSetSamplerPool)(&c8, &sp);
            P(nvnCommandBufferBindProgram)(&c8, &prog_cs, NVN_SHADER_STAGE_COMPUTE_BIT);
            P(nvnCommandBufferBindStorageBuffer)(&c8, NVN_SHADER_STAGE_COMPUTE, 1, ga(O_SSBO + 0x100), 256);
            P(nvnCommandBufferBindImage)(&c8, NVN_SHADER_STAGE_COMPUTE, 0, ih);
            if (run == 0) P(nvnCommandBufferDispatchCompute)(&c8, W / 8, H / 8, 1);
            else {   // the group counts read by the GPU: the left half only
                static const uint32_t groups[3] = {W / 16, H / 8, 1};
                memcpy(pool_mem + O_SSBO + 0x200, groups, sizeof groups);
                P(nvnCommandBufferDispatchComputeIndirect)(&c8, ga(O_SSBO + 0x200));
            }
            P(nvnCommandBufferBarrier)(&c8, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
            memset(pool_mem + O_READ, 0xcd, W * H * 4);
            P(nvnCommandBufferCopyTextureToBuffer)(&c8, &itex, NULL, &full, ga(O_READ), 0);
            submit_wait(&q, P(nvnCommandBufferEndRecording)(&c8), run ? "indirect dispatch" : "dispatch");
            P(nvnCommandBufferFinalize)(&c8);
            if (run == 0) {
                HALVES_CS("dispatch", 0x4080bfffu, 0x00ff00ffu);
                EXPECT("dispatch: the shader's write reached guest memory (groups x)", 8, (long long)sb[4]);
                EXPECT("dispatch: the shader's write reached guest memory (groups y, z, 1)", 1, sb[5] == 8.f && sb[6] == 1.f && sb[7] == 1.f);
                sb[0] = 1; sb[1] = 0; sb[2] = 0; sb[3] = 1;   // the next run writes red where it runs
            } else {
                HALVES_CS("indirect dispatch (4 x 8 groups)", 0xff0000ffu, 0x00ff00ffu);
                EXPECT("indirect dispatch: the group counts the shader saw (x)", 4, (long long)sb[4]);
            }
        }
    }

    // ---------- 9. a geometry shader: quad A (the left half, yellow) drawn as it is and mirrored, so the whole target is yellow ----------
    {
        NVNprogram prog_gs; { const int ctl[3] = {0, 5, 2}; const char *const fx[3] = {"vs", "gs_mirror", "ps_color"}; program_make_n(&prog_gs, 3, ctl, fx, fxdir, libdir); }
        NVNcommandBuffer c9; cmd_init(&c9, 1);
        P(nvnCommandBufferBeginRecording)(&c9);
        const NVNtexture *col[1] = {&rt};
        P(nvnCommandBufferSetRenderTargets)(&c9, 1, col, NULL, NULL, NULL);
        bind_fixed_state(&c9, 0);
        static const float black[4] = {0, 0, 0, 1};
        P(nvnCommandBufferClearColor)(&c9, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        P(nvnCommandBufferBindProgram)(&c9, &prog_gs, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_GEOMETRY_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_vertex_layout(&c9, NVN_FORMAT_RGBA32F, 28);
        P(nvnCommandBufferBindVertexBuffer)(&c9, 0, ga(O_QUAD), sizeof quad);
        P(nvnCommandBufferBindUniformBuffer)(&c9, NVN_SHADER_STAGE_VERTEX, 0, ga(O_UBO), 256);
        P(nvnCommandBufferDrawElements)(&c9, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6, ga(O_IDX));
        memset(pool_mem + O_READ, 0xcd, W * H * 4);
        P(nvnCommandBufferCopyTextureToBuffer)(&c9, &rt, NULL, &full, ga(O_READ), 0);
        submit_wait(&q, P(nvnCommandBufferEndRecording)(&c9), "geometry shader");
        P(nvnCommandBufferFinalize)(&c9);
        HALVES_CS("geometry shader (mirrored in x)", 0xffff00ffu, 0xffff00ffu);
    }

    // ---------- 5. the pipeline cache on disk (DM_PSO_ARCHIVE, set by Makefile.linux; the second run reads the first run's file: --cache-read) ----------
    {
        P(nvnQueueFinish)(&q);
        uint64_t loaded, saved, unsaved;
        vkr_test_pipe_cache(&loaded, &saved, &unsaved);
        if (cache_read) EXPECT("pipeline cache: the earlier run's file was read", 1, loaded >= 32);   // lavapipe keeps no pipelines in its cache data: a header only
        else EXPECT("pipeline cache: nothing to read in a fresh folder", 0, loaded);
        EXPECT("pipeline cache: pipelines made and not saved yet", 1, cache_read || unsaved > 0);
        mtl_arch_save(0, 1);
        vkr_test_pipe_cache(&loaded, &saved, &unsaved);
        EXPECT("pipeline cache: written (at least its header)", 1, saved >= 32);
        EXPECT("pipeline cache: nothing left unsaved", 0, unsaved);
        const char *dir = getenv("DM_PSO_ARCHIVE");
        char cp[1200]; FILE *cf = NULL; uint8_t hdr[32] = {0};
        DIR *dd = dir ? opendir(dir) : NULL; struct dirent *de;
        while (dd && (de = readdir(dd))) if (!strncmp(de->d_name, "vk-", 3) && strstr(de->d_name, ".cache") && !strstr(de->d_name, ".tmp")) { snprintf(cp, sizeof cp, "%s/%s", dir, de->d_name); cf = fopen(cp, "rb"); break; }
        if (dd) closedir(dd);
        EXPECT("pipeline cache: the file is in DM_PSO_ARCHIVE", 1, cf != NULL);
        if (cf) {
            fseek(cf, 0, SEEK_END); long len = ftell(cf); fseek(cf, 0, SEEK_SET);
            EXPECT("pipeline cache: the file holds what was written", (long long)saved, len);
            uint32_t hv = 0; if (fread(hdr, 1, 32, cf) == 32) memcpy(&hv, hdr + 4, 4);
            EXPECT("pipeline cache: a Vulkan cache header (version one)", 1, hv);
            fclose(cf);
        }
    }

    P(nvnQueueFinish)(&q);
    printf("%d of %d checks passed (pool backing %s)\n", g_n - g_fail, g_n, got ? got : "none");
    return g_fail ? 1 : 0;
}
