// Linux / Android compat (dm/host/linux): the two sysctl uses of the host, answered from /proc and the system properties (linux/compat.c); any other name or MIB fails
// with ENOENT and a [RED] line. sysctlbyname: "hw.model" / "hw.machine" (the device model, for logs). sysctl: {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()}, whose
// kinfo_proc carries only kp_proc.p_starttime (the process creation time, wall clock), the one field main.c reads.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stddef.h>
#include <sys/time.h>
#define CTL_KERN 1
#define KERN_PROC 14
#define KERN_PROC_PID 1
struct extern_proc { struct timeval p_starttime; };
struct kinfo_proc { struct extern_proc kp_proc; };
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
int sysctl(int *name, unsigned namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
