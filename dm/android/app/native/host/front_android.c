// The Android app's front end (front.h), linked into the host in place of dm/host/linux/front_linux.c. It is front_linux.c (the windowless front end) plus what the app tells it
// through the records of ../common/dmfront_proto.h: the window the Vulkan replay presents to (dm/gfx/vkr/vkr_front.h), the activity's lifecycle (as front_ios.m's scene events),
// controllers and touches (dm_input.h, pad_slots.h, stick_deadzone.h, dm_touch_set), the display's size and refresh rate, and the software keyboard and error applets, which the
// app shows as dialogs. README.md ("Process model") says how the records arrive:
//   process  the host is the dmhost executable the app started: fd DMF_FD_CTL and DMF_FD_FRAME are its sockets. The window is this process's own AImageReader window: the replay
//            presents into it with an ordinary swapchain, and each picture's AHardwareBuffer goes to the app (frame_bridge_android.c), which shows it on its SurfaceView.
//            Run by hand (adb shell, no fd DMF_FD_CTL socket), the host runs windowless, as front_linux.c does.
//   inproc   the host is a library in the app's process: the app's JNI library calls dmf_host_set_sink(), then the host's main (built as dm_main, as the iOS app builds it) on a
//            thread of its own, and hands each record to dmf_host_post(); a surface record carries the ANativeWindow* itself.
// The guest runs on the thread that calls front_run, as without a window on the Mac; the records are applied on the control thread (process) or the app's threads (inproc).
#include "dm.h"
#include "hle.h"
#include "front.h"
#include "dm_input.h"
#include "pad_slots.h"
#include "stick_deadzone.h"
#include "dm_lan_peers.h"
#include "dmfront_proto.h"
#include "vkr_front.h"
#include "frame_bridge_android.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// The Vulkan replay's front-end entry points (dm/gfx/vkr/vkr_front.h), which the host links by default (Makefile.linux GFX=vk). A host built with GFX=null (linux/gfx_null_linux.c)
// has none: these weak stand-ins then keep the link whole, and the app runs the game with input, sound and lifecycle and shows no picture, which the log says once
static _Atomic int g_no_replay_said;
__attribute__((weak)) int vkr_front_surface_android(void *anative_window, int width, int height) {
    (void)anative_window; (void)width; (void)height;
    if (!atomic_exchange(&g_no_replay_said, 1)) LOG("[RED] front end: this host has no Vulkan replay linked (dm/gfx/vkr): the window shows no picture");
    return 0;
}
__attribute__((weak)) void vkr_front_surface_lost(void) {}
__attribute__((weak)) void vkr_front_resize(int width, int height) { (void)width; (void)height; }

static int g_ctl = -1;                        // process: the control socket; -1 inproc or windowless
static void (*g_sink)(const dmf_msg *m);      // inproc: the app's handler for host -> app records
static _Atomic int g_app;                     // 1 when an app is there to show things (a window may still be missing)
static _Atomic double g_picture_aspect = 16.0 / 9.0;
static _Atomic int g_disp_w, g_disp_h, g_disp_mhz;
static _Atomic int g_surf_w, g_surf_h;
static _Atomic int g_covered = 1;             // no surface yet, or the activity is stopped
static int g_bg;                              // DMF_FOCUS_BACKGROUND applied and not yet undone (control thread only)
static pthread_mutex_t g_send_mu = PTHREAD_MUTEX_INITIALIZER;

static void to_app(const dmf_msg *m) {
    if (g_sink) { g_sink(m); return; }
    if (g_ctl < 0) return;
    pthread_mutex_lock(&g_send_mu);
    if (send(g_ctl, m, sizeof *m, MSG_NOSIGNAL) != (ssize_t)sizeof *m) LOG("[RED] front end: a record to the app was not sent (errno %d)", errno);
    pthread_mutex_unlock(&g_send_mu);
}

// ---- questions the guest asks the player (software keyboard, error applet): one at a time, the guest thread waits for the answer ----
static pthread_mutex_t g_ask_mu = PTHREAD_MUTEX_INITIALIZER;   // one question at a time
static pthread_mutex_t g_ans_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ans_cv = PTHREAD_COND_INITIALIZER;
static int g_ans_type, g_ans_ready; static dmf_msg g_ans;
static int ask(dmf_msg *q, uint32_t answer_type, dmf_msg *out) {   // 0 = answered, -1 = no app (or it went away)
    if (!atomic_load(&g_app)) return -1;
    pthread_mutex_lock(&g_ask_mu);
    pthread_mutex_lock(&g_ans_mu); g_ans_type = (int)answer_type; g_ans_ready = 0; pthread_mutex_unlock(&g_ans_mu);
    to_app(q);
    pthread_mutex_lock(&g_ans_mu);
    while (!g_ans_ready && atomic_load(&g_app)) pthread_cond_wait(&g_ans_cv, &g_ans_mu);
    int ok = g_ans_ready; if (ok) *out = g_ans; g_ans_type = 0;
    pthread_mutex_unlock(&g_ans_mu);
    pthread_mutex_unlock(&g_ask_mu);
    return ok ? 0 : -1;
}
static void answer(const dmf_msg *m) {
    pthread_mutex_lock(&g_ans_mu);
    if ((int)m->type == g_ans_type) { g_ans = *m; g_ans_ready = 1; pthread_cond_broadcast(&g_ans_cv); }
    else LOG("[RED] front end: answer %u from the app to no question", m->type);
    pthread_mutex_unlock(&g_ans_mu);
}
static void app_gone(void) {   // releases a guest thread waiting for an answer
    atomic_store(&g_app, 0);
    pthread_mutex_lock(&g_ans_mu); pthread_cond_broadcast(&g_ans_cv); pthread_mutex_unlock(&g_ans_mu);
}

// ---- controllers: each one a player of its own, as on the Mac and the iPhone (pad_slots.h) ----
static pad_slots g_slots;
static void *pad_owner(int32_t device) { return (void *)(uintptr_t)((uint32_t)device + 1u); }
static void pad_apply(const dmf_msg *m) {
    void *owner = pad_owner(m->a);
    int p = pad_slot_of(&g_slots, owner);
    if (p < 0) {
        char name[sizeof m->name + 1]; memcpy(name, m->name, sizeof m->name); name[sizeof m->name] = 0;
        if ((p = pad_slot_take(&g_slots, owner, name)) < 0) return;   // every player is taken
        dm_pad_players(pad_slot_mask(&g_slots));
        LOG("front end: controller '%s' (input device %d): player %d", name, m->a, p + 1);
    }
    uint64_t b = m->buttons;
    if (!m->c && dm_pad_letters()) b = dm_face_by_letter(b);   // c = 1: a Nintendo controller, whose letters are at the Switch's places
    int32_t st[4];
    stick_deadzone_stick_f(m->f[0], m->f[1], stick_deadzone_for(0, STICK_DEADZONE_GC_DEFAULT), &st[0], &st[1]);
    stick_deadzone_stick_f(m->f[2], m->f[3], stick_deadzone_for(1, STICK_DEADZONE_GC_DEFAULT), &st[2], &st[3]);
    dm_pad_set_player(p, b, st[0], st[1], st[2], st[3]);
}
static void pad_gone(int32_t device) {
    int p = pad_slot_free(&g_slots, pad_owner(device));
    if (p < 0) return;
    dm_pad_set_player(p, 0, 0, 0, 0, 0);
    dm_pad_players(pad_slot_mask(&g_slots));
    LOG("front end: input device %d (player %d) went away", device, p + 1);
}
static void pads_release(void) {   // the activity lost focus: nothing stays pressed
    for (int p = 0; p < DM_PLAYERS; p++) if (g_slots.owner[p]) dm_pad_set_player(p, 0, 0, 0, 0, 0);
}

// ---- touches: surface pixels -> the picture's [0,1) coordinates; each pointer keeps the lowest finger slot free when it went down ----
static int32_t g_finger[16];   // pointer id + 1 per slot, 0 free
static void touch_apply(const dmf_msg *m) {
    int w = atomic_load(&g_surf_w), h = atomic_load(&g_surf_h);
    if (w <= 0 || h <= 0) return;
    // The picture as the replay draws it: the largest rectangle of the picture's shape, centred (an assumption the replay has to keep: README.md, Host changes)
    double asp = atomic_load(&g_picture_aspect), pw = w, ph = w / asp;
    if (ph > h) { ph = h; pw = h * asp; }
    double x0 = (w - pw) / 2, y0 = (h - ph) / 2;
    int down[16] = {0}; dm_touch t[16]; int n = 0;
    for (int i = 0; i < m->n && i < DMF_TOUCH_MAX; i++) {
        int32_t id = m->pt[i].id + 1, s = -1;
        for (int k = 0; k < 16; k++) if (g_finger[k] == id) { s = k; break; }
        if (s < 0) for (int k = 0; k < 16; k++) if (!g_finger[k]) { g_finger[k] = id; s = k; break; }
        if (s < 0) continue;
        down[s] = 1;
        double x = (m->pt[i].x - x0) / pw, y = (m->pt[i].y - y0) / ph;
        if (x < 0) x = 0; if (x > 0.9999) x = 0.9999; if (y < 0) y = 0; if (y > 0.9999) y = 0.9999;   // a finger on the bars touches the picture's edge
        t[n++] = (dm_touch){ (uint32_t)s, (float)x, (float)y };
    }
    for (int k = 0; k < 16; k++) if (!down[k]) g_finger[k] = 0;
    dm_touch_set(t, n);
}

// ---- the window ----
static int g_process;   // 1: the process transport (the window is frame_bridge_android.c's)
static void surface_apply(const dmf_msg *m) {
    atomic_store(&g_surf_w, m->a); atomic_store(&g_surf_h, m->b);
    if (g_process) vkr_front_surface_lost();   // a reader still open goes with fbridge_open: the swapchain must not outlive its window
    void *win = g_process ? fbridge_open(m->a, m->b) : (void *)(uintptr_t)m->win;
    if (!win) { LOG("[RED] front end: no window for a %dx%d surface", m->a, m->b); return; }
    if (!vkr_front_surface_android(win, m->a, m->b)) LOG("front end: the replay did not take the %dx%d window", m->a, m->b);
    else LOG("front end: window %dx%d", m->a, m->b);
    atomic_store(&g_covered, 0);
    dm_fstep_settle();
}
static void surface_lost(void) {
    atomic_store(&g_covered, 1);
    vkr_front_surface_lost();          // the swapchain is gone before this returns, so the reader's window can go
    if (g_process) fbridge_close();
    dmf_msg r = { .type = DMF_SURFACE_LOST };
    to_app(&r);                        // the app may now let its window go
}
static void resize_apply(const dmf_msg *m) {
    atomic_store(&g_surf_w, m->a); atomic_store(&g_surf_h, m->b);
    if (g_process) surface_apply(m);   // an AImageReader has one size: a new reader, which replaces the replay's surface
    else { vkr_front_resize(m->a, m->b); dm_fstep_settle(); }
}

// The activity's lifecycle, as front_ios.m's scene events: pause (resign active), stop (background), start (foreground), resume (active)
static void focus_apply(int ev) {
    switch (ev) {
        case DMF_FOCUS_RESIGN: dm_movie_active(0); pads_release(); dm_focus_set(2); break;
        case DMF_FOCUS_BACKGROUND:
            if (g_bg) break;
            g_bg = 1; dm_focus_set(3); guest_clock_freeze_for(1, 1); dm_gfx_suspend(1);
            break;
        case DMF_FOCUS_FOREGROUND:
            if (!g_bg) break;   // the first start: nothing to undo
            g_bg = 0; dm_gfx_suspend(0); guest_clock_freeze_for(1, 0); dm_focus_set(2);
            break;
        case DMF_FOCUS_ACTIVE: dm_focus_set(1); dm_movie_active(1); break;
        default: LOG("[RED] front end: focus event %d", ev);
    }
}

// One record from the app, on the control thread (process) or the app's thread (inproc)
void dmf_host_post(const dmf_msg *m) {
    switch (m->type) {
        case DMF_HELLO:
            if (m->a != DMF_VERSION) LOG("[RED] front end: the app speaks version %d, the host %d", m->a, DMF_VERSION);
            atomic_store(&g_app, 1);
            { dmf_msg r = { .type = DMF_HELLO, .a = DMF_VERSION }; to_app(&r); }
            break;
        case DMF_DISPLAY: atomic_store(&g_disp_w, m->a); atomic_store(&g_disp_h, m->b); atomic_store(&g_disp_mhz, m->c); break;
        case DMF_SURFACE: surface_apply(m); break;
        case DMF_SURFACE_LOST: surface_lost(); break;
        case DMF_RESIZE: resize_apply(m); break;
        case DMF_FOCUS:
            if (m->a == DMF_FOCUS_BACKGROUND) atomic_store(&g_covered, 1);
            focus_apply(m->a);
            break;
        case DMF_PAD: pad_apply(m); break;
        case DMF_PAD_GONE: pad_gone(m->a); break;
        case DMF_TOUCH: touch_apply(m); break;
        case DMF_TEXT_ANSWER: case DMF_MESSAGE_ANSWER: answer(m); break;
        case DMF_QUIT: app_gone(); dm_host_shutdown("the app's quit"); break;
        default: LOG("[RED] front end: unknown record %u from the app", m->type);
    }
}
void dmf_host_set_sink(void (*sink)(const dmf_msg *m)) { g_sink = sink; }   // inproc: before dmf_host_main

static void *ctl_thread(void *arg) {   // process: the control socket's records, until the app closes it
    (void)arg;
    for (;;) {
        dmf_msg m; ssize_t n = recv(g_ctl, &m, sizeof m, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (n != (ssize_t)sizeof m) { LOG("[RED] front end: a %zd-byte record from the app (want %zu)", n, sizeof m); continue; }
        dmf_host_post(&m);
    }
    LOG("front end: the app closed its socket");
    app_gone();
    if (g_process) { vkr_front_surface_lost(); fbridge_close(); }
    dm_host_shutdown("the app's end");   // the app is gone (or ended this process): end as at SIGTERM
    return NULL;
}
static int is_socket(int fd) { struct stat st; return fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode); }

void front_run(void (*guest)(void)) {
    const char *net = getenv("DM_NETWORK");
    if (net && !strcmp(net, "lan")) { dm_lan_apply_saved_peers(); dm_lan_discovery_start(); }
    if (!g_sink && is_socket(DMF_FD_CTL) && is_socket(DMF_FD_FRAME)) {
        g_ctl = DMF_FD_CTL; g_process = 1;
        fbridge_init(DMF_FD_FRAME);
        pthread_t th;
        if (pthread_create(&th, NULL, ctl_thread, NULL)) die("front end: cannot start the control thread");
        pthread_detach(th);
        LOG("front end: Android app (process transport)");
    } else if (g_sink) LOG("front end: Android app (in-process transport)");
    else LOG("front end: windowless (no app sockets)");
    guest();
}

void *front_metal_layer(void) { return NULL; }   // no CAMetalLayer: the replay's window comes through vkr_front.h
int front_screen_max_fps(void) { int mhz = atomic_load(&g_disp_mhz); return mhz > 0 ? (mhz + 500) / 1000 : 0; }
int front_screen_capable_fps(void) { return front_screen_max_fps(); }
int front_display_pixels(int *w, int *h) {
    int dw = atomic_load(&g_disp_w), dh = atomic_load(&g_disp_h);
    if (dw <= 0 || dh <= 0) return 0;
    *w = dw; *h = dh; return 1;
}
int front_screen_variable_refresh(void) { return 0; }
void front_screen_match(int fps) { (void)fps; }   // the app could ask for a frame rate (Surface.setFrameRate): not yet
int front_screen_settling(void) { return 0; }
int front_window_covered(void) { return atomic_load(&g_covered); }
int front_fullscreen(void) { return 1; }   // not in front.h: front_mac.m's, for the graphics backend's frame latency. The activity is always full screen
void front_picture_shape(int w, int h) {
    if (w <= 0 || h <= 0) return;
    atomic_store(&g_picture_aspect, (double)w / h);
    dmf_msg m = { .type = DMF_PICTURE_SHAPE, .a = w, .b = h }; to_app(&m);
}
void front_layer_hdr(int mode) { (void)mode; }   // SDR only for now: an HDR swapchain is the replay's and the window's decision
void front_edr_poll(void) {}
void (*front_progress_hook)(const char *title, long done, long total);
void front_progress(const char *title, long done, long total) { (void)title; (void)done; (void)total; }   // no progress screen yet (the replay draws nothing before the first frame)

static void copy_str(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src ? src : ""); }
int front_text_input(const char *title, const char *sub, const char *guide, const char *initial, int max_chars, char *out, int out_cap) {
    dmf_msg q = { .type = DMF_TEXT_ASK, .a = max_chars }, r;
    copy_str(q.name, sizeof q.name, title && *title ? title : sub && *sub ? sub : guide);
    copy_str(q.text, sizeof q.text, initial);
    if (ask(&q, DMF_TEXT_ANSWER, &r)) return -1;
    if (!r.a) return 0;
    r.text[sizeof r.text - 1] = 0;
    snprintf(out, (size_t)out_cap, "%s", r.text);
    return 1;
}
int front_ctrl_support(int min, int max) { (void)min; (void)max; return -1; }   // no prompt yet: the caller answers as the player closing it
int front_user_select(const front_user *users, int count, int allow_create, int allow_skip) {
    (void)users; (void)count; (void)allow_create; (void)allow_skip;
    return FRONT_USER_CANCEL;
}
int front_message(const char *title, const char *text) {
    dmf_msg q = { .type = DMF_MESSAGE_ASK }, r;
    copy_str(q.name, sizeof q.name, title); copy_str(q.text, sizeof q.text, text);
    return ask(&q, DMF_MESSAGE_ANSWER, &r) ? -1 : 1;
}
void front_gpu_lost(void) { die("GPU access revoked: the GPU runs none of this process's work any more"); }
