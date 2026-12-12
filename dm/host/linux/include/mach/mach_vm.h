// Linux / Android compat (dm/host/linux): mach_vm_region, mach_vm_remap and mach_vm_protect are declared in include/mach/mach.h. mach_vm_remap aliases
// only pages of shared mappings (memfd, MAP_SHARED): a caller that remaps private memory gets KERN_FAILURE and a [RED] line.
#pragma once
#include <mach/mach.h>
