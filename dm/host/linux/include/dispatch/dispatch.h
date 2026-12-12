// Linux / Android compat (dm/host/linux): the part of libdispatch the host's portable code uses, on pthreads, with GCD's semantics:
//   queues: dispatch_queue_create (serial: one item at a time, in order, on a thread of its own; concurrent) and dispatch_get_global_queue (concurrent, one per QoS class);
//   dispatch_async / dispatch_sync / dispatch_after / dispatch_once, in function form (_f) and, with clang's -fblocks (linux/blocks.c the runtime), in block form;
//   semaphores; dispatch_time (DISPATCH_TIME_NOW / FOREVER, on CLOCK_MONOTONIC); dispatch_release / dispatch_retain;
//   sources of two types: DISPATCH_SOURCE_TYPE_TIMER (a start, an interval, the leeway ignored) and DISPATCH_SOURCE_TYPE_SIGNAL (the signal reaches the source even when
//   its disposition was SIG_IGN, as with kqueue: resuming the source installs a handler, SA_ONSTACK, that only writes to a pipe; a thread hands it to the queue).
// The main queue (a run loop) and other source types have no counterpart here and are NOT declared: a source that uses them needs a Linux branch.
// A global queue's QoS class is applied to its threads as pthread/qos.h does (a nice value) (linux/dispatch.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
#include <pthread/qos.h>
typedef struct dm_dispatch_queue *dispatch_queue_t;
typedef struct dm_dispatch_semaphore *dispatch_semaphore_t;
typedef const struct dm_dispatch_queue_attr *dispatch_queue_attr_t;
typedef uint64_t dispatch_time_t;
typedef long dispatch_once_t;
typedef void (*dispatch_function_t)(void *);
#define DISPATCH_TIME_NOW ((dispatch_time_t)0)
#define DISPATCH_TIME_FOREVER (~(dispatch_time_t)0)
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
#define USEC_PER_SEC 1000000ull
#define NSEC_PER_USEC 1000ull
#define DISPATCH_QUEUE_SERIAL ((dispatch_queue_attr_t)0)
extern const struct dm_dispatch_queue_attr dm_dispatch_queue_concurrent;
#define DISPATCH_QUEUE_CONCURRENT (&dm_dispatch_queue_concurrent)
#define DISPATCH_QUEUE_PRIORITY_HIGH 2
#define DISPATCH_QUEUE_PRIORITY_DEFAULT 0
#define DISPATCH_QUEUE_PRIORITY_LOW (-2)
#define DISPATCH_QUEUE_PRIORITY_BACKGROUND INT16_MIN
dispatch_time_t dispatch_time(dispatch_time_t when, int64_t delta);
dispatch_queue_t dispatch_queue_create(const char *label, dispatch_queue_attr_t attr);
dispatch_queue_t dispatch_get_global_queue(intptr_t identifier, uintptr_t flags);   // identifier: a qos_class_t or a DISPATCH_QUEUE_PRIORITY_*
void dispatch_async_f(dispatch_queue_t q, void *ctx, dispatch_function_t fn);
void dispatch_sync_f(dispatch_queue_t q, void *ctx, dispatch_function_t fn);
void dispatch_after_f(dispatch_time_t when, dispatch_queue_t q, void *ctx, dispatch_function_t fn);
void dispatch_once_f(dispatch_once_t *pred, void *ctx, dispatch_function_t fn);
dispatch_semaphore_t dispatch_semaphore_create(intptr_t value);
intptr_t dispatch_semaphore_wait(dispatch_semaphore_t s, dispatch_time_t timeout);   // 0, or nonzero on timeout
intptr_t dispatch_semaphore_signal(dispatch_semaphore_t s);                          // nonzero when it woke a waiter
void dm_dispatch_release(void *object);
void dm_dispatch_retain(void *object);
#define dispatch_release(o) dm_dispatch_release((void *)(o))
#define dispatch_retain(o) dm_dispatch_retain((void *)(o))
// sources
typedef struct dm_dispatch_source *dispatch_source_t;
typedef const struct dm_dispatch_source_type *dispatch_source_type_t;
extern const struct dm_dispatch_source_type dm_dispatch_source_type_timer, dm_dispatch_source_type_signal;
#define DISPATCH_SOURCE_TYPE_TIMER (&dm_dispatch_source_type_timer)
#define DISPATCH_SOURCE_TYPE_SIGNAL (&dm_dispatch_source_type_signal)
dispatch_source_t dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask, dispatch_queue_t q);   // suspended until dispatch_resume
void dispatch_source_set_timer(dispatch_source_t s, dispatch_time_t start, uint64_t interval, uint64_t leeway);
void dispatch_source_set_event_handler_f(dispatch_source_t s, dispatch_function_t handler);   // called with the source's context (dispatch_set_context)
void dispatch_source_cancel(dispatch_source_t s);   // no handler call starts after it
intptr_t dispatch_source_testcancel(dispatch_source_t s);
void dm_dispatch_set_context(void *object, void *ctx);
void dm_dispatch_resume(void *object);
#define dispatch_set_context(o, c) dm_dispatch_set_context((void *)(o), (c))
#define dispatch_resume(o) dm_dispatch_resume((void *)(o))
#ifdef __BLOCKS__
typedef void (^dispatch_block_t)(void);
void dispatch_async(dispatch_queue_t q, dispatch_block_t block);
void dispatch_sync(dispatch_queue_t q, dispatch_block_t block);
void dispatch_after(dispatch_time_t when, dispatch_queue_t q, dispatch_block_t block);
void dispatch_once(dispatch_once_t *pred, dispatch_block_t block);
void dispatch_source_set_event_handler(dispatch_source_t s, dispatch_block_t handler);
#endif
