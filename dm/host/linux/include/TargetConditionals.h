// Linux / Android compat (dm/host/linux): Apple's TargetConditionals.h, for the host's sources that test TARGET_OS_*. Every Apple target is 0, so an
// `#if TARGET_OS_IPHONE` takes its non-iPhone branch, as on the Mac: the sources that need a Linux branch of their own test __linux__ (or __APPLE__) instead.
// Only on the Linux include path (Makefile.linux, tests/Makefile.linux); the Apple builds use the SDK's header.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#define TARGET_OS_MAC 0
#define TARGET_OS_OSX 0
#define TARGET_OS_IPHONE 0
#define TARGET_OS_IOS 0
#define TARGET_OS_TV 0
#define TARGET_OS_WATCH 0
#define TARGET_OS_VISION 0
#define TARGET_OS_SIMULATOR 0
#define TARGET_OS_MACCATALYST 0
#define TARGET_CPU_ARM64 1
