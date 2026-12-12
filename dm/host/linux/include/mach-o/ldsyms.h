// Linux / Android compat (dm/host/linux): _mh_execute_header, an address inside the executable (linux/compat.c), for getsectiondata.
#pragma once
#include <mach-o/getsect.h>
extern const struct mach_header_64 _mh_execute_header;
