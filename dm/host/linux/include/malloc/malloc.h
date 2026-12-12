// Linux / Android compat (dm/host/linux): the malloc-zone calls the host uses (Darwin's malloc/malloc.h). Linux has one heap: every "zone" is it (a guest heap is not
// kept apart from the host's as Darwin's own zone keeps it; its name is only a label). malloc_size is malloc_usable_size; malloc_good_size rounds up to the 16-byte
// granule both glibc and bionic hand out, never less than asked.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <malloc.h>
#include <stdbool.h>
#include <stdlib.h>
typedef struct dm_linux_malloc_zone malloc_zone_t;
static inline size_t malloc_size(const void *p) { return p ? malloc_usable_size((void *)p) : 0; }
static inline size_t malloc_good_size(size_t n) { return n ? (n + 15) & ~(size_t)15 : 16; }
static inline malloc_zone_t *malloc_create_zone(size_t start, unsigned flags) { (void)start; (void)flags; static char z; return (malloc_zone_t *)&z; }
static inline malloc_zone_t *malloc_default_zone(void) { return malloc_create_zone(0, 0); }
static inline void malloc_set_zone_name(malloc_zone_t *z, const char *name) { (void)z; (void)name; }
static inline void *malloc_zone_malloc(malloc_zone_t *z, size_t n) { (void)z; return malloc(n); }
static inline void *malloc_zone_calloc(malloc_zone_t *z, size_t k, size_t n) { (void)z; return calloc(k, n); }
static inline void *malloc_zone_realloc(malloc_zone_t *z, void *p, size_t n) { (void)z; return realloc(p, n); }
static inline void malloc_zone_free(malloc_zone_t *z, void *p) { (void)z; free(p); }
static inline void *malloc_zone_memalign(malloc_zone_t *z, size_t a, size_t n) { (void)z; void *p = NULL; if (a < sizeof(void *)) a = sizeof(void *); return posix_memalign(&p, a, n) ? NULL : p; }
// malloc_zone_statistics: the one heap's figures (mallinfo2; mallinfo on Android, whose counters are size_t too): size_in_use = the bytes allocated, size_allocated = what
// the heap holds from the system. blocks_in_use has no counterpart (the C library counts free chunks, not used ones): it is 0, and the call says so once in red
typedef struct { unsigned blocks_in_use; size_t size_in_use, max_size_in_use, size_allocated; } malloc_statistics_t;
void malloc_zone_statistics(malloc_zone_t *zone, malloc_statistics_t *stats);   // linux/compat.c
