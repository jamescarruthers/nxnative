// Linux / Android compat (dm/host/linux): os_proc_available_memory, the memory the process can still take before the system ends it. 0 on desktop Linux, as on macOS
// (no fixed per-process limit); on Android MemAvailable from /proc/meminfo, the nearest to iOS's jetsam room (the low-memory killer has no fixed limit either) (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
uint64_t os_proc_available_memory(void);
