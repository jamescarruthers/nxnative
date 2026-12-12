// Linux / Android compat (dm/host/linux): Darwin's <sys/mount.h> statfs, the BSD layout the host reads (f_bsize, f_bavail, f_flags with MNT_LOCAL, f_fstypename), filled from
// Linux's statfs, whose struct has the same name: so the C library's <sys/statfs.h> / <sys/vfs.h> must not be included beside this one (only hle_svc.c includes it). The file
// system's name comes from its magic number (ext4, f2fs, tmpfs, ...); MNT_LOCAL is set unless it is a network file system (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include_next <sys/mount.h>
#include <stdint.h>
#define MFSTYPENAMELEN 16
#define MNT_RDONLY 0x00000001
#define MNT_LOCAL 0x00001000
struct statfs {
    uint32_t f_bsize; int32_t f_iosize; uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree; uint64_t f_fsid; uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[MFSTYPENAMELEN], f_mntonname[1024], f_mntfromname[1024];
};
int statfs(const char *path, struct statfs *buf) __asm__("dm_linux_statfs");
int fstatfs(int fd, struct statfs *buf) __asm__("dm_linux_fstatfs");
