// Linux / Android compat (dm/host/linux): Mach thread policies. THREAD_TIME_CONSTRAINT_POLICY (a period, a computation budget and a constraint, in mach_absolute_time units,
// which are nanoseconds here) becomes SCHED_DEADLINE (sched_setattr: runtime = computation, deadline = constraint, period = period), THREAD_STANDARD_POLICY SCHED_OTHER.
// SCHED_DEADLINE takes CAP_SYS_NICE, which an app does not have: the call then fails (KERN_FAILURE) and the caller keeps the default policy (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <mach/mach.h>
typedef int thread_policy_flavor_t;
typedef int *thread_policy_t;
#define THREAD_STANDARD_POLICY 1
#define THREAD_STANDARD_POLICY_COUNT 0
#define THREAD_TIME_CONSTRAINT_POLICY 2
typedef struct { uint32_t period, computation, constraint; boolean_t preemptible; } thread_time_constraint_policy_data_t;
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT ((mach_msg_type_number_t)(sizeof(thread_time_constraint_policy_data_t) / sizeof(int)))
kern_return_t thread_policy_set(thread_act_t thread, thread_policy_flavor_t flavor, thread_policy_t info, mach_msg_type_number_t count);
