// Linux / Android compat (dm/host/linux): Mach absolute time on CLOCK_MONOTONIC in nanoseconds (timebase 1/1). Like Apple's mach_absolute_time, it does not advance while
// the system sleeps. The host only converts it with mach_timebase_info, never compares it with the counter register (cntvct_el0, 24 MHz on Apple silicon).
// mach_wait_until sleeps to an absolute deadline on the same clock (clock_nanosleep TIMER_ABSTIME), resuming after signals as Mach's does.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <errno.h>
#include <stdint.h>
#include <time.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t, *mach_timebase_info_t;
static inline int mach_timebase_info(mach_timebase_info_t info) { info->numer = 1; info->denom = 1; return 0; }
static inline uint64_t mach_absolute_time(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static inline uint64_t mach_continuous_time(void) { struct timespec ts; clock_gettime(CLOCK_BOOTTIME, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static inline int mach_wait_until(uint64_t deadline) {
    struct timespec ts = {(time_t)(deadline / 1000000000ull), (long)(deadline % 1000000000ull)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    return 0;
}
