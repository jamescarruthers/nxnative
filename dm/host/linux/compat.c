// Linux / Android compat (dm/host/linux): implementations behind the compat headers (dm_linux_compat.h, include/mach/mach.h, include/pthread/qos.h,
// include/mach-o/getsect.h). Linked into every Linux host and unit test (Makefile.linux, tests/Makefile.linux); never part of an Apple build.
#include "dm_linux_compat.h"
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/getsect.h>
#include <pthread/qos.h>
#include <signal.h>

#define RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) { flockfile(stderr); fprintf(stderr, "[dm] [RED] " __VA_ARGS__); fputc('\n', stderr); funlockfile(stderr); } } while (0)

// ---- fault-free copies (Mach vm_read_overwrite / vm_write) ----
// process_vm_readv / process_vm_writev on this process copy through the kernel, which fails with EFAULT on a page that is unmapped or lacks the access instead of
// raising SIGSEGV. Where they are missing (ENOSYS: qemu-user; EPERM: a seccomp policy), a pipe does the same: write() reads the source in the kernel and read() writes
// the destination there, each failing with EFAULT. The pipe is the calling thread's own (made on first use; pipe2 is async-signal-safe, and the crash handler copies
// with this), so no lock is taken. A copy is all or nothing, as Mach's: a short copy is a failure.
static _Atomic int g_pvm_missing;
static __thread int t_pipe[2] = {-1, -1};
static pthread_key_t g_pipe_key; static pthread_once_t g_pipe_once = PTHREAD_ONCE_INIT;
static void pipe_close(void *p) { (void)p; if (t_pipe[0] >= 0) { close(t_pipe[0]); close(t_pipe[1]); t_pipe[0] = t_pipe[1] = -1; } }
static void pipe_key(void) { pthread_key_create(&g_pipe_key, pipe_close); }
static int pipe_get(void) {
    if (t_pipe[0] >= 0) return 0;
    if (pipe2(t_pipe, O_CLOEXEC | O_NONBLOCK)) { t_pipe[0] = t_pipe[1] = -1; return -1; }
    pthread_once(&g_pipe_once, pipe_key); pthread_setspecific(g_pipe_key, (void *)1);
    return 0;
}
static void pipe_drain(void) { char b[512]; while (read(t_pipe[0], b, sizeof b) > 0) {} }
// one chunk of at most 4 KB (under any pipe's capacity): the source through write, the destination through read
static int pipe_copy(void *dst, const void *src, size_t n) {
    ssize_t w = write(t_pipe[1], src, n);
    if (w != (ssize_t)n) { if (w > 0) pipe_drain(); return -1; }
    ssize_t r = read(t_pipe[0], dst, n);
    if (r != (ssize_t)n) { pipe_drain(); return -1; }
    return 0;
}
static int copy_nofault(void *dst, const void *src, size_t n, int local_is_dst) {
    if (!n) return 0;
    if (!atomic_load_explicit(&g_pvm_missing, memory_order_relaxed)) {
        struct iovec l = {local_is_dst ? dst : (void *)src, n}, r = {local_is_dst ? (void *)src : dst, n};
        ssize_t k = local_is_dst ? process_vm_readv(getpid(), &l, 1, &r, 1, 0) : process_vm_writev(getpid(), &l, 1, &r, 1, 0);
        if (k == (ssize_t)n) return 0;
        if (k >= 0 || errno == EFAULT) return -1;
        if (errno != ENOSYS && errno != EPERM) return -1;
        atomic_store(&g_pvm_missing, 1);
    }
    int e = errno;
    if (pipe_get()) { errno = e; return -1; }
    for (size_t o = 0; o < n;) {
        size_t k = n - o < 4096 ? n - o : 4096;
        if (pipe_copy((char *)dst + o, (const char *)src + o, k)) { errno = e; return -1; }
        o += k;
    }
    errno = e;
    return 0;
}
kern_return_t vm_read_overwrite(task_t task, vm_address_t address, vm_size_t size, vm_address_t data, vm_size_t *outsize) {
    (void)task;
    if (outsize) *outsize = 0;
    if (copy_nofault((void *)data, (const void *)address, size, 1)) return KERN_INVALID_ADDRESS;
    if (outsize) *outsize = size;
    return KERN_SUCCESS;
}
kern_return_t vm_write(task_t task, vm_address_t address, vm_offset_t data, mach_msg_type_number_t count) {
    (void)task;
    return copy_nofault((void *)address, (const void *)data, count, 0) ? KERN_INVALID_ADDRESS : KERN_SUCCESS;
}

// ---- threads ----
int dm_linux_setname_self(const char *name) {
    char b[16]; snprintf(b, sizeof b, "%s", name);
    return (pthread_setname_np)(pthread_self(), b);   // the parentheses stop the one-argument macro: this calls glibc's / bionic's two-argument function
}
int pthread_cond_timedwait_relative_np(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *rel) {
    struct timespec ts;
#if defined(__ANDROID__) && __ANDROID_API__ < 30
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += rel->tv_sec; ts.tv_nsec += rel->tv_nsec; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    return pthread_cond_timedwait_monotonic_np(cond, mutex, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += rel->tv_sec; ts.tv_nsec += rel->tv_nsec; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    return pthread_cond_clockwait(cond, mutex, CLOCK_MONOTONIC, &ts);
#endif
}
static int stack_of(pthread_t t, void **lo, size_t *sz) {
    pthread_attr_t a;
    if (pthread_getattr_np(t, &a)) return -1;
    int r = pthread_attr_getstack(&a, lo, sz);
    pthread_attr_destroy(&a);
    return r;
}
void *pthread_get_stackaddr_np(pthread_t t) { void *lo; size_t sz; return stack_of(t, &lo, &sz) ? NULL : (char *)lo + sz; }
size_t pthread_get_stacksize_np(pthread_t t) { void *lo; size_t sz; return stack_of(t, &lo, &sz) ? 0 : sz; }

// QoS classes as nice values (Android's THREAD_PRIORITY_*: URGENT_DISPLAY -8, DISPLAY -4, DEFAULT 0, BACKGROUND 10)
static __thread qos_class_t t_qos = QOS_CLASS_UNSPECIFIED;
static int qos_nice(qos_class_t q) {
    switch (q) {
    case QOS_CLASS_USER_INTERACTIVE: return -8;
    case QOS_CLASS_USER_INITIATED: return -4;
    case QOS_CLASS_UTILITY: return 5;
    case QOS_CLASS_BACKGROUND: return 10;
    default: return 0;
    }
}
int pthread_set_qos_class_self_np(qos_class_t q, int relpri) {
    (void)relpri;
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), qos_nice(q)))
        RED_ONCE("thread QoS %#x: setpriority(nice %d) refused (%s): Linux threads keep their nice value (no CAP_SYS_NICE / RLIMIT_NICE)", q, qos_nice(q), strerror(errno));
    t_qos = q;   // recorded either way, as Darwin records the class even where the scheduler cannot honour it
    return 0;
}
int pthread_get_qos_class_np(pthread_t t, qos_class_t *q, int *relpri) {
    if (q) *q = pthread_equal(t, pthread_self()) ? t_qos : QOS_CLASS_UNSPECIFIED;
    if (relpri) *relpri = 0;
    return 0;
}
qos_class_t qos_class_self(void) { return t_qos; }
qos_class_t qos_class_main(void) { return QOS_CLASS_USER_INTERACTIVE; }
pthread_override_t pthread_override_qos_class_start_np(pthread_t t, qos_class_t q, int relpri) {
    (void)t; (void)q; (void)relpri;
    RED_ONCE("QoS override (priority inheritance for DM_QOS_MAP) has no Linux counterpart: not applied");
    return NULL;
}
int pthread_override_qos_class_end_np(pthread_override_t ov) { (void)ov; return 0; }
int pthread_attr_set_qos_class_np(pthread_attr_t *attr, qos_class_t q, int relpri) {
    (void)attr; (void)relpri;
    if (q != QOS_CLASS_UNSPECIFIED && q != QOS_CLASS_DEFAULT) RED_ONCE("thread attribute QoS %#x: not applied on Linux (the thread sets its own class)", q);
    return 0;
}

// ---- files ----
int renamex_np(const char *from, const char *to, unsigned int flags) {
    unsigned int lf = 0;
    if (flags & RENAME_SWAP) lf |= 2;    // RENAME_EXCHANGE
    if (flags & RENAME_EXCL) lf |= 1;    // RENAME_NOREPLACE
    if (flags & ~(unsigned)(RENAME_SWAP | RENAME_EXCL)) { errno = EINVAL; return -1; }
    return (int)syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, lf);
}

// ---- sorting ----
static void merge_pass(char *a, char *tmp, size_t n, size_t w, int (*cmp)(const void *, const void *)) {
    if (n < 2) return;
    size_t h = n / 2;
    merge_pass(a, tmp, h, w, cmp); merge_pass(a + h * w, tmp, n - h, w, cmp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) { if (cmp(a + j * w, a + i * w) < 0) memcpy(tmp + k++ * w, a + j++ * w, w); else memcpy(tmp + k++ * w, a + i++ * w, w); }
    while (i < h) memcpy(tmp + k++ * w, a + i++ * w, w);
    while (j < n) memcpy(tmp + k++ * w, a + j++ * w, w);
    memcpy(a, tmp, n * w);
}
int mergesort(void *base, size_t nel, size_t width, int (*compar)(const void *, const void *)) {
    if (!width) { errno = EINVAL; return -1; }
    if (nel < 2) return 0;
    char *tmp = malloc(nel * width);
    if (!tmp) return -1;
    merge_pass(base, tmp, nel, width, compar);
    free(tmp);
    return 0;
}

// ---- getsectiondata on ELF ----
// The host's registration tables first: the linker brackets each with __start_ / __stop_ (weak: a program that registers nothing in a section has neither).
#define SECT(n) extern const char __start_##n[] __attribute__((weak)), __stop_##n[] __attribute__((weak));
SECT(swhle) SECT(swforce) SECT(swsf) SECT(swnvn)
#undef SECT
struct sect_find { const char *name; uintptr_t addr; unsigned long size; };
// Any other section: by name in the section headers of the ELF file that holds the image (dladdr on the header pointer). Read once per lookup: the loader asks at
// startup only. An image the kernel mapped without a readable file (an APK's uncompressed library is a file at an offset) is not found: the caller reports it.
static uint8_t *elf_section(const void *in_image, const char *name, unsigned long *size) {
    Dl_info di;
    if (!dladdr(in_image, &di) || !di.dli_fname || !di.dli_fbase) return NULL;
    const char *path = di.dli_fname;
    char exe[4096];
    if (!*path || !strchr(path, '/')) { ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1); if (k <= 0) return NULL; exe[k] = 0; path = exe; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    uint8_t *ret = NULL; Elf64_Ehdr eh; Elf64_Shdr *sh = NULL; char *names = NULL;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_shentsize != sizeof(Elf64_Shdr) || eh.e_shstrndx >= eh.e_shnum) goto out;
    sh = malloc((size_t)eh.e_shnum * sizeof *sh);
    if (!sh || pread(fd, sh, (size_t)eh.e_shnum * sizeof *sh, (off_t)eh.e_shoff) != (ssize_t)((size_t)eh.e_shnum * sizeof *sh)) goto out;
    names = malloc(sh[eh.e_shstrndx].sh_size + 1);
    if (!names || pread(fd, names, sh[eh.e_shstrndx].sh_size, (off_t)sh[eh.e_shstrndx].sh_offset) != (ssize_t)sh[eh.e_shstrndx].sh_size) goto out;
    names[sh[eh.e_shstrndx].sh_size] = 0;
    // The load bias: dli_fbase is where the image's first PT_LOAD (vaddr 0 for PIE and shared objects, its link address otherwise) was mapped
    uintptr_t bias = eh.e_type == ET_EXEC ? 0 : (uintptr_t)di.dli_fbase;
    for (unsigned i = 1; i < eh.e_shnum; i++) {
        if (sh[i].sh_name >= sh[eh.e_shstrndx].sh_size || strcmp(names + sh[i].sh_name, name)) continue;
        if (!(sh[i].sh_flags & SHF_ALLOC)) break;   // not mapped: as absent
        ret = (uint8_t *)(bias + sh[i].sh_addr); *size = (unsigned long)sh[i].sh_size;
        break;
    }
out:
    free(sh); free(names); close(fd);
    return ret;
}
uint8_t *getsectiondata(const struct mach_header_64 *mhp, const char *segname, const char *sectname, unsigned long *size) {
    (void)segname;
    *size = 0;
#define SECT(n) if (!strcmp(sectname, #n)) { if (!__start_##n || __stop_##n <= __start_##n) return NULL; *size = (unsigned long)(__stop_##n - __start_##n); return (uint8_t *)__start_##n; }
    SECT(swhle) SECT(swforce) SECT(swsf) SECT(swnvn)
#undef SECT
    return elf_section(mhp, sectname, size);
}

// ---- Mach thread control (include/mach/mach.h) ----
#include <dirent.h>
#include <linux/futex.h>
#define DM_LINUX_SUSPEND_SIG (SIGRTMIN + 7)
static long futex(_Atomic int *a, int op, int v, const struct timespec *ts) { return syscall(SYS_futex, (int *)a, op, v, ts, NULL, 0); }
static pid_t my_tid(void) { return (pid_t)syscall(SYS_gettid); }
mach_port_t mach_thread_self(void) { return (mach_port_t)my_tid(); }
mach_port_t pthread_mach_thread_np(pthread_t t) { return pthread_equal(t, pthread_self()) ? (mach_port_t)my_tid() : MACH_PORT_NULL; }
// A suspension: free -> requested (the suspender) -> stopped (the handler, registers copied) -> resume (thread_resume) -> free (the handler, as it returns)
enum { SUS_FREE, SUS_REQ, SUS_STOPPED, SUS_RESUME };
typedef struct { _Atomic int state; _Atomic pid_t tid; arm_thread_state64_t regs; } suspension_t;
static suspension_t g_sus[32];
static pthread_once_t g_sus_once = PTHREAD_ONCE_INIT;
static void on_suspend_sig(int sig, siginfo_t *si, void *ucv) {
    (void)sig; (void)si;
    int e = errno; pid_t me = my_tid(); ucontext_t *uc = ucv;
    for (unsigned i = 0; i < sizeof g_sus / sizeof *g_sus; i++) {
        suspension_t *s = &g_sus[i];
        if (atomic_load(&s->tid) != me || atomic_load(&s->state) != SUS_REQ) continue;
        memcpy(&s->regs, &uc->uc_mcontext.regs[0], sizeof s->regs);
        atomic_store(&s->state, SUS_STOPPED); futex(&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL);
        int st;
        while ((st = atomic_load(&s->state)) == SUS_STOPPED) futex(&s->state, FUTEX_WAIT_PRIVATE, SUS_STOPPED, NULL);
        atomic_store(&s->tid, 0); atomic_store(&s->state, SUS_FREE);
        break;
    }
    errno = e;
}
// SA_ONSTACK: a guest thread can be interrupted while the rewriter's stubs keep data below its sp (no red zone on Linux): the handler must not run on that stack
static void sus_install(void) {
    struct sigaction sa = {.sa_sigaction = on_suspend_sig, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigfillset(&sa.sa_mask);
    sigaction(DM_LINUX_SUSPEND_SIG, &sa, NULL);
}
static suspension_t *sus_find(pid_t tid) { for (unsigned i = 0; i < sizeof g_sus / sizeof *g_sus; i++) if (atomic_load(&g_sus[i].tid) == tid) return &g_sus[i]; return NULL; }
kern_return_t thread_suspend(thread_act_t th) {
    pid_t tid = (pid_t)th;
    if (!tid || tid == my_tid()) return KERN_INVALID_ARGUMENT;
    pthread_once(&g_sus_once, sus_install);
    if (sus_find(tid)) return KERN_FAILURE;   // already suspended (Mach would count; the host never nests)
    suspension_t *s = NULL;
    for (unsigned i = 0; i < sizeof g_sus / sizeof *g_sus && !s; i++) { int f = SUS_FREE; pid_t z = 0;
        if (atomic_load(&g_sus[i].tid) == 0 && atomic_compare_exchange_strong(&g_sus[i].tid, &z, tid)) {
            if (atomic_compare_exchange_strong(&g_sus[i].state, &f, SUS_REQ)) s = &g_sus[i]; else atomic_store(&g_sus[i].tid, 0); } }
    if (!s) return KERN_NO_SPACE;
    if (syscall(SYS_tgkill, getpid(), tid, DM_LINUX_SUSPEND_SIG)) { atomic_store(&s->state, SUS_FREE); atomic_store(&s->tid, 0); return KERN_INVALID_ARGUMENT; }
    uint64_t end = mach_absolute_time() + 250000000ull;
    for (;;) {
        int st = atomic_load(&s->state);
        if (st == SUS_STOPPED) return KERN_SUCCESS;
        uint64_t now = mach_absolute_time();
        if (now >= end) {   // not taken: withdraw the request (a handler that runs later finds none and returns at once)
            int r = SUS_REQ;
            if (atomic_compare_exchange_strong(&s->state, &r, SUS_FREE)) { atomic_store(&s->tid, 0); return KERN_FAILURE; }
            continue;   // it stopped just now
        }
        struct timespec ts = {0, (long)((end - now) < 10000000ull ? (end - now) : 10000000ull)};
        futex(&s->state, FUTEX_WAIT_PRIVATE, SUS_REQ, &ts);
    }
}
kern_return_t thread_resume(thread_act_t th) {
    suspension_t *s = sus_find((pid_t)th);
    int st = SUS_STOPPED;
    if (!s || !atomic_compare_exchange_strong(&s->state, &st, SUS_RESUME)) return KERN_FAILURE;
    futex(&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL);
    return KERN_SUCCESS;
}
kern_return_t thread_get_state(thread_act_t th, thread_state_flavor_t flavor, thread_state_t state, mach_msg_type_number_t *count) {
    if (flavor != ARM_THREAD_STATE64 || !count || *count < ARM_THREAD_STATE64_COUNT) return KERN_INVALID_ARGUMENT;
    suspension_t *s = sus_find((pid_t)th);
    if (!s || atomic_load(&s->state) != SUS_STOPPED) return KERN_FAILURE;   // Linux reads another thread's registers only while it is stopped here
    memcpy(state, &s->regs, sizeof s->regs); *count = ARM_THREAD_STATE64_COUNT;
    return KERN_SUCCESS;
}
// /proc/self/task/<tid>/stat with system calls only (no stdio, no malloc: the callers may have a thread stopped that holds their locks)
kern_return_t thread_info(thread_act_t th, thread_flavor_t flavor, thread_info_t info, mach_msg_type_number_t *count) {
    if (flavor != THREAD_BASIC_INFO || !count || *count < THREAD_BASIC_INFO_COUNT) return KERN_INVALID_ARGUMENT;
    char path[64], b[1024]; snprintf(path, sizeof path, "/proc/self/task/%u/stat", th);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return KERN_INVALID_ARGUMENT;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return KERN_FAILURE;
    b[n] = 0;
    char *p = strrchr(b, ')');   // the name (field 2) may hold spaces and parentheses: the fields after it start past the last ')'
    if (!p || p[1] != ' ') return KERN_FAILURE;
    p += 2;
    char state = *p; unsigned long long v[13] = {0}; int f = 3;
    for (char *q = p; *q && f < 16; q++) if (*q == ' ') { f++; if (f >= 4 && f <= 15) v[f - 4] = strtoull(q + 1, NULL, 10); }
    long hz = sysconf(_SC_CLK_TCK); if (hz <= 0) hz = 100;
    unsigned long long ut = v[14 - 4], stt = v[15 - 4];   // utime, stime (fields 14, 15) in clock ticks
    thread_basic_info_data_t *bi = (thread_basic_info_data_t *)info; memset(bi, 0, sizeof *bi);
    bi->user_time.seconds = (int)(ut / (unsigned long long)hz); bi->user_time.microseconds = (int)(ut % (unsigned long long)hz * 1000000ull / (unsigned long long)hz);
    bi->system_time.seconds = (int)(stt / (unsigned long long)hz); bi->system_time.microseconds = (int)(stt % (unsigned long long)hz * 1000000ull / (unsigned long long)hz);
    bi->run_state = state == 'R' ? TH_STATE_RUNNING : state == 'D' ? TH_STATE_UNINTERRUPTIBLE : state == 'T' || state == 't' ? TH_STATE_STOPPED : state == 'Z' || state == 'X' ? TH_STATE_HALTED : TH_STATE_WAITING;
    bi->suspend_count = sus_find((pid_t)th) ? 1 : 0;
    *count = THREAD_BASIC_INFO_COUNT;
    return KERN_SUCCESS;
}
kern_return_t task_threads(task_t task, thread_act_array_t *threads, mach_msg_type_number_t *count) {
    (void)task;
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return KERN_FAILURE;
    size_t cap = 4096; thread_act_t *a = mmap(NULL, cap * sizeof *a, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) { close(fd); return KERN_NO_SPACE; }
    mach_msg_type_number_t n = 0; char buf[4096]; long k;
    while ((k = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0)
        for (long o = 0; o < k;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d = (void *)(buf + o);
            if (d->name[0] >= '0' && d->name[0] <= '9' && n < cap) a[n++] = (thread_act_t)strtoul(d->name, NULL, 10);
            o += d->reclen;
        }
    close(fd);
    // trim to what vm_deallocate(task, a, n * sizeof *a) will unmap (whole pages)
    size_t pg = (size_t)getpagesize(), keep = (n * sizeof *a + pg - 1) & ~(pg - 1), all = cap * sizeof *a;
    if (!keep) keep = pg;
    if (keep < all) munmap((char *)a + keep, all - keep);
    *threads = a; *count = n;
    return KERN_SUCCESS;
}

// ---- process (crt_externs.h, mach-o/dyld.h, os/proc.h, proc_pid_rusage) ----
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <os/proc.h>
#include <sys/clonefile.h>
#include <sys/ioctl.h>
#define DM_LINUX_XATTR_IMPL   // the C library's <sys/xattr.h>, not the Darwin one in include/sys
#include <sys/xattr.h>
#include <linux/fs.h>
extern char **environ;
static int g_argc; static char **g_argv;
static void capture_args(int argc, char **argv, char **envp) { (void)envp; g_argc = argc; g_argv = argv; }
__attribute__((used, section(".init_array"))) static void (*const g_capture_args)(int, char **, char **) = capture_args;
char ***_NSGetEnviron(void) { return &environ; }
char ***_NSGetArgv(void) { return &g_argv; }
int *_NSGetArgc(void) { return &g_argc; }
int _NSGetExecutablePath(char *buf, uint32_t *bufsize) {
    char p[4096]; ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n <= 0) return -1;
    if ((uint32_t)n + 1 > *bufsize) { *bufsize = (uint32_t)n + 1; return -1; }
    memcpy(buf, p, (size_t)n); buf[n] = 0;
    return 0;
}
// A "Key: value kB" line of a /proc file, in bytes (-1: absent); read with system calls only
static int64_t proc_kb(const char *path, const char *key) {
    char b[8192]; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return -1; b[n] = 0;
    size_t kl = strlen(key);
    for (char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL)
        if (!strncmp(l, key, kl) && l[kl] == ':') return (int64_t)strtoll(l + kl + 1, NULL, 10) * (strstr(l, "kB") && strstr(l, "kB") < strchr(l, '\n') ? 1024 : 1);
    return -1;
}
uint64_t os_proc_available_memory(void) {
#ifdef __ANDROID__
    int64_t a = proc_kb("/proc/meminfo", "MemAvailable");
    return a > 0 ? (uint64_t)a : 0;
#else
    return 0;
#endif
}
int dm_linux_proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer) {
    if (pid != getpid() || flavor != RUSAGE_INFO_V4 || !buffer) { errno = EINVAL; return -1; }
    struct rusage_info_v4 *ri = (struct rusage_info_v4 *)buffer; memset(ri, 0, sizeof *ri);
    int64_t r = proc_kb("/proc/self/io", "read_bytes"), w = proc_kb("/proc/self/io", "write_bytes"), wc = proc_kb("/proc/self/io", "wchar");
    ri->ri_diskio_bytesread = r > 0 ? (uint64_t)r : 0; ri->ri_diskio_byteswritten = w > 0 ? (uint64_t)w : 0; ri->ri_logical_writes = wc > 0 ? (uint64_t)wc : 0;
    struct rusage ru; if (!getrusage(RUSAGE_SELF, &ru)) { ri->ri_pageins = (uint64_t)ru.ru_majflt; ri->ri_lifetime_max_phys_footprint = (uint64_t)ru.ru_maxrss * 1024; }
    int64_t an = proc_kb("/proc/self/status", "RssAnon"), sw = proc_kb("/proc/self/status", "VmSwap");
    ri->ri_phys_footprint = (uint64_t)(an > 0 ? an : 0) + (uint64_t)(sw > 0 ? sw : 0);
    return 0;
}
kern_return_t task_info(task_t task, task_flavor_t flavor, task_info_t info, mach_msg_type_number_t *count) {
    (void)task;
    if (flavor != TASK_VM_INFO || !count || *count < TASK_VM_INFO_COUNT) return KERN_INVALID_ARGUMENT;
    task_vm_info_data_t *vi = (task_vm_info_data_t *)info; memset(vi, 0, sizeof *vi);
    int64_t vs = proc_kb("/proc/self/status", "VmSize"), rss = proc_kb("/proc/self/status", "VmRSS"), hwm = proc_kb("/proc/self/status", "VmHWM"),
            an = proc_kb("/proc/self/status", "RssAnon"), fi = proc_kb("/proc/self/status", "RssFile"), sh = proc_kb("/proc/self/status", "RssShmem"), sw = proc_kb("/proc/self/status", "VmSwap");
#define NN(x) ((uint64_t)((x) > 0 ? (x) : 0))
    vi->virtual_size = NN(vs); vi->resident_size = NN(rss); vi->resident_size_peak = NN(hwm); vi->page_size = getpagesize();
    vi->internal = NN(an) + NN(sh); vi->external = NN(fi); vi->compressed = NN(sw); vi->phys_footprint = vi->internal + vi->compressed;
#undef NN
    *count = TASK_VM_INFO_COUNT;
    return KERN_SUCCESS;
}

// ---- address space ----
// One /proc/self/maps line at a time through a small buffer (system calls only): calls fn(lo, hi, perms) until it returns nonzero
static int maps_each(int (*fn)(uint64_t lo, uint64_t hi, const char *perm, void *ctx), void *ctx) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    char b[4096]; size_t have = 0; int r = 0; ssize_t n;
    while (!r && (n = read(fd, b + have, sizeof b - 1 - have)) > 0) {
        have += (size_t)n; b[have] = 0;
        char *l = b, *nl;
        while (!r && (nl = strchr(l, '\n'))) {
            *nl = 0; char *e; uint64_t lo = strtoull(l, &e, 16), hi = *e == '-' ? strtoull(e + 1, &e, 16) : 0;
            if (*e == ' ') r = fn(lo, hi, e + 1, ctx);
            l = nl + 1;
        }
        have = (size_t)(b + have - l); memmove(b, l, have);
        if (have == sizeof b - 1) have = 0;   // a line longer than the buffer: a path; its address fields were in an earlier read
    }
    close(fd);
    return r;
}
// One mapping's line after its addresses: "rwxp offset major:minor inode path" (the path may be absent or cut off)
struct maps_line { char perm[4]; uint64_t off, ino; unsigned dev_major, dev_minor; const char *path; };
static void maps_parse(const char *rest, struct maps_line *l) {
    memset(l, 0, sizeof *l); memcpy(l->perm, rest, 4);
    char *e; l->off = strtoull(rest + 5, &e, 16);
    if (*e == ' ') { l->dev_major = (unsigned)strtoul(e + 1, &e, 16); if (*e == ':') l->dev_minor = (unsigned)strtoul(e + 1, &e, 16); }
    if (*e == ' ') l->ino = strtoull(e + 1, &e, 10);
    while (*e == ' ') e++;
    l->path = e;
}
// Whether a mapping is a file the kernel pages in and out (Mach's external pager: a vnode), not anonymous or shared memory: a path on a file system, but not a memfd
// ("/memfd:name (deleted)"), shared anonymous memory ("/dev/zero (deleted)"), System V shared memory ("/SYSV...") or a tmpfs-backed name the kernel gives ("[anon_shmem:...]")
static int maps_external(const struct maps_line *l) {
    return l->ino && l->path[0] == '/' && strncmp(l->path, "/memfd:", 7) && strncmp(l->path, "/dev/zero", 9) && strncmp(l->path, "/SYSV", 5);
}
struct region_q { uint64_t at, lo, hi; struct maps_line l; char path[64]; };
static int region_fn(uint64_t lo, uint64_t hi, const char *perm, void *ctx) {
    struct region_q *q = ctx;
    if (hi <= q->at) return 0;
    q->lo = lo; q->hi = hi; maps_parse(perm, &q->l);
    snprintf(q->path, sizeof q->path, "%s", q->l.path); q->l.path = q->path;   // the line's buffer is gone once maps_each returns
    return 1;
}
static vm_prot_t maps_prot(const char *perm) { return (perm[0] == 'r' ? VM_PROT_READ : 0) | (perm[1] == 'w' ? VM_PROT_WRITE : 0) | (perm[2] == 'x' ? VM_PROT_EXECUTE : 0); }
static kern_return_t region(uint64_t *address, uint64_t *size, vm_region_info_t info, mach_msg_type_number_t *count) {
    if (!count || *count < VM_REGION_BASIC_INFO_COUNT_64) return KERN_INVALID_ARGUMENT;
    struct region_q q = {.at = *address};
    if (maps_each(region_fn, &q) != 1) return KERN_INVALID_ADDRESS;   // none at or above: as Mach
    vm_region_basic_info_data_64_t *bi = (vm_region_basic_info_data_64_t *)info; memset(bi, 0, sizeof *bi);
    bi->protection = maps_prot(q.l.perm);
    bi->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE; bi->shared = q.l.perm[3] == 's'; bi->offset = q.l.off;
    *address = q.lo; *size = q.hi - q.lo; *count = VM_REGION_BASIC_INFO_COUNT_64;
    return KERN_SUCCESS;
}
kern_return_t vm_region_64(task_t task, vm_address_t *address, vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *object) {
    (void)task; if (object) *object = MACH_PORT_NULL;
    if (flavor != VM_REGION_BASIC_INFO_64) return KERN_INVALID_ARGUMENT;
    uint64_t a = *address, s = 0; kern_return_t kr = region(&a, &s, info, count);
    if (kr == KERN_SUCCESS) { *address = (vm_address_t)a; *size = (vm_size_t)s; }
    return kr;
}
kern_return_t mach_vm_region(task_t task, mach_vm_address_t *address, mach_vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *object) {
    (void)task; if (object) *object = MACH_PORT_NULL;
    if (flavor != VM_REGION_BASIC_INFO_64) return KERN_INVALID_ARGUMENT;
    return region(address, size, info, count);
}
// The submap view: Linux has no submaps (is_submap 0 at any depth). Filled from the mapping's line: protection, offset, share mode, external pager; the page counts
// (pages_resident, pages_dirtied, ...) and object ids are not in /proc/self/maps and stay 0 (include/mach/mach.h)
static kern_return_t region_recurse(uint64_t *address, uint64_t *size, natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count) {
    if (!count || *count < VM_REGION_SUBMAP_INFO_COUNT_64 || !depth) return KERN_INVALID_ARGUMENT;
    struct region_q q = {.at = *address};
    if (maps_each(region_fn, &q) != 1) return KERN_INVALID_ADDRESS;
    vm_region_submap_info_data_64_t *si = (vm_region_submap_info_data_64_t *)info; memset(si, 0, sizeof *si);
    si->protection = maps_prot(q.l.perm); si->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE; si->offset = q.l.off;
    si->external_pager = (unsigned char)maps_external(&q.l);
    si->share_mode = q.l.perm[3] == 's' ? SM_SHARED : q.l.ino ? SM_COW : SM_PRIVATE;
    si->is_submap = 0;
    *address = q.lo; *size = q.hi - q.lo; *count = VM_REGION_SUBMAP_INFO_COUNT_64;
    return KERN_SUCCESS;
}
kern_return_t vm_region_recurse_64(task_t task, vm_address_t *address, vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count) {
    (void)task;
    uint64_t a = *address, s = 0; kern_return_t kr = region_recurse(&a, &s, depth, info, count);
    if (kr == KERN_SUCCESS) { *address = (vm_address_t)a; *size = (vm_size_t)s; }
    return kr;
}
kern_return_t mach_vm_region_recurse(task_t task, mach_vm_address_t *address, mach_vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count) {
    (void)task;
    return region_recurse(address, size, depth, info, count);
}
static int top_fn(uint64_t lo, uint64_t hi, const char *perm, void *ctx) { (void)lo; (void)perm; if (hi > *(uint64_t *)ctx && hi < (1ull << 60)) *(uint64_t *)ctx = hi; return 0; }
uint64_t dm_linux_vm_max_address(void) {
    static _Atomic uint64_t g_max;
    uint64_t m = atomic_load_explicit(&g_max, memory_order_relaxed);
    if (m) return m;
    uint64_t top = 0; maps_each(top_fn, &top);   // the stack and vdso sit just under the top of the user range
    m = 1ull << 39; while (m < top) m <<= 1;      // 39, 42, 47, 48 or 52 VA bits
    atomic_store(&g_max, m);
    return m;
}

// ---- clonefile: a copy of a file or tree with its metadata ----
static int copy_xattrs(int from, int to) {
    char names[4096]; ssize_t n = flistxattr(from, names, sizeof names);
    if (n < 0) return errno == ENOTSUP ? 0 : -1;
    for (char *k = names; k < names + n; k += strlen(k) + 1) {
        char v[4096]; ssize_t vn = fgetxattr(from, k, v, sizeof v);
        if (vn < 0) return -1;
        if (fsetxattr(to, k, v, (size_t)vn, 0) && errno != ENOTSUP && errno != EPERM) return -1;   // security.* / system.* may be refused to an app: as APFS's clone, only what can be kept
    }
    return 0;
}
static void copy_times(int from_fd, int to_fd) {
    struct stat st; if (fstat(from_fd, &st)) return;
    struct timespec t[2] = {st.st_atim, st.st_mtim}; futimens(to_fd, t);
}
static int clone_file(const char *src, const char *dst, const struct stat *st) {
    int in = open(src, O_RDONLY | O_CLOEXEC); if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st->st_mode & 07777);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    int r = 0;
    if (ioctl(out, FICLONE, in)) {   // no reflink here: copy the bytes
        char b[65536]; ssize_t k;
        while ((k = read(in, b, sizeof b)) > 0) for (ssize_t o = 0; o < k;) { ssize_t w = write(out, b + o, (size_t)(k - o)); if (w <= 0) { r = -1; break; } o += w; }
        if (k < 0) r = -1;
    }
    if (!r) r = copy_xattrs(in, out);
    if (!r) { fchmod(out, st->st_mode & 07777); copy_times(in, out); }
    int e = errno; close(in); if (close(out)) r = -1; errno = e;
    return r;
}
static int rm_rf(const char *p) {
    struct stat st; if (lstat(p, &st)) return 0;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(p);
        if (d) { struct dirent *e; char c[4096];
            while ((e = readdir(d))) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; snprintf(c, sizeof c, "%s/%s", p, e->d_name); rm_rf(c); }
            closedir(d); }
        return rmdir(p);
    }
    return unlink(p);
}
static int clone_tree(const char *src, const char *dst) {
    struct stat st; if (lstat(src, &st)) return -1;
    if (S_ISLNK(st.st_mode)) { char t[4096]; ssize_t n = readlink(src, t, sizeof t - 1); if (n < 0) return -1; t[n] = 0; return symlink(t, dst); }
    if (S_ISREG(st.st_mode)) return clone_file(src, dst, &st);
    if (!S_ISDIR(st.st_mode)) { errno = ENOTSUP; return -1; }
    if (mkdir(dst, (st.st_mode & 07777) | 0700)) return -1;
    DIR *d = opendir(src); if (!d) return -1;
    struct dirent *e; int r = 0; char a[4096], b[4096];
    while (!r && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if ((size_t)snprintf(a, sizeof a, "%s/%s", src, e->d_name) >= sizeof a || (size_t)snprintf(b, sizeof b, "%s/%s", dst, e->d_name) >= sizeof b) { errno = ENAMETOOLONG; r = -1; break; }
        r = clone_tree(a, b);
    }
    int er = errno; closedir(d);
    if (!r) { int sf = open(src, O_RDONLY | O_DIRECTORY | O_CLOEXEC), df = open(dst, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (sf >= 0 && df >= 0) { if (copy_xattrs(sf, df)) r = -1; else { fchmod(df, st.st_mode & 07777); copy_times(sf, df); } er = errno; }
        if (sf >= 0) close(sf); if (df >= 0) close(df); }
    errno = er;
    return r;
}
int clonefile(const char *src, const char *dst, uint32_t flags) {
    struct stat st;
    if ((flags & CLONE_NOFOLLOW ? lstat : stat)(src, &st)) return -1;
    if (!lstat(dst, &(struct stat){0})) { errno = EEXIST; return -1; }
    if (clone_tree(src, dst)) { int e = errno; rm_rf(dst); errno = e; return -1; }
    return 0;
}

// ---- extended attributes with Darwin's signatures (include/sys/xattr.h binds getxattr / setxattr / removexattr there to these) ----
enum { D_NOFOLLOW = 0x0001, D_CREATE = 0x0002, D_REPLACE = 0x0004 };   // Darwin's option values, as include/sys/xattr.h defines them
ssize_t dm_linux_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options);
int dm_linux_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options);
int dm_linux_removexattr(const char *path, const char *name, int options);
static const char *xname(const char *name, char *buf, size_t n) {
    if (!strncmp(name, "user.", 5) || !strncmp(name, "security.", 9) || !strncmp(name, "system.", 7) || !strncmp(name, "trusted.", 8)) return name;
    snprintf(buf, n, "user.%s", name); return buf;
}
ssize_t dm_linux_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    if (position) { errno = EINVAL; return -1; }   // resource forks only, on Darwin
    char b[300]; const char *n = xname(name, b, sizeof b);
    return options & D_NOFOLLOW ? lgetxattr(path, n, value, size) : getxattr(path, n, value, size);
}
int dm_linux_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) {
    if (position) { errno = EINVAL; return -1; }
    char b[300]; const char *n = xname(name, b, sizeof b);
    int fl = (options & D_CREATE ? XATTR_CREATE : 0) | (options & D_REPLACE ? XATTR_REPLACE : 0);
    return options & D_NOFOLLOW ? lsetxattr(path, n, value, size, fl) : setxattr(path, n, value, size, fl);
}
int dm_linux_removexattr(const char *path, const char *name, int options) {
    char b[300]; const char *n = xname(name, b, sizeof b);
    return options & D_NOFOLLOW ? lremovexattr(path, n) : removexattr(path, n);
}

// ---- Mach-O image symbols ----
// The unit tests name the executable's image as &_mh_execute_header for getsectiondata: here a byte inside the executable (weak; any address in the image does, since
// getsectiondata looks up the image that holds it)
__asm__(".pushsection .rodata\n.weak _mh_execute_header\n.type _mh_execute_header, %object\n_mh_execute_header:\n.byte 0\n.size _mh_execute_header, 1\n.popsection\n");

// ---- sysctl (include/sys/sysctl.h) ----
#include <sys/sysctl.h>
#include <sys/utsname.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
static int sysctl_out(void *oldp, size_t *oldlenp, const void *v, size_t n) {
    if (!oldp) { *oldlenp = n; return 0; }
    if (*oldlenp < n) { errno = ENOMEM; return -1; }
    memcpy(oldp, v, n); *oldlenp = n; return 0;
}
static void model_name(char *out, size_t n) {   // the device model, as hw.model / hw.machine name it on Apple devices
    out[0] = 0;
#ifdef __ANDROID__
    char v[PROP_VALUE_MAX] = "";
    if (__system_property_get("ro.product.model", v) > 0) { snprintf(out, n, "%s", v); return; }
#endif
    static const char *const files[] = {"/proc/device-tree/model", "/sys/class/dmi/id/product_name"};
    for (unsigned i = 0; i < sizeof files / sizeof *files && !out[0]; i++) {
        int fd = open(files[i], O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        ssize_t k = read(fd, out, n - 1); close(fd);
        out[k > 0 ? k : 0] = 0;
        size_t l = strlen(out); while (l && (out[l - 1] == '\n' || out[l - 1] == ' ')) out[--l] = 0;   // device-tree strings end in NUL, DMI ones in a newline
    }
    struct utsname u;
    if (!out[0] && !uname(&u)) snprintf(out, n, "%s", u.machine);
}
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    if (newp || newlen) { errno = EPERM; return -1; }
    if (!strcmp(name, "hw.model") || !strcmp(name, "hw.machine")) { char m[128]; model_name(m, sizeof m); return sysctl_out(oldp, oldlenp, m, strlen(m) + 1); }
    RED_ONCE("linux: sysctlbyname(\"%s\") is not implemented", name);
    errno = ENOENT; return -1;
}
static int64_t start_time_us(void) {   // the process creation time, wall clock in microseconds: btime from /proc/stat plus starttime (field 22) of /proc/self/stat
    char b[1024]; int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    ssize_t k = read(fd, b, sizeof b - 1); close(fd); if (k <= 0) return -1; b[k] = 0;
    char *p = strrchr(b, ')'); if (!p) return -1;
    unsigned long long ticks = 0; int f = 2;   // p is at the end of field 2
    for (char *s = p + 1; *s; s++) if (*s == ' ' && ++f == 22) { ticks = strtoull(s + 1, NULL, 10); break; }
    if (f != 22) return -1;
    char st[4096]; fd = open("/proc/stat", O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    k = read(fd, st, sizeof st - 1); close(fd); if (k <= 0) return -1; st[k] = 0;
    char *bt = strstr(st, "\nbtime "); if (!bt) return -1;
    long hz = sysconf(_SC_CLK_TCK); if (hz <= 0) hz = 100;
    return (int64_t)strtoll(bt + 7, NULL, 10) * 1000000 + (int64_t)(ticks * 1000000ull / (unsigned long long)hz);
}
int sysctl(int *name, unsigned namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    if (newp || newlen) { errno = EPERM; return -1; }
    if (namelen == 4 && name[0] == CTL_KERN && name[1] == KERN_PROC && name[2] == KERN_PROC_PID && name[3] == getpid()) {
        int64_t us = start_time_us(); if (us < 0) { errno = ENOENT; return -1; }
        struct kinfo_proc kp; memset(&kp, 0, sizeof kp);
        kp.kp_proc.p_starttime.tv_sec = (time_t)(us / 1000000); kp.kp_proc.p_starttime.tv_usec = (suseconds_t)(us % 1000000);
        return sysctl_out(oldp, oldlenp, &kp, sizeof kp);
    }
    RED_ONCE("linux: sysctl {%d, %d, ...} is not implemented", namelen > 0 ? name[0] : -1, namelen > 1 ? name[1] : -1);
    errno = ENOENT; return -1;
}

// ---- funopen on fopencookie (glibc; bionic has its own) ----
#ifndef __ANDROID__
typedef struct {
    void *cookie;
    int (*readfn)(void *, char *, int); int (*writefn)(void *, const char *, int); off_t (*seekfn)(void *, off_t, int); int (*closefn)(void *);
} funopen_t;
static ssize_t fo_read(void *c, char *b, size_t n) { funopen_t *f = c; return f->readfn(f->cookie, b, n > INT_MAX ? INT_MAX : (int)n); }
static ssize_t fo_write(void *c, const char *b, size_t n) { funopen_t *f = c; int r = f->writefn(f->cookie, b, n > INT_MAX ? INT_MAX : (int)n); return r < 0 ? 0 : r; }
static int fo_seek(void *c, off64_t *off, int whence) {
    funopen_t *f = c; off_t r = f->seekfn(f->cookie, (off_t)*off, whence);
    if (r < 0) return -1;
    *off = r; return 0;
}
static int fo_close(void *c) { funopen_t *f = c; int r = f->closefn ? f->closefn(f->cookie) : 0; free(f); return r; }
FILE *funopen(const void *cookie, int (*readfn)(void *, char *, int), int (*writefn)(void *, const char *, int), off_t (*seekfn)(void *, off_t, int),
              int (*closefn)(void *)) {
    if (!readfn && !writefn) { errno = EINVAL; return NULL; }
    funopen_t *f = malloc(sizeof *f); if (!f) return NULL;
    *f = (funopen_t){(void *)cookie, readfn, writefn, seekfn, closefn};
    cookie_io_functions_t io = {readfn ? fo_read : NULL, writefn ? fo_write : NULL, seekfn ? fo_seek : NULL, fo_close};
    FILE *s = fopencookie(f, readfn && writefn ? "r+" : readfn ? "r" : "w", io);
    if (!s) free(f);
    return s;
}
#endif

// ---- memory the host aliases: memfds and their mappings (include/mach/mach.h dm_linux_memfd, dm_linux_vm_share) ----
// A table of address ranges and the file range mapped there (a descriptor of its own, dup'ed, and the file's device and inode). mach_vm_remap maps that descriptor again for a
// range the table covers, when /proc/self/maps still shows the same file at the same offset there: no mremap with an old size of 0, no /proc/self/map_files
#include <sys/sysmacros.h>
int dm_linux_memfd(const char *name, uint64_t size) {
    int fd = (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);   // the system call: bionic declares memfd_create only from API 30
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size)) { int e = errno; close(fd); errno = e; return -1; }
    return fd;
}
struct vshare { uint64_t lo, hi, off, ino; dev_t dev; int fd; };
static struct vshare *g_vs; static int g_nvs, g_cvs;
static pthread_mutex_t g_vs_mu = PTHREAD_MUTEX_INITIALIZER;
// Take [lo, hi) out of the table (caller holds g_vs_mu): entries inside it go, entries across its ends are cut (a split one gets a descriptor of its own). -1 when out of memory
static int vs_cut(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < g_nvs; i++) {
        struct vshare *v = &g_vs[i];
        if (v->hi <= lo || v->lo >= hi) continue;
        if (v->lo < lo && v->hi > hi) {   // split in two
            if (g_nvs == g_cvs) { int c = g_cvs ? 2 * g_cvs : 16; struct vshare *t = realloc(g_vs, (size_t)c * sizeof *t); if (!t) return -1; g_vs = t; g_cvs = c; v = &g_vs[i]; }
            int fd = fcntl(v->fd, F_DUPFD_CLOEXEC, 0); if (fd < 0) return -1;
            g_vs[g_nvs++] = (struct vshare){hi, v->hi, v->off + (hi - v->lo), v->ino, v->dev, fd};
            v->hi = lo;
        } else if (v->lo < lo) v->hi = lo;
        else if (v->hi > hi) { v->off += hi - v->lo; v->lo = hi; }
        else { close(v->fd); g_vs[i--] = g_vs[--g_nvs]; }
    }
    return 0;
}
int dm_linux_vm_share(void *addr, size_t len, int fd, uint64_t off) {
    uint64_t lo = (uintptr_t)addr, hi = lo + len; struct stat st;
    if (!len || hi < lo || fstat(fd, &st)) { errno = EINVAL; return -1; }
    int d = fcntl(fd, F_DUPFD_CLOEXEC, 0); if (d < 0) return -1;
    pthread_mutex_lock(&g_vs_mu);
    int r = vs_cut(lo, hi);
    if (!r && g_nvs == g_cvs) { int c = g_cvs ? 2 * g_cvs : 16; struct vshare *t = realloc(g_vs, (size_t)c * sizeof *t); if (t) { g_vs = t; g_cvs = c; } else r = -1; }
    if (!r) g_vs[g_nvs++] = (struct vshare){lo, hi, off, (uint64_t)st.st_ino, st.st_dev, d};
    pthread_mutex_unlock(&g_vs_mu);
    if (r) { close(d); errno = ENOMEM; }
    return r;
}
void dm_linux_vm_unshare(void *addr, size_t len) {
    pthread_mutex_lock(&g_vs_mu);
    if (vs_cut((uintptr_t)addr, (uintptr_t)addr + len)) RED_ONCE("linux: dm_linux_vm_unshare: out of memory splitting an entry; the range stays in the table");
    pthread_mutex_unlock(&g_vs_mu);
}
int dm_linux_vm_share_fd(const void *addr, uint64_t *off) {
    uint64_t a = (uintptr_t)addr; int fd = -1;
    pthread_mutex_lock(&g_vs_mu);
    for (int i = 0; i < g_nvs && fd < 0; i++) if (a >= g_vs[i].lo && a < g_vs[i].hi) { fd = g_vs[i].fd; if (off) *off = g_vs[i].off + (a - g_vs[i].lo); }
    pthread_mutex_unlock(&g_vs_mu);
    return fd;
}

// ---- vm_remap / mach_vm_remap (include/mach/mach.h) ----
#define SHARE_PIECES 64
struct share_piece { uint64_t lo, hi, file_off, ino; unsigned dev_major, dev_minor; int prot; };
struct share_q { uint64_t lo, hi; int ok, n; vm_prot_t prot; struct share_piece piece[SHARE_PIECES]; };
static int share_fn(uint64_t lo, uint64_t hi, const char *perm, void *ctx) {   // ok while [q->lo, q->hi) is covered by shared mappings, from the lowest up
    struct share_q *q = ctx;
    if (hi <= q->lo) return 0;
    if (lo > q->lo || perm[3] != 's') { q->ok = 0; return 1; }
    struct maps_line l; maps_parse(perm, &l);
    int prot = (perm[0] == 'r' ? PROT_READ : 0) | (perm[1] == 'w' ? PROT_WRITE : 0) | (perm[2] == 'x' ? PROT_EXEC : 0);
    if (!q->n) q->prot = maps_prot(perm);
    if (q->n < SHARE_PIECES) q->piece[q->n] = (struct share_piece){lo, hi, l.off, l.ino, l.dev_major, l.dev_minor, prot};   // each mapping and where it lies in its file
    q->n++;
    q->lo = hi;
    if (hi >= q->hi) { q->ok = 1; return 1; }
    return 0;
}
// The file of the mapping that holds [lo, hi), from /proc/self/map_files: by its exact name, else by the entry that contains it (under qemu-user /proc/self/maps is the
// guest's view, while map_files lists the host's mappings, which qemu splits and merges in its own way; the file and its offsets are the same)
static int map_file_open(uint64_t lo, uint64_t hi) {
    char path[96]; snprintf(path, sizeof path, "/proc/self/map_files/%llx-%llx", (unsigned long long)lo, (unsigned long long)hi);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) return fd;
    int err = errno;   // the exact name's (ENOENT when the entries are split or merged otherwise; EPERM without the capability)
    DIR *d = opendir("/proc/self/map_files"); if (!d) return -1;
    struct dirent *e;
    while (fd < 0 && (e = readdir(d))) {
        char *end; unsigned long long a = strtoull(e->d_name, &end, 16), b = *end == '-' ? strtoull(end + 1, NULL, 16) : 0;
        if (a > lo || b < hi) continue;
        snprintf(path, sizeof path, "/proc/self/map_files/%s", e->d_name);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) err = errno;
    }
    closedir(d);
    if (fd < 0) errno = err;
    return fd;
}
// One piece [lo, hi) of the source, inside one mapping p, mapped again at `to`: from the descriptor the table holds for it (the same file at the same offset), else by mremap with
// an old size of 0 from that piece alone (it maps the piece's own file from the piece's offset, with its mapping's protection), else through /proc/self/map_files. 0 on success;
// else -1, with why[] saying how each of the three failed (the last one's errno alone would hide the others: EPERM from map_files over a range the table does not know)
static int remap_piece(const struct share_piece *p, uint64_t lo, uint64_t hi, uint8_t *to, char *why, size_t n) {
    uint64_t file_off = p->file_off + (lo - p->lo);
    int fd = -1, found = 0, e1 = 0, e2, e3; uint64_t off = 0;
    pthread_mutex_lock(&g_vs_mu);
    for (int i = 0; i < g_nvs; i++) {
        const struct vshare *v = &g_vs[i];
        if (lo < v->lo || hi > v->hi || v->ino != p->ino || v->off + (lo - v->lo) != file_off) continue;
        if (p->dev_major | p->dev_minor) { if (major(v->dev) != p->dev_major || minor(v->dev) != p->dev_minor) continue; }
        found = 1; fd = fcntl(v->fd, F_DUPFD_CLOEXEC, 0); if (fd < 0) e1 = errno;
        off = v->off + (lo - v->lo); break;
    }
    pthread_mutex_unlock(&g_vs_mu);
    if (fd >= 0) {
        void *r = mmap(to, hi - lo, p->prot, MAP_SHARED | MAP_FIXED, fd, (off_t)off);
        if (r != to) e1 = errno;
        close(fd);
        if (r == to) return 0;
    }
    if (mremap((void *)(uintptr_t)lo, 0, hi - lo, MREMAP_MAYMOVE | MREMAP_FIXED, to) == to) return 0;
    e2 = errno;
    // qemu-user does not emulate mremap with an old size of 0 (ENOMEM). Opening a map_files link takes CAP_SYS_ADMIN (CAP_CHECKPOINT_RESTORE from Linux 5.9), which an Android app has not:
    // there the table or mremap must do
    fd = map_file_open(p->lo, p->hi); e3 = fd < 0 ? errno : 0;
    void *r = fd < 0 ? MAP_FAILED : mmap(to, hi - lo, p->prot, MAP_SHARED | MAP_FIXED, fd, (off_t)file_off);
    if (fd >= 0) { if (r != to) e3 = errno; close(fd); }
    if (r == to) return 0;
    char t1[96];
    if (!found) snprintf(t1, sizeof t1, "no descriptor registered for it");
    else snprintf(t1, sizeof t1, "its registered descriptor: %s", strerror(e1));
    snprintf(why, n, "table: %s; mremap with an old size of 0: %s; /proc/self/map_files: %s%s", t1, strerror(e2), fd < 0 ? "open: " : "mmap: ", strerror(e3));
    return -1;
}
kern_return_t mach_vm_remap(task_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size, mach_vm_address_t mask, int flags, task_t src_task,
                            mach_vm_address_t src_address, boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection, vm_inherit_t inheritance) {
    (void)target_task; (void)src_task; (void)inheritance;
    long pg = getpagesize();
    if (copy || mask || !size || (src_address | size) % (uint64_t)pg || (!(flags & VM_FLAGS_ANYWHERE) && *target_address % (uint64_t)pg)) {
        RED_ONCE("linux: vm_remap with copy, an alignment mask or an unaligned range is not implemented");
        return KERN_INVALID_ARGUMENT;
    }
    static __thread struct share_q q; memset(&q, 0, sizeof q); q.lo = src_address; q.hi = src_address + size;   // thread-local: too large for a small stack
    maps_each(share_fn, &q);
    if (!q.ok) {
        RED_ONCE("linux: vm_remap of %#llx (+%#llx): not a shared mapping, so Linux cannot alias it (the memory must come from a memfd or MAP_SHARED)",
                 (unsigned long long)src_address, (unsigned long long)size);
        return KERN_FAILURE;
    }
    if (q.n > SHARE_PIECES) {
        RED_ONCE("linux: vm_remap of %#llx (+%#llx) spans %d mappings, more than %d", (unsigned long long)src_address, (unsigned long long)size, q.n, SHARE_PIECES);
        return KERN_FAILURE;
    }
    // Each mapping of the source separately, into a reservation of the whole range (at the address asked for, replacing what is there, or anywhere): the pieces may be
    // different files, or one file at offsets that do not follow on, which one mremap of the whole range would not reproduce
    int fixed = !(flags & VM_FLAGS_ANYWHERE);
    uint8_t *base = mmap(fixed ? (void *)(uintptr_t)*target_address : NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (fixed ? MAP_FIXED : 0), -1, 0);
    if (base == MAP_FAILED) return KERN_NO_SPACE;
    for (int i = 0; i < q.n; i++) {
        uint64_t lo = q.piece[i].lo > src_address ? q.piece[i].lo : src_address, hi = q.piece[i].hi < src_address + size ? q.piece[i].hi : src_address + size;
        char why[320];
        if (remap_piece(&q.piece[i], lo, hi, base + (lo - src_address), why, sizeof why)) {
            RED_ONCE("linux: vm_remap of %#llx (+%#llx): its piece %#llx-%#llx could not be mapped again (%s)", (unsigned long long)src_address, (unsigned long long)size,
                     (unsigned long long)lo, (unsigned long long)hi, why);
            if (!fixed) munmap(base, size);   // a fixed target is left inaccessible: what was there is gone, as the mapping the caller asked for replaces it
            return KERN_NO_SPACE;
        }
    }
    *target_address = (uintptr_t)base;
    if (cur_protection) *cur_protection = q.prot;
    if (max_protection) *max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
    return KERN_SUCCESS;
}
kern_return_t vm_remap(task_t target_task, vm_address_t *target_address, vm_size_t size, vm_address_t mask, int flags, task_t src_task, vm_address_t src_address,
                       boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection, vm_inherit_t inheritance) {
    mach_vm_address_t a = *target_address;
    kern_return_t r = mach_vm_remap(target_task, &a, size, mask, flags, src_task, src_address, copy, cur_protection, max_protection, inheritance);
    if (r == KERN_SUCCESS) *target_address = (vm_address_t)a;
    return r;
}
kern_return_t mach_vm_protect(task_t task, mach_vm_address_t address, mach_vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection) {
    (void)task;
    if (set_maximum) { RED_ONCE("linux: vm_protect with set_maximum: Linux keeps no maximum protection"); return KERN_INVALID_ARGUMENT; }
    long pg = getpagesize(); uint64_t lo = address & ~(uint64_t)(pg - 1), hi = (address + size + (uint64_t)pg - 1) & ~(uint64_t)(pg - 1);   // Mach rounds out to pages
    int prot = (new_protection & VM_PROT_READ ? PROT_READ : 0) | (new_protection & VM_PROT_WRITE ? PROT_WRITE : 0) | (new_protection & VM_PROT_EXECUTE ? PROT_EXEC : 0);
    if (!mprotect((void *)(uintptr_t)lo, hi - lo, prot)) return KERN_SUCCESS;
    return errno == ENOMEM ? KERN_INVALID_ADDRESS : KERN_PROTECTION_FAILURE;
}
kern_return_t vm_protect(task_t task, vm_address_t address, vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection) {
    return mach_vm_protect(task, address, size, set_maximum, new_protection);
}

// ---- fcntl's Darwin commands and confstr's temporary folder (dm_linux_compat.h) ----
#undef fcntl
#undef confstr
#include <stdarg.h>
int dm_linux_fcntl(int fd, int cmd, ...) {
    va_list ap; va_start(ap, cmd); void *arg = va_arg(ap, void *); va_end(ap);   // as the C library's own fcntl: the third argument read as a register's worth
    if (cmd == F_GETPATH) {   // the path, at most MAXPATHLEN bytes with its NUL; a descriptor that is not a file or folder (a socket, a pipe) fails as on Darwin
        char link[40], *out = arg; snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(link, out, MAXPATHLEN - 1);
        if (n < 0) return -1;
        out[n] = 0;
        if (out[0] != '/') { out[0] = 0; errno = EBADF; return -1; }   // "socket:[123]", "pipe:[45]", "anon_inode:..."
        return 0;
    }
    if (cmd == F_PUNCHHOLE) {
        const fpunchhole_t *ph = arg;
        return fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, ph->fp_offset, ph->fp_length);
    }
    return fcntl(fd, cmd, arg);
}
size_t dm_linux_confstr(int name, char *buf, size_t len) {
#ifdef __ANDROID__
    if (name != _CS_DARWIN_USER_TEMP_DIR) { errno = EINVAL; return 0; }   // bionic has no confstr
#else
    if (name != _CS_DARWIN_USER_TEMP_DIR) return confstr(name, buf, len);
#endif
    const char *t = getenv("TMPDIR"); if (!t || !*t) t = "/tmp";
    char v[1024]; size_t n = (size_t)snprintf(v, sizeof v, "%s%s", t, t[strlen(t) - 1] == '/' ? "" : "/");   // Darwin's ends in a slash
    if (buf && len) snprintf(buf, len, "%s", v);
    return n + 1;
}

// ---- Darwin's statfs (include/sys/mount.h) ----
#include <sys/vfs.h>
#include <sys/statvfs.h>   // ST_RDONLY
typedef struct {   // include/sys/mount.h's struct statfs, under another name here, where the C library's own is in scope
    uint32_t f_bsize; int32_t f_iosize; uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree; uint64_t f_fsid; uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[16], f_mntonname[1024], f_mntfromname[1024];
} darwin_statfs;
static int statfs_out(int r, const struct statfs *l, darwin_statfs *d) {
    if (r) return r;
    static const struct { unsigned long magic; const char *name; int net; } fs[] = {
        {0xEF53, "ext4", 0}, {0xF2F52010, "f2fs", 0}, {0x01021994, "tmpfs", 0}, {0x9123683E, "btrfs", 0}, {0x58465342, "xfs", 0}, {0x794c7630, "overlay", 0},
        {0x65735546, "fuse", 0}, {0x4d44, "msdos", 0}, {0x2011BAB0, "exfat", 0}, {0x5346544e, "ntfs", 0}, {0x6969, "nfs", 1}, {0xFF534D42, "cifs", 1}, {0xFE534D42, "smb2", 1},
    };
    memset(d, 0, sizeof *d);
    d->f_bsize = (uint32_t)l->f_bsize; d->f_iosize = (int32_t)l->f_bsize; d->f_blocks = l->f_blocks; d->f_bfree = l->f_bfree; d->f_bavail = l->f_bavail;
    d->f_files = l->f_files; d->f_ffree = l->f_ffree; d->f_type = (uint32_t)l->f_type; d->f_flags = 0x00001000;   // MNT_LOCAL
    snprintf(d->f_fstypename, sizeof d->f_fstypename, "%#lx", (unsigned long)l->f_type);
    for (unsigned i = 0; i < sizeof fs / sizeof *fs; i++) if ((unsigned long)(uint32_t)l->f_type == fs[i].magic) {
        snprintf(d->f_fstypename, sizeof d->f_fstypename, "%s", fs[i].name); if (fs[i].net) d->f_flags = 0;
    }
    if (l->f_flags & ST_RDONLY) d->f_flags |= 0x00000001;   // MNT_RDONLY
    return 0;
}
int dm_linux_statfs(const char *path, darwin_statfs *d) { struct statfs l; return statfs_out(statfs(path, &l), &l, d); }
int dm_linux_fstatfs(int fd, darwin_statfs *d) { struct statfs l; return statfs_out(fstatfs(fd, &l), &l, d); }

// ---- time zones (hle_time.c) ----
#ifdef __ANDROID__
// bionic's database: one tzdata file ("tzdata2024a\0", then the index's, data's and zone table's offsets, big-endian), an index of 52-byte entries: name[40], offset, length, raw
static int tzdata_has(const char *path, const char *name) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    unsigned char h[24]; int found = 0;
    if (pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h && !memcmp(h, "tzdata", 6)) {
        uint32_t idx = (uint32_t)h[12] << 24 | h[13] << 16 | h[14] << 8 | h[15], data = (uint32_t)h[16] << 24 | h[17] << 16 | h[18] << 8 | h[19];
        unsigned char e[52];
        for (uint32_t o = idx; !found && o + 52 <= data && pread(fd, e, 52, o) == 52; o += 52) found = !strncmp((const char *)e, name, 40) && strlen(name) < 40;
    }
    close(fd); return found;
}
#endif
int dm_linux_tz_known(const char *name) {
    if (!name || !*name || name[0] == '/' || strstr(name, "..")) return 0;
#ifdef __ANDROID__
    static const char *const dbs[] = {"/data/misc/zoneinfo/current/tzdata", "/apex/com.android.tzdata/etc/tz/tzdata", "/system/usr/share/zoneinfo/tzdata"};
    for (unsigned i = 0; i < sizeof dbs / sizeof *dbs; i++) { int r = tzdata_has(dbs[i], name); if (r >= 0) return r; }
    return 0;
#else
    const char *env = getenv("TZDIR");
    const char *dirs[] = {env && *env ? env : "/usr/share/zoneinfo", "/usr/share/lib/zoneinfo", "/usr/lib/zoneinfo"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        char p[1200]; snprintf(p, sizeof p, "%s/%s", dirs[i], name);
        int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        char m[4]; int ok = read(fd, m, 4) == 4 && !memcmp(m, "TZif", 4); close(fd);   // a zone file, not a folder or another file in the tree
        if (ok) return 1;
    }
    return 0;
#endif
}
int dm_linux_tz_system(char *out, size_t n) {
    out[0] = 0;
#ifdef __ANDROID__
    char v[PROP_VALUE_MAX] = "";
    if (__system_property_get("persist.sys.timezone", v) > 0) { snprintf(out, n, "%s", v); return 1; }
    return 0;
#else
    char l[1024]; ssize_t k = readlink("/etc/localtime", l, sizeof l - 1);
    if (k > 0) {
        l[k] = 0; const char *z = l;
        for (const char *p; (p = strstr(z, "zoneinfo/"));) z = p + 9;
        if (z != l) { snprintf(out, n, "%s", z); return 1; }
    }
    int fd = open("/etc/timezone", O_RDONLY | O_CLOEXEC);   // Debian's name file
    if (fd >= 0) {
        k = read(fd, l, sizeof l - 1); close(fd);
        if (k > 0) { l[k] = 0; l[strcspn(l, "\n ")] = 0; if (l[0]) { snprintf(out, n, "%s", l); return 1; } }
    }
    return 0;
#endif
}

// ---- the app's Info dictionary from the environment (include/CoreFoundation/CoreFoundation.h) ----
#include <CoreFoundation/CoreFoundation.h>
struct dm_cf_object { CFTypeID type; char s[]; };
struct dm_cf_bundle { int unused; };
enum { CF_STRING = 7 };
static pthread_mutex_t g_cf_mu = PTHREAD_MUTEX_INITIALIZER;
static struct dm_cf_object *g_cf_strings[64]; static unsigned g_cf_n;
CFStringRef dm_cf_string_literal(const char *s) {   // kept for the process, as a constant string is; the same text is the same object
    pthread_mutex_lock(&g_cf_mu);
    for (unsigned i = 0; i < g_cf_n; i++) if (!strcmp(g_cf_strings[i]->s, s)) { pthread_mutex_unlock(&g_cf_mu); return g_cf_strings[i]; }
    struct dm_cf_object *o = malloc(sizeof *o + strlen(s) + 1); if (!o) abort();
    o->type = CF_STRING; strcpy(o->s, s);
    if (g_cf_n < sizeof g_cf_strings / sizeof *g_cf_strings) g_cf_strings[g_cf_n++] = o;
    else RED_ONCE("linux: more than 64 CoreFoundation constant strings: the rest are not shared");
    pthread_mutex_unlock(&g_cf_mu);
    return o;
}
CFBundleRef CFBundleGetMainBundle(void) { static const struct dm_cf_bundle main_bundle; return &main_bundle; }
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef bundle, CFStringRef key) {
    if (!bundle || !key || key->type != CF_STRING) return NULL;
    char name[160]; snprintf(name, sizeof name, "DM_INFO_%s", key->s);
    const char *v = getenv(name);
    return v ? dm_cf_string_literal(v) : NULL;
}
CFTypeID CFGetTypeID(CFTypeRef v) { return v ? v->type : 0; }
CFTypeID CFStringGetTypeID(void) { return CF_STRING; }
Boolean CFStringGetCString(CFStringRef s, char *buf, CFIndex size, CFStringEncoding enc) {
    if (!s || s->type != CF_STRING || enc != kCFStringEncodingUTF8 || size <= 0 || strlen(s->s) >= (size_t)size) return 0;   // too small: false, as on Apple
    strcpy(buf, s->s); return 1;
}

// ---- thread policies (include/mach/thread_policy.h) ----
#include <mach/thread_policy.h>
#include <sched.h>
struct dm_sched_attr { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period; };
kern_return_t thread_policy_set(thread_act_t thread, thread_policy_flavor_t flavor, thread_policy_t info, mach_msg_type_number_t count) {
    struct dm_sched_attr a; memset(&a, 0, sizeof a); a.size = sizeof a;
    if (flavor == THREAD_TIME_CONSTRAINT_POLICY && info && count >= THREAD_TIME_CONSTRAINT_POLICY_COUNT) {
        const thread_time_constraint_policy_data_t *p = (const void *)info;
        a.policy = 6;   // SCHED_DEADLINE
        a.flags = 0x01; // SCHED_FLAG_RESET_ON_FORK: the kernel refuses clone() from a deadline thread (EAGAIN) without it, and these threads create threads (dispatch timers)
        a.runtime = p->computation; a.deadline = p->constraint; a.period = p->period;
    } else if (flavor == THREAD_STANDARD_POLICY) a.policy = SCHED_OTHER;
    else { RED_ONCE("linux: thread_policy_set flavor %d is not implemented", flavor); return KERN_INVALID_ARGUMENT; }
    return syscall(SYS_sched_setattr, (pid_t)thread, &a, 0) ? KERN_FAILURE : KERN_SUCCESS;
}

// ---- the four thread slots (dm.h): static TLS of the executable, so one offset from tpidr_el0 in every thread (the key page holds it; loader.c) ----
__thread void *dm_slot[4] __attribute__((tls_model("initial-exec")));

// ---- removefile (include/removefile.h) ----
#include <removefile.h>
int removefile(const char *path, removefile_state_t state, removefile_flags_t flags) {
    if (state || (flags & ~REMOVEFILE_RECURSIVE)) { RED_ONCE("linux: removefile with a state or flags other than REMOVEFILE_RECURSIVE is not implemented"); errno = EINVAL; return -1; }
    if (flags & REMOVEFILE_RECURSIVE) return rm_rf(path);
    struct stat st; if (lstat(path, &st)) return -1;
    return S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
}

// ---- malloc_zone_statistics (include/malloc/malloc.h) ----
#include <malloc/malloc.h>
void malloc_zone_statistics(malloc_zone_t *zone, malloc_statistics_t *st) {
    (void)zone;
#if defined(__ANDROID__) || !defined(__GLIBC__)
    struct mallinfo m = mallinfo();
#else
    struct mallinfo2 m = mallinfo2();
#endif
    RED_ONCE("linux: malloc_zone_statistics: blocks_in_use is not counted here (0); size_in_use is the heap's allocated bytes");
    st->blocks_in_use = 0; st->size_in_use = (size_t)m.uordblks + (size_t)m.hblkhd; st->max_size_in_use = 0; st->size_allocated = (size_t)m.arena + (size_t)m.hblkhd;
}

// A program without loader.c (unit tests that link thread.c) has no key page to check against: loader.c's strong definition replaces this one in the host
__attribute__((weak)) void dm_linux_tsd_check(void) {}
