#ifndef _BERYL_SHIM_SYS_BOARD_NET_H_
#define _BERYL_SHIM_SYS_BOARD_NET_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define HAKIOS_NET_FRAME_MAX 1518U

struct hakios_net_link {
	const char *name;
	uint32_t unit;
	uint8_t address[6];
	bool wireless;
	bool up;
	bool (*transmit)(const uint8_t *frame, size_t len);
	void (*poll)(void);
};

bool hakios_net_attach(struct hakios_net_link *link);
void hakios_net_link_state_unit(uint32_t unit, bool up);
void hakios_net_input_unit(uint32_t unit, const uint8_t *frame, size_t len);

#endif
