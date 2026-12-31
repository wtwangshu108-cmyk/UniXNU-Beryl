#ifndef _BERYL_SHIM_MMIO_H_
#define _BERYL_SHIM_MMIO_H_

#include <stdint.h>
#include <mach/vm_types.h>

static inline uint32_t
rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
wr(vm_offset_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

#endif
