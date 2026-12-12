// Linux / Android compat (dm/host/linux): the blocks runtime's interface (Block_copy / Block_release), for clang's -fblocks. Apple's libSystem has the runtime; glibc and
// bionic have none, so linux/blocks.c implements clang's Block ABI (global, stack and heap blocks, copy / dispose helpers, __block variables). No Objective-C objects.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
void *_Block_copy(const void *block);
void _Block_release(const void *block);
#define Block_copy(b) ((__typeof__(b))_Block_copy((const void *)(b)))
#define Block_release(b) _Block_release((const void *)(b))
