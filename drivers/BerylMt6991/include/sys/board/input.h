#ifndef _BERYL_SHIM_SYS_BOARD_INPUT_H_
#define _BERYL_SHIM_SYS_BOARD_INPUT_H_

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_BUTTON_LOCK        1U
#define HAKIOS_BUTTON_VOLUME_UP   2U
#define HAKIOS_BUTTON_VOLUME_DOWN 3U
#define HAKIOS_BUTTON_DOWN        1U
#define HAKIOS_BUTTON_UP          0U

#define HAKIOS_TOUCH_DOWN         1U
#define HAKIOS_TOUCH_MOVE         2U
#define HAKIOS_TOUCH_UP           3U

void hakios_spmi_lock(void);
void hakios_spmi_unlock(void);
void hakios_touch_post(int kind, int id, int x, int y);

#endif
