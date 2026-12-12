// The rest of the replay interface (nvn_mtl.h, nvn_obj.h and the declarations hle_nvn.c makes itself): what the Vulkan replay does not do yet, and what has no meaning without
// Metal. Each function carries one marker that vkr_coverage.py reads into VULKAN.md:
//   VKR_TODO: not implemented; one red line at its first call ("... is not implemented on Vulkan yet")
//   VKR_NOOP: nothing to do on Vulkan by design (a Metal statistic, a Metal-only tuning knob, a submit-time snapshot the Vulkan replay does not need); the reason is beside it
//   VKR_PARTIAL: an answer that holds for the offscreen replay of this first version; the reason says what is missing
// Statistics read as zero. Present pacing has no display: there is no display link, and presents complete as their copy into host memory completes (vkr_submit.c).
#include "vkr.h"
#include "../nvn/nvn_accel.h"
#include "../nvn/nvn_raytrace.h"
#include <string.h>

#define Z1(p) do { if (p) *(p) = 0; } while (0)

// ---------- submit-time snapshots (nvn_queue.inc): the queue copies CPU-written ranges at submit when these say so; the Vulkan replay reads guest memory in order instead ----------
int mtl_ub_snap_mode(void) { VKR_NOOP("mtl_ub_snap_mode", "uniform updates are recorded in order (OP_UPDATE_UB → vkCmdUpdateBuffer); no submit-time snapshots"); return 0; }
mtl_ubq *mtl_ubq_begin(void) { VKR_NOOP("mtl_ubq_begin", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); return NULL; }
void mtl_ubq_take(mtl_ubq *t, uint64_t addr, uint64_t size) { VKR_NOOP("mtl_ubq_take", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)addr; (void)size; }
void mtl_ubq_seal(mtl_ubq *t) { VKR_NOOP("mtl_ubq_seal", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; }
void mtl_ubq_set(mtl_ubq *t) { VKR_NOOP("mtl_ubq_set", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; }
void mtl_ubq_release(mtl_ubq *t, uint64_t fence) { VKR_NOOP("mtl_ubq_release", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)fence; }
int mtl_b2t_snap_on(void) { VKR_NOOP("mtl_b2t_snap_on", "buffer-to-texture sources are read by the GPU in order; no submit-time snapshots"); return 0; }
mtl_b2tq *mtl_b2tq_begin(void) { VKR_NOOP("mtl_b2tq_begin", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); return NULL; }
void mtl_b2tq_take(mtl_b2tq *t, const void *copy_rec, uint32_t rec_size, uint32_t rec_off) { VKR_NOOP("mtl_b2tq_take", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)copy_rec; (void)rec_size; (void)rec_off; }
void mtl_b2tq_seal(mtl_b2tq *t) { VKR_NOOP("mtl_b2tq_seal", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; }
void mtl_b2tq_set(mtl_b2tq *t, const uint8_t *cmd_base) { VKR_NOOP("mtl_b2tq_set", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)cmd_base; }
void mtl_b2tq_release(mtl_b2tq *t, uint64_t fence) { VKR_NOOP("mtl_b2tq_release", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)fence; }
int mtl_sb_snap_on(void) { VKR_NOOP("mtl_sb_snap_on", "compute storage buffers are bound in the pools themselves; no submit-time snapshots (a Metal replay optimization)"); return 0; }
uint32_t mtl_cs_ro_mask(uint64_t serial) { VKR_NOOP("mtl_cs_ro_mask", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)serial; return 0; }
mtl_sbq *mtl_sbq_begin(void) { VKR_NOOP("mtl_sbq_begin", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); return NULL; }
void mtl_sbq_take(mtl_sbq *t, uint64_t addr, uint64_t size) { VKR_NOOP("mtl_sbq_take", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)addr; (void)size; }
void mtl_sbq_seal(mtl_sbq *t) { VKR_NOOP("mtl_sbq_seal", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; }
void mtl_sbq_set(mtl_sbq *t) { VKR_NOOP("mtl_sbq_set", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; }
void mtl_sbq_release(mtl_sbq *t, uint64_t fence) { VKR_NOOP("mtl_sbq_release", "no submit-time snapshots on Vulkan (mtl_ub_snap_mode)"); (void)t; (void)fence; }
int mtl_sub_stream_on(void) { VKR_NOOP("mtl_sub_stream_on", "one command buffer per submission"); return 0; }

// ---------- present pacing and the display (no window yet: the Android surface comes later) ----------
int mtl_has_window(void) { return vkr_present_has_surface(); }   // a surface from the front end (vkr_front.h)
int mtl_display_hz(void) { VKR_PARTIAL("mtl_display_hz", "no display yet: the answer of an offscreen replay"); return 0; }
int mtl_fps_target(void) { VKR_PARTIAL("mtl_fps_target", "60 (NVN's default interval); power modes, DM_FPS and the game's own 30 fps are not followed yet"); return 60; }
int mtl_link_active(void) { VKR_TODO("mtl_link_active (display-link pacing)"); return 0; }
int mtl_link_rate(void) { VKR_PARTIAL("mtl_link_rate", "no display yet: the answer of an offscreen replay"); return 60; }
int mtl_link_stalled(void) { VKR_PARTIAL("mtl_link_stalled", "no display yet: the answer of an offscreen replay"); return 0; }
int mtl_link_wait_tick(int vsyncs, uint64_t timeout_ns) { VKR_PARTIAL("mtl_link_wait_tick", "no display yet: the answer of an offscreen replay"); (void)vsyncs; (void)timeout_ns; return 1; }
int mtl_link_wait_ticks(int ticks, uint64_t timeout_ns) { VKR_PARTIAL("mtl_link_wait_ticks", "no display yet: the answer of an offscreen replay"); (void)ticks; (void)timeout_ns; return 1; }
int mtl_link_ready_tick(int vsyncs) { VKR_PARTIAL("mtl_link_ready_tick", "no display yet: the answer of an offscreen replay"); (void)vsyncs; return 1; }
int mtl_link_ready_ticks(int ticks) { VKR_PARTIAL("mtl_link_ready_ticks", "no display yet: the answer of an offscreen replay"); (void)ticks; return 1; }
uint64_t mtl_link_drain_take_ns(void) { VKR_PARTIAL("mtl_link_drain_take_ns", "no display yet: the answer of an offscreen replay"); return 0; }
void mtl_link_mode_set(int mode) { VKR_PARTIAL("mtl_link_mode_set", "no display yet: the answer of an offscreen replay"); (void)mode; }
int mtl_link_tick(uint64_t n, double *target, double *lead_ms, int *ticks, double *gap_ms) { VKR_PARTIAL("mtl_link_tick", "no display yet: the answer of an offscreen replay"); (void)n; Z1(target); Z1(lead_ms); Z1(ticks); Z1(gap_ms); return 0; }
double mtl_presented_time(uint64_t n) { (void)n; VKR_TODO("mtl_presented_time (presentation timestamps)"); return 0; }
void mtl_frame_pacing_times(uint64_t n, uint64_t since, double *a, double *b) { VKR_PARTIAL("mtl_frame_pacing_times", "no display yet: the answer of an offscreen replay"); (void)n; (void)since; Z1(a); Z1(b); }
int mtl_present_queue_ms(uint64_t n, double *ms) { VKR_PARTIAL("mtl_present_queue_ms", "no display yet: the answer of an offscreen replay"); (void)n; Z1(ms); return 0; }
void mtl_present_recorded(uint64_t n) { VKR_PARTIAL("mtl_present_recorded", "no display yet: the answer of an offscreen replay"); (void)n; }
uint32_t mtl_present_qos(void) { VKR_PARTIAL("mtl_present_qos", "no display yet: the answer of an offscreen replay"); return 0; }
int mtl_present_screen_ready(void) { VKR_PARTIAL("mtl_present_screen_ready", "no display yet: the answer of an offscreen replay"); return 1; }
int mtl_present_screen_wait_timeout(double period, uint64_t timeout_ns, uint64_t *waited_ns) { VKR_PARTIAL("mtl_present_screen_wait_timeout", "no display yet: the answer of an offscreen replay"); (void)period; (void)timeout_ns; Z1(waited_ns); return 1; }
int mtl_snap_on(void) { VKR_NOOP("mtl_snap_on", "present snapshots (DM_PRESENT_SNAP) are a Metal present-path option"); return 0; }
int mtl_snap_acquire_ready(void) { VKR_PARTIAL("mtl_snap_acquire_ready", "no display yet: the answer of an offscreen replay"); return 1; }
int mtl_snap_acquire_wait_timeout(uint64_t timeout_ns, uint64_t *waited_ns) { VKR_PARTIAL("mtl_snap_acquire_wait_timeout", "no display yet: the answer of an offscreen replay"); (void)timeout_ns; Z1(waited_ns); return 1; }
void mtl_set_present_suspended(int on) { (void)on; VKR_TODO("mtl_set_present_suspended (the graphics gate)"); }
void mtl_drop_queued_presents(void) { VKR_NOOP("mtl_drop_queued_presents", "presents are not queued: each completes with its submission"); }
void mtl_set_fstep_fine(int on) { VKR_PARTIAL("mtl_set_fstep_fine", "no display yet: the answer of an offscreen replay"); (void)on; }
void mtl_set_vrr_fps(int fps) { VKR_PARTIAL("mtl_set_vrr_fps", "no display yet: the answer of an offscreen replay"); (void)fps; }
void mtl_set_present_cap_fps(int fps) { VKR_PARTIAL("mtl_set_present_cap_fps", "no display yet: the answer of an offscreen replay"); (void)fps; }
void mtl_ub_present(double iv_ms) { VKR_PARTIAL("mtl_ub_present", "no display yet: the answer of an offscreen replay"); (void)iv_ms; }
int mtl_hdr_vi_answer(void) { VKR_PARTIAL("mtl_hdr_vi_answer", "SDR: no HDR output yet"); return 0; }
uint64_t mtl_drawable_ns_take(void) { VKR_PARTIAL("mtl_drawable_ns_take", "no display yet: the answer of an offscreen replay"); return 0; }
int mtl_probe_ramp_on(void) { VKR_PARTIAL("mtl_probe_ramp_on", "no display yet: the answer of an offscreen replay"); return 0; }

// ---------- pipeline archive, prewarm, other back ends ----------
void mtl_warm_stop(void) { VKR_NOOP("mtl_warm_stop", "no pipeline prewarm on Vulkan yet"); }
void mtl_pc_claim(void) { VKR_NOOP("mtl_pc_claim", "no pipeline prewarm on Vulkan yet"); }
void mtl_pso_line(char *out, size_t n) { VKR_NOOP("mtl_pso_line", "no pipeline prewarm on Vulkan yet"); if (out && n) out[0] = 0; }
void mtl_dlss_forget(uint64_t serial) { (void)serial; VKR_NOOP("mtl_dlss_forget", "DLSS is not replayed on Vulkan (OP_DLSS)"); }
void mtl_wait_gl_event(void *event, uint64_t value) { (void)event; (void)value; VKR_TODO("mtl_wait_gl_event (NVN beside the GL layer)"); }
void mtl_as_sizes(const nvn_as_build *build, uint64_t *storage, uint64_t *scratch, uint64_t *update) { (void)build; Z1(storage); Z1(scratch); Z1(update); VKR_TODO("mtl_as_sizes (ray tracing)"); }
int mtl_rt_program_set(prog_t *program, int count, const NVNshaderData *modules, uint32_t trace_depth, uint32_t callable_depth, uint32_t flags) {
    (void)program; (void)count; (void)modules; (void)trace_depth; (void)callable_depth; (void)flags; VKR_TODO("mtl_rt_program_set (ray tracing)"); return 0;
}
void mtl_rt_group_handle(const prog_t *program, const int32_t indices[3], void *out16) { (void)program; (void)indices; if (out16) memset(out16, 0, 16); VKR_TODO("mtl_rt_group_handle (ray tracing)"); }

// ---------- statistics (the Metal replay's counters for the power and frame lines): zero ----------
void mtl_ab_gpu(uint64_t f, double gpu_ms, double frame_ms) { VKR_NOOP("mtl_ab_gpu", "a Metal replay statistic: reads zero"); (void)f; (void)gpu_ms; (void)frame_ms; }
double mtl_gpu_ms(uint64_t f) { (void)f; VKR_TODO("mtl_gpu_ms (GPU time per frame: timestamp queries)"); return -1; }
double mtl_gpu_queue_ms(uint64_t f) { VKR_NOOP("mtl_gpu_queue_ms", "a Metal replay statistic: reads zero"); (void)f; return -1; }
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) { VKR_NOOP("mtl_gpu_span", "a Metal replay statistic: reads zero"); (void)f; Z1(t0); Z1(t1); return 0; }
void mtl_alloc_stats(uint64_t *a, uint64_t *b, int *c) { VKR_NOOP("mtl_alloc_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); }
void mtl_args_stats(uint64_t *enc, uint64_t *reuse, uint64_t *patch) { VKR_NOOP("mtl_args_stats", "a Metal replay statistic: reads zero"); Z1(enc); Z1(reuse); Z1(patch); }
void mtl_barrier_stats(uint64_t *skip, uint64_t *full) { VKR_NOOP("mtl_barrier_stats", "a Metal replay statistic: reads zero"); Z1(skip); Z1(full); }
uint64_t mtl_blit_splits(void) { VKR_NOOP("mtl_blit_splits", "a Metal replay statistic: reads zero"); return 0; }
uint64_t mtl_cut_count(void) { VKR_NOOP("mtl_cut_count", "a Metal replay statistic: reads zero"); return 0; }
uint64_t mtl_copy_cut_count(void) { VKR_NOOP("mtl_copy_cut_count", "a Metal replay statistic: reads zero"); return 0; }
void mtl_bw(uint64_t *load, uint64_t *store, uint64_t *full_rw_passes) { VKR_NOOP("mtl_bw", "a Metal replay statistic: reads zero"); Z1(load); Z1(store); Z1(full_rw_passes); }
unsigned mtl_cpu_tex_count(void) { VKR_NOOP("mtl_cpu_tex_count", "a Metal replay statistic: reads zero"); return 0; }
void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns) { VKR_NOOP("mtl_create_ns", "a Metal replay statistic: reads zero"); Z1(lib_ns); Z1(pso_ns); }
void mtl_create_stats(uint64_t *lib, uint64_t *pso) { VKR_NOOP("mtl_create_stats", "a Metal replay statistic: reads zero"); Z1(lib); Z1(pso); }
void mtl_cshoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { VKR_NOOP("mtl_cshoist_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); }
void mtl_dbnd_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { VKR_NOOP("mtl_dbnd_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); Z1(d); }
void mtl_dispatch_barrier_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { VKR_NOOP("mtl_dispatch_barrier_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); Z1(d); }
void mtl_fb_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { VKR_NOOP("mtl_fb_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); Z1(d); }
uint64_t mtl_geocomp_stats(char *out, size_t n) { VKR_NOOP("mtl_geocomp_stats", "a Metal replay statistic: reads zero"); if (out && n) out[0] = 0; return 0; }
void mtl_geohoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { VKR_NOOP("mtl_geohoist_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); }
void mtl_geomesh_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e) { VKR_NOOP("mtl_geomesh_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); Z1(d); Z1(e); }
void mtl_gsb_stats(uint64_t *a, uint64_t *b) { VKR_NOOP("mtl_gsb_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); }
void mtl_hybrid_stats(uint64_t *draws, uint64_t *made, uint64_t *none) { VKR_NOOP("mtl_hybrid_stats", "a Metal replay statistic: reads zero"); Z1(draws); Z1(made); Z1(none); }
void mtl_lc_stats(uint64_t *a, uint64_t *b) { VKR_NOOP("mtl_lc_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); }
void mtl_mem_stat(unsigned long long a, unsigned long long b) { VKR_NOOP("mtl_mem_stat", "a Metal replay statistic: reads zero"); (void)a; (void)b; }
uint64_t mtl_pkg_edge_skips(void) { VKR_NOOP("mtl_pkg_edge_skips", "a Metal replay statistic: reads zero"); return 0; }
void mtl_pkg_edge_stats(uint64_t *allocs, uint64_t *bytes, uint64_t *peak_bytes, uint64_t *fails, uint64_t *fail_bytes) { VKR_NOOP("mtl_pkg_edge_stats", "a Metal replay statistic: reads zero"); Z1(allocs); Z1(bytes); Z1(peak_bytes); Z1(fails); Z1(fail_bytes); }
uint64_t mtl_pkg_miss(void) { VKR_NOOP("mtl_pkg_miss", "a Metal replay statistic: reads zero"); return 0; }
void mtl_pkg_stats(uint64_t *uploads, uint64_t *reuploads) { VKR_NOOP("mtl_pkg_stats", "a Metal replay statistic: reads zero"); Z1(uploads); Z1(reuploads); }
void mtl_res_stats(char *out, size_t n) { VKR_NOOP("mtl_res_stats", "a Metal replay statistic: reads zero"); if (out && n) out[0] = 0; }
void mtl_sm_stats(uint64_t *a, uint64_t *b, uint64_t *c) { VKR_NOOP("mtl_sm_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); }
void mtl_spare_stats(uint64_t *held, uint64_t *trimmed, uint64_t *trimmed_mb) { VKR_NOOP("mtl_spare_stats", "a Metal replay statistic: reads zero"); Z1(held); Z1(trimmed); Z1(trimmed_mb); }
void mtl_stats(uint64_t *passes, uint64_t *draws) { VKR_NOOP("mtl_stats", "a Metal replay statistic: reads zero"); Z1(passes); Z1(draws); }
void mtl_tf_stats(uint64_t v[4]) { VKR_NOOP("mtl_tf_stats", "a Metal replay statistic: reads zero"); if (v) memset(v, 0, 4 * sizeof *v); }
void mtl_ubd_stats(uint64_t *a, uint64_t *b) { VKR_NOOP("mtl_ubd_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); }
void mtl_ubp_stats(uint64_t *a, uint64_t *b, uint64_t *c) { VKR_NOOP("mtl_ubp_stats", "a Metal replay statistic: reads zero"); Z1(a); Z1(b); Z1(c); }
void mtl_ubp_why(uint64_t w[6]) { VKR_NOOP("mtl_ubp_why", "a Metal replay statistic: reads zero"); if (w) memset(w, 0, 6 * sizeof *w); }
uint64_t mtl_udc_saved_bytes(void) { VKR_NOOP("mtl_udc_saved_bytes", "a Metal replay statistic: reads zero"); return 0; }
uint64_t mtl_upload_bytes(void) { VKR_NOOP("mtl_upload_bytes", "a Metal replay statistic: reads zero"); return 0; }
uint64_t mtl_upload_gpu_ns_take(void) { VKR_NOOP("mtl_upload_gpu_ns_take", "a Metal replay statistic: reads zero"); return 0; }
uint64_t mtl_upload_ns_take(void) { VKR_NOOP("mtl_upload_ns_take", "a Metal replay statistic: reads zero"); return 0; }
void mtl_use_stats(uint64_t *call, uint64_t *skip) { VKR_NOOP("mtl_use_stats", "a Metal replay statistic: reads zero"); Z1(call); Z1(skip); }
void mtl_vbuf_stats(uint64_t *resolve, uint64_t *reuse, uint64_t *set, uint64_t *skip, uint64_t *copies, uint64_t *copy_bytes) { VKR_NOOP("mtl_vbuf_stats", "a Metal replay statistic: reads zero"); Z1(resolve); Z1(reuse); Z1(set); Z1(skip); Z1(copies); Z1(copy_bytes); }
void mtl_wt_stats(uint64_t *blits, uint64_t *bytes) { VKR_NOOP("mtl_wt_stats", "a Metal replay statistic: reads zero"); Z1(blits); Z1(bytes); }

// ---------- capture (DM_NVN_CAPTURE, nvn_capture.inc, which nvn_mtl.m includes): not on Vulkan yet ----------
#include "../nvn/nvn_capture.h"
#include <stdlib.h>
static int cap_asked(void) { static int v = -1; if (v < 0) v = getenv("DM_NVN_CAPTURE") && *getenv("DM_NVN_CAPTURE"); return v; }
void nvn_cap_submit(int n, const uint64_t *handles) { (void)n; (void)handles; if (cap_asked()) VKR_RED_ONCE("DM_NVN_CAPTURE: capturing command streams is not implemented on Vulkan yet"); }
void nvn_cap_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void nvn_cap_queue(uint64_t serial, int waits) { (void)serial; (void)waits; }

// ---------- the rest of nvn_mtl.h: what front ends, the host and the other graphics layers ask of the replay ----------
// Resource counts (dm_res_report_register): the Vulkan objects are not counted yet
void mtl_res_snapshot(mtl_res_count *out) { VKR_PARTIAL("mtl_res_snapshot", "reads zero: the Vulkan objects are not counted yet"); if (out) memset(out, 0, sizeof *out); }
void mtl_res_counts(uint32_t tick, const char *why) { VKR_PARTIAL("mtl_res_counts", "the line has no Vulkan counts yet"); vkr_log("[nvn] resource counts tick %u %s: (Vulkan replay: not counted yet)", tick, why ? why : ""); }
// External producers (the Vulkan-on-Metal layer dm/gfx/vk and the GL layer dm/gfx/gl present through the Metal device): on Android those layers are not built on this replay yet
void *mtl_device(void) { VKR_TODO("mtl_device (the Metal device the Vulkan and GL layers share: those layers do not run on Android yet)"); return NULL; }
void *mtl_device_classic(void) { VKR_TODO("mtl_device_classic"); return NULL; }
void *mtl_nvn_event(void) { VKR_TODO("mtl_nvn_event (the shared event of the GL interop)"); return NULL; }
uint64_t mtl_ext_tex(void *tex) { (void)tex; VKR_TODO("mtl_ext_tex (textures of external producers)"); return 0; }
void mtl_ext_tex_release(uint64_t serial) { (void)serial; VKR_TODO("mtl_ext_tex_release"); }
uint64_t mtl_present_ext(uint64_t serial, double period, void *ev, uint64_t ev_val, const int crop[4], int origin_ll) {
    (void)serial; (void)period; (void)ev; (void)ev_val; (void)crop; (void)origin_ll;
    VKR_TODO("mtl_present_ext (presents of external producers)");
    return mtl_last_fence();
}
int mtl_depth_bounds_hw(void) { return vkr_init() && g_vk.depth_bounds; }   // the device's depthBounds feature (enabled when offered; vkr_device.c)
// HDR: the Vulkan present is SDR. The mode logic is nvn_mtl.m's own (a front end's menu reads it the same way); the requested mode is kept, and shown as Off
static _Atomic int g_hdr_req;
void mtl_present_edr(float potential, float live) { (void)potential; (void)live; VKR_PARTIAL("mtl_present_edr", "SDR present: the headroom is not used"); }
int mtl_hdr_requested(void) { return atomic_load(&g_hdr_req); }
void mtl_hdr_set_requested(int mode) { atomic_store(&g_hdr_req, mode >= 0 && mode <= 2 ? mode : 0); }
int mtl_hdr_game_native(void) { VKR_PARTIAL("mtl_hdr_game_native", "the game's imports are not looked at: no HDR present to choose"); return 0; }
int mtl_hdr_mode_shown(int requested, int game_native) { return requested == 2 && !game_native ? 1 : requested >= 0 && requested <= 2 ? requested : 0; }
int mtl_hdr_mode_allowed(int mode, int game_native, int screen_edr) { return mode == 0 || (screen_edr && (mode == 1 || (mode == 2 && game_native))); }
int mtl_hdr_mode_next(int shown, int game_native, int screen_edr) {
    if (!screen_edr) return shown;
    for (int i = 1; i <= 3; i++) { int m = (shown + i) % 3; if (mtl_hdr_mode_allowed(m, game_native, screen_edr)) return m; }
    return shown;
}
int mtl_hdr_vi(uint16_t *peak) { VKR_PARTIAL("mtl_hdr_vi", "SDR output: vi answers SDR"); if (peak) *peak = 0; return 0; }
// Unit-test hook of the Metal present thread: the Vulkan present has no thread of its own
void mtl_present_test_stall(uint64_t ns) { (void)ns; VKR_NOOP("mtl_present_test_stall", "no present thread: presents are copies in the submission order"); }
// Frame GPU records (DM_AB, pacing): not kept yet
int mtl_gpu_done(uint64_t f, uint64_t *t1) { (void)f; (void)t1; VKR_TODO("mtl_gpu_done (per-frame GPU records)"); return -1; }
int mtl_warm_wait(int timeout_ms) { (void)timeout_ms; VKR_NOOP("mtl_warm_wait", "no pipeline prewarm runs on Vulkan yet: nothing to wait for"); return 0; }

// ---------- the host's other calls into the graphics backend (vkr.h; nvn_mtl.m's on Apple platforms) ----------
// DM_PSO_PREBUILD=tool / export: the Metal pipeline prebuild, run in place of a game (main.c). The Vulkan pipeline cache is filled by playing (vkr_pipe.c): the run stops with exit
// status 1, so that a script asking for a prebuild does not take an empty one for a made one
int mtl_pso_prebuild_tool(void) {
    const char *e = getenv("DM_PSO_PREBUILD");
    if (!e || (strcmp(e, "tool") && strcmp(e, "export"))) return 0;
    vkr_log("[RED] [vk] DM_PSO_PREBUILD=%s: the pipeline prebuild is the Metal backend's; the Vulkan replay has none, nothing is built", e);
    return 2;
}
// DM_CTL diagnostics of the Metal backend (hle_hid.c) that have no Vulkan counterpart yet ("shot" is vkr_submit.c's, "texlist" vkr_tex.c's)
void dm_gfx_texraw(uint64_t serial, const char *path) { (void)serial; (void)path; VKR_RED_ONCE("DM_CTL texraw: raw texture dumps are not implemented on Vulkan yet"); }
void dm_gfx_texdump_next(const char *path) { (void)path; VKR_RED_ONCE("DM_CTL texdump: colour target dumps are not implemented on Vulkan yet"); }
void dm_gfx_passdump_next(long n) { (void)n; VKR_RED_ONCE("DM_CTL passdump: pass dumps are not implemented on Vulkan yet"); }
void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path) { (void)key; (void)a; (void)n; (void)path; VKR_RED_ONCE("DM_CTL bufsnap: buffer snapshots after a dispatch are not implemented on Vulkan yet"); }
void dm_gfx_restop(void) { VKR_RED_ONCE("DM_CTL restop: the Vulkan objects are not counted yet (mtl_res_counts)"); }
void dm_gfx_memtrim(void) { VKR_RED_ONCE("DM_CTL memtrim: a memory pressure trim is not implemented on Vulkan yet"); }
