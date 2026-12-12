// The process transport's pictures (README.md, "Process model"). The host runs in a process of its own, which has no window: Android hands a SurfaceView's window only to the
// app's process. So the replay presents into this process's AImageReader (NdkImageReader.h), with an ordinary swapchain on the reader's ANativeWindow, and every picture the
// reader receives goes to the app over the frame socket: a DMF_FRAME record, the GPU's fence (SCM_RIGHTS), then the picture's AHardwareBuffer
// (AHardwareBuffer_sendHandleToUnixSocket). The app shows it on its window (ASurfaceControl, native/app/presenter.cpp) and sends DMF_RELEASE with the compositor's release fence
// when it is off screen; the image then goes back to the reader (AImage_deleteAsync), so the swapchain can draw into it again. Nothing is copied.
// The reader holds FB_IMAGES pictures: the swapchain draws into those the reader does not hold, so with the app holding two (one shown, one waiting) the replay still has one or two to
// draw into, and a slow compositor holds the replay back (a picture comes back only when it is off screen): the pacing is the display's.
// A reader has one size: a new window size is a new reader (front_android.c resize_apply). Pictures and releases carry the reader's generation, so a release of a picture of a closed
// reader is only closed.
#include "dm.h"
#include "dmfront_proto.h"
#include "frame_bridge_android.h"
#include <android/hardware_buffer.h>
#include <errno.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define FB_IMAGES 4

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_fd = -1;
static AImageReader *g_reader;
static int g_gen;
static AImage *g_img[FB_IMAGES];

static int send_fd(int sock, int fd) {
    char one = 1; struct iovec io = { &one, 1 };
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u; memset(&u, 0, sizeof u);
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &mh, MSG_NOSIGNAL) == 1 ? 0 : -1;
}
static int recv_fd(int sock) {
    char one; struct iovec io = { &one, 1 };
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    if (recvmsg(sock, &mh, MSG_CMSG_CLOEXEC) != 1) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    int fd; memcpy(&fd, CMSG_DATA(c), sizeof fd); return fd;
}

// Takes every picture the reader has ready and sends it; with g_mu held
static void pump_locked(void) {
    while (g_reader && g_fd >= 0) {
        int slot = -1;
        for (int k = 0; k < FB_IMAGES; k++) if (!g_img[k]) { slot = k; break; }
        if (slot < 0) return;   // the app holds them all: the next release pumps again
        AImage *img = NULL; int fence = -1;
        media_status_t st = AImageReader_acquireNextImageAsync(g_reader, &img, &fence);
        if (st == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE || st == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) return;
        if (st != AMEDIA_OK) { LOG("[RED] frame bridge: AImageReader_acquireNextImageAsync failed (%d)", (int)st); return; }
        AHardwareBuffer *hb = NULL;
        if (AImage_getHardwareBuffer(img, &hb) != AMEDIA_OK || !hb) {
            LOG("[RED] frame bridge: a picture without an AHardwareBuffer"); AImage_deleteAsync(img, fence); continue;
        }
        g_img[slot] = img;
        dmf_msg m = { .type = DMF_FRAME, .a = slot, .b = fence >= 0, .c = g_gen };
        int ok = send(g_fd, &m, sizeof m, MSG_NOSIGNAL) == (ssize_t)sizeof m && (fence < 0 || !send_fd(g_fd, fence)) && !AHardwareBuffer_sendHandleToUnixSocket(hb, g_fd);
        if (fence >= 0) close(fence);
        if (!ok) {   // the app is gone (its end closes this process too)
            LOG("[RED] frame bridge: a picture was not sent (errno %d)", errno);
            g_img[slot] = NULL; AImage_delete(img); return;
        }
    }
}
static void on_image(void *ctx, AImageReader *r) {   // the reader's own thread
    (void)ctx;
    pthread_mutex_lock(&g_mu);
    if (r == g_reader) pump_locked();
    pthread_mutex_unlock(&g_mu);
}

static void *release_thread(void *arg) {   // the app's DMF_RELEASE records, until it closes the socket
    (void)arg;
    for (;;) {
        dmf_msg m; ssize_t n = recv(g_fd, &m, sizeof m, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (n != (ssize_t)sizeof m || m.type != DMF_RELEASE) { LOG("[RED] frame bridge: record %u (%zd bytes) on the frame socket", m.type, n); continue; }
        int fence = m.b ? recv_fd(g_fd) : -1;
        pthread_mutex_lock(&g_mu);
        if (m.c == g_gen && m.a >= 0 && m.a < FB_IMAGES && g_img[m.a]) {
            AImage_deleteAsync(g_img[m.a], fence);   // takes the fence: the reader waits for it before the swapchain gets the image back
            g_img[m.a] = NULL; fence = -1;
            pump_locked();
        }
        pthread_mutex_unlock(&g_mu);
        if (fence >= 0) close(fence);
    }
    LOG("front end: the app closed the frame socket");
    return NULL;
}

void fbridge_init(int frame_fd) {
    g_fd = frame_fd;
    pthread_t th;
    if (pthread_create(&th, NULL, release_thread, NULL)) die("frame bridge: cannot start the release thread");
    pthread_detach(th);
}

void fbridge_close(void) {
    pthread_mutex_lock(&g_mu);
    AImageReader *r = g_reader; g_reader = NULL; g_gen++;
    memset(g_img, 0, sizeof g_img);   // AImageReader_delete returns the images still held; the app keeps its own references to their buffers
    pthread_mutex_unlock(&g_mu);
    if (r) AImageReader_delete(r);    // outside g_mu: it waits for a listener call in progress, which takes g_mu
}

void *fbridge_open(int width, int height) {
    fbridge_close();
    if (width <= 0 || height <= 0) return NULL;
    AImageReader *r = NULL;
    // RGBA_8888: the format of an 8-bit swapchain (VK_FORMAT_R8G8B8A8_UNORM or _SRGB); the reader refuses a picture of another format. The app's compositor samples or overlays it
    media_status_t st = AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_RGBA_8888,
                                                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY, FB_IMAGES, &r);
    if (st != AMEDIA_OK || !r) { LOG("[RED] frame bridge: AImageReader_newWithUsage %dx%d failed (%d)", width, height, (int)st); return NULL; }
    AImageReader_ImageListener l = { .context = NULL, .onImageAvailable = on_image };
    ANativeWindow *win = NULL;
    if (AImageReader_setImageListener(r, &l) != AMEDIA_OK || AImageReader_getWindow(r, &win) != AMEDIA_OK || !win) {
        LOG("[RED] frame bridge: the %dx%d reader has no window", width, height); AImageReader_delete(r); return NULL;
    }
    pthread_mutex_lock(&g_mu); g_reader = r; pthread_mutex_unlock(&g_mu);
    LOG("frame bridge: reader %dx%d, %d images (generation %d)", width, height, FB_IMAGES, g_gen);
    return win;
}
