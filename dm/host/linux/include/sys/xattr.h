// Linux / Android compat (dm/host/linux): Darwin's <sys/xattr.h>. getxattr / setxattr / removexattr keep Darwin's signatures (a position and options) under their own
// names, so callers and tests that wrap them (#define getxattr test_getxattr) need no Linux branch; asm labels bind them to dm_linux_* in linux/compat.c, which calls
// the Linux functions. A bare name lives in user.<name>, the namespace Linux requires (a Darwin tree's attributes do not travel). The options take Darwin's values.
// linux/compat.c defines DM_LINUX_XATTR_IMPL and gets the C library's header instead.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#ifdef DM_LINUX_XATTR_IMPL
#include_next <sys/xattr.h>
#else
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#define XATTR_NOFOLLOW 0x0001
#define XATTR_CREATE 0x0002
#define XATTR_REPLACE 0x0004
#ifndef ENOATTR
#define ENOATTR ENODATA
#endif
ssize_t getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) __asm__("dm_linux_getxattr");
int setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) __asm__("dm_linux_setxattr");
int removexattr(const char *path, const char *name, int options) __asm__("dm_linux_removexattr");
#endif
