// libdmapp.so: the app's native library (JNI for nxnative.android.NativeHost). It starts the host and carries the activity's records to it (../common/dmfront_proto.h), in one of
// the two transports README.md ("Process model") describes, chosen when it is built (Makefile TRANSPORT):
//   process (default)  the host is the dmhost executable, packaged as lib/arm64-v8a/libdmhost.so and run from the app's native library folder as a child process: fork, the two
//                      sockets at fd DMF_FD_CTL / DMF_FD_FRAME, stdout and stderr into the log, exec. Its pictures come back over the frame socket (presenter.cpp).
//   inproc (-DDMAPP_INPROC)  the host is libdmhost.so, a shared library (main built as dm_main): dlopen'ed, its main run on a thread of 64 MiB stack as the iOS app runs it,
//                      the records handed to dmf_host_post() by direct call, the ANativeWindow* itself in DMF_SURFACE.
// Records the host sends the app (questions, the picture's shape) and the host's end reach Java on one thread of this library's (NativeHost.onHostEvent), never on a host thread.
#include "../common/dmfront_proto.h"
#include "presenter.h"
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define TAG "dmapp"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define DMAPP_EXITED 1000   // app-internal event for Java: the host ended (a = its exit status, or 128 + the signal)

static JavaVM *g_vm;
static jclass g_cls;
static jmethodID g_on_event;
static int g_started;
static int g_ctl = -1;          // the app's end of the control socket (process), or of the event pair the host's sink writes to (inproc)
#ifndef DMAPP_INPROC
static pid_t g_child;
#endif
#ifdef DMAPP_INPROC
static void (*h_post)(const dmf_msg *);
static ANativeWindow *g_win;    // the window the host presents to, held until DMF_SURFACE_LOST returned
static int g_sink_fd = -1;      // the host's end of the event pair
#endif

jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    g_vm = vm;
    JNIEnv *env;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    jclass c = (*env)->FindClass(env, "nxnative/android/NativeHost");
    if (!c) return JNI_ERR;
    g_cls = (*env)->NewGlobalRef(env, c);
    g_on_event = (*env)->GetStaticMethodID(env, c, "onHostEvent", "(III[B[B)V");
    return g_on_event ? JNI_VERSION_1_6 : JNI_ERR;
}

static void post(const dmf_msg *m) {
#ifdef DMAPP_INPROC
    if (h_post) h_post(m);
#else
    if (g_ctl >= 0 && send(g_ctl, m, sizeof *m, MSG_NOSIGNAL) != (ssize_t)sizeof *m) LOGE("record %u not sent (errno %d)", m->type, errno);
#endif
}

static jbyteArray bytes(JNIEnv *env, const char *s, size_t cap) {   // UTF-8 as bytes: Java decodes it (NewStringUTF takes modified UTF-8 only)
    size_t n = strnlen(s, cap);
    jbyteArray a = (*env)->NewByteArray(env, (jsize)n);
    if (a) (*env)->SetByteArrayRegion(env, a, 0, (jsize)n, (const jbyte *)s);
    return a;
}
static void to_java(JNIEnv *env, const dmf_msg *m) {
    jbyteArray name = bytes(env, m->name, sizeof m->name), text = bytes(env, m->text, sizeof m->text);
    (*env)->CallStaticVoidMethod(env, g_cls, g_on_event, (jint)m->type, (jint)m->a, (jint)m->b, name, text);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionDescribe(env); (*env)->ExceptionClear(env); }
    (*env)->DeleteLocalRef(env, name); (*env)->DeleteLocalRef(env, text);
}
static void *event_thread(void *arg) {   // the host's records, then its end
    (void)arg;
    JNIEnv *env;
    if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK) { LOGE("cannot attach the event thread"); return NULL; }
    for (;;) {
        dmf_msg m; ssize_t n = recv(g_ctl, &m, sizeof m, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (n == (ssize_t)sizeof m) to_java(env, &m);
    }
    int code = 0;
#ifndef DMAPP_INPROC
    int st = 0;
    while (waitpid(g_child, &st, 0) < 0 && errno == EINTR) {}
    code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
    LOGI("the host ended (status %d)", code);
    close(g_ctl); g_ctl = -1; g_child = 0;
    __atomic_store_n(&g_started, 0, __ATOMIC_SEQ_CST);   // Play may start it again
#endif
    dmf_msg e = { .type = DMAPP_EXITED, .a = code };
    to_java(env, &e);
    (*g_vm)->DetachCurrentThread(g_vm);
    return NULL;
}
static void start_event_thread(void) {
    pthread_t th;
    if (!pthread_create(&th, NULL, event_thread, NULL)) pthread_detach(th);
    else LOGE("cannot start the event thread");
}

// Java's String[] as a NULL-terminated array of strdup'ed C strings
static char **strings(JNIEnv *env, jobjectArray a, int extra) {
    jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
    char **out = calloc((size_t)n + (size_t)extra + 1, sizeof *out);
    for (jsize i = 0; i < n; i++) {
        jstring s = (*env)->GetObjectArrayElement(env, a, i);
        const char *c = (*env)->GetStringUTFChars(env, s, NULL);
        out[i] = strdup(c);
        (*env)->ReleaseStringUTFChars(env, s, c); (*env)->DeleteLocalRef(env, s);
    }
    return out;
}

#ifndef DMAPP_INPROC
extern char **environ;
static int high_fd(int fd) { int h = fcntl(fd, F_DUPFD_CLOEXEC, 10); close(fd); return h; }   // above the child's fixed numbers, so its dup2 onto them always copies
static int start_process(const char *exe, char **argv, char **envp, const char *cwd, const char *log) {
    int ctl[2], frm[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ctl) || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, frm)) { LOGE("socketpair: %s", strerror(errno)); return -1; }
    ctl[1] = high_fd(ctl[1]); frm[1] = high_fd(frm[1]);
    int logfd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (logfd < 0) { LOGE("%s: %s", log, strerror(errno)); return -1; }
    logfd = high_fd(logfd);
    int devnull = high_fd(open("/dev/null", O_RDONLY | O_CLOEXEC));
    // The environment: the app's own (ANDROID_ROOT, ANDROID_DATA, ...), then the launcher's entries, which replace an inherited one of the same name
    int ne = 0; while (environ[ne]) ne++;
    int nx = 0; while (envp[nx]) nx++;
    char **ev = calloc((size_t)(ne + nx + 1), sizeof *ev); int k = 0;
    for (int i = 0; i < ne; i++) {
        size_t l = strcspn(environ[i], "="); int replaced = 0;
        for (int j = 0; j < nx && !replaced; j++) replaced = !strncmp(envp[j], environ[i], l + 1);
        if (!replaced) ev[k++] = environ[i];
    }
    for (int j = 0; j < nx; j++) ev[k++] = envp[j];
    pid_t pid = fork();
    if (pid < 0) { LOGE("fork: %s", strerror(errno)); return -1; }
    if (pid == 0) {   // the child: async-signal-safe calls only, until exec
        prctl(PR_SET_PDEATHSIG, SIGTERM);   // the app's process gone: the host's graceful exit (dm_term_install)
        if (chdir(cwd) || dup2(devnull, 0) < 0 || dup2(logfd, 1) < 0 || dup2(logfd, 2) < 0 || dup2(ctl[1], DMF_FD_CTL) < 0 || dup2(frm[1], DMF_FD_FRAME) < 0) _exit(126);
        execve(exe, argv, ev);
        _exit(127);
    }
    close(ctl[1]); close(frm[1]); close(logfd); close(devnull); free(ev);
    g_child = pid; g_ctl = ctl[0];
    presenter_init(frm[0]);
    start_event_thread();
    LOGI("host started: pid %d", (int)pid);
    return 0;
}
#else
static void sink(const dmf_msg *m) {   // a host thread: on to the event thread
    if (send(g_sink_fd, m, sizeof *m, MSG_NOSIGNAL) != (ssize_t)sizeof *m) LOGE("event %u lost", m->type);
}
typedef struct { int (*main)(int, char **); int argc; char **argv; } host_run;
static void *host_thread(void *arg) {
    host_run *r = arg;
    int rc = r->main(r->argc, r->argv);
    LOGI("the host's main returned %d", rc);
    close(g_sink_fd);   // the event thread sees the end
    return NULL;
}
static int start_inproc(const char *lib, char **argv, char **envp, const char *cwd, const char *log) {
    void *h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
    if (!h) { LOGE("dlopen %s: %s", lib, dlerror()); return -1; }
    int (*dm_main)(int, char **) = (int (*)(int, char **))dlsym(h, "dm_main");
    void (*set_sink)(void (*)(const dmf_msg *)) = (void (*)(void (*)(const dmf_msg *)))dlsym(h, "dmf_host_set_sink");
    h_post = (void (*)(const dmf_msg *))dlsym(h, "dmf_host_post");
    if (!dm_main || !set_sink || !h_post) { LOGE("%s lacks dm_main, dmf_host_set_sink or dmf_host_post", lib); return -1; }
    int ev[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ev)) return -1;
    g_ctl = ev[0]; g_sink_fd = ev[1];
    for (int i = 0; envp[i]; i++) { char *eq = strchr(envp[i], '='); if (eq) { *eq = 0; setenv(envp[i], eq + 1, 1); *eq = '='; } }
    if (chdir(cwd)) LOGE("chdir %s: %s", cwd, strerror(errno));
    if (!freopen(log, "w", stderr)) LOGE("%s: %s", log, strerror(errno)); else setvbuf(stderr, NULL, _IOLBF, 0);
    set_sink(sink);
    start_event_thread();
    static host_run r; r.main = dm_main; r.argv = argv; while (argv[r.argc]) r.argc++;
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &a, host_thread, &r)) { LOGE("cannot start the host thread"); return -1; }
    pthread_detach(th);
    return 0;
}
#endif

JNIEXPORT jint JNICALL Java_nxnative_android_NativeHost_start(JNIEnv *env, jclass c, jstring jhost, jobjectArray jargs, jobjectArray jenv, jstring jcwd, jstring jlog) {
    (void)c;
    if (g_started) return 0;
    const char *host = (*env)->GetStringUTFChars(env, jhost, NULL), *cwd = (*env)->GetStringUTFChars(env, jcwd, NULL), *log = (*env)->GetStringUTFChars(env, jlog, NULL);
    char **argv = strings(env, jargs, 0), **envp = strings(env, jenv, 0);
#ifdef DMAPP_INPROC
    int rc = start_inproc(host, argv, envp, cwd, log);
#else
    int rc = start_process(host, argv, envp, cwd, log);
#endif
    (*env)->ReleaseStringUTFChars(env, jhost, host); (*env)->ReleaseStringUTFChars(env, jcwd, cwd); (*env)->ReleaseStringUTFChars(env, jlog, log);
    if (rc) return rc;
    g_started = 1;
    dmf_msg m = { .type = DMF_HELLO, .a = DMF_VERSION }; post(&m);
    return 0;
}

JNIEXPORT jint JNICALL Java_nxnative_android_NativeHost_transport(JNIEnv *env, jclass c) {   // 0 process, 1 inproc: what the activity tells the player and the log
    (void)env; (void)c;
#ifdef DMAPP_INPROC
    return 1;
#else
    return 0;
#endif
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_display(JNIEnv *env, jclass c, jint w, jint h, jint mhz) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_DISPLAY, .a = w, .b = h, .c = mhz }; post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_surface(JNIEnv *env, jclass c, jobject surface, jint w, jint h) {
    (void)c;
    ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
    if (!win) { LOGE("no window for the surface"); return; }
    dmf_msg m = { .type = DMF_SURFACE, .a = w, .b = h };
#ifdef DMAPP_INPROC
    if (g_win) ANativeWindow_release(g_win);
    g_win = win; m.win = (uint64_t)(uintptr_t)win;
    post(&m);
#else
    presenter_window(win, w, h);   // takes its own reference
    ANativeWindow_release(win);
    post(&m);
#endif
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_surfaceLost(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_SURFACE_LOST };
    post(&m);   // inproc: returns once the replay no longer presents to the window
#ifdef DMAPP_INPROC
    if (g_win) { ANativeWindow_release(g_win); g_win = NULL; }
#else
    presenter_window(NULL, 0, 0);
#endif
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_resize(JNIEnv *env, jclass c, jint w, jint h) {
    (void)env; (void)c;
#ifndef DMAPP_INPROC
    presenter_size(w, h);   // the same child surface, scaled to the new size; the host makes a reader of that size
#endif
    dmf_msg m = { .type = DMF_RESIZE, .a = w, .b = h }; post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_focus(JNIEnv *env, jclass c, jint ev) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_FOCUS, .a = ev }; post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_pad(JNIEnv *env, jclass c, jint device, jlong buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jboolean nintendo, jbyteArray name) {
    (void)c;
    dmf_msg m = { .type = DMF_PAD, .a = device, .c = nintendo ? 1 : 0, .buttons = (uint64_t)buttons, .f = { lx, ly, rx, ry } };
    if (name) {
        jsize n = (*env)->GetArrayLength(env, name); if (n > (jsize)sizeof m.name - 1) n = (jsize)sizeof m.name - 1;
        (*env)->GetByteArrayRegion(env, name, 0, n, (jbyte *)m.name);
    }
    post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_padGone(JNIEnv *env, jclass c, jint device) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_PAD_GONE, .a = device }; post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_touch(JNIEnv *env, jclass c, jint n, jintArray ids, jfloatArray xs, jfloatArray ys) {
    (void)c;
    dmf_msg m = { .type = DMF_TOUCH };
    if (n > DMF_TOUCH_MAX) n = DMF_TOUCH_MAX;
    if (n > 0) {
        jint id[DMF_TOUCH_MAX]; jfloat x[DMF_TOUCH_MAX], y[DMF_TOUCH_MAX];
        (*env)->GetIntArrayRegion(env, ids, 0, n, id); (*env)->GetFloatArrayRegion(env, xs, 0, n, x); (*env)->GetFloatArrayRegion(env, ys, 0, n, y);
        for (int i = 0; i < n; i++) m.pt[i] = (dmf_point){ id[i], x[i], y[i] };
        m.n = n;
    }
    post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_answerText(JNIEnv *env, jclass c, jboolean ok, jbyteArray text) {
    (void)c;
    dmf_msg m = { .type = DMF_TEXT_ANSWER, .a = ok ? 1 : 0 };
    if (text) {
        jsize n = (*env)->GetArrayLength(env, text); if (n > (jsize)sizeof m.text - 1) n = (jsize)sizeof m.text - 1;
        (*env)->GetByteArrayRegion(env, text, 0, n, (jbyte *)m.text);
    }
    post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_answerMessage(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_MESSAGE_ANSWER, .a = 1 }; post(&m);
}

JNIEXPORT void JNICALL Java_nxnative_android_NativeHost_quit(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    dmf_msg m = { .type = DMF_QUIT }; post(&m);   // the host's graceful exit (inproc: the app's process ends with it)
}
