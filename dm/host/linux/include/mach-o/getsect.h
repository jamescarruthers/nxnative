// Linux / Android compat (dm/host/linux): getsectiondata() for ELF images. The host's linker-collected tables (registration.h DM_REGISTER: swhle, swforce, swsf, swnvn)
// are ELF sections of the same name, which the linker brackets with __start_<name> / __stop_<name>; the game image's embedded sections are looked up by name in the
// image's ELF section headers (linux/getsect_elf.c). segname is ignored on ELF: section names are unique in the image.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
struct mach_header_64;   // opaque on Linux: any address inside the image (DM_HOST_IMAGE is &__dso_handle, which crtbegin defines in every ELF object)
uint8_t *getsectiondata(const struct mach_header_64 *mhp, const char *segname, const char *sectname, unsigned long *size);
