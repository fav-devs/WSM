// Syntax-check shim (tests/guest/check_objc.sh): <mach/mach_time.h>.
#pragma once
#include <stdint.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
int mach_timebase_info(mach_timebase_info_data_t *);
uint64_t mach_absolute_time(void);
int mach_wait_until(uint64_t);
