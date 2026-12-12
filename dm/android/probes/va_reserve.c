// va_reserve: what the address space of an arm64 Linux / Android process allows, for the guest
// memory layout of dm/host/hle_svc.c (mem_init_once / reserve_guest_as) and the nn::jit path
// (dm/host/hle_jit.c).
//
// The host today reserves one block for the guest: mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON)
// (no MAP_NORESERVE). The block is the profile's heap + stack region (2 GiB on the Mac,
// DM_SWITCH_STACK) + alias region (64 GiB DM_SWITCH_ALIAS for Switch 1 on the Mac, 128 GiB
// DM_SWITCH2_ALIAS for Switch 2; on iOS the profile's mem_alias, probe-expanded to 16 GiB with 16 GiB
// of headroom, IOS_PROBE_ALIAS / IOS_PROBE_HEADROOM). Pieces are then mapped over it with MAP_FIXED
// (anonymous, or MAP_SHARED file chunks for DM_GUEST_FILE), protected with mprotect for dirty
// tracking, and code is aliased (vm_remap on Apple, which a memfd mapped twice would replace here).
//
// Output: one fact per line, "name<TAB>value[<TAB>note]". Exit 1 only when the probe cannot run
// (no 4 GiB reservation at all); every other "no" is a result.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif

#define GiB (UINT64_C(1) << 30)
#define MiB (UINT64_C(1) << 20)

static uintptr_t g_highest;   // highest end address any mmap returned
static size_t g_pg;

static void note_addr(void *p, size_t sz) {
    uintptr_t e = (uintptr_t)p + sz;
    if (e > g_highest) g_highest = e;
}

static void print_file_line(const char *name, const char *path) {
    char buf[256] = "";
    FILE *f = fopen(path, "r");
    if (!f) { printf("%s\tunreadable\terrno %d (%s)\n", name, errno, strerror(errno)); return; }
    if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
    fclose(f);
    buf[strcspn(buf, "\n")] = 0;
    printf("%s\t%s\n", name, buf);
}

static void print_rlimit(const char *name, int res) {
    struct rlimit rl;
    if (getrlimit(res, &rl)) { printf("%s\terror\terrno %d\n", name, errno); return; }
    if (rl.rlim_cur == RLIM_INFINITY) printf("%s\tunlimited", name);
    else printf("%s\t%llu", name, (unsigned long long)rl.rlim_cur);
    if (rl.rlim_max == RLIM_INFINITY) printf("\tmax unlimited\n");
    else printf("\tmax %llu\n", (unsigned long long)rl.rlim_max);
}

static int count_maps(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    int n = 0, c, last = '\n';
    while ((c = fgetc(f)) != EOF) { if (c == '\n') n++; last = c; }
    if (last != '\n') n++;
    fclose(f);
    return n;
}

// The highest end address in /proc/self/maps (the stack and vdso sit near the top of the user VA).
static uintptr_t maps_highest(char *what, size_t nwhat) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512]; uintptr_t hi = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, e;
        if (sscanf(line, "%lx-%lx", &lo, &e) != 2) continue;
        if (e > hi) {
            hi = e;
            char *nm = strrchr(line, ' ');
            snprintf(what, nwhat, "%s", nm ? nm + 1 : "");
            what[strcspn(what, "\n")] = 0;
        }
    }
    fclose(f);
    return hi;
}

static void *try_reserve(size_t sz, int flags, int *err) {
    void *p = mmap(NULL, sz, PROT_NONE, flags, -1, 0);
    *err = p == MAP_FAILED ? errno : 0;
    if (p != MAP_FAILED) note_addr(p, sz);
    return p;
}

// Largest contiguous PROT_NONE reservation, by binary search at 64 MiB granularity up to 256 TiB.
static size_t largest_reservation(int flags, uintptr_t *at) {
    uint64_t lo = 0, hi = (UINT64_C(1) << 48) / (64 * MiB);   // in 64 MiB units; lo works, hi fails
    *at = 0;
    while (hi - lo > 1) {
        uint64_t mid = lo + (hi - lo) / 2;
        int err;
        void *p = try_reserve((size_t)(mid * 64 * MiB), flags, &err);
        if (p != MAP_FAILED) { lo = mid; *at = (uintptr_t)p; munmap(p, (size_t)(mid * 64 * MiB)); }
        else hi = mid;
    }
    return (size_t)(lo * 64 * MiB);
}

static sigjmp_buf g_jb;
static volatile sig_atomic_t g_faults;
static void on_segv(int sig) { (void)sig; g_faults++; siglongjmp(g_jb, 1); }

// 1 if a byte store to p faults.
static int store_faults(volatile uint8_t *p) {
    struct sigaction sa, old_segv, old_bus;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_segv;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
    int faulted = 0;
    if (sigsetjmp(g_jb, 1) == 0) *p = 0x5a;
    else faulted = 1;
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    return faulted;
}

// arm64 code: mov w0, #imm16 ; ret
static void put_ret_imm(void *at, unsigned imm) {
    uint32_t code[2] = { 0x52800000u | ((imm & 0xffffu) << 5), 0xd65f03c0u };
    memcpy(at, code, sizeof code);
}
typedef int (*fn_t)(void);
static int call_code(void *rx) {
    __builtin___clear_cache((char *)rx, (char *)rx + 8);
    return ((fn_t)rx)();
}

static int memfd(const char *name) {
#ifdef SYS_memfd_create
    return (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
#else
    (void)name; errno = ENOSYS; return -1;
#endif
}

int main(void) {
    long pgl = sysconf(_SC_PAGESIZE);
    g_pg = pgl > 0 ? (size_t)pgl : 4096;
    printf("probe\tva_reserve\n");
    printf("page_size\t%zu\tsysconf(_SC_PAGESIZE)\n", g_pg);
    printf("host_flags\tmmap(NULL, size, PROT_NONE, MAP_PRIVATE|MAP_ANON)\thle_svc.c reserve_guest_as; no MAP_NORESERVE\n");
    printf("host_sizes\tMac alias 64 GiB (Switch 1) / 128 GiB (Switch 2) + 2 GiB stack + heap; iOS 16 GiB alias + 16 GiB headroom probe\tdm.h DM_SWITCH_ALIAS, DM_SWITCH2_ALIAS, DM_SWITCH_STACK; hle_svc.c IOS_PROBE_*\n");

    print_rlimit("rlimit_as", RLIMIT_AS);
    print_rlimit("rlimit_data", RLIMIT_DATA);
    print_rlimit("rlimit_memlock", RLIMIT_MEMLOCK);
    print_file_line("overcommit_memory", "/proc/sys/vm/overcommit_memory");
    print_file_line("overcommit_ratio", "/proc/sys/vm/overcommit_ratio");
    print_file_line("max_map_count", "/proc/sys/vm/max_map_count");
    print_file_line("mmap_min_addr", "/proc/sys/vm/mmap_min_addr");
    print_file_line("kernel_release", "/proc/sys/kernel/osrelease");

    char what[256] = "";
    uintptr_t top = maps_highest(what, sizeof what);
    printf("maps_highest_end\t0x%lx\t%s\n", (unsigned long)top, what);

    // Fixed sizes, each alone: the requested NORESERVE flags, then the host's flags.
    static const unsigned sizes[] = { 4, 8, 16, 32, 48, 64, 128, 256 };
    int any4 = 0;
    for (int pass = 0; pass < 2; pass++) {
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | (pass == 0 ? MAP_NORESERVE : 0);
        const char *tag = pass == 0 ? "noreserve" : "hostflags";
        for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
            int err; size_t sz = (size_t)sizes[i] * GiB;
            void *p = try_reserve(sz, flags, &err);
            if (p == MAP_FAILED) printf("reserve_%s_%uG\tno\terrno %d (%s)\n", tag, sizes[i], err, strerror(err));
            else {
                printf("reserve_%s_%uG\tyes\t%p-%p\n", tag, sizes[i], p, (void *)((uintptr_t)p + sz));
                if (sizes[i] == 4) any4 = 1;
                munmap(p, sz);
            }
        }
    }
    if (!any4) { printf("verdict\tva_reserve\tno\tcannot reserve even 4 GiB PROT_NONE\n"); return 1; }

    uintptr_t at;
    size_t big = largest_reservation(MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, &at);
    printf("largest_noreserve\t%.2f GiB\tat 0x%lx (64 MiB granularity)\n", (double)big / GiB, (unsigned long)at);
    size_t bigh = largest_reservation(MAP_PRIVATE | MAP_ANONYMOUS, &at);
    printf("largest_hostflags\t%.2f GiB\tat 0x%lx\n", (double)bigh / GiB, (unsigned long)at);

    // A hint near the top of a 48-bit space: the kernel only honours hints above 2^47 when asked
    // for (arm64 caps the default at 48 bits; a 39-bit kernel cannot place it there at all).
    void *hint = (void *)((UINT64_C(1) << 47) - 2 * GiB);
    void *hp = mmap(hint, GiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (hp == MAP_FAILED) printf("hint_2^47-2G\tfailed\terrno %d\n", errno);
    else { printf("hint_2^47-2G\t%p\t%s\n", hp, hp == hint ? "placed at the hint" : "moved"); note_addr(hp, GiB); munmap(hp, GiB); }

    printf("highest_returned\t0x%lx\n", (unsigned long)g_highest);
    uintptr_t hi = g_highest > top ? g_highest : top;
    int bits = 0; while (bits < 64 && (UINT64_C(1) << bits) < hi) bits++;
    printf("va_bits_inferred\t%d\t%s\n", bits,
           bits <= 39 ? "39-bit user VA (512 GiB): a 64/128 GiB alias region is a large share of it" :
           bits <= 48 ? "48-bit user VA (256 TiB)" : "more than 48 bits");

    // Work inside one reservation like the host does.
    size_t rsz = 4 * GiB;
    int err;
    uint8_t *r = try_reserve(rsz, MAP_PRIVATE | MAP_ANONYMOUS, &err);
    if (r == MAP_FAILED) { printf("verdict\tva_reserve\tno\t4 GiB reservation failed on retry\n"); return 1; }
    int maps0 = count_maps();

    // MAP_FIXED over the reservation (what the host does) and MAP_FIXED_NOREPLACE.
    uint8_t *a = r + 64 * MiB;
    void *q = mmap(a, 1 * MiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    printf("map_fixed_in_reservation\t%s\t%s\n", q == a ? "yes" : "no", q == a ? "" : strerror(errno));
    q = mmap(r + 128 * MiB, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (q == MAP_FAILED) printf("fixed_noreplace_over_reservation\trefused\terrno %d (%s): expected EEXIST, the range is the reservation\n", errno, strerror(errno));
    else if (q == r + 128 * MiB) printf("fixed_noreplace_over_reservation\treplaced\tunexpected: the kernel replaced the PROT_NONE range\n");
    else { printf("fixed_noreplace_over_reservation\tignored\tkernel older than 4.17 placed it at %p\n", q); munmap(q, 64 * 1024); }
    munmap(r + 192 * MiB, 1 * MiB);   // punch a hole, then fill it with NOREPLACE
    q = mmap(r + 192 * MiB, 1 * MiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    printf("fixed_noreplace_in_hole\t%s\t%s\n", q == r + 192 * MiB ? "yes" : "no",
           q == MAP_FAILED ? strerror(errno) : q == r + 192 * MiB ? "hole punched with munmap, refilled at the same address" : "placed elsewhere");

    // mprotect of 4 KiB slices of a RW piece: alternate RO / RW, then check stores fault only on RO.
    int slices = 64, ok = 1, prot_err = 0;
    for (int i = 0; i < slices; i++) {
        if (mprotect(a + (size_t)i * 4096, 4096, (i & 1) ? PROT_READ : PROT_READ | PROT_WRITE)) { ok = 0; prot_err = errno; break; }
    }
    if (!ok) printf("mprotect_4k_slices\tno\terrno %d (%s)%s\n", prot_err, strerror(prot_err),
                    g_pg > 4096 ? ": the page size is larger than 4 KiB" : "");
    else {
        int bad = 0;
        for (int i = 0; i < slices; i++) if (store_faults(a + (size_t)i * 4096 + 8) != (i & 1)) bad++;
        printf("mprotect_4k_slices\t%s\t%d slices, %d with the wrong fault behaviour; maps lines %d -> %d\n",
               bad ? "no" : "yes", slices, bad, maps0, count_maps());
    }

    // Commit accounting: a large PROT_NONE block turned RW (strict overcommit refuses this).
    int rc = mprotect(r + 1 * GiB, 2 * GiB, PROT_READ | PROT_WRITE);
    printf("mprotect_2G_none_to_rw\t%s\t%s\n", rc ? "no" : "yes", rc ? strerror(errno) : "accounted as committed when not MAP_NORESERVE");
    if (!rc) mprotect(r + 1 * GiB, 2 * GiB, PROT_NONE);
    void *big_rw = mmap(NULL, 64 * GiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    printf("rw_private_64G_reserve\t%s\t%s\n", big_rw == MAP_FAILED ? "no" : "yes", big_rw == MAP_FAILED ? strerror(errno) : "heuristic overcommit allowed it");
    if (big_rw != MAP_FAILED) munmap(big_rw, 64 * GiB);
    big_rw = mmap(NULL, 64 * GiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    printf("rw_private_64G_noreserve\t%s\t%s\n", big_rw == MAP_FAILED ? "no" : "yes", big_rw == MAP_FAILED ? strerror(errno) : "");
    if (big_rw != MAP_FAILED) munmap(big_rw, 64 * GiB);

    // memfd mapped twice inside the reservation: a RW alias and a RX alias of the same pages.
    int fd = memfd("dm-probe-code");
    int alias_ok = 0;
    if (fd < 0) printf("memfd_create\tno\terrno %d (%s)\n", errno, strerror(errno));
    else if (ftruncate(fd, (off_t)(1 * MiB))) printf("memfd_ftruncate\tno\terrno %d\n", errno);
    else {
        printf("memfd_create\tyes\n");
        uint8_t *rw = mmap(r + 256 * MiB, 1 * MiB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
        uint8_t *rx = mmap(r + 512 * MiB, 1 * MiB, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, 0);
        if (rw == MAP_FAILED) printf("memfd_rw_alias\tno\terrno %d (%s)\n", errno, strerror(errno));
        else if (rx == MAP_FAILED) printf("memfd_rx_alias\tno\terrno %d (%s)\n", errno, strerror(errno));
        else {
            put_ret_imm(rw + 4096, 42);
            int v1 = call_code(rx + 4096);
            put_ret_imm(rw + 4096, 43);   // rewrite through the RW alias, call through the RX alias again
            int v2 = call_code(rx + 4096);
            alias_ok = v1 == 42 && v2 == 43;
            printf("memfd_double_map\t%s\trx alias returned %d then %d (want 42, 43); rw %p rx %p\n", alias_ok ? "yes" : "no", v1, v2, (void *)rw, (void *)rx);
            // Data alias: two RW views of the same pages (what a guest double mapping needs).
            uint8_t *rw2 = mmap(NULL, 1 * MiB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (rw2 != MAP_FAILED) {
                rw[100] = 0xa5; int same = rw2[100] == 0xa5;
                printf("memfd_rw_rw_alias\t%s\n", same ? "yes" : "no");
                munmap(rw2, 1 * MiB);
            } else printf("memfd_rw_rw_alias\tno\terrno %d\n", errno);
        }
        // Executable memfd mapping requested PROT_READ|PROT_WRITE|PROT_EXEC in one view.
        void *rwx = mmap(NULL, 1 * MiB, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, 0);
        printf("memfd_rwx_shared\t%s\t%s\n", rwx == MAP_FAILED ? "no" : "yes", rwx == MAP_FAILED ? strerror(errno) : "");
        if (rwx != MAP_FAILED) munmap(rwx, 1 * MiB);
        close(fd);
    }

    // RWX anonymous mapping.
    uint8_t *x = mmap(NULL, g_pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (x == MAP_FAILED) printf("rwx_anon\tno\terrno %d (%s)\n", errno, strerror(errno));
    else { put_ret_imm(x, 7); int v = call_code(x); printf("rwx_anon\t%s\treturned %d (want 7)\n", v == 7 ? "yes" : "no", v); munmap(x, g_pg); }

    // RW -> RX flip with mprotect, and back.
    int flip_ok = 0;
    x = mmap(NULL, g_pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (x == MAP_FAILED) printf("rw_rx_flip\tno\tmmap errno %d\n", errno);
    else {
        put_ret_imm(x, 9);
        if (mprotect(x, g_pg, PROT_READ | PROT_EXEC)) printf("rw_rx_flip\tno\tmprotect RX errno %d (%s)\n", errno, strerror(errno));
        else {
            int v1 = call_code(x);
            int v2 = -1;
            if (!mprotect(x, g_pg, PROT_READ | PROT_WRITE)) { put_ret_imm(x, 10); if (!mprotect(x, g_pg, PROT_READ | PROT_EXEC)) v2 = call_code(x); }
            flip_ok = v1 == 9 && v2 == 10;
            printf("rw_rx_flip\t%s\treturned %d then %d (want 9, 10)\n", flip_ok ? "yes" : "no", v1, v2);
        }
        munmap(x, g_pg);
    }

    munmap(r, rsz);
    printf("verdict\tva_reserve\tyes\tlargest %.2f GiB (noreserve) / %.2f GiB (host flags); %d-bit VA; memfd double map %s; RW->RX flip %s\n",
           (double)big / GiB, (double)bigh / GiB, bits, alias_ok ? "yes" : "no", flip_ok ? "yes" : "no");
    return 0;
}
