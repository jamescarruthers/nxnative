// Linux / Android compat (dm/host/linux): Darwin's removefile with REMOVEFILE_RECURSIVE (a folder and everything in it, or a file), the only use; no state object (linux/compat.c)
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
typedef struct dm_removefile_state *removefile_state_t;
typedef uint32_t removefile_flags_t;
#define REMOVEFILE_RECURSIVE 0x0001
int removefile(const char *path, removefile_state_t state, removefile_flags_t flags);
