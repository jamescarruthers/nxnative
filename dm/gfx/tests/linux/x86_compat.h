// Force-included (-include) into every source of the x86_64 Linux graphics test build (dm/gfx/tests/Makefile.linux), which runs the record layer and the Vulkan replay
// (dm/gfx/vkr) on this machine's software Vulkan driver, with no phone. It is dm/host/linux/dm_linux_compat.h, the host's Linux / Android compat layer, as is; that header
// views arm64 signal contexts (uc_mcontext.__reserved, fault_address, pc, regs), which x86_64's mcontext_t lacks. Here those views compile against a stand-in context
// of the same member names; nothing in these tests takes a signal through them (crash reporting and thread sampling are host matters). An arm64 build (Android) includes
// dm_linux_compat.h directly and never this file.
#pragma once
#if !defined(__x86_64__)
#error "x86_compat.h is for the x86_64 graphics test build only; arm64 Linux and Android builds include dm/host/linux/dm_linux_compat.h"
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <stdint.h>
#include <signal.h>
#include <sys/ucontext.h>
typedef struct { struct { uint64_t fault_address, regs[31], sp, pc, pstate; uint8_t __reserved[4096]; } uc_mcontext; } dm_x86_test_ucontext;
#define ucontext_t dm_x86_test_ucontext
#include "../../../host/linux/dm_linux_compat.h"
#ifndef DM_X86_TEST_KEEP_UC   // dm/host/linux/compat.c reads the same members in its own thread-sampling handler: its compile keeps the stand-in (Makefile.linux)
#undef ucontext_t
#endif
