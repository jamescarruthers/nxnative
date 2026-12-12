// The Vulkan replay (dm/gfx/vkr) driven through the real NVN API of the record layer (hle_nvn.c, #included as t_nvn.c does), on whatever Vulkan driver the machine has (Mesa's
// lavapipe on a Linux machine with no phone). Expected values are worked out by hand from the scene, not by calling the code under test.
//   1. a frame: clear, a textured triangle (texture written with WriteTexels, sampled with a nearest sampler through the texture and sampler pools), CopyTextureToBuffer,
//      FenceSync + SyncWait, then the bytes compared; then the frame presented and the offscreen screen compared (rows flipped: lower-left origin)
//   2. depth: an indexed quad nearer than a later full-screen quad, depth test LESS, for D24S8 and D32F: the near quad's z is -0.5, which a missing NVN depth mode would clip
//   3. completion order: with the GPU held at a gate (vkr_test_gate), a submitted copy, event and fence are all still pending (the sync not ready, the event value and the
//      copy's destination unchanged); once the gate opens all of them complete
// Run once per pool backing (Makefile.linux check: DM_VK_POOL=import, then copy); the test checks the backing its pools got.
// Usage: t_vk_nvn <fixture dir (vk_fixtures.py)> <output dir>
#include "game_profile.h"
#include "../../nvn/hle_nvn.c"
#include <sys/stat.h>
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
enum { O_TRI = 0x0, O_QUAD = 0x1000, O_IDX = 0x2000, O_UBO = 0x3000, O_EVENT = 0x4000, O_READ = 0x8000, O_CODE = 0x10000, O_TPOOL = 0x20000, O_SPOOL = 0x30000,
       O_CMD = 0x100000, O_SRC = 0x200000, O_DST = 0x201000 };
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

// A program of a vertex and a fragment shader. Its control sections are made here (NVN's 0x880-byte form: +0x704 the code length) and its code is bytes in the pool, so
// the record layer keys it as a game's (hle_nvn.c prog_key); the fixture modules are then copied into the shader library under those keys.
static uint8_t g_ctl[4][0x880];
static void program_make(NVNprogram *p, int vs_ctl, int ps_ctl, const char *vs_fx, const char *ps_fx, const char *fxdir, const char *libdir) {
    int ctl[2] = {vs_ctl, ps_ctl};
    NVNshaderData sd[2];
    for (int i = 0; i < 2; i++) {
        uint8_t *c = g_ctl[ctl[i]]; uint32_t ncode = 0x100;
        memset(c, 0, sizeof g_ctl[0]); memcpy(c + 0x704, &ncode, 4); c[0x10] = (uint8_t)(0xa0 + ctl[i]);
        uint8_t *code = pool_mem + O_CODE + ctl[i] * 0x100;
        for (int k = 0; k < 0x100; k++) code[k] = (uint8_t)(k * 7 + ctl[i] * 31 + 1);
        sd[i] = (NVNshaderData){ga(O_CODE + ctl[i] * 0x100), c};
    }
    P(nvnProgramInitialize)(p, &dev);
    if (!P(nvnProgramSetShaders)(p, 2, sd)) { printf("ProgramSetShaders failed\n"); exit(1); }
    const char *fx[2] = {vs_fx, ps_fx};
    for (int i = 0; i < 2; i++) {
        uint8_t key[8];
        if (!prog_key((const prog_t *)p, (unsigned)i, key)) { printf("no shader key for stage %d\n", i); exit(1); }
        char hex[17]; for (int k = 0; k < 8; k++) snprintf(hex + 2 * k, 3, "%02x", key[k]);
        for (int e = 0; e < 2; e++) {
            char src[1200], dst[1200]; const char *ext = e ? "json" : "spv";
            snprintf(src, sizeof src, "%s/%s_v.%s", fxdir, fx[i], ext); snprintf(dst, sizeof dst, "%s/%s_v.%s", libdir, hex, ext);
            FILE *in = fopen(src, "rb"), *out = fopen(dst, "wb");
            if (!in || !out) { printf("cannot copy %s to %s\n", src, dst); exit(1); }
            char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            fclose(in); fclose(out);
        }
    }
}

static void submit_wait(NVNqueue *q, NVNcommandHandle h, const char *what) {
    P(nvnQueueSubmitCommands)(q, 1, &h);
    NVNsync s; P(nvnSyncInitialize)(&s, &dev); P(nvnQueueFenceSync)(q, &s, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
    int r = P(nvnSyncWait)(&s, 10000000000ull);
    char name[128]; snprintf(name, sizeof name, "%s: SyncWait satisfied", what);
    EXPECT(name, 1, r == NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED || r == NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED);
    P(nvnSyncFinalize)(&s);
}
static uint32_t px(const uint8_t *img, int x, int y) { const uint8_t *p = img + ((size_t)y * W + x) * 4; return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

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
    P(nvnQueuePresentTexture)(&q, &win, wi);
    P(nvnQueueFinish)(&q);
    uint8_t *scr = NULL; uint32_t sw = 0, sh = 0; uint64_t count1 = 0;
    for (int t = 0; t < 500 && !(vkr_screen(NULL, NULL, NULL, NULL, &count1) && count1 > count0); t++) usleep(10000);
    EXPECT("the present reached the offscreen screen", 1, vkr_screen(&scr, &sw, &sh, NULL, &count1) && count1 > count0);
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

    P(nvnQueueFinish)(&q);
    printf("%d of %d checks passed (pool backing %s)\n", g_n - g_fail, g_n, got ? got : "none");
    return g_fail ? 1 : 0;
}
