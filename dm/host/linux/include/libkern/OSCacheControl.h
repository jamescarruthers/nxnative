// Linux / Android compat (dm/host/linux): Apple's instruction and data cache maintenance (libkern/OSCacheControl.h) on arm64.
// sys_icache_invalidate makes new instructions visible to instruction fetch: __builtin___clear_cache emits the same dc cvau / ic ivau / dsb / isb sequence
// (compiler-rt's __clear_cache, which reads CTR_EL0 for the line sizes). sys_dcache_flush cleans the data cache to the point of coherency (dc civac).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stddef.h>
#include <stdint.h>
static inline void sys_icache_invalidate(void *start, size_t len) { __builtin___clear_cache((char *)start, (char *)start + len); }
static inline void sys_dcache_flush(void *start, size_t len) {
    uint64_t ctr; __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = (uintptr_t)4 << ((ctr >> 16) & 15), a = (uintptr_t)start & ~(line - 1), e = (uintptr_t)start + len;
    for (; a < e; a += line) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
}
