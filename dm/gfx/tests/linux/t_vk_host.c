// Test shims of the x86_64 Vulkan replay test build (dm/gfx/tests/Makefile.linux): the host functions the record layer (hle_nvn.c) calls that live in dm/host files this build
// does not compile (the host's own Linux build is another agent's work in progress, and its sources are arm64 guest-facing). Each one is what a standalone graphics test needs:
// no guest, no front end, no game clock but the host's. dm/gfx/tests/t_host_stubs.c (the Mac tests' weak stubs) is linked too and gives the rest.
// A function here that the real host grows a different meaning for is a test shim only: the Android host build links dm/host's own definitions instead of this file.
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif
#include <signal.h>
#include <ucontext.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct module module_t;

static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
uint64_t now_ns(void) { return mono_ns(); }                   // the host's clock (hle_os.c)
uint64_t guest_ns(void) { return mono_ns(); }                 // the guest's clock: the host's, as without DM_DETCLOCK
int dm_detclock_enabled(void) { return 0; }                   // no deterministic clock (hle_os.c)
uint64_t dm_focus_in_since(void) { return 0; }                // no front end focus events (front.m)
void dm_guest_frame_tick(void) {}                             // no guest frame pacing (hle_os.c)
int front_screen_capable_fps(void) { return 60; }             // no screen: a 60 Hz one
int front_screen_max_fps(void) { return 60; }
int front_screen_variable_refresh(void) { return 0; }
module_t *module_of(const void *p) { (void)p; return NULL; }  // no guest modules
module_t *g_mod; int g_nmod;
void svc_thread_dump(void) {}
#if defined(__GLIBC__)
void dm_backtrace(uint64_t fp) { (void)fp; void *b[32]; int n = backtrace(b, 32); backtrace_symbols_fd(b, n, 2); }
#else
void dm_backtrace(uint64_t fp) { (void)fp; }   // bionic before API 33 has no backtrace(): nothing printed
#endif
#if defined(__aarch64__)
// nvn_entry.S's DM_NVN_PROF wrapper calls mach_absolute_time from assembly, so it needs a symbol (dm/host/linux/include/mach/mach_time.h has only an inline): the same clock
uint64_t dm_t_mach_absolute_time(void) __asm__("mach_absolute_time");
uint64_t dm_t_mach_absolute_time(void) { return mono_ns(); }
#endif
void *objc_autoreleasePoolPush(void) { return NULL; }          // the record layer's Objective-C autorelease scopes: no Objective-C runtime here
void objc_autoreleasePoolPop(void *p) { (void)p; }
int thread_selfcounts(int kind, void *buf, size_t n) { (void)kind; (void)buf; (void)n; return -1; }   // no per-thread instruction counters (Darwin)
void *front_metal_layer(void) { return NULL; }

// The page-fault hooks (crash.c): nvn_dirty.c write-protects memory pool pages to learn which ones the CPU writes, and releases a page from its fault hook. The host's crash.c
// runs the hooks from its SIGSEGV handler (the write bit from arm64's ESR); this shim does the same on x86_64 (the write bit of the page-fault error code) and, when no hook
// claims the fault, restores the default action so the crash is reported as one.
enum { MAX_HOOK = 8 };
static int (*g_hook[MAX_HOOK])(void *addr, int is_write, void *uc); static int g_nhook;
static void (*g_prep[MAX_HOOK])(void *addr, size_t len); static int g_nprep;
static void on_segv(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
#if defined(__x86_64__)
    int is_write = (int)((uc->uc_mcontext.gregs[REG_ERR] >> 1) & 1);
#else
    int is_write = 1;   // no write bit read on this architecture in the test shim: every hook is asked as for a write
#endif
    for (int i = 0; i < g_nhook; i++) if (g_hook[i](si->si_addr, is_write, uc)) return;
    signal(sig, SIG_DFL);
}
static void install(void) {
    static int done; if (done) return; done = 1;
    struct sigaction sa = {0}; sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
}
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) { install(); if (g_nhook < MAX_HOOK) g_hook[g_nhook++] = fn; else abort(); }
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) { if (g_nprep < MAX_HOOK) g_prep[g_nprep++] = fn; else abort(); }
void dm_guest_write_prepare(void *p, size_t n) { for (int i = 0; i < g_nprep; i++) g_prep[i](p, n); }   // a host write into guest memory: its pages released first (crash.c)
