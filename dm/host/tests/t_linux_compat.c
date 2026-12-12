// The Linux / Android compat layer (dm/host/linux) against the Darwin semantics each piece stands in for: SHA-256 (FIPS 180-4 vectors), fault-free copies,
// getsectiondata on ELF, renamex_np, mergesort's stability, the relative timed wait, clonefile of a tree with its attributes, Mach thread suspension and state,
// thread_info, task_threads, vm_region_64, the dispatch subset, the signal-context views (dm.h DM_UC_SS / DM_UC_ES) and the four-slot TLS offsets.
// Linux only (Makefile.linux): make -C dm/host/tests -f Makefile.linux GAME=<id> run
#include "dm.h"
#include "registration.h"
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/getsect.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void hex(const uint8_t *d, char *o) { for (int i = 0; i < 32; i++) sprintf(o + 2 * i, "%02x", d[i]); }
static void test_sha256(void) {
    uint8_t d[32]; char h[65];
    CC_SHA256("abc", 3, d); hex(d, h);
    CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 abc: %s", h);
    CC_SHA256("", 0, d); hex(d, h);
    CHECK(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "SHA-256 empty: %s", h);
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CC_SHA256(m, (CC_LONG)strlen(m), d); hex(d, h);
    CHECK(!strcmp(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "SHA-256 448 bits: %s", h);
    // one million 'a' fed in uneven pieces
    CC_SHA256_CTX c; CC_SHA256_Init(&c); char a[1000]; memset(a, 'a', sizeof a);
    for (int i = 0, left = 1000000; left > 0; i++) { int k = (i * 37) % 997 + 1; if (k > left) k = left; CC_SHA256_Update(&c, a, (CC_LONG)k); left -= k; }
    CC_SHA256_Final(d, &c); hex(d, h);
    CHECK(!strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "SHA-256 million a: %s", h);
}

static void test_copies(void) {
    size_t pg = (size_t)getpagesize();
    uint8_t *p = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memset(p, 0x5a, 3 * pg); munmap(p + pg, pg); mprotect(p + 2 * pg, pg, PROT_NONE);
    uint64_t v = 0; vm_size_t got = 9;
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)p, 8, (vm_address_t)&v, &got) == KERN_SUCCESS && got == 8 && v == 0x5a5a5a5a5a5a5a5aull, "vm_read_overwrite of a mapped page");
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)(p + pg), 8, (vm_address_t)&v, &got) != KERN_SUCCESS && got == 0, "vm_read_overwrite of an unmapped page fails instead of faulting");
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)(p + 2 * pg), 8, (vm_address_t)&v, &got) != KERN_SUCCESS, "vm_read_overwrite of a PROT_NONE page fails");
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)(p + pg - 4), 8, (vm_address_t)&v, &got) != KERN_SUCCESS, "a copy across into an unmapped page fails as a whole");
    uint8_t big[20000]; memset(big, 1, sizeof big);
    uint8_t *q = mmap(NULL, 5 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); memset(q, 7, 5 * pg);
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)q, sizeof big, (vm_address_t)big, &got) == KERN_SUCCESS && big[0] == 7 && big[sizeof big - 1] == 7, "a copy longer than a pipe chunk");
    uint64_t w = 0x1122334455667788ull;
    CHECK(vm_write(mach_task_self(), (vm_address_t)q, (vm_offset_t)&w, 8) == KERN_SUCCESS && !memcmp(q, &w, 8), "vm_write to a writable page");
    mprotect(q, pg, PROT_READ);
    CHECK(vm_write(mach_task_self(), (vm_address_t)q, (vm_offset_t)&w, 8) != KERN_SUCCESS, "vm_write to a read-only page fails instead of faulting");
    CHECK(vm_read_overwrite(mach_task_self(), (vm_address_t)p, 8, (vm_address_t)&v, &got) == KERN_SUCCESS, "copies work again after failures (the pipe is drained)");
    munmap(p, pg); munmap(p + 2 * pg, pg); munmap(q, 5 * pg);
}

typedef struct { const char *name; int v; } reg_ent;
DM_REGISTER("swsf", reg_ent, reg_a, {"a", 1});
DM_REGISTER("swsf", reg_ent, reg_b, {"b", 2});
static void test_sections(void) {
    unsigned long sz = 0;
    const reg_ent *e = (const reg_ent *)getsectiondata(DM_HOST_IMAGE, "__DATA", "swsf", &sz);
    int sum = 0; for (unsigned long i = 0; e && i < sz / sizeof *e; i++) sum += e[i].v;
    CHECK(e && sz == 2 * sizeof *e && sum == 3, "registered entries are found as one array (%lu bytes)", sz);
    CHECK(!getsectiondata(DM_HOST_IMAGE, "__DATA", "swnvn", &sz) && !sz, "an empty registration section reads as absent");
    const uint8_t *t = getsectiondata(DM_HOST_IMAGE, "__TEXT", ".rodata", &sz);
    CHECK(t && sz > 0, "an image section by name from the ELF section headers");
}

static int cmp_key(const void *a, const void *b) { return ((const int *)a)[0] - ((const int *)b)[0]; }
static void test_misc(const char *tmp) {
    int v[64][2]; for (int i = 0; i < 64; i++) { v[i][0] = (i * 7) % 5; v[i][1] = i; }
    CHECK(!mergesort(v, 64, sizeof v[0], cmp_key), "mergesort");
    int stable = 1; for (int i = 1; i < 64; i++) if (v[i][0] < v[i - 1][0] || (v[i][0] == v[i - 1][0] && v[i][1] < v[i - 1][1])) stable = 0;
    CHECK(stable, "mergesort is stable");
    char a[512], b[512]; snprintf(a, sizeof a, "%s/swap_a", tmp); snprintf(b, sizeof b, "%s/swap_b", tmp);
    FILE *f = fopen(a, "w"); fputs("A", f); fclose(f); f = fopen(b, "w"); fputs("B", f); fclose(f);
    CHECK(!renamex_np(a, b, RENAME_SWAP), "RENAME_SWAP");
    char c = 0; f = fopen(a, "r"); c = (char)fgetc(f); fclose(f);
    CHECK(c == 'B', "RENAME_SWAP exchanged the two");
    CHECK(renamex_np(a, b, RENAME_EXCL) && errno == EEXIST, "RENAME_EXCL refuses an existing target");
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    struct timespec rel = {0, 30000000}; uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&m); int r = pthread_cond_timedwait_relative_np(&cv, &m, &rel); pthread_mutex_unlock(&m);
    uint64_t el = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    CHECK(r == ETIMEDOUT && el >= 29000000 && el < 2000000000, "relative timed wait: %d after %llu ns", r, (unsigned long long)el);
    char self[1024]; uint32_t n = sizeof self;
    extern int _NSGetExecutablePath(char *, uint32_t *); extern char ***_NSGetArgv(void);
    CHECK(!_NSGetExecutablePath(self, &n) && strstr(self, "t_linux_compat"), "_NSGetExecutablePath: %s", self);
    CHECK(*_NSGetArgv() && strstr((*_NSGetArgv())[0], "t_linux_compat"), "_NSGetArgv");
    // the extended attributes the file system code keeps its guest names in
    snprintf(a, sizeof a, "%s/xa", tmp); f = fopen(a, "w"); fclose(f);
    int xs = setxattr(a, "org.d2rmobile.guest-name", "Guest", 5, 0, XATTR_NOFOLLOW);
    if (xs && (errno == ENOTSUP || errno == EPERM)) fprintf(stderr, "note: %s takes no user extended attributes; skipping those checks\n", tmp);
    else {
        char o[16] = {0}; ssize_t k = getxattr(a, "org.d2rmobile.guest-name", o, sizeof o, 0, XATTR_NOFOLLOW);
        CHECK(!xs && k == 5 && !memcmp(o, "Guest", 5), "a bare attribute name round-trips (as user.<name>)");
        CHECK(!removexattr(a, "org.d2rmobile.guest-name", XATTR_NOFOLLOW) && getxattr(a, "org.d2rmobile.guest-name", o, sizeof o, 0, 0) < 0 && errno == ENOATTR, "removed: ENOATTR");
    }
}

static void test_clonefile(const char *tmp) {
    char s[512], d[512], p[600]; snprintf(s, sizeof s, "%s/tree", tmp); snprintf(d, sizeof d, "%s/tree.work", tmp);
    mkdir(s, 0755); snprintf(p, sizeof p, "%s/sub", s); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/sub/file", s); FILE *f = fopen(p, "w"); for (int i = 0; i < 100000; i++) fputc('a' + i % 26, f); fclose(f);
    int xa = !setxattr(p, "org.d2rmobile.guest-name", "Name", 4, 0, 0);
    struct timespec t[2] = {{1000000, 0}, {2000000, 0}}; utimensat(AT_FDCWD, p, t, 0);
    CHECK(!clonefile(s, d, 0), "clonefile of a tree");
    snprintf(p, sizeof p, "%s/sub/file", d); struct stat st;
    CHECK(!stat(p, &st) && st.st_size == 100000 && st.st_mtim.tv_sec == 2000000, "the clone keeps sizes and times");
    if (xa) { char o[8] = {0}; CHECK(getxattr(p, "org.d2rmobile.guest-name", o, sizeof o, 0, 0) == 4 && !memcmp(o, "Name", 4), "the clone keeps extended attributes"); }
    snprintf(p, sizeof p, "%s/sub", d); CHECK(!stat(p, &st) && (st.st_mode & 0777) == 0700, "the clone keeps folder modes");
    CHECK(clonefile(s, d, 0) && errno == EEXIST, "clonefile refuses an existing destination");
}

static _Atomic int spin_stop, spin_go;
static pthread_t g_spin; static _Atomic mach_port_t g_spin_port;
static void *spinner(void *arg) {
    (void)arg; stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536}; sigaltstack(&ss, 0);   // as crash_thread_init: the suspension handler runs SA_ONSTACK
    g_spin_port = mach_thread_self(); atomic_store(&spin_go, 1);
    volatile uint64_t x = 0; while (!atomic_load(&spin_stop)) x++;
    return NULL;
}
static void test_threads(void) {
    pthread_create(&g_spin, NULL, spinner, NULL);
    while (!atomic_load(&spin_go)) usleep(1000);
    mach_port_t th = g_spin_port;
    CHECK(pthread_mach_thread_np(pthread_self()) == mach_thread_self() && th && th != mach_thread_self(), "thread ports are tids");
    CHECK(thread_suspend(th) == KERN_SUCCESS, "thread_suspend");
    arm_thread_state64_t a, b; mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    CHECK(thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&a, &n) == KERN_SUCCESS && a.__pc && a.__sp, "thread_get_state of a suspended thread");
    usleep(20000); n = ARM_THREAD_STATE64_COUNT; thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&b, &n);
    CHECK(!memcmp(&a, &b, sizeof a), "a suspended thread does not run");
    CHECK(thread_suspend(th) != KERN_SUCCESS, "a nested suspend is refused");
    thread_basic_info_data_t bi; n = THREAD_BASIC_INFO_COUNT;
    CHECK(thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&bi, &n) == KERN_SUCCESS && bi.suspend_count == 1, "thread_info sees the suspension");
    CHECK(thread_resume(th) == KERN_SUCCESS && thread_resume(th) != KERN_SUCCESS, "thread_resume once");
    usleep(50000); n = THREAD_BASIC_INFO_COUNT;
    CHECK(thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&bi, &n) == KERN_SUCCESS && bi.user_time.seconds + bi.user_time.microseconds + bi.system_time.seconds + bi.system_time.microseconds >= 0,
          "thread_info CPU time");
    CHECK(thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&a, &n) != KERN_SUCCESS, "no state of a running thread");
    thread_act_array_t ths; mach_msg_type_number_t nth = 0; int seen = 0, me = 0;
    CHECK(task_threads(mach_task_self(), &ths, &nth) == KERN_SUCCESS && nth >= 2, "task_threads: %u", nth);
    for (unsigned i = 0; i < nth; i++) { seen |= ths[i] == th; me |= ths[i] == mach_thread_self(); }
    CHECK(seen && me, "task_threads lists both threads");
    vm_deallocate(mach_task_self(), (vm_address_t)ths, nth * sizeof *ths);
    atomic_store(&spin_stop, 1); pthread_join(g_spin, NULL);
}

static void test_regions(void) {
    size_t pg = (size_t)getpagesize();
    uint8_t *p = mmap(NULL, 4 * pg, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    mprotect(p + 2 * pg, 2 * pg, PROT_READ | PROT_WRITE);
    vm_address_t at = (vm_address_t)p + 2 * pg + 8; vm_size_t sz = 0; vm_region_basic_info_data_64_t bi; mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t o;
    CHECK(vm_region_64(mach_task_self(), &at, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &c, &o) == KERN_SUCCESS && at == (vm_address_t)p + 2 * pg && sz == 2 * pg
          && bi.protection == (VM_PROT_READ | VM_PROT_WRITE), "vm_region_64 gives the mapping and its protection");
    munmap(p, pg);
    at = (vm_address_t)p; c = VM_REGION_BASIC_INFO_COUNT_64;
    CHECK(vm_region_64(mach_task_self(), &at, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &c, &o) == KERN_SUCCESS && at == (vm_address_t)p + pg, "vm_region_64 of a hole gives the next mapping");
    CHECK(MACH_VM_MAX_ADDRESS >= (1ull << 39) && MACH_VM_MAX_ADDRESS > (uint64_t)(uintptr_t)&at, "the address space end: %#llx", (unsigned long long)MACH_VM_MAX_ADDRESS);
    munmap(p + pg, 3 * pg);
}

// vm_remap / mach_vm_remap: an alias of a shared mapping is the same memory, read-only stays read-only at the source; a private mapping is refused, not copied.
// linux/compat.c remap_piece maps a piece again in one of three ways: from the descriptor dm_linux_vm_share registered for it (what the host's own memory uses: loader.c's
// module images, hle_svc.c's guest block, hle_jit.c), else by mremap with an old size of 0, else through /proc/self/map_files. Both sources are checked: a registered memfd
// (the first way) always; a shared mapping nobody registered (the second or third way) only where one of those two exists, which unregistered_alias_ways says

// Whether this kernel or emulator can alias a shared mapping without a registered descriptor: mremap with an old size of 0 (every real kernel; qemu-user does not emulate it:
// ENOMEM), or opening a /proc/self/map_files link (CAP_SYS_ADMIN, or CAP_CHECKPOINT_RESTORE from Linux 5.9: root under qemu-user, never an Android app). why: how each failed
static int unregistered_alias_ways(char *why, size_t n) {
    size_t pg = (size_t)getpagesize();
    uint8_t *p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { snprintf(why, n, "a shared page: %s", strerror(errno)); return 1; }   // 1: let the checks run and fail on what is really wrong
    void *q = mremap(p, 0, pg, MREMAP_MAYMOVE); int e1 = errno;
    if (q != MAP_FAILED) { munmap(q, pg); munmap(p, pg); return 1; }
    munmap(p, pg);
    int ok = 0, e2 = ENOENT; DIR *d = opendir("/proc/self/map_files");
    if (!d) e2 = errno;
    else {
        struct dirent *e;
        while (!ok && (e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char path[320]; snprintf(path, sizeof path, "/proc/self/map_files/%s", e->d_name);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) { ok = 1; close(fd); } else e2 = errno;
        }
        closedir(d);
    }
    if (!ok) snprintf(why, n, "mremap with an old size of 0: %s; /proc/self/map_files: %s", strerror(e1), strerror(e2));
    return ok;
}
static void remap_checks(int registered) {
    const char *how = registered ? "a registered memfd" : "an unregistered shared mapping";
    size_t pg = (size_t)getpagesize();
    int fd = (int)syscall(SYS_memfd_create, "t_remap", 1u /* MFD_CLOEXEC */);   // the system call: bionic declares memfd_create only from API 30
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)(2 * pg)), "memfd");
    uint8_t *src = mmap(NULL, 2 * pg, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    CHECK(src != MAP_FAILED && (!registered || !dm_linux_vm_share(src, 2 * pg, fd, 0)), "%s: the source", how);
    close(fd);
    if (src == MAP_FAILED) return;
    mach_vm_address_t al = 0; vm_prot_t cur = 0, max = 0;
    int aliased = mach_vm_remap(mach_task_self(), &al, 2 * pg, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (uintptr_t)src, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS && al
                  && al != (uintptr_t)src;
    CHECK(aliased && cur == (VM_PROT_READ | VM_PROT_EXECUTE), "%s: mach_vm_remap aliases it (cur %#x)", how, cur);
    if (aliased) {   // what follows uses the alias: without one it would fault, not fail
        CHECK(!mprotect((void *)(uintptr_t)al, 2 * pg, PROT_READ | PROT_WRITE), "%s: the alias can be made writable", how);
        ((volatile uint8_t *)(uintptr_t)al)[pg + 5] = 0x5a;
        CHECK(src[pg + 5] == 0x5a, "%s: a store through the alias shows at the source (same pages)", how);
        munmap((void *)(uintptr_t)al, 2 * pg);
    }
    vm_address_t fixed = (vm_address_t)mmap(NULL, pg, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(vm_remap(mach_task_self(), &fixed, pg, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (uintptr_t)src + pg, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS
          && ((volatile uint8_t *)fixed)[5] == (aliased ? 0x5a : 0), "%s: vm_remap with VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE puts the alias at the address asked for", how);
    if (registered) dm_linux_vm_unshare(src, 2 * pg);
    munmap(src, 2 * pg); munmap((void *)fixed, pg);
}
static void test_remap(void) {
    remap_checks(1);
    char why[256];
    if (unregistered_alias_ways(why, sizeof why)) remap_checks(0);
    else printf("not runnable here: the alias checks of an unregistered shared mapping (this kernel or emulator has neither way: %s); the registered memfd's ran\n", why);
    size_t pg = (size_t)getpagesize(); vm_prot_t cur = 0, max = 0;
    uint8_t *priv = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); mach_vm_address_t pa = 0;
    CHECK(mach_vm_remap(mach_task_self(), &pa, pg, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (uintptr_t)priv, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_FAILURE && !pa,
          "a private mapping is refused (Linux cannot alias it)");
    munmap(priv, pg);
}

static _Atomic int g_order[8], g_n, g_after;
static void put(void *c) { int k = atomic_fetch_add(&g_n, 1); if (k < 8) atomic_store(&g_order[k], (int)(intptr_t)c); }
static void sig_sem(void *s) { dispatch_semaphore_signal(s); }
static void after(void *s) { atomic_store(&g_after, 1); dispatch_semaphore_signal(s); }
static void once_fn(void *c) { (*(int *)c)++; }
static void test_dispatch(void) {
    dispatch_queue_t q = dispatch_queue_create("t.serial", DISPATCH_QUEUE_SERIAL);
    for (intptr_t i = 0; i < 6; i++) dispatch_async_f(q, (void *)i, put);
    dispatch_sync_f(q, (void *)(intptr_t)6, put);
    int ok = atomic_load(&g_n) == 7; for (int i = 0; i < 7; i++) ok &= atomic_load(&g_order[i]) == i;
    CHECK(ok, "a serial queue runs its items in order, and dispatch_sync_f after them");
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    CHECK(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC)) != 0, "a semaphore wait times out");
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), s, sig_sem);
    CHECK(dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER) == 0, "a global queue runs an item");
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC), q, s, after);
    CHECK(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 && atomic_load(&g_after) && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 >= 39000000ull,
          "dispatch_after_f runs no sooner than asked");
    static dispatch_once_t once; int count = 0; dispatch_once_f(&once, &count, once_fn); dispatch_once_f(&once, &count, once_fn);
    CHECK(count == 1, "dispatch_once_f once");
    dispatch_release(s); dispatch_release(q);
}

// Blocks (clang -fblocks, linux/blocks.c) through the dispatch block forms, and the two source types: a repeating timer, and a signal whose disposition was SIG_IGN
static void tick_f(void *c) { atomic_fetch_add((_Atomic int *)c, 1); }
static void test_blocks_sources(void) {
    dispatch_queue_t q = dispatch_queue_create("t.blocks", DISPATCH_QUEUE_SERIAL);
    __block int byref = 0; int captured = 7; _Atomic int sum = 0;
    _Atomic int *ps = &sum;
    for (int i = 0; i < 5; i++) dispatch_async(q, ^{ atomic_fetch_add(ps, captured + i); byref++; });   // the copy outlives this frame's loop variable: captured by value
    dispatch_sync(q, ^{});
    CHECK(atomic_load(&sum) == 5 * 7 + 10 && byref == 5, "dispatch_async of copied blocks: values captured, a __block variable shared (%d, %d)", atomic_load(&sum), byref);
    static dispatch_once_t once; __block int n1 = 0; for (int i = 0; i < 3; i++) dispatch_once(&once, ^{ n1++; });
    CHECK(n1 == 1, "dispatch_once with a block");
    dispatch_block_t inner = ^{ byref += 100; };
    dispatch_async(q, ^{ inner(); }); dispatch_sync(q, ^{});   // a block that holds a block: the copy helper copies the inner one
    CHECK(byref == 105, "a captured block outlives its frame");
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), q, ^{ dispatch_semaphore_signal(done); });
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), "dispatch_after with a block");

    _Atomic int ticks = 0;
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_MSEC), 10 * NSEC_PER_MSEC, NSEC_PER_MSEC);
    dispatch_set_context(t, &ticks); dispatch_source_set_event_handler_f(t, tick_f);
    usleep(30000);
    CHECK(atomic_load(&ticks) == 0, "a source does not fire before dispatch_resume");
    dispatch_resume(t);
    for (int i = 0; i < 500 && atomic_load(&ticks) < 3; i++) usleep(10000);
    CHECK(atomic_load(&ticks) >= 3, "a repeating timer source fires (%d)", atomic_load(&ticks));
    dispatch_source_cancel(t); dispatch_sync(q, ^{}); usleep(20000);
    int at_cancel = atomic_load(&ticks); usleep(50000);
    CHECK(atomic_load(&ticks) == at_cancel && dispatch_source_testcancel(t), "no fire after cancel");

    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t sg = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    __block _Atomic int got = 0;
    dispatch_source_set_event_handler(sg, ^{ atomic_fetch_add(&got, 1); dispatch_semaphore_signal(done); });
    dispatch_resume(sg);
    raise(SIGUSR1);
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) && atomic_load(&got) == 1, "a signal source sees a signal that was SIG_IGN");
    struct sigaction now; sigaction(SIGUSR1, NULL, &now);
    CHECK(now.sa_flags & SA_ONSTACK, "its handler runs on the alternate stack (SA_ONSTACK)");
    dispatch_source_cancel(sg);
}

// The signal-context views: a write fault's pc, address and WnR bit, and a register value, as on_crash and the dirty-page hooks read them
static volatile uint64_t g_pc, g_x, g_far; static volatile int g_wnr = -1; static uint8_t *g_ro;
static void on_segv(int sig, siginfo_t *si, void *ucv) {
    (void)sig; ucontext_t *uc = ucv;
    g_pc = DM_UC_SS(uc).__pc; g_x = DM_UC_SS(uc).__x[9]; g_far = (uint64_t)si->si_addr; g_wnr = (int)((DM_UC_ES(uc).__esr >> 6) & 1);
    mprotect(g_ro, (size_t)getpagesize(), PROT_READ | PROT_WRITE);   // as a dirty-page hook: the write is retried and succeeds
}
static void test_ucontext(void) {
    g_ro = mmap(NULL, (size_t)getpagesize(), PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    struct sigaction sa = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old; sigaction(SIGSEGV, &sa, &old);
    uint64_t pc;
    __asm__ volatile("mov x9, #0x1234\n adr %0, 1f\n1: str x9, [%1]" : "=&r"(pc) : "r"(g_ro + 16) : "x9", "memory");
    sigaction(SIGSEGV, &old, NULL);
    CHECK(g_pc == pc && g_x == 0x1234 && g_far == (uint64_t)(uintptr_t)(g_ro + 16), "DM_UC_SS: pc %#llx (want %#llx), x9 %#llx", (unsigned long long)g_pc, (unsigned long long)pc, (unsigned long long)g_x);
    CHECK(g_wnr == 1, "DM_UC_ES: the WnR bit of a write fault (%d)", g_wnr);
    CHECK(*(uint64_t *)(g_ro + 16) == 0x1234, "the faulting write completed after the handler");
}

static void test_wnr_decode(void) {
    static const struct { uint32_t in; uint32_t w; const char *what; } k[] = {
        {0xf9000020, 1, "str x0, [x1]"}, {0xf9400020, 0, "ldr x0, [x1]"}, {0xb8004420, 1, "str w0, [x1], #4"}, {0x38400420, 0, "ldrb w0, [x1], #0"},
        {0xa9000440, 1, "stp x0, x1, [x2]"}, {0xa9400440, 0, "ldp x0, x1, [x2]"}, {0x3d800020, 1, "str q0, [x1]"}, {0x3dc00020, 0, "ldr q0, [x1]"},
        {0x58000040, 0, "ldr x0, literal"}, {0xc8027c20, 1, "stxr w2, x0, [x1]"}, {0xc85f7c20, 0, "ldxr x0, [x1]"}, {0xc8a27c20, 1, "cas x2, x0, [x1]"},
        {0xf8220020, 1, "ldadd x2, x0, [x1]"}, {0xb8a28020, 1, "swpa w2, w0, [x1]"}, {0xf8216820, 1, "str x0, [x1, x1]"}, {0x8b020020, 0, "add (not memory)"},
    };
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) CHECK(dm_linux_insn_wnr(k[i].in) == k[i].w, "WnR of %s", k[i].what);
}
int main(void) {
    char tmp[512]; snprintf(tmp, sizeof tmp, "%s/t_linux_compat.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    test_sha256(); test_copies(); test_sections(); test_misc(tmp); test_clonefile(tmp); test_threads(); test_regions(); test_remap(); test_dispatch(); test_blocks_sources(); test_ucontext(); test_wnr_decode();
    printf("t_linux_compat: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
