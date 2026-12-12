// Linux / Android builds of hle_nvn.c: the few Darwin interfaces it uses that the host's compat layer (dm/host/linux, force-included by its cc.sh) does not supply.
// Included by hle_nvn.c under #ifndef __APPLE__ only; Apple builds never see this file. Each item belongs in dm/host/linux/include once that layer takes it; until then it lives here.
//   - CFMutableDictionary with NULL callbacks (pointer -> pointer, nothing retained): the program key tables g_pk and g_program_devices.
//   - pthread_threadid_np: the calling thread's kernel thread ID (gettid), the ID dm/host/linux's thread ports carry.
//   - MIN / MAX: <sys/param.h> on glibc and bionic, as on Darwin.
//   - The Mach info and policy flavours the power line and the frame threads' policy code name (task_power_info_v2, thread_extended_info, thread_identifier_info,
//     THREAD_PRECEDENCE_POLICY): declared with Darwin's names, and dm/host/linux's task_info / thread_info / thread_policy_set refuse these flavours, so every caller takes
//     its existing failure path: the power line (power_line) and the efficiency-core check (fstep_cpu_slowed) print nothing, rt_retire / rt_stall_check treat the
//     thread as ended (no policy to restore: SCHED_DEADLINE needs CAP_SYS_NICE, which an app lacks). Open: Linux sources for these (/proc, perf, sysfs) are not written.
#pragma once
#ifdef __APPLE__
#error "nvn_linux.h is for Linux and Android builds only"
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/param.h>
#include <sys/syscall.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>

// ---- CFMutableDictionary, NULL callbacks only ----
typedef struct nvn_cfdict { const void **k; const void **v; uint8_t *used; size_t cap, n, tomb; } *CFMutableDictionaryRef;
static inline size_t nvn_cfdict_hash(const void *p) { uint64_t x = (uint64_t)(uintptr_t)p; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (size_t)x; }
static inline CFMutableDictionaryRef CFDictionaryCreateMutable(const void *alloc, long cap, const void *kcb, const void *vcb) {
    (void)alloc; (void)cap;
    if (kcb || vcb) abort();   // only NULL callbacks (plain pointers) are implemented
    return calloc(1, sizeof(struct nvn_cfdict));
}
static inline long nvn_cfdict_find(const struct nvn_cfdict *d, const void *key) {   // slot holding key, or -1
    if (!d->cap) return -1;
    for (size_t i = nvn_cfdict_hash(key) & (d->cap - 1), k = 0; k < d->cap; k++, i = (i + 1) & (d->cap - 1)) {
        if (d->used[i] == 0) return -1;
        if (d->used[i] == 1 && d->k[i] == key) return (long)i;
    }
    return -1;
}
static inline void nvn_cfdict_grow(struct nvn_cfdict *d) {
    struct nvn_cfdict o = *d; size_t cap = o.cap ? o.cap * 2 : 64;
    if (o.cap && o.n * 4 < o.cap) cap = o.cap;   // mostly tombstones: rehash at the same size
    d->k = calloc(cap, sizeof *d->k); d->v = calloc(cap, sizeof *d->v); d->used = calloc(cap, 1);
    if (!d->k || !d->v || !d->used) abort();
    d->cap = cap; d->n = 0; d->tomb = 0;
    for (size_t i = 0; i < o.cap; i++)
        if (o.used[i] == 1) {
            size_t j = nvn_cfdict_hash(o.k[i]) & (cap - 1);
            while (d->used[j]) j = (j + 1) & (cap - 1);
            d->used[j] = 1; d->k[j] = o.k[i]; d->v[j] = o.v[i]; d->n++;
        }
    free(o.k); free(o.v); free(o.used);
}
static inline const void *CFDictionaryGetValue(CFMutableDictionaryRef d, const void *key) { long i = nvn_cfdict_find(d, key); return i < 0 ? NULL : d->v[i]; }
static inline void CFDictionarySetValue(CFMutableDictionaryRef d, const void *key, const void *value) {
    long i = nvn_cfdict_find(d, key);
    if (i >= 0) { d->v[i] = value; return; }
    if ((d->n + d->tomb + 1) * 4 >= d->cap * 3) nvn_cfdict_grow(d);
    size_t j = nvn_cfdict_hash(key) & (d->cap - 1);
    while (d->used[j] == 1) j = (j + 1) & (d->cap - 1);
    if (d->used[j] == 2) d->tomb--;
    d->used[j] = 1; d->k[j] = key; d->v[j] = value; d->n++;
}
static inline void CFDictionaryRemoveValue(CFMutableDictionaryRef d, const void *key) {
    long i = nvn_cfdict_find(d, key);
    if (i >= 0) { d->used[i] = 2; d->n--; d->tomb++; }
}

// ---- pthread_threadid_np ----
static inline int nvn_threadid_np(uintptr_t thread, uint64_t *id) {   // Darwin passes NULL for the calling thread; pthread_t is an integer on glibc and bionic
    if (thread && !pthread_equal((pthread_t)thread, pthread_self())) return 3;   // ESRCH: only the calling thread, as the host asks
    *id = (uint64_t)syscall(SYS_gettid); return 0;
}
#define pthread_threadid_np(thread, id) nvn_threadid_np((uintptr_t)(thread), (id))

// ---- Mach info / policy flavours dm/host/linux refuses (see the header comment) ----
typedef struct { uint64_t total_user, total_system, task_interrupt_wakeups, task_platform_idle_wakeups, task_timer_wakeups_bin_1, task_timer_wakeups_bin_2; } nvn_task_power_info_t;
typedef struct { uint64_t task_gpu_utilisation, task_gpu_stat_reserved0, task_gpu_stat_reserved1, task_gpu_stat_reserved2; } nvn_gpu_energy_data_t;
typedef struct { nvn_task_power_info_t cpu_energy; nvn_gpu_energy_data_t gpu_energy; uint64_t task_energy, task_ptime, task_pset_switches; } task_power_info_v2_data_t;
#define TASK_POWER_INFO_V2 0x7f001
#define TASK_POWER_INFO_V2_COUNT ((mach_msg_type_number_t)(sizeof(task_power_info_v2_data_t) / sizeof(int)))
typedef struct { uint64_t pth_user_time, pth_system_time; int32_t pth_cpu_usage, pth_policy, pth_run_state, pth_flags, pth_sleep_time, pth_curpri, pth_priority, pth_maxpriority; char pth_name[64]; } thread_extended_info_data_t;
#define THREAD_EXTENDED_INFO 0x7f002
#define THREAD_EXTENDED_INFO_COUNT ((mach_msg_type_number_t)(sizeof(thread_extended_info_data_t) / sizeof(int)))
typedef struct { uint64_t thread_id, thread_handle, dispatch_qaddr; } thread_identifier_info_data_t;
#define THREAD_IDENTIFIER_INFO 0x7f003
#define THREAD_IDENTIFIER_INFO_COUNT ((mach_msg_type_number_t)(sizeof(thread_identifier_info_data_t) / sizeof(int)))
typedef struct { int no_data; } thread_standard_policy_data_t;
typedef struct { int importance; } thread_precedence_policy_data_t;
#define THREAD_PRECEDENCE_POLICY 0x7f004
#define THREAD_PRECEDENCE_POLICY_COUNT ((mach_msg_type_number_t)(sizeof(thread_precedence_policy_data_t) / sizeof(int)))
