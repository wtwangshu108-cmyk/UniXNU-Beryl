#ifndef _BERYL_SHIM_BOARD_H_
#define _BERYL_SHIM_BOARD_H_

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_HAS_GPU_MALI (1U << 0)

struct hakios_storage_cfg {
	uint64_t first_lba;
	uint64_t blocks;
	uint64_t write_first;
};

struct hakios_board_cfg {
	uint32_t features;
	struct hakios_storage_cfg storage;
};

const struct hakios_board_cfg *hakios_board(void);
bool hakios_board_has(uint32_t feature);

#endif
