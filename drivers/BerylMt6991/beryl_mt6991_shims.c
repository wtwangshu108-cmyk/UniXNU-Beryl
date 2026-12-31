/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal TB711FU (MT6991) board shims for Stage B2 ufshc.c + usb_mtk.c + mtk_pmif.c. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <libkern/libkern.h>
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "beryl_mt6991_config.h"
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "sys/board/input.h"
#include "sys/board/net.h"

struct beryl_ramoops_hdr {
	volatile uint32_t signature;
	volatile uint32_t start;
	volatile uint32_t size;
};

static const struct hakios_board_cfg g_beryl_board = {
	.features = HAKIOS_HAS_GPU_MALI,
	.storage = {
		.first_lba   = BERYL_USERDATA_START_LBA_4K,
		.blocks      = BERYL_USERDATA_BLOCKS_4K,
		.write_first = UINT64_MAX, /* read-only until explicit pinned extents are loaded */
	},
};

static vm_offset_t g_ramoops_va;
static LCK_GRP_DECLARE(g_beryl_spmi_grp, "beryl-spmi");
static LCK_MTX_DECLARE(g_beryl_spmi_mtx, &g_beryl_spmi_grp);
static LCK_GRP_DECLARE(g_beryl_log_grp, "beryl-log");
static LCK_SPIN_DECLARE(g_beryl_log_lock, &g_beryl_log_grp);

const struct hakios_board_cfg *
hakios_board(void)
{
	return &g_beryl_board;
}

bool
hakios_board_has(uint32_t feature)
{
	return (g_beryl_board.features & feature) == feature;
}

void
hakios_spmi_lock(void)
{
	lck_mtx_lock(&g_beryl_spmi_mtx);
}

void
hakios_spmi_unlock(void)
{
	lck_mtx_unlock(&g_beryl_spmi_mtx);
}

static struct beryl_ramoops_hdr *
beryl_ramoops_map(void)
{
	if (g_ramoops_va == 0) {
		g_ramoops_va = ml_io_map(BERYL_RAMOOPS_CONSOLE_PA, BERYL_RAMOOPS_CONSOLE_SIZE);
	}
	if (g_ramoops_va == 0) {
		return NULL;
	}
	struct beryl_ramoops_hdr *hdr = (struct beryl_ramoops_hdr *)g_ramoops_va;
	const uint32_t cap = BERYL_RAMOOPS_CONSOLE_SIZE - (uint32_t)sizeof(*hdr);
	if (hdr->signature != BERYL_RAMOOPS_SIGNATURE || hdr->start >= cap || hdr->size > cap) {
		return NULL;
	}
	return hdr;
}

void
hakios_vsay(bool late, const char *format, va_list args)
{
	char buf[256];
	int n = vsnprintf(buf, sizeof(buf), format, args);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	(void)late;
	/* Map outside spinlock/IRQ-off context; subsequent calls hit cached g_ramoops_va. */
	if (beryl_ramoops_map() == NULL) {
		return;
	}
	uint64_t daif;
	__asm__ volatile("mrs %0, daif\n\tmsr daifset, #3" : "=r"(daif) :: "memory");
	lck_spin_lock(&g_beryl_log_lock);
	struct beryl_ramoops_hdr *hdr = (struct beryl_ramoops_hdr *)g_ramoops_va;
	const uint32_t cap = BERYL_RAMOOPS_CONSOLE_SIZE - (uint32_t)sizeof(*hdr);
	if (hdr != NULL && hdr->signature == BERYL_RAMOOPS_SIGNATURE && hdr->start < cap && hdr->size <= cap) {
		volatile uint8_t *data = (volatile uint8_t *)(hdr + 1);
		for (int i = 0; i < n; i++) {
			const uint32_t at = hdr->start;
			data[at] = (uint8_t)buf[i];
			hdr->start = (at + 1U == cap) ? 0U : (at + 1U);
			if (hdr->size < cap) {
				hdr->size++;
			}
		}
		hakios_barrier();
	}
	lck_spin_unlock(&g_beryl_log_lock);
	__asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

uint64_t
hakios_ramoops_total(void)
{
	struct beryl_ramoops_hdr *hdr = beryl_ramoops_map();
	return hdr ? (uint64_t)hdr->size : 0ULL;
}

size_t
hakios_ramoops_read_live(uint64_t *cursor, char *out, size_t max_len)
{
	if (cursor == NULL || out == NULL || max_len == 0) {
		return 0;
	}
	struct beryl_ramoops_hdr *hdr = beryl_ramoops_map();
	if (hdr == NULL || *cursor >= hdr->size) {
		return 0;
	}
	const uint32_t cap = BERYL_RAMOOPS_CONSOLE_SIZE - (uint32_t)sizeof(*hdr);
	volatile uint8_t *data = (volatile uint8_t *)(hdr + 1);
	const uint32_t oldest = (hdr->size == cap) ? hdr->start : 0U;
	size_t n = 0;
	while (n < max_len && *cursor < hdr->size) {
		uint32_t idx = (oldest + (uint32_t)(*cursor)) % cap;
		out[n++] = (char)data[idx];
		(*cursor)++;
	}
	return n;
}

void
hakios_klimt_warm_reboot(void)
{
	register uint64_t x0 __asm__("x0") = BERYL_PSCI_FN_RESET2;
	register uint64_t x1 __asm__("x1") = BERYL_PSCI_AEE_RESET_TYPE;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	       "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
}

/* Weak defaults for optional Stage B3/B4 peripheral hooks referenced by usb_mtk.c */
__attribute__((weak)) bool hakios_net_attach(struct hakios_net_link *link) { (void)link; return false; }
__attribute__((weak)) void hakios_net_link_state_unit(uint32_t unit, bool up) { (void)unit; (void)up; }
__attribute__((weak)) void hakios_net_input_unit(uint32_t unit, const uint8_t *f, size_t l) { (void)unit; (void)f; (void)l; }
__attribute__((weak)) void hakios_touch_post(int kind, int id, int x, int y) { (void)kind; (void)id; (void)x; (void)y; }
__attribute__((weak)) int hakios_pmif_write(uint8_t sid, uint16_t addr, const uint8_t *buf, unsigned len) { (void)sid; (void)addr; (void)buf; (void)len; return -1; }
__attribute__((weak)) void hakios_battery_klimt_dump(void) {}
__attribute__((weak)) void hakios_mtk_wifi_cmd(const char *arg) { (void)arg; }
__attribute__((weak)) void hakios_audio_mtk_quiesce(void) {}
__attribute__((weak)) void hakios_audio_mtk_diag(void) {}
__attribute__((weak)) void hakios_audio_mtk_beep_now(void) {}
__attribute__((weak)) bool hakios_audio_mtk_i2c_rd(uint8_t a, uint8_t r, uint16_t *v) { (void)a; (void)r; (void)v; return false; }
__attribute__((weak)) bool hakios_audio_mtk_i2c_wr(uint8_t a, uint8_t r, uint16_t v) { (void)a; (void)r; (void)v; return false; }
__attribute__((weak)) bool hakios_audio_mtk_afe_rd(uint32_t off, uint32_t *v) { (void)off; (void)v; return false; }
__attribute__((weak)) void hakios_var_save_on_return(void) {}
__attribute__((weak)) void hakios_audio_mtk_sgen(bool on) { (void)on; }
__attribute__((weak)) void hakios_audio_mtk_start_afe(void) {}
__attribute__((weak)) void hakios_audio_mtk_start_feed(void) {}
__attribute__((weak)) void hakios_buttons_mtk_diag(void) {}
__attribute__((weak)) void hakios_panel_gt7_cmd(const char *arg) { (void)arg; }
__attribute__((weak)) void hakios_cpufreq_mtk_diag(void) {}
__attribute__((weak)) int32_t hakios_mali_set_opp(uint32_t opp) { (void)opp; return -1; }
__attribute__((weak)) void hakios_mali_opp_diag(void) {}
__attribute__((weak)) uint32_t hakios_backlight_power(void) { return 0; }
__attribute__((weak)) void hakios_backlight_set_power(uint32_t v) { (void)v; }
