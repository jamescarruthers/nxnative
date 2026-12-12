// Linux / Android: the Mach VM calls linux/compat.c answers for the memory model (include/mach/mach.h): memfds registered for aliasing (dm_linux_memfd, dm_linux_vm_share),
// mach_vm_remap of ranges made of several mappings (two memfds, one memfd at offsets that do not follow on, protections that differ), the table's splitting when part of a
// range is given up (dm_linux_vm_unshare), what cannot be aliased (private anonymous memory: a [RED] line and KERN_FAILURE), and vm_region_recurse_64's answers.
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

static size_t pg;
static uint8_t *alias_of(void *src, size_t n, vm_prot_t *cur) {
    mach_vm_address_t a = 0; vm_prot_t c = 0, m = 0;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &a, n, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (mach_vm_address_t)(uintptr_t)src, FALSE, &c, &m, VM_INHERIT_SHARE);
    if (cur) *cur = c;
    return kr == KERN_SUCCESS ? (uint8_t *)(uintptr_t)a : NULL;
}
static vm_region_submap_info_data_64_t region(void *p, mach_vm_address_t *lo, mach_vm_size_t *size) {
    mach_vm_address_t a = (uintptr_t)p; mach_vm_size_t sz = 0; natural_t depth = 0;
    vm_region_submap_info_data_64_t in; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    assert(mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth, (vm_region_recurse_info_t)&in, &cnt) == KERN_SUCCESS);
    assert(!in.is_submap && a <= (uintptr_t)p && (uintptr_t)p < a + sz);
    if (lo) *lo = a;
    if (size) *size = sz;
    return in;
}

int main(void) {
    pg = (size_t)getpagesize();
    // Two memfds side by side, the second mapped from its second page: one source range of three mappings, two files, offsets that do not follow on, two protections
    int f1 = dm_linux_memfd("t-vm-1", 4 * pg), f2 = dm_linux_memfd("t-vm-2", 4 * pg);
    assert(f1 >= 0 && f2 >= 0);
    uint8_t *src = mmap(NULL, 4 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(src != MAP_FAILED);
    assert(mmap(src, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f1, 0) == src);
    assert(mmap(src + 2 * pg, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f2, (off_t)pg) == src + 2 * pg);
    assert(mmap(src + 3 * pg, pg, PROT_READ, MAP_SHARED | MAP_FIXED, f2, (off_t)(3 * pg)) == src + 3 * pg);
    assert(!dm_linux_vm_share(src, 2 * pg, f1, 0) && !dm_linux_vm_share(src + 2 * pg, pg, f2, pg) && !dm_linux_vm_share(src + 3 * pg, pg, f2, 3 * pg));
    uint64_t off = 0;
    assert(dm_linux_vm_share_fd(src + 3 * pg, &off) >= 0 && off == 3 * pg);
    close(f1); close(f2);   // the table holds its own descriptors
    for (int i = 0; i < 3; i++) src[i * pg] = (uint8_t)(0x10 + i);
    vm_prot_t cur = 0;
    uint8_t *a = alias_of(src, 4 * pg, &cur);
    assert(a && cur == (VM_PROT_READ | VM_PROT_WRITE));
    for (int i = 0; i < 3; i++) assert(a[i * pg] == 0x10 + i);
    a[pg + 1] = 0x77; a[2 * pg + 1] = 0x78;
    assert(src[pg + 1] == 0x77 && src[2 * pg + 1] == 0x78);
    src[3 * pg - 1] = 0x79;
    assert(a[3 * pg - 1] == 0x79);
    // Each piece keeps its own protection: the last page is read-only in the alias too
    vm_region_submap_info_data_64_t in = region(a + 3 * pg, NULL, NULL);
    assert(in.protection == VM_PROT_READ && in.share_mode == SM_SHARED && !in.external_pager);
    in = region(a, NULL, NULL);
    assert(in.protection == (VM_PROT_READ | VM_PROT_WRITE) && in.max_protection == (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE));
    // An alias of part of a range, at an address asked for (VM_FLAGS_FIXED replaces what is there)
    uint8_t *b = mmap(NULL, pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mach_vm_address_t at = (uintptr_t)b; vm_prot_t c = 0, m = 0;
    assert(mach_vm_remap(mach_task_self(), &at, pg, 0, VM_FLAGS_FIXED, mach_task_self(), (uintptr_t)(src + 2 * pg), FALSE, &c, &m, VM_INHERIT_SHARE) == KERN_SUCCESS && at == (uintptr_t)b);
    assert(b[1] == 0x78);
    // Given up in the middle: the table splits the entry and keeps both ends; an alias of the ends still maps the file
    dm_linux_vm_unshare(src + pg, pg);
    assert(dm_linux_vm_share_fd(src + pg, NULL) < 0 && dm_linux_vm_share_fd(src, &off) >= 0 && off == 0);
    uint8_t *e = alias_of(src, pg, NULL);
    assert(e && e[0] == 0x10);
    // A file on disk is an external pager; private anonymous memory is SM_PRIVATE and cannot be aliased (KERN_FAILURE with a [RED] line, nothing mapped)
    const char *td = getenv("TMPDIR"); char tpath[512];
    snprintf(tpath, sizeof tpath, "%s/t_linux_vm.XXXXXX", td && *td ? td : "/tmp");
    int fd = mkstemp(tpath);
    assert(fd >= 0 && !ftruncate(fd, (off_t)pg)); unlink(tpath);
    uint8_t *fm = mmap(NULL, pg, PROT_READ, MAP_SHARED, fd, 0); close(fd);
    assert(fm != MAP_FAILED);
    in = region(fm, NULL, NULL);
    assert(in.external_pager && in.share_mode == SM_SHARED && in.protection == VM_PROT_READ);
    uint8_t *anon = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    anon[0] = 1;
    in = region(anon, NULL, NULL);
    assert(in.share_mode == SM_PRIVATE && !in.external_pager);
    assert(!alias_of(anon, 2 * pg, NULL));
    printf("Mach VM on Linux passed: aliases of memfd ranges in %d mappings, fixed and anywhere, the table's splitting, region info (page %zu)\n", 3, pg);
    return 0;
}
