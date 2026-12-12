// Linux / Android compat (dm/host/linux): memory and thread accounting (memstat.m on Apple), from /proc instead of the Mach VM calls. The same switches, files and columns:
//   DM_MEMSTAT=<tsv path>: one line a second. Totals: footprint = RssAnon + RssShmem + VmSwap of /proc/self/status (what the kernel charges the process and what Android's
//     low-memory killer weighs; Apple's phys_footprint), available = MemAvailable of /proc/meminfo (os_proc_available_memory on iOS), Metal's allocated size 0 (no GPU device
//     here), internal = RssAnon, compressed = VmSwap (zram on Android), graphics ledger 0 and headroom -1 (neither exists on Linux). Class columns (virtual/resident/charged,
//     MiB) from /proc/self/smaps: Size, Rss, and Private_Dirty + Swap for private mappings (file pages that are clean are reclaimable, as Apple's external pager pages).
//     DM_MEMSTAT_WALK=<N>: the smaps walk every N seconds; DM_MEMSTAT_DUMP=<s>: every region of 1 MiB or more, at that second, to <tsv>.regions.
//   Classes: guest (svc_guest_range), code (the loaded modules), malloc ([heap]: glibc's large blocks are anonymous mappings and count as other), gpu (mappings of a GPU
//     device node: /dev/dri, /dev/kgsl-3d0, /dev/mali*), stack ([stack] and [stack:tid]), file (any other path), other (anonymous), system ([vdso], [vvar], [vectors]).
//   DM_THRCPU=<tsv path>[,seconds]: per-thread CPU from /proc/self/task/<tid>/stat (utime + stime) and its comm name, differenced by thread ID.
//   dm_vm_census: the crash handler's census of the address space by class, its largest gaps between the lowest and highest mapping and the thread count; it reads
//     /proc/self/maps with open / read into static storage (no allocation, as the signal handler needs) and prints as memstat.m does.
#include "../dm.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

void svc_guest_range(uint8_t **base, size_t *size);
int dm_memstat_walk_interval(const char *s);
int dm_memstat_dump_at(const char *s);
int dm_memstat_should_dump(int dump_at, double elapsed_s);
int dm_memstat_dump_regions(const char *path);
void dm_vm_census(FILE *f);
void dm_diag_samplers_start(void);

enum { C_GUEST, C_CODE, C_MALLOC, C_GPU, C_STACK, C_FILE, C_OTHER, NC };
enum { C_SYS = NC, NCC };
static const char *k_cls[NCC] = {"guest", "code", "malloc", "gpu", "stack", "file", "other", "system"};

static int classify(uint64_t a, const char *name) {
    uint8_t *gb; size_t gs; svc_guest_range(&gb, &gs);
    if (gb && a >= (uint64_t)(uintptr_t)gb && a < (uint64_t)(uintptr_t)gb + gs) return C_GUEST;
    for (int i = 0; i < g_nmod; i++)
        if (a >= (uint64_t)(uintptr_t)g_mod[i].base && a < (uint64_t)(uintptr_t)g_mod[i].base + g_mod[i].size) return C_CODE;
    if (!name[0]) return C_OTHER;
    if (!strcmp(name, "[heap]")) return C_MALLOC;
    if (!strncmp(name, "[stack", 6)) return C_STACK;
    if (!strcmp(name, "[vdso]") || !strcmp(name, "[vvar]") || !strcmp(name, "[vectors]") || !strcmp(name, "[vsyscall]")) return C_SYS;
    if (!strncmp(name, "/dev/dri/", 9) || !strncmp(name, "/dev/kgsl", 9) || !strncmp(name, "/dev/mali", 9)) return C_GPU;
    if (name[0] == '[') return C_OTHER;   // [anon:...] (Android's named anonymous memory) and the like
    return C_FILE;
}

// One line of /proc/self/maps: "start-end perms offset dev inode   name"
typedef struct { uint64_t s, e; char perms[5]; const char *name; } map_line;
static int parse_map_line(char *l, map_line *m) {
    char *p = l, *end;
    m->s = strtoull(p, &end, 16); if (*end != '-') return 0; p = end + 1;
    m->e = strtoull(p, &end, 16); if (*end != ' ') return 0; p = end + 1;
    memcpy(m->perms, p, 4); m->perms[4] = 0;
    for (int f = 0; f < 4 && *p; f++) { while (*p && *p != ' ') p++; while (*p == ' ') p++; }   // perms, offset, dev, inode
    m->name = p;
    return 1;
}
// Reads a /proc file whole into buf (NUL-terminated); open / read only. Returns its length, or -1
static long read_proc(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = 0;
    while (n + 1 < cap) { ssize_t r = read(fd, buf + n, cap - 1 - n); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; n += (size_t)r; }
    close(fd);
    buf[n] = 0;
    return (long)n;
}
static uint64_t status_kb(const char *status, const char *key) {   // "Key:\t   123 kB" of /proc/self/status, in bytes
    const char *p = strstr(status, key);
    return p ? strtoull(p + strlen(key), NULL, 10) * 1024 : 0;
}

static void vm_fmt_size(char *b, size_t n, uint64_t v) {
    if (v >= (1ull << 30)) snprintf(b, n, "%.2f GB", v / 1073741824.0);
    else if (v >= (1ull << 20)) snprintf(b, n, "%.2f MB", v / 1048576.0);
    else if (v >= (1ull << 10)) snprintf(b, n, "%.1f KB", v / 1024.0);
    else snprintf(b, n, "%llu B", (unsigned long long)v);
}
typedef struct { uint64_t addr, size; char perms[5]; } vm_top_reg_t;
static void vm_top_add(vm_top_reg_t top[4], uint64_t addr, uint64_t size, const char *perms) {
    for (int i = 0; i < 4; i++)
        if (size > top[i].size) {
            for (int j = 3; j > i; j--) top[j] = top[j - 1];
            top[i].addr = addr; top[i].size = size; memcpy(top[i].perms, perms, 5);
            return;
        }
}
static void gap_note(uint64_t g, uint64_t at, uint64_t gap[3], uint64_t *gap_at) {
    if (g > gap[0]) { gap[2] = gap[1]; gap[1] = gap[0]; gap[0] = g; *gap_at = at; } else if (g > gap[1]) { gap[2] = gap[1]; gap[1] = g; } else if (g > gap[2]) gap[2] = g;
}

void dm_vm_census(FILE *f) {
    static char buf[4 << 20], status[8192];   // static: the crash handler allocates nothing
    if (read_proc("/proc/self/maps", buf, sizeof buf) < 0) { fprintf(f, "[dm] address space: /proc/self/maps unreadable (errno %d)\n", errno); return; }
    uint64_t virt[NCC] = {0}, rcnt[NCC] = {0}, gap[3] = {0}, gap_at = 0, prev = 0, lo = 0, hi = 0, nreg = 0;
    vm_top_reg_t top_file[4] = {{0}}, top_other[4] = {{0}};
    for (char *l = buf, *nl; *l; l = nl ? nl + 1 : l + strlen(l)) {
        nl = strchr(l, '\n'); if (nl) *nl = 0;
        map_line m; if (!parse_map_line(l, &m) || m.e <= m.s) { if (!nl) break; continue; }
        if (!nreg) lo = prev = m.s;
        if (m.s > prev) gap_note(m.s - prev, prev, gap, &gap_at);
        if (m.e > prev) prev = m.e;
        if (m.e > hi) hi = m.e;
        int c = classify(m.s, m.name); uint64_t sz = m.e - m.s;
        virt[c] += sz; rcnt[c]++; nreg++;
        if (c == C_FILE) vm_top_add(top_file, m.s, sz, m.perms);
        if (c == C_OTHER && strcmp(m.perms, "---p")) vm_top_add(top_other, m.s, sz, m.perms);   // guard and reserved-only (no access) mappings aside, as Apple's VM_MEMORY_GUARD
        if (!nl) break;
    }
    uint64_t used = 0; for (int c = 0; c < NCC; c++) used += virt[c];
    int threads = -1; uint64_t fp = 0;
    if (read_proc("/proc/self/status", status, sizeof status) > 0) {
        const char *t = strstr(status, "Threads:"); if (t) threads = atoi(t + 8);
        fp = status_kb(status, "RssAnon:") + status_kb(status, "RssShmem:") + status_kb(status, "VmSwap:");
    }
    const double G = 1073741824.0;
    char g0[32], g1[32], g2[32]; vm_fmt_size(g0, sizeof g0, gap[0]); vm_fmt_size(g1, sizeof g1, gap[1]); vm_fmt_size(g2, sizeof g2, gap[2]);
    fprintf(f, "[dm] address space: %.2f GB in %llu regions between %#llx and %#llx (%.2f GB); largest free %s at %#llx, then %s and %s; threads %d\n",
            used / G, (unsigned long long)nreg, (unsigned long long)lo, (unsigned long long)hi, (hi - lo) / G, g0, (unsigned long long)gap_at, g1, g2, threads);
    fprintf(f, "[dm] address space by class (GB):");
    for (int c = 0; c < NCC; c++) fprintf(f, " %s %.2f", k_cls[c], virt[c] / G);
    fprintf(f, "; footprint %.2f GB\n", fp / G);
    fprintf(f, "[dm] address space regions: malloc %llu, gpu %llu, file %llu, other %llu; top file:",
            (unsigned long long)rcnt[C_MALLOC], (unsigned long long)rcnt[C_GPU], (unsigned long long)rcnt[C_FILE], (unsigned long long)rcnt[C_OTHER]);
    for (int i = 0; i < 4 && top_file[i].size; i++) { char sb[32]; vm_fmt_size(sb, sizeof sb, top_file[i].size); fprintf(f, " %#llx+%s(%.3s)", (unsigned long long)top_file[i].addr, sb, top_file[i].perms); }
    fprintf(f, "; top other:");
    for (int i = 0; i < 4 && top_other[i].size; i++) { char sb[32]; vm_fmt_size(sb, sizeof sb, top_other[i].size); fprintf(f, " %#llx+%s(%.3s)", (unsigned long long)top_other[i].addr, sb, top_other[i].perms); }
    fputc('\n', f);
}

int dm_memstat_walk_interval(const char *s) {
    if (!s || s[0] < '0' || s[0] > '9') return 1;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < 1 || v > INT_MAX) return 1;
    return (int)v;
}
int dm_memstat_dump_at(const char *s) {
    if (!s || s[0] < '0' || s[0] > '9') return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < 0 || v > INT_MAX) return -1;
    return (int)v;
}
int dm_memstat_should_dump(int dump_at, double elapsed_s) { return dump_at >= 0 && elapsed_s + 0.5 >= (double)dump_at; }

// /proc/self/smaps, region by region: calls fn with the region and its Size / Rss / Private_Dirty / Swap in bytes
typedef void (*smaps_fn)(void *ctx, const map_line *m, uint64_t size, uint64_t rss, uint64_t dirty, uint64_t swap);
static int smaps_walk(smaps_fn fn, void *ctx) {
    FILE *f = fopen("/proc/self/smaps", "re");
    if (!f) return 0;
    char line[1024], head[1024] = ""; map_line m; int have = 0; uint64_t size = 0, rss = 0, dirty = 0, swap = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        // A region's first line starts with its address in lowercase hex; its fields ("Size:", "VmFlags:") start with a capital letter
        if ((line[0] >= '0' && line[0] <= '9') || (line[0] >= 'a' && line[0] <= 'f')) {
            if (have) fn(ctx, &m, size, rss, dirty, swap);
            snprintf(head, sizeof head, "%s", line);
            have = parse_map_line(head, &m); size = rss = dirty = swap = 0;
            continue;
        }
        uint64_t v;
        if (sscanf(line, "Size: %llu kB", (unsigned long long *)&v) == 1) size = v * 1024;
        else if (sscanf(line, "Rss: %llu kB", (unsigned long long *)&v) == 1) rss = v * 1024;
        else if (sscanf(line, "Private_Dirty: %llu kB", (unsigned long long *)&v) == 1) dirty = v * 1024;
        else if (sscanf(line, "Swap: %llu kB", (unsigned long long *)&v) == 1) swap = v * 1024;
    }
    if (have) fn(ctx, &m, size, rss, dirty, swap);
    fclose(f);
    return 1;
}
typedef struct { uint64_t virt[NC], res[NC], bill[NC]; } class_sums;
static void sum_region(void *ctx, const map_line *m, uint64_t size, uint64_t rss, uint64_t dirty, uint64_t swap) {
    class_sums *s = ctx; int c = classify(m->s, m->name); if (c >= NC) c = C_OTHER;
    s->virt[c] += size; s->res[c] += rss;
    if (m->perms[3] == 'p') s->bill[c] += dirty + swap;   // private: dirty and swapped pages are the process's own (a shared mapping's are the file's or another process's too)
}
static void dump_region(void *ctx, const map_line *m, uint64_t size, uint64_t rss, uint64_t dirty, uint64_t swap) {
    if (size < (1ull << 20) && rss < (1ull << 20)) return;
    int c = classify(m->s, m->name);
    fprintf((FILE *)ctx, "%#llx\t%llu\t%s\t%s\t%llu\t%llu\t%llu\t%s\n", (unsigned long long)m->s, (unsigned long long)(size >> 20), k_cls[c], m->perms,
            (unsigned long long)(rss >> 20), (unsigned long long)(dirty >> 20), (unsigned long long)(swap >> 20), m->name);
}
int dm_memstat_dump_regions(const char *path) {
    FILE *f = fopen(path, "w"); if (!f) return 0;
    fprintf(f, "start\tsize MiB\tclass\tperms\tresident MiB\tdirty MiB\tswapped MiB\tfile\n");
    int ok = smaps_walk(dump_region, f);
    fclose(f);
    return ok;
}

static void memstat_sample(FILE *f, double t, int walk) {
    static char status[8192], meminfo[8192];
    uint64_t anon = 0, shmem = 0, swap = 0, avail = 0;
    if (read_proc("/proc/self/status", status, sizeof status) > 0) { anon = status_kb(status, "RssAnon:"); shmem = status_kb(status, "RssShmem:"); swap = status_kb(status, "VmSwap:"); }
    if (read_proc("/proc/meminfo", meminfo, sizeof meminfo) > 0) avail = status_kb(meminfo, "MemAvailable:");
    uint64_t fp = anon + shmem + swap;
    static class_sums s;   // kept between walks: a line without a walk repeats the last one's classes
    if (walk) { memset(&s, 0, sizeof s); smaps_walk(sum_region, &s); }
    uint64_t sum = 0; for (int c = 0; c < NC; c++) sum += s.bill[c];
    fprintf(f, "%.0f\t%llu\t%llu\t%llu\t%llu\t%llu\t%lld\t%lld", t, (unsigned long long)(fp >> 20), (unsigned long long)(avail >> 20), 0ull,
            (unsigned long long)(anon >> 20), (unsigned long long)(swap >> 20), 0ll, -1ll);
    for (int c = 0; c < NC; c++) fprintf(f, "\t%llu/%llu/%llu", (unsigned long long)(s.virt[c] >> 20), (unsigned long long)(s.res[c] >> 20), (unsigned long long)(s.bill[c] >> 20));
    fprintf(f, "\t%llu\t%lld\n", (unsigned long long)(sum >> 20), (long long)(((int64_t)fp - (int64_t)sum) >> 20));
    fflush(f);
}
typedef struct { char *path; int walk_every; } memstat_cfg_t;
static void *memstat_thread(void *arg) {
    memstat_cfg_t *cfg = arg;
    pthread_setname_np("memstat");
    FILE *f = fopen(cfg->path, "w");
    if (!f) { LOG("memstat: cannot open %s", cfg->path); free(cfg->path); free(cfg); return NULL; }
    LOG("memstat: regions every %d s", cfg->walk_every);
    fprintf(f, "# unit MiB; Linux: footprint = RssAnon + RssShmem + VmSwap, available = MemAvailable, Metal allocated 0, internal = RssAnon, compressed = VmSwap, graphics ledger 0, "
               "headroom -1 (none on Linux); class columns = virtual/resident/charged (charged = private dirty + swapped); unattributed = footprint - charged total\n");
    fprintf(f, "seconds\tfootprint\tavailable\tMetal allocated\tinternal\tcompressed\tgraphics ledger\theadroom");
    for (int c = 0; c < NC; c++) fprintf(f, "\t%s", k_cls[c]);
    fprintf(f, "\tcharged total\tunattributed\n");
    uint64_t t0 = now_ns();
    int dump_at = dm_memstat_dump_at(getenv("DM_MEMSTAT_DUMP")), dumped = 0, walk_every = cfg->walk_every;
    char dp[1100]; snprintf(dp, sizeof dp, "%s.regions", cfg->path);
    free(cfg->path); free(cfg);
    for (int sec = 0;; sec++) {
        double elapsed = (now_ns() - t0) / 1e9;
        memstat_sample(f, elapsed, sec % walk_every == 0);
        if (!dumped && dm_memstat_should_dump(dump_at, elapsed)) {
            dumped = 1;
            if (dm_memstat_dump_regions(dp)) LOG("memstat: wrote regions to %s at %.1f s", dp, elapsed);
            else LOG("memstat: cannot write regions to %s", dp);
        }
        sleep(1);
    }
    return NULL;
}
static void memstat_start(void) {
    const char *p = getenv("DM_MEMSTAT");
    if (!p || !*p) return;
    memstat_cfg_t *cfg = malloc(sizeof *cfg);
    char *path = strdup(p);
    if (!cfg || !path) { free(path); free(cfg); return; }
    cfg->path = path; cfg->walk_every = dm_memstat_walk_interval(getenv("DM_MEMSTAT_WALK"));
    pthread_t th;
    if (pthread_create(&th, NULL, memstat_thread, cfg) != 0) { free(cfg->path); free(cfg); return; }
    pthread_detach(th);
}

// ---------- Per-thread CPU (DM_THRCPU) ----------
#define THR_MAX 512
static int thread_cpu(long tid, uint64_t *ns, char *name, size_t n) {   // utime + stime of /proc/self/task/<tid>/stat, and its comm
    char path[64], buf[1024]; snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
    if (read_proc(path, buf, sizeof buf) <= 0) return 0;
    char *l = strchr(buf, '('), *r = strrchr(buf, ')');
    if (!l || !r || r < l) return 0;
    snprintf(name, n, "%.*s", (int)(r - l - 1), l + 1);
    char *p = r + 2; unsigned long long ut = 0, st = 0;
    for (int field = 3; field < 14 && *p; field++) { while (*p && *p != ' ') p++; while (*p == ' ') p++; }   // fields 3..13: state .. cmajflt
    if (sscanf(p, "%llu %llu", &ut, &st) != 2) return 0;
    long hz = sysconf(_SC_CLK_TCK); if (hz <= 0) hz = 100;
    *ns = (ut + st) * (1000000000ull / (uint64_t)hz);
    return 1;
}
static void *thrcpu_thread(void *p) {
    char path[1024]; int iv = 10; { const char *c = strchr((const char *)p, ','); snprintf(path, sizeof path, "%.*s", c ? (int)(c - (const char *)p) : (int)strlen(p), (const char *)p); if (c) iv = atoi(c + 1); }
    free(p);
    if (iv < 1) iv = 10;
    pthread_setname_np("thrcpu");
    FILE *f = fopen(path, "w"); if (!f) return NULL;
    fprintf(f, "seconds\tthread ID\tthread name\tCPU%%\n"); fflush(f);
    static uint64_t ids[THR_MAX], last[THR_MAX]; int n = 0; uint64_t t0 = now_ns(), tl = t0;
    for (;;) {
        sleep((unsigned)iv); uint64_t t = now_ns(); double dt = (t - tl) / 1e9, tot = 0; tl = t;
        DIR *d = opendir("/proc/self/task"); if (!d) continue;
        for (struct dirent *e; (e = readdir(d));) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            long tid = atol(e->d_name); uint64_t cpu; char nm[64];
            if (!thread_cpu(tid, &cpu, nm, sizeof nm)) continue;
            int k = 0; while (k < n && ids[k] != (uint64_t)tid) k++;
            if (k == n && n < THR_MAX) { ids[n] = (uint64_t)tid; last[n] = cpu; n++; }   // a new thread: only its baseline this round
            else if (k < n) { double pct = (cpu - last[k]) / 1e9 / dt * 100; last[k] = cpu; tot += pct;
                if (pct >= 0.5) fprintf(f, "%.0f\t%ld\t%s\t%.1f\n", (t - t0) / 1e9, tid, nm, pct); }
        }
        closedir(d);
        fprintf(f, "%.0f\t-\ttotal\t%.1f\n", (t - t0) / 1e9, tot); fflush(f);
    }
    return NULL;
}
static void thrcpu_start(void) {
    const char *p = getenv("DM_THRCPU");
    if (!p || !*p) return;
    char *spec = strdup(p); if (!spec) return;
    pthread_t th; if (pthread_create(&th, NULL, thrcpu_thread, spec)) { free(spec); return; }
    pthread_detach(th);
}
// DM_MEMSTAT and DM_THRCPU, started once by the host's loading (main.c host_preload), as memstat.m
void dm_diag_samplers_start(void) {
    static atomic_int once;
    if (atomic_exchange(&once, 1)) return;
    memstat_start(); thrcpu_start();
}
