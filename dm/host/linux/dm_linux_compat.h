// Linux / Android compat (dm/host/linux): force-included (-include) into every host source of the Linux build (Makefile.linux, tests/Makefile.linux), ahead of
// its own headers. It supplies the few Darwin libc extensions the host's portable code calls, each with the same semantics. Apple builds never see this file.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux is for Linux and Android builds only"
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <stdint.h>
#include <string.h>
#include <time.h>
// Darwin's clock_gettime_nsec_np (time.h): the clock's time in nanoseconds, 0 on error. CLOCK_UPTIME_RAW (Darwin: monotonic, stops while asleep) is CLOCK_MONOTONIC on
// Linux, which also stops in suspend; CLOCK_MONOTONIC_RAW is Darwin's continuous-while-awake raw clock without NTP slewing, as on Linux.
#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
#endif
static inline uint64_t clock_gettime_nsec_np(clockid_t clk) {
    struct timespec ts;
    if (clock_gettime(clk, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#include <pthread.h>
#include <pthread/qos.h>   // Darwin's <pthread.h> includes it
#include <stdlib.h>
#include <sys/stat.h>
// Darwin's one-argument pthread_setname_np names the calling thread; Linux's takes the thread and refuses names over 15 bytes, so the wrapper truncates (linux/compat.c).
int dm_linux_setname_self(const char *name);
#define pthread_setname_np(name) dm_linux_setname_self(name)
// Darwin's relative timed wait: wait at most *reltime, measured on the monotonic clock whatever clock the condition variable was made with (linux/compat.c).
int pthread_cond_timedwait_relative_np(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *reltime);
// The calling (or any) thread's stack: Darwin's stackaddr is the stack's top (highest address); pthread_getattr_np gives the lowest (linux/compat.c).
void *pthread_get_stackaddr_np(pthread_t thread);
size_t pthread_get_stacksize_np(pthread_t thread);
// Darwin's struct stat names its timespec fields st_*timespec; Linux names the same fields st_*tim
#define st_mtimespec st_mtim
#define st_atimespec st_atim
#define st_ctimespec st_ctim
// Darwin's renamex_np: RENAME_SWAP exchanges the two paths atomically, RENAME_EXCL refuses an existing target: renameat2's RENAME_EXCHANGE and RENAME_NOREPLACE (linux/compat.c)
#ifndef RENAME_SWAP
#define RENAME_SWAP 0x2
#define RENAME_EXCL 0x4
#endif
int renamex_np(const char *from, const char *to, unsigned int flags);
// BSD mergesort: a stable sort, 0 on success (linux/compat.c)
int mergesort(void *base, size_t nel, size_t width, int (*compar)(const void *, const void *));
#ifndef __ANDROID__
// BSD funopen: a stream on caller functions (glibc has fopencookie instead; bionic has funopen itself) (linux/compat.c)
#include <stdio.h>
FILE *funopen(const void *cookie, int (*readfn)(void *, char *, int), int (*writefn)(void *, const char *, int), off_t (*seekfn)(void *, off_t, int),
              int (*closefn)(void *));
#endif
// ---- signal contexts in Darwin's terms (dm.h DM_UC_SS / DM_UC_NS / DM_UC_ES) ----
// Linux's arm64 mcontext_t holds x0-x30, sp, pc and pstate in the same order and widths as Darwin's __ss (x0-x28, fp, lr, sp, pc, then the 32-bit cpsr in pstate's low
// half on a little-endian machine), so DM_UC_SS views them in place, writes included. The FP/SIMD registers and ESR are records in __reserved (FPSIMD_MAGIC, ESR_MAGIC);
// DM_UC_NS views the FP/SIMD record with Darwin's member names (its fields are in another order, so it is a view by name, not a layout copy).
#include <signal.h>
#include <sys/ucontext.h>
struct __darwin_arm_thread_state64 { uint64_t __x[29], __fp, __lr, __sp, __pc; uint32_t __cpsr, __pad; };
struct __darwin_arm_neon_state64 { uint32_t __fpsr, __fpcr; __uint128_t __v[32]; };   // Linux's struct fpsimd_context after its 8-byte record head
struct __darwin_arm_exception_state64 { uint64_t __far; uint32_t __esr, __exception; };
#define _STRUCT_ARM_THREAD_STATE64 struct __darwin_arm_thread_state64
#define _STRUCT_ARM_NEON_STATE64 struct __darwin_arm_neon_state64
#define __darwin_arm_thread_state64_get_pc(ts) ((ts).__pc)
#define __darwin_arm_thread_state64_get_lr(ts) ((ts).__lr)
#define __darwin_arm_thread_state64_get_sp(ts) ((ts).__sp)
#define __darwin_arm_thread_state64_get_fp(ts) ((ts).__fp)
_Static_assert(sizeof(struct __darwin_arm_thread_state64) == 34 * 8, "Darwin's thread state view must cover regs[31], sp, pc and pstate");
static inline void *dm_linux_uc_record(const ucontext_t *uc, uint32_t magic) {
    const uint8_t *p = (const uint8_t *)uc->uc_mcontext.__reserved, *end = p + sizeof uc->uc_mcontext.__reserved;
    while (p + 8 <= end) {
        uint32_t m = ((const uint32_t *)p)[0], size = ((const uint32_t *)p)[1];
        if (!m || size < 8) return NULL;
        if (m == magic) return (void *)p;
        p += size;
    }
    return NULL;
}
static inline struct __darwin_arm_neon_state64 *dm_linux_uc_ns(const ucontext_t *uc) {
    uint8_t *r = (uint8_t *)dm_linux_uc_record(uc, 0x46508001u);   // FPSIMD_MAGIC: always present on arm64
    if (!r) abort();
    return (struct __darwin_arm_neon_state64 *)(r + 8);
}
// The WnR bit (1: the access that faulted writes) from the faulting instruction itself, for a signal frame without an ESR record (qemu-user gives none; Linux kernels
// give one for data aborts). Literal loads read; CAS and the LSE atomics read and write (write, as ESR reports them); every other load / store has its L bit at 22.
static inline uint32_t dm_linux_insn_wnr(uint32_t in) {
    if ((in & 0x0a000000) != 0x08000000) return 0;                // not a load / store
    if ((in & 0x3b000000) == 0x18000000) return 0;                // LDR (literal), LDRSW (literal), PRFM (literal)
    if ((in & 0x3f000000) == 0x08000000 && (in & 0x00a00000) == 0x00a00000) return 1;   // CAS / CASP (exclusive class, o2 and o1 set)
    if ((in & 0x3b200c00) == 0x38200000) return 1;                // LDADD ... SWP (atomic memory operations)
    return ((in >> 22) & 1) ^ 1;
}
static inline struct __darwin_arm_exception_state64 dm_linux_uc_es(const ucontext_t *uc) {
    struct __darwin_arm_exception_state64 es = {uc->uc_mcontext.fault_address, 0, 0};
    const uint8_t *r = (const uint8_t *)dm_linux_uc_record(uc, 0x45535201u);   // ESR_MAGIC: present for synchronous faults (SIGSEGV, SIGBUS, ...)
    if (r) { uint64_t esr; memcpy(&esr, r + 8, 8); es.__esr = (uint32_t)esr; es.__exception = (uint32_t)(esr >> 26); }
    else if (uc->uc_mcontext.fault_address) es.__esr = dm_linux_insn_wnr(*(const uint32_t *)(uintptr_t)uc->uc_mcontext.pc) << 6;   // no ESR record (qemu-user): WnR from the instruction
    return es;
}
// Darwin's per-process resource usage (libproc proc_pid_rusage, RUSAGE_INFO_V4): the fields the host reads, from /proc/self/io (bytes read from storage, bytes written),
// getrusage (major faults as page-ins, peak resident size as the lifetime peak footprint) (linux/compat.c)
#define RUSAGE_INFO_V4 4
struct rusage_info_v4 { uint64_t ri_diskio_bytesread, ri_diskio_byteswritten, ri_pageins, ri_logical_writes, ri_lifetime_max_phys_footprint, ri_phys_footprint; };
typedef void *rusage_info_t;
int dm_linux_proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);
#define proc_pid_rusage dm_linux_proc_pid_rusage   // hle_svc.c declares Darwin's prototype itself: the name moves so that declaration does not clash
// Darwin's fcntl commands the host uses: F_GETPATH (the path of a descriptor, from /proc/self/fd) and F_PUNCHHOLE (fallocate's FALLOC_FL_PUNCH_HOLE); any other command goes
// to the C library. F_GETPROTECTIONCLASS / F_SETPROTECTIONCLASS (iOS data protection) are not defined: their callers are iOS-only (linux/compat.c)
#include <fcntl.h>
#define F_GETPATH 0x10032
#define F_PUNCHHOLE 0x10063
typedef struct fpunchhole { unsigned int fp_flags, reserved; off_t fp_offset, fp_length; } fpunchhole_t;
int dm_linux_fcntl(int fd, int cmd, ...);
#define fcntl dm_linux_fcntl   // the same signature: a declaration after this one names dm_linux_fcntl too
#ifndef MAXPATHLEN
#define MAXPATHLEN 1024
#endif
// mincore: Linux reports only whether a page is resident (bit 0), not Darwin's MINCORE_MODIFIED. Taken as resident, a dirty-page count (hle_svc.c guest_file_dirty) becomes
// an upper bound: every resident page of a shared file mapping may need writing out. The guest-file mode (DM_GUEST_FILE) then stops the game early rather than late
#include <sys/mman.h>
static inline int dm_linux_mincore(void *addr, size_t len, char *vec) { return mincore(addr, len, (unsigned char *)vec); }   // Darwin's vector is char *, Linux's unsigned char *
#define mincore dm_linux_mincore
#define MINCORE_INCORE 0x1
#define MINCORE_MODIFIED 0x1
// confstr(_CS_DARWIN_USER_TEMP_DIR): the per-user temporary folder, TMPDIR here (an Android front end sets it to the app's cache folder), else /tmp (linux/compat.c)
#include <unistd.h>
#define _CS_DARWIN_USER_TEMP_DIR 0x10001
size_t dm_linux_confstr(int name, char *buf, size_t len);
#define confstr dm_linux_confstr
#ifdef __ANDROID__
static inline int getdtablesize(void) { return (int)sysconf(_SC_OPEN_MAX); }   // bionic dropped it; the descriptor table's size
#endif
// Time zones, for hle_time.c (CFTimeZone on Apple): whether an IANA name ("Asia/Tokyo") is in the system's database (zoneinfo files; Android's tzdata index), and the
// system's own zone name, 1 when found (linux/compat.c)
int dm_linux_tz_known(const char *name);
int dm_linux_tz_system(char *out, size_t n);
// Darwin's extended attributes: include/sys/xattr.h (Darwin's signatures, bound to linux/compat.c). ENOATTR is in Darwin's <errno.h>; Linux calls it ENODATA
#include <errno.h>
#ifndef ENOATTR
#define ENOATTR ENODATA
#endif
