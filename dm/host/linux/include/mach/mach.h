// Linux / Android compat (dm/host/linux): the subset of Mach the host's portable code calls that has an exact Linux equivalent, so those call sites stay as they are.
//   thread ports are kernel thread ids (tid); thread_suspend / thread_get_state / thread_resume stop a thread in a signal handler (DM_LINUX_SUSPEND_SIG, SA_ONSTACK) that
//   snapshots its registers and waits on a futex until resumed, so a stopped thread holds no lock it did not hold already, as with Mach; one suspension per thread at a
//   time (a nested suspend fails), and a thread that blocks the signal or does not take it within 250 ms is reported as not suspended (KERN_FAILURE).
//   thread_info (THREAD_BASIC_INFO: run state, CPU time) reads /proc/self/task/<tid>/stat; task_threads lists /proc/self/task.
//   vm_region_64 / mach_vm_region: the mapping that holds the address, or the next one above it, from /proc/self/maps (start, size, protection).
//   task_info (TASK_VM_INFO): footprint from /proc/self/status (resident anonymous + swapped = Darwin's internal + compressed; resident file = external).
//   vm_remap / mach_vm_remap: an alias of a shared mapping only (a registered memfd, mremap with an old size of 0); see the declaration.
// It is deliberately partial: thread policies and exception ports are NOT declared here, so a source that needs them fails to compile on Linux until it has a Linux branch of its own.
//   vm_read_overwrite / vm_write: copy without faulting, failing on an unmapped or protected page as Mach does (process_vm_readv / process_vm_writev; qemu-user and
//   seccomp-filtered processes lack them, so a pipe copy is the fallback: the kernel's copy from or to the address fails with EFAULT instead of raising SIGSEGV).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <pthread.h>
#include <mach/mach_time.h>
typedef int kern_return_t;
typedef unsigned int mach_port_t;
typedef mach_port_t task_t;
typedef unsigned int mach_msg_type_number_t;
typedef unsigned int natural_t;
typedef int integer_t;
typedef uintptr_t vm_address_t, vm_offset_t;
typedef uintptr_t vm_size_t;
typedef uint64_t mach_vm_address_t, mach_vm_size_t;
typedef int vm_prot_t;
#define KERN_SUCCESS 0
#define KERN_INVALID_ADDRESS 1
#define KERN_PROTECTION_FAILURE 2
#define KERN_NO_SPACE 3
#define KERN_INVALID_ARGUMENT 4
#define KERN_FAILURE 5
#define VM_PROT_NONE 0
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define MACH_PORT_NULL 0u
static inline mach_port_t mach_task_self(void) { return 1; }   // the only task the host names is itself
#define vm_page_size ((vm_size_t)getpagesize())
kern_return_t vm_read_overwrite(task_t task, vm_address_t address, vm_size_t size, vm_address_t data, vm_size_t *outsize);   // linux/compat.c
kern_return_t vm_write(task_t task, vm_address_t address, vm_offset_t data, mach_msg_type_number_t count);                  // linux/compat.c
static inline kern_return_t vm_deallocate(task_t task, vm_address_t address, vm_size_t size) { (void)task; return munmap((void *)address, size) ? KERN_INVALID_ADDRESS : KERN_SUCCESS; }
static inline kern_return_t mach_vm_deallocate(task_t task, mach_vm_address_t address, mach_vm_size_t size) { (void)task; return munmap((void *)(uintptr_t)address, size) ? KERN_INVALID_ADDRESS : KERN_SUCCESS; }

// ---- threads (linux/compat.c) ----
typedef mach_port_t thread_t, thread_act_t;
typedef thread_act_t *thread_act_array_t;
typedef int *thread_state_t, *thread_info_t;
typedef int thread_state_flavor_t, thread_flavor_t;
typedef struct __darwin_arm_thread_state64 arm_thread_state64_t;   // dm_linux_compat.h: x0-x28, fp, lr, sp, pc, cpsr
#define ARM_THREAD_STATE64 6
#define ARM_THREAD_STATE64_COUNT ((mach_msg_type_number_t)(sizeof(arm_thread_state64_t) / sizeof(int)))
typedef struct { int seconds, microseconds; } time_value_t;
typedef struct { time_value_t user_time, system_time; int cpu_usage, policy, run_state, flags, suspend_count, sleep_time; } thread_basic_info_data_t;
#define THREAD_BASIC_INFO 3
#define THREAD_BASIC_INFO_COUNT ((mach_msg_type_number_t)(sizeof(thread_basic_info_data_t) / sizeof(int)))
#define TH_STATE_RUNNING 1
#define TH_STATE_STOPPED 2
#define TH_STATE_WAITING 3
#define TH_STATE_UNINTERRUPTIBLE 4
#define TH_STATE_HALTED 5
mach_port_t mach_thread_self(void);
mach_port_t pthread_mach_thread_np(pthread_t thread);   // the calling thread's only (as the host uses it); another thread's is MACH_PORT_NULL
static inline kern_return_t mach_port_deallocate(task_t task, mach_port_t name) { (void)task; (void)name; return KERN_SUCCESS; }   // tids are not references
kern_return_t thread_suspend(thread_act_t thread);
kern_return_t thread_resume(thread_act_t thread);
kern_return_t thread_get_state(thread_act_t thread, thread_state_flavor_t flavor, thread_state_t state, mach_msg_type_number_t *count);
kern_return_t thread_info(thread_act_t thread, thread_flavor_t flavor, thread_info_t info, mach_msg_type_number_t *count);
kern_return_t task_threads(task_t task, thread_act_array_t *threads, mach_msg_type_number_t *count);   // the array is mmap'd: vm_deallocate frees it, as on Mach

// ---- address space (linux/compat.c) ----
// The end of the user address space: 1 << the kernel's VA bits (48 on most arm64 Linux kernels, 39 on many Android ones), found once from the highest mapping
uint64_t dm_linux_vm_max_address(void);
#define MACH_VM_MAX_ADDRESS dm_linux_vm_max_address()
typedef int vm_region_flavor_t, *vm_region_info_t;
typedef unsigned int vm_inherit_t;
typedef int boolean_t;
#define VM_REGION_BASIC_INFO_64 9
typedef struct { vm_prot_t protection, max_protection; vm_inherit_t inheritance; boolean_t shared, reserved; unsigned long long offset; int behavior; unsigned short user_wired_count; } vm_region_basic_info_data_64_t;
#define VM_REGION_BASIC_INFO_COUNT_64 ((mach_msg_type_number_t)(sizeof(vm_region_basic_info_data_64_t) / sizeof(int)))
kern_return_t vm_region_64(task_t task, vm_address_t *address, vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *object);
kern_return_t mach_vm_region(task_t task, mach_vm_address_t *address, mach_vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *object);
// vm_region_recurse_64 / mach_vm_region_recurse (VM_REGION_SUBMAP_INFO_64): the same lookup; Linux has no submaps, so is_submap is 0 at every depth. Filled: protection,
// max_protection (read+write+execute: Linux keeps none), offset, share_mode (SM_SHARED for a shared mapping, SM_COW for a private file mapping, SM_PRIVATE for anonymous
// memory) and external_pager (1 for a mapping of a file on a file system, 0 for anonymous memory, memfds and shared anonymous memory: what Mach's vnode pager covers).
// The page counts, ref_count, object ids and user_tag are not in /proc/self/maps: they are 0
typedef int *vm_region_recurse_info_t;
typedef struct {
    vm_prot_t protection, max_protection; vm_inherit_t inheritance; unsigned long long offset; unsigned int user_tag, pages_resident, pages_shared_now_private, pages_swapped_out,
    pages_dirtied, ref_count; unsigned short shadow_depth; unsigned char external_pager, share_mode; boolean_t is_submap; int behavior; unsigned int object_id;
    unsigned short user_wired_count; unsigned int pages_reusable; unsigned long long object_id_full;
} vm_region_submap_info_data_64_t;
#define VM_REGION_SUBMAP_INFO_COUNT_64 ((mach_msg_type_number_t)(sizeof(vm_region_submap_info_data_64_t) / sizeof(int)))
#define SM_COW 1
#define SM_PRIVATE 2
#define SM_EMPTY 3
#define SM_SHARED 4
kern_return_t vm_region_recurse_64(task_t task, vm_address_t *address, vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count);
kern_return_t mach_vm_region_recurse(task_t task, mach_vm_address_t *address, mach_vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info, mach_msg_type_number_t *count);
// vm_remap / mach_vm_remap with copy = FALSE: a second mapping of the same pages. Linux can do that only for a shared mapping (memfd, MAP_SHARED): a private one
// (MAP_PRIVATE | MAP_ANON, a MAP_PRIVATE file) fails with KERN_FAILURE and a [RED] line, as does copy = TRUE, rather than handing back a mapping that only looks like an alias.
// Each mapping the source range spans is mapped again on its own: from the descriptor dm_linux_vm_share registered for it (below), else by mremap with an old size of 0
// (the kernel's own alias of a shared mapping), else through /proc/self/map_files (qemu-user; it takes a privilege an Android app has not). cur / max: the source's protection /
// read+write+execute. VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE replaces what is at *target
// Memory the host aliases comes from a memfd the owner keeps (loader.c's module images, hle_svc.c's guest block, hle_jit.c's code memory): dm_linux_memfd makes one (the
// memfd_create system call, which bionic declares only from API 30; close-on-exec; sized, sparse). dm_linux_vm_share registers [addr, addr + len) as fd's range from off
// (the table keeps a descriptor of its own: the caller may close fd); mach_vm_remap maps that descriptor for a source the table covers, as long as /proc/self/maps shows the
// same file at the same offset there (a range since mapped over by something else is not taken for it). dm_linux_vm_unshare drops a range; dm_linux_vm_share_fd gives the
// descriptor registered at addr (the table's own: do not close it) and its file offset, or -1 (linux/compat.c)
int dm_linux_memfd(const char *name, uint64_t size);
int dm_linux_vm_share(void *addr, size_t len, int fd, uint64_t off);
void dm_linux_vm_unshare(void *addr, size_t len);
int dm_linux_vm_share_fd(const void *addr, uint64_t *off);
#ifndef FALSE
#define FALSE 0
#endif
#ifndef TRUE
#define TRUE 1
#endif
#define VM_FLAGS_FIXED 0x0000
#define VM_FLAGS_ANYWHERE 0x0001
#define VM_FLAGS_OVERWRITE 0x4000
#define VM_INHERIT_SHARE 0
#define VM_INHERIT_COPY 1
#define VM_INHERIT_NONE 2
// vm_protect / mach_vm_protect: mprotect; Linux keeps no maximum protection, so set_maximum = TRUE is refused (KERN_INVALID_ARGUMENT, a [RED] line) (linux/compat.c)
kern_return_t mach_vm_protect(task_t task, mach_vm_address_t address, mach_vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection);
kern_return_t vm_protect(task_t task, vm_address_t address, vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection);
kern_return_t vm_remap(task_t target_task, vm_address_t *target_address, vm_size_t size, vm_address_t mask, int flags, task_t src_task, vm_address_t src_address,
                       boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection, vm_inherit_t inheritance);
kern_return_t mach_vm_remap(task_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size, mach_vm_address_t mask, int flags, task_t src_task,
                            mach_vm_address_t src_address, boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection, vm_inherit_t inheritance);
typedef int task_flavor_t, *task_info_t;
#define TASK_VM_INFO 22
typedef struct { uint64_t virtual_size; int region_count, page_size; uint64_t resident_size, resident_size_peak, device, device_peak, internal, internal_peak, external, external_peak,
                 reusable, reusable_peak, purgeable_volatile_pmap, purgeable_volatile_resident, purgeable_volatile_virtual, compressed, compressed_peak, compressed_lifetime, phys_footprint; } task_vm_info_data_t;
#define TASK_VM_INFO_COUNT ((mach_msg_type_number_t)(sizeof(task_vm_info_data_t) / sizeof(int)))
kern_return_t task_info(task_t task, task_flavor_t flavor, task_info_t info, mach_msg_type_number_t *count);
