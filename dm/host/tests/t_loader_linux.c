// Linux / Android: loader.c on a real rewritten image, without game files. linux_image.py writes a synthetic main rewritten with DM_TARGET=linux (Makefile.linux makes it
// at build time); this loads it with load_modules, as the host does, and runs its rewritten stubs on a thread: an x18 access (slot K18), mrs / msr tpidr_el0 (KTLS),
// mrs tpidrro_el0 (KTLR) and an svc through the gate (KGATE: entry.S dm_gate_stubs and dm_gate, assembled for ELF as the host build does, linux/macho_asm.py).
// Then the image's memory: on a memfd registered for aliasing, so the code write alias (code_write.h, cheats and exlaunch) maps the same pages; its code pages and patch
// area are read + execute without PROT_BTI; and entry.S's stubs start with BTI landing pads, their strides unchanged.
// Usage: t_loader_linux <folder with main.patched.bin, main.fixups.tsv, main.gates.tsv>
#include "../loader.c"
#include "../code_write.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

// What loader.c calls that this fixture does not exercise (no imports, no NROs, no exlaunch, no counting stubs, no GPU)
struct dm_flags g_flag;
uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
uint64_t resolve_import(module_t *m, const char *name) { (void)m; LOG("t_loader_linux: unexpected import %s", name); abort(); }
int hle_implements(const char *name) { (void)name; return 0; }
void *hlecount_wrap(const char *kind, const char *name, void *p) { (void)kind; (void)name; return p; }
void hlecount_seal(void) {}
void mtl_present_screen(uint32_t w, uint32_t h) { (void)w; (void)h; }
int svc_nro_deactivate(module_t *m) { (void)m; return 0; }
void dm_exl_sync_all(void) {}
int dm_guest_file_map_bss(const char *name, void *base, size_t len) { (void)name; (void)base; (void)len; return 0; }
uint64_t unimpl_c(unsigned idx, uint64_t *regs) { (void)regs; LOG("t_loader_linux: unimplemented stub %u", idx); abort(); }
void dm_thread_returned(void) { abort(); }
void dm_gate_nested(uint64_t sp) { LOG("t_loader_linux: gate entered on its own gate stack (sp %#llx)", (unsigned long long)sp); abort(); }

// The gates: gate_register records the rewriter's table (gates.tsv), gate_dispatch answers the svc as GetInfo would, from the registers dm_gate saved
static uint64_t g_svc_ret; static int g_svc_num, g_ngates;
void gate_register(uint64_t ret, const char *kind, int arg, uint64_t orig) {
    (void)orig;
    assert(!strcmp(kind, "svc") && !g_ngates++);
    g_svc_ret = ret; g_svc_num = arg;
}
static _Atomic int g_dispatched;
static uint64_t g_seen_x1, g_seen_x19;
uint64_t gate_dispatch(uint64_t ret, uint64_t *regs) {
    assert(ret == g_svc_ret && g_svc_num == 0x29);
    g_seen_x1 = regs[1]; g_seen_x19 = regs[19];
    regs[0] = 0; regs[1] = regs[1] * 3;   // result 0, out x1
    atomic_fetch_add(&g_dispatched, 1);
    return 0;
}

extern const uint32_t unimpl_stubs[], dm_gate_stubs[];
extern uint64_t dm_gate_top[];
enum { GATE_SLOT = 5 };

typedef uint64_t (*fn1)(uint64_t);
static module_t *g_main;
static fn1 at(uint64_t off) { return (fn1)(void *)(g_main->base + off); }
// The svc runs with x1 = 7 and x19 = 0x1919 (callee-saved: dm_gate must give it back); returns x1 after the svc
static uint64_t call_svc(void) {
    register uint64_t x1 __asm__("x1") = 7, x19 __asm__("x19") = 0x1919;
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t target __asm__("x9") = (uint64_t)(uintptr_t)at(0x30);
    __asm__ volatile("blr %3" : "+r"(x0), "+r"(x1), "+r"(x19) : "r"(target)
                     : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "memory", "cc",
                       "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
    assert(x0 == 0 && x19 == 0x1919);
    return x1;
}

static void *guest_thread(void *arg) {
    (void)arg;
    // Each guest thread checks its slots' layout, as thread.c does when it starts one
    dm_linux_tsd_check();
    // x18: written and read through slot K18; the host's own x18 is untouched (-ffixed-x18)
    dm_slot[KEY_K18] = 0;
    assert(at(0x08)(41) == 42 && (uintptr_t)dm_slot[KEY_K18] == 42);
    // tpidr_el0 (the guest's TLS pointer): slot KTLS, written and read back; the host's own tpidr_el0 is unchanged
    uint64_t tp0; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp0));
    at(0x20)(0x5150);
    uint64_t tp1; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp1));
    assert(tp0 == tp1 && (uintptr_t)dm_slot[KEY_KTLS] == 0x5150 && at(0x18)(0) == 0x5150);
    // tpidrro_el0: slot KTLR (Linux keeps the register itself at 0 for user space)
    dm_slot[KEY_KTLR] = (void *)0x7172;
    assert(at(0x28)(0) == 0x7172);
    // svc #0x29: the gate block calls this thread's stub (the KGATE slot), which runs dm_gate on the slot's gate stack
    static uint8_t gate_stack[0x100000] __attribute__((aligned(16)));
    dm_gate_top[GATE_SLOT] = (uint64_t)(uintptr_t)(gate_stack + sizeof gate_stack);
    dm_slot[KEY_KGATE] = (void *)(dm_gate_stubs + 4 * GATE_SLOT);
    assert(call_svc() == 21 && g_seen_x1 == 7 && g_seen_x19 == 0x1919 && atomic_load(&g_dispatched) == 1);
    assert(call_svc() == 21 && atomic_load(&g_dispatched) == 2);
    return NULL;
}

// The protection and sharing of [a, a + n) from /proc/self/maps: every line covering part of it has perms prot ("r-xs" ...); 1 when all do
static int maps_are(const void *a, size_t n, const char *prot) {
    FILE *f = fopen("/proc/self/maps", "r"); assert(f);
    char line[512]; uintptr_t lo = (uintptr_t)a, hi = lo + n, covered = lo; int ok = 1;
    while (fgets(line, sizeof line, f)) {
        unsigned long s, e; char p[8];
        if (sscanf(line, "%lx-%lx %7s", &s, &e, p) != 3 || e <= lo || s >= hi) continue;
        if (strcmp(p, prot)) ok = 0;
        if (s <= covered && e > covered) covered = e;
    }
    fclose(f);
    return ok && covered >= hi;
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: t_loader_linux <module folder>\n"); return 2; }
    const char *names[] = {"main"};
    load_modules(argv[1], names, 1);
    assert(g_nmod == 1 && g_ngates == 1);
    g_main = &g_mod[0];
    assert(g_main->patch_off == 0x10000 && g_svc_ret == (uint64_t)(uintptr_t)g_main->base + 0x10100);

    // The image: on its memfd, registered for aliasing; text and patch area read + execute, shared (no PROT_BTI: /proc/self/maps does not show it, the mprotect calls never ask it)
    uint64_t off = 1;
    assert(dm_linux_vm_share_fd(g_main->base, &off) >= 0 && off == 0);
    assert(maps_are(g_main->base, 0x4000, "r-xs"));
    assert(maps_are(g_main->base + g_main->patch_off, g_main->size - (size_t)g_main->patch_off, "r-xs"));
    assert(maps_are(g_main->base + g_main->key_page_off, g_main->key_page_size, "r--s"));

    pthread_t t; assert(!pthread_create(&t, NULL, guest_thread, NULL) && !pthread_join(t, NULL));

    // The code write alias (code_write.h: cheats, exlaunch): the same pages. A function written through it at the spare text words runs at the image's own address
    uint8_t *w = dm_code_alias_map(g_main);
    assert(w);
    const uint32_t code[2] = {0xD2800EE0, 0xD65F03C0};   // movz x0, #0x77; ret
    memcpy(w + 0x38, code, sizeof code);
    __builtin___clear_cache((char *)g_main->base + 0x38, (char *)g_main->base + 0x40);
    assert(at(0x38)(0) == 0x77 && !memcmp(g_main->base + 0x38, code, sizeof code));
    assert(maps_are(g_main->base, 0x4000, "r-xs"));   // the image's own mapping keeps its protection

    // entry.S's stubs: each starts with bti c (0xd503245f), strides unchanged (8 and 16 bytes); dm_thread_enter too
    extern const uint32_t dm_thread_enter[];
    for (int k = 0; k < 4096; k++) assert(unimpl_stubs[2 * k] == 0xD503245F);
    for (int k = 0; k < 1024; k++) assert(dm_gate_stubs[4 * k] == 0xD503245F && dm_gate_stubs[4 * k + 1] == 0xAA1E03FD);   // bti c; mov x29, x30
    assert(dm_thread_enter[0] == 0xD503245F);
    assert(((uintptr_t)dm_gate_top & 0xFFF) == 0);
    printf("loader on Linux passed: %s base %p, slots K18 / KTLS / KTLR / KGATE through tpidr_el0, svc %#x through the gate, the code alias on the image's memfd\n",
           g_main->name, (void *)g_main->base, g_svc_num);
    return 0;
}
