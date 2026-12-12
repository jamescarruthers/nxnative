// Linux / Android compat (dm/host/linux): Darwin runtime entry points that the host's objects call out of line, where the compat headers' inline forms cannot serve.
//   - mach_absolute_time: nvn_entry.S's timing wrapper (DM_NVN_PROF=1) calls it from assembly, so it needs a symbol; the same clock as include/mach/mach_time.h's inline
//     (CLOCK_MONOTONIC nanoseconds, timebase 1/1). Defined under its assembly name only, so this file never meets that inline's C name.
//   - objc_autoreleasePoolPush / Pop: hle_nvn.c's submit path (nvn_queue.inc) brackets each replay with an autorelease pool for the Metal backend's objects. A Linux replay
//     makes no Objective-C objects, so a pool has nothing to hold or drain: Push returns a token, Pop takes it back.
//   - thread_selfcounts: libSystem's private per-thread {instructions, cycles} (hle_nvn.c thr_counts, the submit-cost statistics). Linux has them only through
//     perf_event_open, which apps and containers are often refused; this returns -1 (not available) and leaves the caller's zeros, which the statistics print as 0.
//     Open: perf_event_open counters where the kernel allows them.
#include <stddef.h>
#include <stdint.h>
#include <time.h>

uint64_t dm_mach_absolute_time_sym(void) __asm__("mach_absolute_time");
uint64_t dm_mach_absolute_time_sym(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }

void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);
void *objc_autoreleasePoolPush(void) { static char token; return &token; }
void objc_autoreleasePoolPop(void *pool) { (void)pool; }

int thread_selfcounts(int type, void *buf, size_t nbytes);
int thread_selfcounts(int type, void *buf, size_t nbytes) { (void)type; (void)buf; (void)nbytes; return -1; }
