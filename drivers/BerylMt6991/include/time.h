#ifndef _BERYL_SHIM_TIME_H_
#define _BERYL_SHIM_TIME_H_

#include <stdint.h>
#include <kern/clock.h>

static inline uint64_t
hakios_now_us(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

#endif
