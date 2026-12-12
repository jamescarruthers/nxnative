// Linux / Android compat (dm/host/linux): the libdispatch subset of include/dispatch/dispatch.h on pthreads. Never part of an Apple build.
#include "dm_linux_compat.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>

enum { OBJ_QUEUE = 0x51, OBJ_SEMA = 0x53, OBJ_SOURCE = 0x55 };
typedef struct { int kind; _Atomic int refs; } obj_hdr;
typedef struct item { dispatch_function_t fn; void *ctx; struct item *next; _Atomic int *done; } item;
struct dm_dispatch_queue_attr { int concurrent; };
const struct dm_dispatch_queue_attr dm_dispatch_queue_concurrent = {1};
struct dm_dispatch_queue {
    obj_hdr h; char label[64]; int concurrent, global; qos_class_t qos;
    pthread_mutex_t mu; pthread_cond_t cv;
    item *head, *tail;
    int workers, idle;   // serial: workers is 0 or 1
};
struct dm_dispatch_semaphore { obj_hdr h; pthread_mutex_t mu; pthread_cond_t cv; intptr_t value; unsigned waiters; };

static uint64_t mono_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static void abs_ts(uint64_t ns, struct timespec *ts) { ts->tv_sec = (time_t)(ns / 1000000000ull); ts->tv_nsec = (long)(ns % 1000000000ull); }
static void cond_init_mono(pthread_cond_t *c) { pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC); pthread_cond_init(c, &a); pthread_condattr_destroy(&a); }

dispatch_time_t dispatch_time(dispatch_time_t when, int64_t delta) {
    if (when == DISPATCH_TIME_FOREVER) return DISPATCH_TIME_FOREVER;
    uint64_t base = when == DISPATCH_TIME_NOW ? mono_ns() : when;
    if (delta < 0) return (uint64_t)-delta > base ? 1 : base + (uint64_t)delta;
    return base > DISPATCH_TIME_FOREVER - 1 - (uint64_t)delta ? DISPATCH_TIME_FOREVER - 1 : base + (uint64_t)delta;
}

// ---- queues ----
static dispatch_queue_t queue_new(const char *label, int concurrent, int global, qos_class_t qos) {
    dispatch_queue_t q = calloc(1, sizeof *q);
    if (!q) abort();
    q->h.kind = OBJ_QUEUE; atomic_store(&q->h.refs, 1);
    snprintf(q->label, sizeof q->label, "%s", label ? label : "");
    q->concurrent = concurrent; q->global = global; q->qos = qos;
    pthread_mutex_init(&q->mu, NULL); cond_init_mono(&q->cv);
    return q;
}
static void queue_free(dispatch_queue_t q) { pthread_mutex_destroy(&q->mu); pthread_cond_destroy(&q->cv); free(q); }
dispatch_queue_t dispatch_queue_create(const char *label, dispatch_queue_attr_t attr) { return queue_new(label, attr && attr->concurrent, 0, QOS_CLASS_UNSPECIFIED); }
dispatch_queue_t dispatch_get_global_queue(intptr_t id, uintptr_t flags) {
    (void)flags;
    static dispatch_queue_t g[6]; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    qos_class_t q = id == DISPATCH_QUEUE_PRIORITY_HIGH ? QOS_CLASS_USER_INITIATED : id == DISPATCH_QUEUE_PRIORITY_LOW ? QOS_CLASS_UTILITY :
                    id == DISPATCH_QUEUE_PRIORITY_BACKGROUND ? QOS_CLASS_BACKGROUND : id == DISPATCH_QUEUE_PRIORITY_DEFAULT ? QOS_CLASS_DEFAULT : (qos_class_t)id;
    int k = q == QOS_CLASS_USER_INTERACTIVE ? 0 : q == QOS_CLASS_USER_INITIATED ? 1 : q == QOS_CLASS_UTILITY ? 3 : q == QOS_CLASS_BACKGROUND ? 4 : 2;
    pthread_mutex_lock(&mu);
    if (!g[k]) { char l[48]; snprintf(l, sizeof l, "com.apple.root.qos-%#x", q); g[k] = queue_new(l, 1, 1, q); atomic_store(&g[k]->h.refs, 1 << 30); }
    pthread_mutex_unlock(&mu);
    return g[k];
}
static void *worker(void *arg) {
    dispatch_queue_t q = arg;
    char nm[16]; snprintf(nm, sizeof nm, "%s", q->label); pthread_setname_np(nm);
    if (q->qos != QOS_CLASS_UNSPECIFIED) pthread_set_qos_class_self_np(q->qos, 0);
    pthread_mutex_lock(&q->mu);
    for (;;) {
        item *it = q->head;
        if (!it) {
            if (!q->concurrent) break;   // serial: a new worker starts with the next item
            q->idle++;
            uint64_t dl = mono_ns() + 5000000000ull; struct timespec ts; abs_ts(dl, &ts);
            int r = 0; while (!q->head && r != ETIMEDOUT) r = pthread_cond_timedwait(&q->cv, &q->mu, &ts);
            q->idle--;
            if (!q->head) break;          // idle for 5 s: this worker ends
            continue;
        }
        q->head = it->next; if (!q->head) q->tail = NULL;
        pthread_mutex_unlock(&q->mu);
        it->fn(it->ctx);
        if (it->done) { atomic_store(it->done, 1); syscall(SYS_futex, (int *)it->done, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }
        free(it);
        pthread_mutex_lock(&q->mu);
    }
    q->workers--;
    int gone = !q->workers && !q->head && !q->global && atomic_load(&q->h.refs) == 0;
    pthread_mutex_unlock(&q->mu);
    if (gone) queue_free(q);
    return NULL;
}
static void enqueue(dispatch_queue_t q, item *it) {
    pthread_mutex_lock(&q->mu);
    if (q->tail) q->tail->next = it; else q->head = it;
    q->tail = it;
    int start = q->concurrent ? (!q->idle && q->workers < 64) : !q->workers;
    if (q->concurrent && q->idle) pthread_cond_signal(&q->cv);
    if (start) {
        pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, worker, q)) { pthread_mutex_unlock(&q->mu); fprintf(stderr, "[dm] FATAL dispatch: cannot start a worker for %s\n", q->label); abort(); }
        pthread_attr_destroy(&a);
        q->workers++;
    }
    pthread_mutex_unlock(&q->mu);
}
void dispatch_async_f(dispatch_queue_t q, void *ctx, dispatch_function_t fn) {
    item *it = calloc(1, sizeof *it); if (!it) abort();
    it->fn = fn; it->ctx = ctx; enqueue(q, it);
}
void dispatch_sync_f(dispatch_queue_t q, void *ctx, dispatch_function_t fn) {
    if (q->concurrent) { fn(ctx); return; }   // as GCD: on the calling thread, at once
    _Atomic int done = 0;
    item *it = calloc(1, sizeof *it); if (!it) abort();
    it->fn = fn; it->ctx = ctx; it->done = &done; enqueue(q, it);
    while (!atomic_load(&done)) syscall(SYS_futex, (int *)&done, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);   // after every item before it (from the queue itself it deadlocks, as in GCD)
}
void dispatch_once_f(dispatch_once_t *pred, void *ctx, dispatch_function_t fn) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (__atomic_load_n(pred, __ATOMIC_ACQUIRE) == ~0l) return;
    pthread_mutex_lock(&mu);
    if (*pred != ~0l) { fn(ctx); __atomic_store_n(pred, ~0l, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&mu);
}

// ---- dispatch_after_f: one timer thread, items in deadline order ----
typedef struct timed { uint64_t when; dispatch_queue_t q; void *ctx; dispatch_function_t fn; struct timed *next; } timed;
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_tcv; static timed *g_timed; static int g_tstarted;
static void *timer_main(void *arg) {
    (void)arg; pthread_setname_np("dispatch-timer");
    pthread_mutex_lock(&g_tmu);
    for (;;) {
        if (!g_timed) { pthread_cond_wait(&g_tcv, &g_tmu); continue; }
        uint64_t now = mono_ns();
        if (g_timed->when > now) { struct timespec ts; abs_ts(g_timed->when, &ts); pthread_cond_timedwait(&g_tcv, &g_tmu, &ts); continue; }
        timed *t = g_timed; g_timed = t->next;
        pthread_mutex_unlock(&g_tmu);
        dispatch_async_f(t->q, t->ctx, t->fn); free(t);
        pthread_mutex_lock(&g_tmu);
    }
    return NULL;
}
void dispatch_after_f(dispatch_time_t when, dispatch_queue_t q, void *ctx, dispatch_function_t fn) {
    if (when == DISPATCH_TIME_FOREVER) return;   // never, as GCD
    timed *t = calloc(1, sizeof *t); if (!t) abort();
    t->when = when == DISPATCH_TIME_NOW ? mono_ns() : when; t->q = q; t->ctx = ctx; t->fn = fn;
    pthread_mutex_lock(&g_tmu);
    if (!g_tstarted) { cond_init_mono(&g_tcv); pthread_t th; if (pthread_create(&th, NULL, timer_main, NULL)) abort(); pthread_detach(th); g_tstarted = 1; }
    timed **p = &g_timed; while (*p && (*p)->when <= t->when) p = &(*p)->next;
    t->next = *p; *p = t;
    pthread_cond_signal(&g_tcv);
    pthread_mutex_unlock(&g_tmu);
}

// ---- semaphores ----
dispatch_semaphore_t dispatch_semaphore_create(intptr_t value) {
    if (value < 0) return NULL;
    dispatch_semaphore_t s = calloc(1, sizeof *s); if (!s) abort();
    s->h.kind = OBJ_SEMA; atomic_store(&s->h.refs, 1); s->value = value;
    pthread_mutex_init(&s->mu, NULL); cond_init_mono(&s->cv);
    return s;
}
intptr_t dispatch_semaphore_wait(dispatch_semaphore_t s, dispatch_time_t timeout) {
    pthread_mutex_lock(&s->mu);
    s->waiters++;
    int r = 0;
    while (s->value <= 0) {
        if (timeout == DISPATCH_TIME_FOREVER) pthread_cond_wait(&s->cv, &s->mu);
        else {
            uint64_t dl = timeout == DISPATCH_TIME_NOW ? 0 : timeout;
            if (mono_ns() >= dl) { r = 1; break; }
            struct timespec ts; abs_ts(dl, &ts); pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        }
    }
    s->waiters--;
    if (!r) s->value--;
    pthread_mutex_unlock(&s->mu);
    return r ? -1 /* KERN_OPERATION_TIMED_OUT's sign: nonzero */ : 0;
}
intptr_t dispatch_semaphore_signal(dispatch_semaphore_t s) {
    pthread_mutex_lock(&s->mu);
    s->value++;
    int woke = s->waiters > 0;
    if (woke) pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return woke;
}

// ---- sources ----
struct dm_dispatch_source_type { int timer; };
const struct dm_dispatch_source_type dm_dispatch_source_type_timer = {1}, dm_dispatch_source_type_signal = {0};
struct dm_dispatch_source {
    obj_hdr h; int timer, sig; dispatch_queue_t q;
    dispatch_function_t handler; void *ctx;
    void *block;                     // a handler set in block form (Block_copy'd), called through block_call
    _Atomic int cancelled, resumed; _Atomic unsigned gen;   // gen: a set_timer starts a new chain of fires; an older one stops at its next fire
    pthread_mutex_t mu; uint64_t start, interval;
};
static void source_call(dispatch_source_t s) {
    if (atomic_load(&s->cancelled)) return;
    pthread_mutex_lock(&s->mu); dispatch_function_t fn = s->handler; void *ctx = s->block ? s->block : s->ctx; pthread_mutex_unlock(&s->mu);
    if (fn) fn(ctx);   // a block handler is called with itself (block_call), a function with the source's context
}
dispatch_source_t dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask, dispatch_queue_t q) {
    (void)mask;
    if (!type || (!type->timer && (handle == 0 || handle >= 65))) return NULL;
    dispatch_source_t s = calloc(1, sizeof *s); if (!s) abort();
    s->h.kind = OBJ_SOURCE; atomic_store(&s->h.refs, 1); s->timer = type->timer; s->sig = (int)handle;
    s->q = q ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    pthread_mutex_init(&s->mu, NULL); s->start = DISPATCH_TIME_FOREVER; s->interval = DISPATCH_TIME_FOREVER;
    return s;
}
void dispatch_source_set_event_handler_f(dispatch_source_t s, dispatch_function_t handler) { pthread_mutex_lock(&s->mu); s->handler = handler; s->block = NULL; pthread_mutex_unlock(&s->mu); }
void dispatch_source_cancel(dispatch_source_t s) { atomic_store(&s->cancelled, 1); }
intptr_t dispatch_source_testcancel(dispatch_source_t s) { return atomic_load(&s->cancelled); }
void dm_dispatch_set_context(void *o, void *ctx) {
    obj_hdr *h = o;
    if (h->kind != OBJ_SOURCE) { fprintf(stderr, "[dm] [RED] linux: dispatch_set_context on a queue or semaphore is not implemented\n"); return; }
    dispatch_source_t s = o; pthread_mutex_lock(&s->mu); s->ctx = ctx; pthread_mutex_unlock(&s->mu);
}

// timers: each fire runs on the source's queue and arms the next one (a timer fires again only after its handler: GCD coalesces fires the same way)
typedef struct { dispatch_source_t s; unsigned gen; uint64_t due; } fire_t;
static void timer_arm(dispatch_source_t s, unsigned gen, uint64_t due);
static void timer_fire(void *arg) {
    fire_t *f = arg; dispatch_source_t s = f->s; unsigned gen = f->gen; uint64_t due = f->due; free(f);
    if (atomic_load(&s->cancelled) || atomic_load(&s->gen) != gen) return;
    source_call(s);
    pthread_mutex_lock(&s->mu); uint64_t iv = s->interval; pthread_mutex_unlock(&s->mu);
    if (iv == DISPATCH_TIME_FOREVER || !iv) return;   // a one-shot timer
    uint64_t next = due + iv, now = mono_ns();
    if (next < now) next = now + iv - (now - due) % iv;   // fires missed while the handler ran are coalesced, as GCD does
    timer_arm(s, gen, next);
}
static void timer_arm(dispatch_source_t s, unsigned gen, uint64_t due) {
    fire_t *f = malloc(sizeof *f); if (!f) abort();
    f->s = s; f->gen = gen; f->due = due;
    dispatch_after_f(due, s->q, f, timer_fire);
}
void dispatch_source_set_timer(dispatch_source_t s, dispatch_time_t start, uint64_t interval, uint64_t leeway) {
    (void)leeway;
    pthread_mutex_lock(&s->mu); s->start = start == DISPATCH_TIME_NOW ? mono_ns() : start; s->interval = interval; pthread_mutex_unlock(&s->mu);
    unsigned gen = atomic_fetch_add(&s->gen, 1) + 1;
    if (atomic_load(&s->resumed) && start != DISPATCH_TIME_FOREVER) timer_arm(s, gen, s->start);
}

// signals: the handler (async-signal-safe: one write) puts the number in a pipe; a thread hands each to the sources of that signal
static dispatch_source_t g_sig_src[65][4]; static pthread_mutex_t g_sig_mu = PTHREAD_MUTEX_INITIALIZER; static int g_sig_pipe[2] = {-1, -1};
static void on_source_signal(int sig) { int e = errno; unsigned char b = (unsigned char)sig; ssize_t r = write(g_sig_pipe[1], &b, 1); (void)r; errno = e; }
static void source_call_f(void *s) { source_call(s); }
static void *signal_main(void *arg) {
    (void)arg; pthread_setname_np("dispatch-signal");
    for (;;) {
        unsigned char b; ssize_t r = read(g_sig_pipe[0], &b, 1);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return NULL; }
        pthread_mutex_lock(&g_sig_mu);
        for (int i = 0; i < 4; i++) { dispatch_source_t s = g_sig_src[b][i]; if (s && !atomic_load(&s->cancelled)) dispatch_async_f(s->q, s, source_call_f); }
        pthread_mutex_unlock(&g_sig_mu);
    }
}
static void signal_arm(dispatch_source_t s) {
    pthread_mutex_lock(&g_sig_mu);
    if (g_sig_pipe[0] < 0) {
        if (pipe2(g_sig_pipe, O_CLOEXEC)) abort();
        pthread_t th; if (pthread_create(&th, NULL, signal_main, NULL)) abort(); pthread_detach(th);
    }
    int i = 0; while (i < 4 && g_sig_src[s->sig][i]) i++;
    if (i == 4) { pthread_mutex_unlock(&g_sig_mu); fprintf(stderr, "[dm] [RED] linux: more than 4 dispatch sources for signal %d\n", s->sig); return; }
    g_sig_src[s->sig][i] = s;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_source_signal; sa.sa_flags = SA_ONSTACK | SA_RESTART; sigfillset(&sa.sa_mask);
    sigaction(s->sig, &sa, NULL);   // replaces SIG_IGN: on Darwin the kqueue sees an ignored signal, here the handler must take it
    pthread_mutex_unlock(&g_sig_mu);
}
void dm_dispatch_resume(void *o) {
    obj_hdr *h = o;
    if (h->kind != OBJ_SOURCE) { fprintf(stderr, "[dm] [RED] linux: dispatch_resume of a queue is not implemented (queues are never suspended here)\n"); return; }
    dispatch_source_t s = o;
    if (atomic_exchange(&s->resumed, 1)) return;
    if (!s->timer) { signal_arm(s); return; }
    pthread_mutex_lock(&s->mu); uint64_t start = s->start; pthread_mutex_unlock(&s->mu);
    if (start != DISPATCH_TIME_FOREVER) timer_arm(s, atomic_load(&s->gen), start);
}

// ---- block forms (clang -fblocks; linux/blocks.c) ----
#ifdef __BLOCKS__
#include <Block.h>
static void block_call(void *b) { ((dispatch_block_t)b)(); }
static void block_call_release(void *b) { ((dispatch_block_t)b)(); Block_release((dispatch_block_t)b); }
void dispatch_async(dispatch_queue_t q, dispatch_block_t block) { dispatch_async_f(q, Block_copy(block), block_call_release); }
void dispatch_sync(dispatch_queue_t q, dispatch_block_t block) { dispatch_sync_f(q, (void *)block, block_call); }   // the caller waits: the stack block lives on
void dispatch_after(dispatch_time_t when, dispatch_queue_t q, dispatch_block_t block) {
    if (when == DISPATCH_TIME_FOREVER) return;
    dispatch_after_f(when, q, Block_copy(block), block_call_release);
}
void dispatch_once(dispatch_once_t *pred, dispatch_block_t block) { dispatch_once_f(pred, (void *)block, block_call); }
void dispatch_source_set_event_handler(dispatch_source_t s, dispatch_block_t handler) {
    void *b = handler ? Block_copy(handler) : NULL;
    // The block it replaces is kept, not released: a fire under way may still be running it (the host sets a source's handler once, before dispatch_resume)
    pthread_mutex_lock(&s->mu); s->block = b; s->handler = b ? block_call : NULL; pthread_mutex_unlock(&s->mu);
}
#endif

void dm_dispatch_retain(void *o) { atomic_fetch_add(&((obj_hdr *)o)->refs, 1); }
void dm_dispatch_release(void *o) {
    obj_hdr *h = o;
    if (atomic_fetch_sub(&h->refs, 1) != 1) return;
    if (h->kind == OBJ_SOURCE) {   // armed timers and signal registrations still point at it: kept (never freed), and stopped
        atomic_store(&((dispatch_source_t)o)->cancelled, 1); return;
    }
    if (h->kind == OBJ_SEMA) { dispatch_semaphore_t s = o; pthread_mutex_destroy(&s->mu); pthread_cond_destroy(&s->cv); free(s); return; }
    dispatch_queue_t q = o;   // a queue goes when its last item has run (the worker frees it)
    pthread_mutex_lock(&q->mu); int idle = !q->workers && !q->head; pthread_mutex_unlock(&q->mu);
    if (idle) queue_free(q);
}
