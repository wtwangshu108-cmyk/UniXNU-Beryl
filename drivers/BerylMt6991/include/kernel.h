#ifndef _BERYL_SHIM_KERNEL_H_
#define _BERYL_SHIM_KERNEL_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <mach/vm_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);

static inline void
hakios_barrier(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

#endif
