#ifndef _BERYL_SHIM_CACHE_H_
#define _BERYL_SHIM_CACHE_H_

#include <stddef.h>
#include <mach/vm_types.h>

extern void FlushPoC_DcacheRegion(vm_offset_t addr, size_t length);

#endif
