// The process transport's presenter (README.md, "Process model"): the host's pictures (AHardwareBuffers from its AImageReader, ../host/frame_bridge_android.c) shown on the
// SurfaceView's window through a child surface (ASurfaceControl, API 29), and each one given back (DMF_RELEASE with the compositor's release fence) once a later one replaced it.
// One transaction at a time: a picture that arrives while one is in flight waits, and a newer one replaces it (the waiting one goes back at once with its own acquire fence, so the
// host's GPU work on it is still waited for). So the latest picture is the one shown, and the callbacks come in order.
// C++ only because the NDK's surface_control.h declares ASurfaceTransaction_setGeometry with C++ references; no C++ library is used (built with -fno-exceptions -fno-rtti, linked by clang)
#include "presenter.h"
extern "C" {
#include "../common/dmfront_proto.h"
#include <android/log.h>
#include <android/surface_control.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
}

#define TAG "dmapp"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

typedef struct { int valid, slot, gen, fence; AHardwareBuffer *hb; } frame;
typedef struct { frame f; ASurfaceControl *sc; } done_ctx;

static pthread_mutex_t g_mu;
static int g_fd = -1;
static ANativeWindow *g_win;
static ASurfaceControl *g_sc, *g_sc_dead;   // g_sc_dead: taken off the window while a transaction was in flight; released by its callback
static int g_w, g_h, g_pending;
static frame g_shown, g_held;

static int send_fd(int sock, int fd) {
    char one = 1; struct iovec io = { &one, 1 };
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u; memset(&u, 0, sizeof u);
    struct msghdr mh = {}; mh.msg_iov = &io; mh.msg_iovlen = 1; mh.msg_control = u.b; mh.msg_controllen = sizeof u.b;
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &mh, MSG_NOSIGNAL) == 1 ? 0 : -1;
}
static int recv_fd(int sock) {
    char one; struct iovec io = { &one, 1 };
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr mh = {}; mh.msg_iov = &io; mh.msg_iovlen = 1; mh.msg_control = u.b; mh.msg_controllen = sizeof u.b;
    if (recvmsg(sock, &mh, MSG_CMSG_CLOEXEC) != 1) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    int fd; memcpy(&fd, CMSG_DATA(c), sizeof fd); return fd;
}

// Gives a picture back to the host (fence: when the compositor is done with it; -1 at once). Takes the fence and the buffer reference; f->fence must be -1 (the caller passes
// or closes a fence the picture still holds); with g_mu held
static void give_back(frame *f, int fence) {
    if (!f->valid) { if (fence >= 0) close(fence); return; }
    dmf_msg m = {}; m.type = DMF_RELEASE; m.a = f->slot; m.b = fence >= 0; m.c = f->gen;
    if (send(g_fd, &m, sizeof m, MSG_NOSIGNAL) != (ssize_t)sizeof m || (fence >= 0 && send_fd(g_fd, fence))) LOGE("a release did not reach the host (errno %d)", errno);
    if (fence >= 0) close(fence);
    AHardwareBuffer_release(f->hb);
    memset(f, 0, sizeof *f); f->fence = -1;
}

static void submit(frame *f);
static void on_complete(void *context, ASurfaceTransactionStats *stats) {   // a binder thread
    done_ctx *d = (done_ctx *)context;
    pthread_mutex_lock(&g_mu);
    int rf = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, d->sc);   // the fence of the picture this one replaced
    give_back(&g_shown, rf);
    g_shown = d->f;
    g_pending = 0;
    if (g_sc_dead == d->sc) { ASurfaceControl_release(g_sc_dead); g_sc_dead = NULL; give_back(&g_shown, -1); }
    if (g_held.valid && g_sc) { frame f = g_held; memset(&g_held, 0, sizeof g_held); g_held.fence = -1; submit(&f); }
    pthread_mutex_unlock(&g_mu);
    free(d);
}
static void submit(frame *f) {   // with g_mu held and g_sc set
    AHardwareBuffer_Desc desc; AHardwareBuffer_describe(f->hb, &desc);
    done_ctx *d = (done_ctx *)calloc(1, sizeof *d);
    d->f = *f; d->f.fence = -1; d->sc = g_sc;
    ASurfaceTransaction *t = ASurfaceTransaction_create();
    ASurfaceTransaction_setBuffer(t, g_sc, f->hb, f->fence);   // the transaction takes the acquire fence
    ARect src = { 0, 0, (int32_t)desc.width, (int32_t)desc.height }, dst = { 0, 0, g_w, g_h };
    ASurfaceTransaction_setGeometry(t, g_sc, src, dst, 0);
    ASurfaceTransaction_setBufferTransparency(t, g_sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setVisibility(t, g_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_setOnComplete(t, d, on_complete);
    g_pending = 1;
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
}
static void offer(frame *f) {   // with g_mu held
    if (!g_sc) { int fe = f->fence; f->fence = -1; give_back(f, fe); return; }   // no window: straight back, after the GPU is done with it
    if (g_pending) {
        if (g_held.valid) { int fe = g_held.fence; g_held.fence = -1; give_back(&g_held, fe); }
        g_held = *f; return;
    }
    submit(f);
}

static void *frame_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    for (;;) {
        dmf_msg m; ssize_t n = recv(fd, &m, sizeof m, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (n != (ssize_t)sizeof m || m.type != DMF_FRAME) { LOGE("record %u (%zd bytes) on the frame socket", m.type, n); continue; }
        frame f = {}; f.valid = 1; f.slot = m.a; f.gen = m.c; f.fence = m.b ? recv_fd(fd) : -1;
        if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &f.hb) || !f.hb) { LOGE("a picture without its buffer"); if (f.fence >= 0) close(f.fence); continue; }
        pthread_mutex_lock(&g_mu); offer(&f); pthread_mutex_unlock(&g_mu);
    }
    LOGI("the host closed the frame socket");
    return NULL;
}

extern "C" void presenter_init(int frame_fd) {
    static int once;
    if (!once++) {   // once per process: a later host start keeps the lock (a binder callback of the last one may still hold it)
        pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_mu, &a);
        g_shown.fence = g_held.fence = -1;
    }
    pthread_mutex_lock(&g_mu);
    if (g_fd >= 0) close(g_fd);   // the last host's socket
    g_fd = frame_fd;
    pthread_mutex_unlock(&g_mu);
    pthread_t th;
    if (!pthread_create(&th, NULL, frame_thread, (void *)(intptr_t)frame_fd)) pthread_detach(th);
    else LOGE("cannot start the frame thread");
}

extern "C" void presenter_window(ANativeWindow *win, int w, int h) {
    pthread_mutex_lock(&g_mu);
    if (g_sc) {   // the old child surface leaves the window; its buffers go back
        ASurfaceTransaction *t = ASurfaceTransaction_create();
        ASurfaceTransaction_reparent(t, g_sc, NULL);
        ASurfaceTransaction_apply(t); ASurfaceTransaction_delete(t);
        if (g_pending) g_sc_dead = g_sc;   // its callback releases it
        else { ASurfaceControl_release(g_sc); give_back(&g_shown, -1); }
        g_sc = NULL;
        if (g_held.valid) { int fe = g_held.fence; g_held.fence = -1; give_back(&g_held, fe); }
    }
    if (g_win) { ANativeWindow_release(g_win); g_win = NULL; }
    if (win) {
        g_sc = ASurfaceControl_createFromWindow(win, "dmhost picture");
        if (!g_sc) LOGE("ASurfaceControl_createFromWindow failed");
        else { ANativeWindow_acquire(win); g_win = win; g_w = w; g_h = h; }
    }
    pthread_mutex_unlock(&g_mu);
}

extern "C" void presenter_size(int w, int h) {
    pthread_mutex_lock(&g_mu); g_w = w; g_h = h; pthread_mutex_unlock(&g_mu);
}
