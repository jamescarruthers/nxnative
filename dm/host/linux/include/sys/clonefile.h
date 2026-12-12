// Linux / Android compat (dm/host/linux): Darwin's clonefile(). APFS clones a file or a whole directory tree copy-on-write; Linux has no tree clone, so this makes the
// same result by copying: directories made anew, each file cloned with FICLONE where the file system can (btrfs, XFS) and copied otherwise (ext4, f2fs: a full copy,
// so a save's mount and every commit cost a copy of the save on Android), with modes, times and extended attributes kept (hle_fs.c relies on xattrs surviving a clone).
// Like clonefile it refuses an existing destination (EEXIST); on any failure the partial copy is removed (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
#define CLONE_NOFOLLOW 0x0001
#define CLONE_NOOWNERCOPY 0x0002
int clonefile(const char *src, const char *dst, uint32_t flags);
