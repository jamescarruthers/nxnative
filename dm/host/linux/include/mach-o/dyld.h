// Linux / Android compat (dm/host/linux): _NSGetExecutablePath (readlink /proc/self/exe): 0, or -1 with *bufsize set to the size needed, as on Darwin (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
int _NSGetExecutablePath(char *buf, uint32_t *bufsize);
