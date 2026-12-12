// Linux / Android compat (dm/host/linux): the front end (front.h) of the null host, in place of front_mac.m. It is front_mac.m without a window, which is the Mac host's own
// windowless mode (DM_WINDOW unset): the guest runs on the calling thread, there is no layer (front_metal_layer NULL), the screen is not known (0 for its rate, its pixels and
// its variable refresh), nothing is ever settling or covered, the progress screen is not shown, and every applet that needs a window answers as front_mac.m does without one
// (software keyboard -1, controller prompt -1, account picker cancel, error dialog -1); a lost GPU ends the run as there. DM_WINDOW set: there is no window on Linux yet, so
// a [RED] line says so and the game runs windowless. DM_NETWORK=lan starts the LAN discovery first, as front_mac.m does (linux/lan_discovery_linux.c).
// Not here, as on the Mac without a window: controllers (GameController, raw HID; scripted input, DM_KEYS / DM_CTL, is hle_hid.c's and works), haptics, the activity token
// and the windowless task role (DM_WINDOWLESS_ROLE: Mach task policy, macOS only). The web applet's view, the save-failed prompt and the program hand-off keep the host's
// weak defaults (hle_web.c, hle_fs.c, hle_oe.c), which front_mac.m too leaves to them or answers the same way without a window.
#include "dm.h"
#include "front.h"
#include "dm_lan_peers.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Atomic double g_picture_aspect = 16.0 / 9.0;   // front_picture_shape: kept as front_mac.m keeps it; nothing lays the picture out without a window

void front_run(void (*guest)(void)) {
    const char *net = getenv("DM_NETWORK");
    if (net && !strcmp(net, "lan")) {
        dm_lan_apply_saved_peers();
        dm_lan_discovery_start();
    }
    if (getenv("DM_WINDOW")) LOG("[RED] front end: DM_WINDOW is set, but the Linux host has no window yet: running windowless");
    else LOG("front end: windowless");
    guest();
}

void *front_metal_layer(void) { return NULL; }
int front_screen_max_fps(void) { return 0; }
int front_screen_capable_fps(void) { return 0; }
int front_display_pixels(int *w, int *h) { (void)w; (void)h; return 0; }
int front_screen_variable_refresh(void) { return 0; }
void front_screen_match(int fps) { (void)fps; }   // front_mac.m switches only a fullscreen window's screen
int front_screen_settling(void) { return 0; }
int front_window_covered(void) { return 0; }
int front_fullscreen(void) { return 0; }   // not in front.h: front_mac.m's, for the graphics backend's frame latency
void front_picture_shape(int w, int h) { if (w > 0 && h > 0) g_picture_aspect = (double)w / h; }
void front_layer_hdr(int mode) { (void)mode; }   // front_mac.m applies it to its layer; there is none
void front_edr_poll(void) {}                     // no screen, so no EDR headroom to report (mtl_present_edr keeps its SDR default)
void (*front_progress_hook)(const char *title, long done, long total);
void front_progress(const char *title, long done, long total) { (void)title; (void)done; (void)total; }   // front_mac.m: nothing shown without a layer, the hook included

int front_text_input(const char *title, const char *sub, const char *guide, const char *initial, int max_chars, char *out, int out_cap) {
    (void)title; (void)sub; (void)guide; (void)initial; (void)max_chars; (void)out; (void)out_cap;
    return -1;
}
int front_ctrl_support(int min, int max) { (void)min; (void)max; return -1; }
int front_user_select(const front_user *users, int count, int allow_create, int allow_skip) {
    (void)users; (void)count; (void)allow_create; (void)allow_skip;
    return FRONT_USER_CANCEL;
}
int front_message(const char *title, const char *text) { (void)title; (void)text; return -1; }
void front_gpu_lost(void) { die("GPU access revoked: the GPU runs none of this process's work any more"); }
