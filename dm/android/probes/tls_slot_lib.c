// tls_slot_lib: the shared library half of tls_slot.c, built twice:
//   libtlsprobe_ie.so  with -DTLS_IE  (initial-exec: a static TLS offset fixed at dlopen time)
//   libtlsprobe_gd.so  without it     (the default model for a .so: general dynamic / TLSDESC)
// tls_slot dlopens each one, as an Android app's loader dlopens its native code.
#include <stdint.h>

#ifdef TLS_IE
#define MODEL __attribute__((tls_model("initial-exec")))
#else
#define MODEL
#endif

__thread uint64_t probe_lib_slots[8] MODEL __attribute__((aligned(64)));

uint64_t *probe_lib_addr(void) { return &probe_lib_slots[0]; }
