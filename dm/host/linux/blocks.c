// Linux / Android compat (dm/host/linux): a blocks runtime for clang's -fblocks (include/Block.h), written from clang's Block ABI specification (Block-ABI-Apple.rst):
// the isa classes, _Block_copy / _Block_release with an atomic reference count, the copy / dispose helpers, and _Block_object_assign / _Block_object_dispose for captured
// blocks and __block variables (byrefs, moved to the heap on the first copy and shared through their forwarding pointer). C only: an Objective-C object field (none in
// the host) is assigned as a plain pointer. Never part of an Apple build.
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void *_NSConcreteStackBlock[32], *_NSConcreteMallocBlock[32], *_NSConcreteGlobalBlock[32], *_NSConcreteAutoBlock[32], *_NSConcreteFinalizingBlock[32],
     *_NSConcreteWeakBlockVariable[32];

enum {
    BLOCK_REFCOUNT_MASK = 0xfffe, BLOCK_NEEDS_FREE = 1 << 24, BLOCK_HAS_COPY_DISPOSE = 1 << 25, BLOCK_IS_GLOBAL = 1 << 28,
    BLOCK_FIELD_IS_OBJECT = 3, BLOCK_FIELD_IS_BLOCK = 7, BLOCK_FIELD_IS_BYREF = 8, BLOCK_FIELD_IS_WEAK = 16, BLOCK_BYREF_CALLER = 128,
    BLOCK_BYREF_HAS_COPY_DISPOSE = 1 << 25, BLOCK_BYREF_NEEDS_FREE = 1 << 24,
};
struct block_descriptor { unsigned long reserved, size; void (*copy)(void *dst, const void *src); void (*dispose)(const void *); };
struct block { void *isa; _Atomic int32_t flags; int32_t reserved; void (*invoke)(void *, ...); struct block_descriptor *descriptor; };
struct byref { void *isa; struct byref *forwarding; _Atomic int32_t flags; uint32_t size; void (*keep)(struct byref *dst, struct byref *src); void (*destroy)(struct byref *); };

void *_Block_copy(const void *arg) {
    struct block *b = (struct block *)arg;
    if (!b) return NULL;
    int32_t f = atomic_load(&b->flags);
    if (f & BLOCK_IS_GLOBAL) return b;
    if (f & BLOCK_NEEDS_FREE) { atomic_fetch_add(&b->flags, 2); return b; }   // on the heap already: one more reference
    struct block *h = malloc(b->descriptor->size);
    if (!h) abort();
    memcpy(h, b, b->descriptor->size);
    atomic_store(&h->flags, (f & ~BLOCK_REFCOUNT_MASK) | BLOCK_NEEDS_FREE | 2);
    h->isa = _NSConcreteMallocBlock;
    if (f & BLOCK_HAS_COPY_DISPOSE) b->descriptor->copy(h, b);   // the captured blocks and byrefs take their references
    return h;
}
void _Block_release(const void *arg) {
    struct block *b = (struct block *)arg;
    if (!b) return;
    int32_t f = atomic_load(&b->flags);
    if (f & BLOCK_IS_GLOBAL || !(f & BLOCK_NEEDS_FREE)) return;   // a global or stack block is not released
    if ((atomic_fetch_sub(&b->flags, 2) & BLOCK_REFCOUNT_MASK) != 2) return;
    if (f & BLOCK_HAS_COPY_DISPOSE) b->descriptor->dispose(b);
    free(b);
}

static struct byref *byref_copy(struct byref *src) {
    struct byref *s = src->forwarding;
    if (atomic_load(&s->flags) & BLOCK_BYREF_NEEDS_FREE) { atomic_fetch_add(&s->flags, 2); return s; }
    struct byref *h = malloc(s->size);
    if (!h) abort();
    int32_t f = atomic_load(&s->flags);
    h->isa = NULL; atomic_store(&h->flags, (f & ~BLOCK_REFCOUNT_MASK) | BLOCK_BYREF_NEEDS_FREE | 4);   // 2 references: the stack copy's forwarding and the caller's
    h->forwarding = h; h->size = s->size;
    s->forwarding = h;
    if (f & BLOCK_BYREF_HAS_COPY_DISPOSE) {
        h->keep = s->keep; h->destroy = s->destroy;
        size_t head = sizeof *h;
        memcpy((char *)h + head, (char *)s + head, s->size - head);   // the layout word and the variable itself; keep then takes what it holds
        s->keep(h, s);
    } else {
        size_t head = offsetof(struct byref, keep);
        memcpy((char *)h + head, (char *)s + head, s->size - head);
    }
    return h;
}
static void byref_release(struct byref *b) {
    b = b->forwarding;
    int32_t f = atomic_load(&b->flags);
    if (!(f & BLOCK_BYREF_NEEDS_FREE)) return;
    if ((atomic_fetch_sub(&b->flags, 2) & BLOCK_REFCOUNT_MASK) != 2) return;
    if (f & BLOCK_BYREF_HAS_COPY_DISPOSE) b->destroy(b);
    free(b);
}
void _Block_object_assign(void *dst, const void *obj, const int flags) {
    void **d = dst;
    if (flags & BLOCK_BYREF_CALLER) { *d = (void *)obj; return; }   // a field of a __block variable, copied by its keep helper: as is
    switch (flags & (BLOCK_FIELD_IS_BYREF | BLOCK_FIELD_IS_BLOCK | BLOCK_FIELD_IS_OBJECT)) {
    case BLOCK_FIELD_IS_BYREF: *d = byref_copy((struct byref *)obj); break;
    case BLOCK_FIELD_IS_BLOCK: *d = _Block_copy(obj); break;
    default: *d = (void *)obj; break;   // an object: no Objective-C runtime here
    }
}
void _Block_object_dispose(const void *obj, const int flags) {
    if (flags & BLOCK_BYREF_CALLER) return;
    switch (flags & (BLOCK_FIELD_IS_BYREF | BLOCK_FIELD_IS_BLOCK | BLOCK_FIELD_IS_OBJECT)) {
    case BLOCK_FIELD_IS_BYREF: byref_release((struct byref *)obj); break;
    case BLOCK_FIELD_IS_BLOCK: _Block_release(obj); break;
    default: break;
    }
}
