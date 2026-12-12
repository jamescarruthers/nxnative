// tls_slot: which per-thread slot scheme can the rewriter's stubs use on Android?
//
// On Apple the stubs that replace guest uses of x18 / tpidr_el0 / tpidrro_el0 / svc
// (dm/tools/patch_nso.py) do "mrs xT, tpidrro_el0", add an offset loaded from the module's read-only
// key page (pthread key number x 8, dm/host/loader.c install_key_page) and load/store the slot:
// slot address = thread pointer + constant. On Android tpidr_el0 is bionic's thread pointer. This probe
// checks, for each candidate scheme, that the slot address is tpidr_el0 + one constant on the main
// thread and on 8 spawned threads, and that a raw "mrs; ldr [x, off]" sees what C wrote:
//   exe_ie       a __thread array, initial-exec, in the executable
//   so_ie        the same in a dlopen'ed shared library (libtlsprobe_ie.so)
//   so_gd        a default-model __thread array in a dlopen'ed library (libtlsprobe_gd.so)
//   bionic_slot  a word of bionic's TCB, tpidr_el0[N]; the NDK headers do not define the slot
//                numbers, so N is given with --app-slot=N (without it: a read-only survey)
//   pthread_key  pthread_setspecific data, located by scanning near tpidr_el0 and behind the TCB words
// It also checks that x18 and tpidr_el0 survive a syscall and a signal handler, and where x18 points
// (bionic's shadow call stack, when it has one).
//
// Usage: tls_slot [--app-slot=N]   (run from the directory that holds libtlsprobe_*.so)
// Output: "name<TAB>value[<TAB>note]" lines, then one "verdict<TAB>scheme<TAB>yes|no|unknown<TAB>reason"
// per scheme. Exit 1 on a hard failure (a thread cannot start, or tpidr_el0 reads 0).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__aarch64__)
#error "tls_slot is an arm64 probe"
#endif

#define NTHREADS 9          // the main thread + 8 spawned threads
#define SLOT_LO (-2)        // TCB words surveyed: tpidr_el0[SLOT_LO .. SLOT_HI]
#define SLOT_HI 7
#define NSLOTS (SLOT_HI - SLOT_LO + 1)
#define SCAN 0x10000        // bytes scanned on each side of tpidr_el0 / after each TCB pointer

static __thread uint64_t exe_slots[8] __attribute__((tls_model("initial-exec"), aligned(64)));

typedef uint64_t *(*addr_fn)(void);

typedef struct {
    int idx;
    long tid;
    uintptr_t tp, tpro, x18;
    char x18_map[128];
    // schemes: offset from tp, and the raw asm round trip
    intptr_t off[3]; int asm_ok[3]; int have[3];     // 0 exe_ie, 1 so_ie, 2 so_gd
    uint64_t tcb[NSLOTS];
    int app_initial_zero, app_ok; char app_why[96];
    int key_found; intptr_t key_direct; int key_slot; intptr_t key_ind;
    // preservation
    int x18_sys, tp_sys, x18_sig, tp_sig, handler_ran;
    uint64_t x18_in_handler, tp_in_handler, x18_mctx;
} trec_t;

static trec_t g_rec[NTHREADS];
static addr_fn g_so_ie, g_so_gd;
static int g_app_slot = INT_MIN;
static pthread_key_t g_key;
static pthread_barrier_t g_start, g_bar;   // all threads exist before any measures; all live until all have measured
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_run = PTHREAD_MUTEX_INITIALIZER;   // one thread measures at a time
static int g_pipe[2];
static volatile uint64_t g_h_x18, g_h_tp, g_h_mctx; static volatile int g_h_ran;

static inline uintptr_t read_tp(void) { uintptr_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static inline uintptr_t read_tpro(void) { uintptr_t v; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v)); return v; }
static inline uintptr_t read_x18(void) { uintptr_t v; __asm__ volatile("mov %0, x18" : "=r"(v)); return v; }

// What the rewriter's stub does: mrs xT, tpidr_el0; ldr / str [xT, xOff].
static inline uint64_t asm_load(intptr_t off) {
    uint64_t v; __asm__ volatile("mrs %0, tpidr_el0\n\tldr %0, [%0, %1]" : "=&r"(v) : "r"(off) : "memory"); return v;
}
static inline void asm_store(intptr_t off, uint64_t v) {
    uint64_t t; __asm__ volatile("mrs %0, tpidr_el0\n\tstr %2, [%0, %1]" : "=&r"(t) : "r"(off), "r"(v) : "memory");
}

static long gettid_(void) { return (long)syscall(SYS_gettid); }

// 1 if the page holding p can be read (a write of it to a pipe does not fail with EFAULT).
static int readable(uintptr_t p) {
    char c;
    if (write(g_pipe[1], (const void *)p, 1) != 1) return 0;
    if (read(g_pipe[0], &c, 1) != 1) return 0;
    return 1;
}

static void map_name(uintptr_t a, char *out, size_t n) {
    snprintf(out, n, "not mapped");
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) != 2 || a < lo || a >= hi) continue;
        char *nm = strchr(line, '/'); if (!nm) nm = strchr(line, '[');
        if (nm) { nm[strcspn(nm, "\n")] = 0; snprintf(out, n, "%s", nm); }
        else snprintf(out, n, "anonymous");
        break;
    }
    fclose(f);
}

// A slot at p: offset from tp, and the raw asm round trip in both directions.
static void check_slot(volatile uint64_t *p, uintptr_t tp, intptr_t *off, int *ok, uint64_t salt) {
    *off = (intptr_t)((uintptr_t)p - tp);
    uint64_t m1 = 0xA11CE00000000000ull ^ salt, m2 = 0xB0B0000000000000ull ^ salt;
    p[0] = m1;
    int a = asm_load(*off) == m1;
    asm_store(*off + 8, m2);
    int b = p[1] == m2;
    *ok = a && b;
}

// pthread key data: find a word that holds the key's value and that getspecific reads back.
static uintptr_t find_key_word(uintptr_t lo, uintptr_t hi, uint64_t want) {
    for (uintptr_t pg = lo & ~(uintptr_t)4095; pg < hi; pg += 4096) {
        if (!readable(pg)) continue;
        uintptr_t s = pg < lo ? lo : pg, e = pg + 4096 > hi ? hi : pg + 4096;
        for (uintptr_t a = (s + 7) & ~(uintptr_t)7; a + 8 <= e; a += 8) {
            if (*(volatile uint64_t *)a != want) continue;
            uint64_t probe = want ^ 0x00FF00FF00FF0000ull;
            *(volatile uint64_t *)a = probe;
            int hit = (uint64_t)(uintptr_t)pthread_getspecific(g_key) == probe;
            *(volatile uint64_t *)a = want;
            if (hit) return a;
        }
    }
    return 0;
}

static void on_usr1(int sig, siginfo_t *si, void *ucv) {
    (void)sig; (void)si;
    ucontext_t *uc = ucv;
    g_h_x18 = read_x18();
    g_h_tp = read_tp();
    g_h_mctx = uc->uc_mcontext.regs[18];
    g_h_ran = 1;
}

static void preserve_checks(trec_t *r) {
    uint64_t o[4];
    __asm__ volatile(
        "mov x9, x18\n\tmrs x10, tpidr_el0\n\t"
        "mov x8, %[nr]\n\tsvc #0\n\t"
        "mov x11, x18\n\tmrs x12, tpidr_el0\n\t"
        "stp x9, x10, [%[o]]\n\tstp x11, x12, [%[o], #16]"
        : : [o] "r"(o), [nr] "i"(SYS_getpid) : "x0", "x8", "x9", "x10", "x11", "x12", "memory");
    r->x18_sys = o[0] == o[2]; r->tp_sys = o[1] == o[3];

    g_h_ran = 0;
    uint64_t pid = (uint64_t)getpid(), tid = (uint64_t)gettid_();
    __asm__ volatile(
        "mov x9, x18\n\tmrs x10, tpidr_el0\n\t"
        "mov x0, %[pid]\n\tmov x1, %[tid]\n\tmov x2, %[sig]\n\tmov x8, %[nr]\n\tsvc #0\n\t"
        "mov x11, x18\n\tmrs x12, tpidr_el0\n\t"
        "stp x9, x10, [%[o]]\n\tstp x11, x12, [%[o], #16]"
        : : [o] "r"(o), [pid] "r"(pid), [tid] "r"(tid), [sig] "i"(SIGUSR1), [nr] "i"(SYS_tgkill)
        : "x0", "x1", "x2", "x8", "x9", "x10", "x11", "x12", "memory");
    r->handler_ran = g_h_ran;
    r->x18_sig = o[0] == o[2]; r->tp_sig = o[1] == o[3];
    r->x18_in_handler = g_h_x18; r->tp_in_handler = g_h_tp; r->x18_mctx = g_h_mctx;
}

static void app_slot_check(trec_t *r) {
#ifdef __BIONIC__
    if (g_app_slot == INT_MIN) return;
    volatile uint64_t *tp = (volatile uint64_t *)r->tp;
    intptr_t off = (intptr_t)g_app_slot * 8;
    uint64_t saved = tp[g_app_slot];
    r->app_initial_zero = saved == 0;
    uint64_t m = 0xC0DE000000000000ull ^ ((uint64_t)r->idx << 8);
    tp[g_app_slot] = m;
    int ok = asm_load(off) == m;
    if (!ok) snprintf(r->app_why, sizeof r->app_why, "asm read differs");
    // libc calls that might use the slot
    void *mp = malloc(4096); char buf[64]; snprintf(buf, sizeof buf, "%p", mp); free(mp);
    (void)dlsym(RTLD_DEFAULT, "malloc"); pthread_mutex_lock(&g_mu); pthread_mutex_unlock(&g_mu);
    (void)syscall(SYS_getpid);
    raise(SIGUSR1);
    if (ok && tp[g_app_slot] != m) { ok = 0; snprintf(r->app_why, sizeof r->app_why, "libc / syscall / signal changed it to %#llx", (unsigned long long)tp[g_app_slot]); }
    tp[g_app_slot] = saved;
    r->app_ok = ok;
#else
    (void)r;
#endif
}

static void key_check(trec_t *r) {
    uint64_t want = 0x5EC1000000000000ull ^ ((uint64_t)r->idx << 12) ^ 0x777;
    pthread_setspecific(g_key, (void *)(uintptr_t)want);
    r->key_slot = INT_MIN;
    uintptr_t a = find_key_word(r->tp - SCAN, r->tp + SCAN, want);
    if (a) { r->key_found = 1; r->key_direct = (intptr_t)(a - r->tp); }
    volatile uint64_t *tp = (volatile uint64_t *)r->tp;
    for (int k = SLOT_LO; k <= SLOT_HI && r->key_slot == INT_MIN; k++) {
        if (!readable(r->tp + (uintptr_t)(k * 8))) continue;
        uintptr_t s = (uintptr_t)tp[k];
        if (s < 0x10000 || (s & 7)) continue;
        uintptr_t b = find_key_word(s, s + SCAN, want);
        if (b) { r->key_found = 1; r->key_slot = k; r->key_ind = (intptr_t)(b - s); }
    }
    pthread_setspecific(g_key, NULL);
}

static void run_checks(trec_t *r) {
    r->tid = gettid_();
    r->tp = read_tp();
    r->tpro = read_tpro();
    map_name(r->x18, r->x18_map, sizeof r->x18_map);
    uint64_t salt = (uint64_t)r->idx << 4;
    check_slot(exe_slots, r->tp, &r->off[0], &r->asm_ok[0], salt); r->have[0] = 1;
    if (g_so_ie) { check_slot(g_so_ie(), r->tp, &r->off[1], &r->asm_ok[1], salt); r->have[1] = 1; }
    if (g_so_gd) { check_slot(g_so_gd(), r->tp, &r->off[2], &r->asm_ok[2], salt); r->have[2] = 1; }
    for (int k = SLOT_LO; k <= SLOT_HI; k++)
        r->tcb[k - SLOT_LO] = readable(r->tp + (uintptr_t)(k * 8)) ? ((volatile uint64_t *)r->tp)[k] : 0xDEADDEADDEADDEADull;
    pthread_mutex_lock(&g_mu);   // the signal handler reports through globals
    preserve_checks(r);
    app_slot_check(r);
    pthread_mutex_unlock(&g_mu);
    key_check(r);
}

static void *thread_main(void *arg) {
    trec_t *r = arg;
    r->x18 = read_x18();   // as the thread starts, before much C has run
    pthread_barrier_wait(&g_start);
    pthread_mutex_lock(&g_run);
    run_checks(r);
    pthread_mutex_unlock(&g_run);
    pthread_barrier_wait(&g_bar);   // keep every thread alive until all have measured
    return NULL;
}

static addr_fn load_lib(const char *dir, const char *name, char *err, size_t nerr) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { const char *e = dlerror(); snprintf(err, nerr, "%s", e ? e : "dlopen failed"); return NULL; }
    addr_fn f = (addr_fn)dlsym(h, "probe_lib_addr");
    if (!f) snprintf(err, nerr, "no probe_lib_addr");
    return f;
}

static void verdict_offset(const char *name, int s, const char *lib_err) {
    if (!g_rec[0].have[s]) { printf("verdict\t%s\tno\tlibrary not loaded: %s\n", name, lib_err); return; }
    int same = 1, asm_ok = 1;
    for (int i = 0; i < NTHREADS; i++) { if (g_rec[i].off[s] != g_rec[0].off[s]) same = 0; if (!g_rec[i].asm_ok[s]) asm_ok = 0; }
    for (int i = 0; i < NTHREADS; i++) printf("%s_offset_t%d\t%ld\n", name, i, (long)g_rec[i].off[s]);
    if (same && asm_ok) printf("verdict\t%s\tyes\tslot = tpidr_el0 + %ld on all %d threads; raw mrs/ldr/str agrees with C\n", name, (long)g_rec[0].off[s], NTHREADS);
    else printf("verdict\t%s\tno\t%s%s\n", name, same ? "" : "offset differs between threads; ", asm_ok ? "" : "raw asm access disagrees with C");
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--app-slot=", 11)) g_app_slot = atoi(argv[i] + 11);
        else { fprintf(stderr, "usage: %s [--app-slot=N]\n", argv[0]); return 2; }
    }
    g_rec[0].x18 = read_x18();
    if (pipe(g_pipe)) { perror("pipe"); return 1; }
    printf("probe\ttls_slot\n");
#ifdef __BIONIC__
    printf("libc\tbionic\n");
#else
    printf("libc\tnot bionic (glibc smoke test: the bionic_slot scheme is skipped)\n");
#endif
#ifdef __ANDROID_API__
    printf("android_api_built_for\t%d\n", __ANDROID_API__);
#endif

    char dir[PATH_MAX] = ".";
    ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
    if (n > 0) { dir[n] = 0; char *sl = strrchr(dir, '/'); if (sl) *sl = 0; } else snprintf(dir, sizeof dir, ".");
    char ie_err[512] = "", gd_err[512] = "";
    g_so_ie = load_lib(dir, "libtlsprobe_ie.so", ie_err, sizeof ie_err);
    g_so_gd = load_lib(dir, "libtlsprobe_gd.so", gd_err, sizeof gd_err);
    printf("dlopen_ie_lib\t%s\t%s\n", g_so_ie ? "yes" : "no", ie_err);
    printf("dlopen_gd_lib\t%s\t%s\n", g_so_gd ? "yes" : "no", gd_err);

    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_usr1; sa.sa_flags = SA_SIGINFO; sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL)) { perror("sigaction"); return 1; }
    if (pthread_key_create(&g_key, NULL)) { perror("pthread_key_create"); return 1; }
    printf("pthread_key\t%u\tkey x 8 = %u (the Apple key page value)\n", (unsigned)g_key, (unsigned)g_key * 8);

    pthread_barrier_init(&g_start, NULL, NTHREADS);
    pthread_barrier_init(&g_bar, NULL, NTHREADS);
    g_rec[0].idx = 0;
    pthread_t th[NTHREADS];
    for (int i = 1; i < NTHREADS; i++) {
        g_rec[i].idx = i;
        if (pthread_create(&th[i], NULL, thread_main, &g_rec[i])) { fprintf(stderr, "pthread_create failed\n"); return 1; }
    }
    pthread_barrier_wait(&g_start);
    pthread_mutex_lock(&g_run);
    run_checks(&g_rec[0]);
    pthread_mutex_unlock(&g_run);
    pthread_barrier_wait(&g_bar);
    for (int i = 1; i < NTHREADS; i++) pthread_join(th[i], NULL);
    if (!g_rec[0].tp) { printf("verdict\ttls_slot\tno\ttpidr_el0 reads 0\n"); return 1; }

    for (int i = 0; i < NTHREADS; i++) {
        trec_t *r = &g_rec[i];
        printf("thread_t%d\ttid %ld\ttp %#lx tpidrro_el0 %#lx x18 %#lx (%s)\n", i, r->tid, (unsigned long)r->tp,
               (unsigned long)r->tpro, (unsigned long)r->x18, r->x18_map);
    }

#ifdef __BIONIC__
    void (*bounds)(void **, void **) = (void (*)(void **, void **))dlsym(RTLD_DEFAULT, "__libc_get_static_tls_bounds");
    if (bounds) {
        void *b = NULL, *e = NULL; bounds(&b, &e);
        printf("static_tls_bounds\t%ld .. %ld\trelative to tpidr_el0 on the main thread (__libc_get_static_tls_bounds, API 31+)\n",
               (long)((uintptr_t)b - g_rec[0].tp), (long)((uintptr_t)e - g_rec[0].tp));
    } else printf("static_tls_bounds\tunavailable\t__libc_get_static_tls_bounds not found (API < 31)\n");
#endif

    verdict_offset("exe_ie", 0, "");
    verdict_offset("so_ie", 1, ie_err);
    verdict_offset("so_gd", 2, gd_err);

    // TCB words: survey on every thread.
    for (int k = SLOT_LO; k <= SLOT_HI; k++) {
        int zero = 1, same = 1;
        for (int i = 0; i < NTHREADS; i++) {
            uint64_t v = g_rec[i].tcb[k - SLOT_LO];
            if (v) zero = 0;
            if (v != g_rec[0].tcb[k - SLOT_LO]) same = 0;
        }
        printf("tcb_word[%d]\tt0 %#llx t1 %#llx\t%s\n", k, (unsigned long long)g_rec[0].tcb[k - SLOT_LO],
               (unsigned long long)g_rec[1].tcb[k - SLOT_LO], zero ? "zero on all threads" : same ? "same on all threads" : "differs per thread");
    }
#ifdef __BIONIC__
    if (g_app_slot == INT_MIN)
        printf("verdict\tbionic_slot\tunknown\tthe NDK headers define no TLS slot numbers; check bionic's tls_defines.h for this release and rerun with --app-slot=N (see the tcb_word lines)\n");
    else {
        int ok = 1, zero = 1; const char *why = "";
        for (int i = 0; i < NTHREADS; i++) { if (!g_rec[i].app_ok) { ok = 0; why = g_rec[i].app_why; } if (!g_rec[i].app_initial_zero) zero = 0; }
        printf("verdict\tbionic_slot\t%s\ttpidr_el0[%d] (offset %d): %s; %s at thread start\n", ok ? "yes" : "no", g_app_slot, g_app_slot * 8,
               ok ? "kept across libc calls, a syscall and a signal on all threads" : why, zero ? "0" : "not 0 on some thread (someone uses it)");
    }
#else
    printf("verdict\tbionic_slot\tunknown\tnot bionic\n");
#endif

    // pthread keys
    int direct_same = 1, ind_same = 1, found_all = 1;
    for (int i = 0; i < NTHREADS; i++) {
        trec_t *r = &g_rec[i];
        if (!r->key_found) found_all = 0;
        if (r->key_direct != g_rec[0].key_direct || !r->key_direct) direct_same = 0;
        if (r->key_slot != g_rec[0].key_slot || r->key_ind != g_rec[0].key_ind || r->key_slot == INT_MIN) ind_same = 0;
        if (r->key_slot == INT_MIN) printf("key_t%d\tdirect %ld\tindirect none\n", i, (long)r->key_direct);
        else printf("key_t%d\tdirect %ld\tindirect tpidr_el0[%d] + %ld\n", i, (long)r->key_direct, r->key_slot, (long)r->key_ind);
    }
    if (!found_all) printf("verdict\tpthread_key\tno\tkey data not found within %d bytes of tpidr_el0 or behind a TCB word on some thread\n", SCAN);
    else if (direct_same) printf("verdict\tpthread_key\tyes\tdata = tpidr_el0 + %ld on all threads (one load, like Apple)\n", (long)g_rec[0].key_direct);
    else if (ind_same) printf("verdict\tpthread_key\tno\tnot at a constant offset from tpidr_el0; reachable with two loads: *(tpidr_el0 + %d) + %ld\n", g_rec[0].key_slot * 8, (long)g_rec[0].key_ind);
    else printf("verdict\tpthread_key\tno\tnot at a constant offset from tpidr_el0, nor behind one TCB word\n");

    // x18 and tpidr_el0 preservation
    int xs = 1, ts = 1, xg = 1, tg = 1, hr = 1, hx = 1;
    for (int i = 0; i < NTHREADS; i++) {
        trec_t *r = &g_rec[i];
        xs &= r->x18_sys; ts &= r->tp_sys; xg &= r->x18_sig; tg &= r->tp_sig; hr &= r->handler_ran;
        if (r->handler_ran && r->tp_in_handler != r->tp) hx = 0;
    }
    printf("signal_handler_ran\t%s\n", hr ? "yes" : "no");
    printf("handler_tp_same\t%s\ttpidr_el0 inside the handler equals the thread's\n", hx ? "yes" : "no");
    printf("handler_x18\t%#llx\tmcontext x18 %#llx (thread 8, last run)\n", (unsigned long long)g_rec[NTHREADS - 1].x18_in_handler, (unsigned long long)g_rec[NTHREADS - 1].x18_mctx);
    printf("verdict\tx18_syscall\t%s\n", xs ? "yes" : "no");
    printf("verdict\ttp_syscall\t%s\n", ts ? "yes" : "no");
    printf("verdict\tx18_signal\t%s\n", xg && hr ? "yes" : "no");
    printf("verdict\ttp_signal\t%s\n", tg && hr ? "yes" : "no");

    int scs = 0, nonzero = 0;
    for (int i = 0; i < NTHREADS; i++) {
        if (g_rec[i].x18) nonzero++;
        if (strstr(g_rec[i].x18_map, "shadow")) scs++;
    }
    printf("verdict\tbionic_x18\t%s\tx18 nonzero on %d of %d threads; points into a mapping named \"shadow...\" on %d\n",
           scs ? "yes" : nonzero ? "unknown" : "no", nonzero, NTHREADS, scs);
    return 0;
}
