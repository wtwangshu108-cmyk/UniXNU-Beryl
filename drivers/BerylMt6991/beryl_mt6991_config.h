/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB711FU (Lenovo Legion Y900 11 / MT6991) verified Stage B2 hardware constants. */
#ifndef _BERYL_MT6991_CONFIG_H_
#define _BERYL_MT6991_CONFIG_H_

/* UFSHCI (live.fdt: /soc/ufshci@16810000, mediatek,mt8183-ufshci) */
#define BERYL_UFSHC_PHYS            0x16810000ULL
#define BERYL_UFSHC_SIZE            0x3000U
#define BERYL_UFSHC_LUN_USERDATA    2U          /* /dev/block/sdc */
#define BERYL_UFS_BLOCK_SIZE        4096U
#define BERYL_USERDATA_START_LBA_4K 6952960ULL  /* 55623680 * 512 / 4096 */
#define BERYL_USERDATA_BLOCKS_4K    24217592ULL /* 193740736 * 512 / 4096 = 92.38 GiB */
#define BERYL_UFSHC_WINDOW_SIZE     (1u << 20)  /* 1 MiB unmapped DMA window (KLIMT_WINDOW) */

/* MTU3 USB 2.0/3.0 Gadget (live.fdt: /soc/usb0@16701000, /soc/usb-phy0@16730000) */
#define BERYL_MTU3_MAC_PHYS         0x16701000ULL
#define BERYL_MTU3_MAC_SIZE         0x2e00U
#define BERYL_MTU3_IPPC_PHYS        0x16703e00ULL
#define BERYL_MTU3_IPPC_SIZE        0x200U
#define BERYL_MTU3_U2PHY_PHYS       0x16730000ULL
#define BERYL_MTU3_U2PHY_SIZE       0x400U
#define BERYL_MTU3_IRQ_SPI          0x257U

/* SPMI / PMIF & MT6379 PMIC (live.fdt: /soc/spmi@1c01a000, mt6379@e) */
#define BERYL_SPMI_PMIF_PHYS        0x1c01a000ULL
#define BERYL_SPMI_PMIF_SIZE        0x900U
#define BERYL_MT6379_SID            0x0eU

/* Ramoops DBGC ring inherited from LK/UEFI */
#define BERYL_RAMOOPS_CONSOLE_PA    0xAEC0F000ULL
#define BERYL_RAMOOPS_CONSOLE_SIZE  0x00200000U
#define BERYL_RAMOOPS_SIGNATURE     0x43474244U

/* Verified MT6991 AEE warm-reset PSCI_RESET2 type */
#define BERYL_PSCI_FN_RESET2        0xC4000012U
#define BERYL_PSCI_AEE_RESET_TYPE   0x80000201U

#endif /* _BERYL_MT6991_CONFIG_H_ */
