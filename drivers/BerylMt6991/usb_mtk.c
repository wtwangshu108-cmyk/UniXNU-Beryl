/*
 * usb_mtk: MediaTek MT6991 (RMX6688) MTU3 USB 2.0 High-Speed Composite Gadget
 *
 * Exposes TWO native macOS-inbox USB functions simultaneously over one USB-C cable (zero Mac drivers):
 *   1) CDC-ACM Virtual Serial (/dev/cu.usbmodemRMX66881):
 *      - Automatically streams the full live XNU/ramoops log from boot byte 0 on DTR connect
 *      - Interactive live kernel debugger: log, tail, audio, beep, i2c6 r/w, pmif r, rd, net, reboot
 *   2) CDC-ECM Ethernet (iOS en0 <-> macOS USB Ethernet):
 *      - Hooks directly into hakios_net_attach() / hakios_net_input() / hakios_net_link_state()
 *      - Provides USB-C Internet Sharing AND SSH/SCP into live iOS without ever rebooting to Android
 *
 * All register offsets and bring-up sequences are verified directly against RMX6688 phone.dts,
 * stock mtu3.ko, spmi-mtk-pmif.ko, and lk_b.img (bare-metal MT6991 Fastboot MTU3 driver).
 *
 * Boot-arg: usb_mtk=0 disables the driver (default: enabled on MT6991).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/board/net.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

static struct hakios_net_link usb_ecm_link;

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void sched_set_kernel_thread_priority(thread_t thread, int new_priority);
extern int hakios_pmif_read(uint8_t sid, uint16_t addr, uint8_t *buf, unsigned len);
extern int hakios_pmif_write(uint8_t sid, uint16_t addr, const uint8_t *buf, unsigned len);
extern uint64_t hakios_ramoops_total(void);
extern size_t hakios_ramoops_read_live(uint64_t *cursor, char *out, size_t max_len);
extern void hakios_klimt_warm_reboot(void);
extern void hakios_battery_klimt_dump(void);
extern void hakios_mtk_wifi_cmd(const char *arg);
extern void hakios_audio_mtk_quiesce(void);
extern void hakios_audio_mtk_diag(void);
extern void hakios_audio_mtk_beep_now(void);
extern bool hakios_audio_mtk_i2c_rd(uint8_t addr7, uint8_t reg, uint16_t *val);
extern bool hakios_audio_mtk_i2c_wr(uint8_t addr7, uint8_t reg, uint16_t val);
extern bool hakios_audio_mtk_afe_rd(uint32_t off, uint32_t *val);
extern void hakios_var_save_on_return(void);
extern void hakios_audio_mtk_sgen(bool on);
extern void hakios_audio_mtk_start_afe(void);
extern void hakios_audio_mtk_start_feed(void);
extern void hakios_buttons_mtk_diag(void);
extern void hakios_panel_gt7_cmd(const char *arg);
extern void hakios_cpufreq_mtk_diag(void);
extern int32_t hakios_mali_set_opp(uint32_t opp);
extern void hakios_mali_opp_diag(void);
extern uint32_t hakios_backlight_power(void);
extern void hakios_backlight_set_power(uint32_t value);

void hakios_usb_mtk_init(void);
void hakios_usb_mtk_quiesce(void);

static bool usb_leaving;
HAKIOS_DEFINE_SAY(!usb_leaving)

/* ---- Physical Addresses (RMX6688 phone.dts + lk_b.img) --------------------------------------------- */

#define MTU3_MAC_PHYS           0x16701000ULL
#define MTU3_MAC_SIZE           0x2e00U
#define MTU3_IPPC_PHYS          0x16703e00ULL
#define MTU3_IPPC_SIZE          0x200U
#define MTU3_U2PHY_PHYS         0x16730000ULL
#define MTU3_U2PHY_SIZE         0x400U
#define MTK_PIO_PHYS            0x1002d000ULL
#define MTK_PIO_SIZE            0x1000U

/* MT6379 SPMI slave 0x0e eUSB2 repeater */
#define MT6379_SID              0x0eU

/* MT6991 GPIO 72 (NXP eUSB2 repeater reset/enable, LK 0x9b11c) */
#define GPIO_DIR(p)             (0x000U + ((p) / 32U) * 0x10U)
#define GPIO_DOUT(p)            (0x100U + ((p) / 32U) * 0x10U)
#define GPIO_MODE(p)            (0x300U + ((p) / 8U) * 0x10U)
#define REG_SET                 0x4U
#define REG_CLR                 0x8U

/* ---- MTU3 IPPC Registers (base 0x16703e00) --------------------------------------------------------- */

#define U3D_SSUSB_IP_PW_CTRL0   0x0000U
#define U3D_SSUSB_IP_PW_CTRL2   0x0008U
#define U3D_SSUSB_IP_PW_STS1    0x0010U
#define U3D_SSUSB_IP_PW_STS2    0x0014U
#define U3D_SSUSB_U3_CTRL_0P    0x0030U
#define U3D_SSUSB_U2_CTRL_0P    0x0050U
#define U3D_SSUSB_DEV_RST_CTRL  0x0098U
#define U3D_SSUSB_IP_SPAR0_MTK  0x009cU /* bit 3 = utmi_width 16 (mtu3.ko 0x5f18) */
#define U3D_SSUSB_HW_ID         0x00a0U

#define SSUSB_IP_SW_RST         (1U << 0)
#define SSUSB_IP_DEV_PDN        (1U << 0)
#define SSUSB_DEV_SW_RST        (1U << 0)
#define SSUSB_CLK_STS1_MASK     0x0501U /* SYSPLL | REF_RST_B | SYS125_RST_B */
#define SSUSB_U2_MAC_RST_B_STS  (1U << 0)

#define SSUSB_U2_PORT_DIS       (1U << 0)
#define SSUSB_U2_PORT_PDN       (1U << 1)
#define SSUSB_U2_PORT_HOST      (1U << 2)
#define SSUSB_U2_PORT_OTG_SEL   (1U << 7)
#define SSUSB_U2_PORT_VBUSVALID (1U << 9)
#define SSUSB_U2_PORT_FRC_IDDIG (1U << 11)
#define SSUSB_U2_PORT_RG_IDDIG  (1U << 12)

/* ---- MTU3 MAC Registers (base 0x16701000) ---------------------------------------------------------- */

#define U3D_LV1ISR              0x0000U
#define U3D_LV1IER              0x0004U
#define U3D_LV1IESR             0x0008U
#define U3D_LV1IECR             0x000cU

#define U3D_EPISR               0x0080U
#define U3D_EPIER               0x0084U
#define U3D_EPIESR              0x0088U
#define U3D_EPIECR              0x008cU

#define U3D_EP0CSR              0x0100U
#define U3D_RXCOUNT0            0x0108U

#define U3D_TXnCSR0(n)          (0x0110U + ((uint32_t)((n) - 1U) * 0x10U))
#define U3D_TXnCSR1(n)          (0x0114U + ((uint32_t)((n) - 1U) * 0x10U))
#define U3D_TXnCSR2(n)          (0x0118U + ((uint32_t)((n) - 1U) * 0x10U))

#define U3D_RXnCSR0(n)          (0x0210U + ((uint32_t)((n) - 1U) * 0x10U))
#define U3D_RXnCSR1(n)          (0x0214U + ((uint32_t)((n) - 1U) * 0x10U))
#define U3D_RXnCSR2(n)          (0x0218U + ((uint32_t)((n) - 1U) * 0x10U))
#define U3D_RXnCSR3(n)          (0x021cU + ((uint32_t)((n) - 1U) * 0x10U)) /* [26:16] = RXCOUNT (LK 0x99f4c) */

#define U3D_FIFOn(n)            (0x0300U + ((uint32_t)(n) * 0x10U))

#define U3D_QISAR0              0x0700U
#define U3D_QIECR0              0x070cU

#define U3D_DEVICE_CONF         0x0800U
#define U3D_EP_RST              0x0804U
#define U3D_DEV_LINK_INTR_EN    0x0850U
#define U3D_DEV_LINK_INTR       0x0854U

#define U3D_CAP_EPNTXFFSZ       0x0c08U
#define U3D_CAP_EPNRXFFSZ       0x0c0cU
#define U3D_CAP_EPINFO          0x0c10U
#define U3D_MISC_CTRL           0x0c84U

#define U3D_USB3_CONFIG         0x141cU
#define U3D_LTSSM_INTR          0x1540U

#define U3D_POWER_MANAGEMENT    0x2404U
#define U3D_COMMON_USB_INTR_EN  0x2418U
#define U3D_COMMON_USB_INTR     0x241cU
#define U3D_LINK_RESET_INFO     0x2424U

/* Bitmasks */
#define EP0ISR                  (1U << 0)
#define SETUPENDISR             (1U << 16)

#define EP0_RXPKTRDY            (1U << 16)
#define EP0_SETUPPKTRDY         (1U << 17)
#define EP0_TXPKTRDY            (1U << 18)
#define EP0_DATAEND             (1U << 19)
#define EP0_DPHTX               (1U << 20)
#define EP0_SENTSTALL           (1U << 22)
#define EP0_FIFOFULL            (1U << 23)
#define EP0_SENDSTALL           (1U << 25)
#define EP0_W1C_BITS            (~(EP0_RXPKTRDY | EP0_SETUPPKTRDY | EP0_SENTSTALL))

#define TX_TXPKTRDY             (1U << 16)
#define TX_FLUSHFIFO            (1U << 20)
#define TX_SENDSTALL            (1U << 21)
#define TX_SENTSTALL            (1U << 22)
#define TX_FIFOEMPTY            (1U << 24)
#define TX_FIFOFULL             (1U << 25)
#define TX_W1C_BITS             (~TX_SENTSTALL)

#define RX_RXPKTRDY             (1U << 16)
#define RX_SENDSTALL            (1U << 21)
#define RX_SENTSTALL            (1U << 22)
#define RX_W1C_BITS             (~(RX_SENTSTALL | RX_RXPKTRDY))

#define TYPE_BULK               0U
#define TYPE_INT                1U

#define DEV_ADDR_MSK            (0x7fU << 24)
#define DEV_ADDR(x)             (((uint32_t)(x) & 0x7fU) << 24)
#define EP_RST_BIT(is_in, ep)   (((is_in) ? (1U << 16) : 1U) << (ep))

#define VBUS_FRC_EN             (1U << 0)
#define VBUS_ON                 (1U << 1)

#define PM_SUSPENDM_EN          (1U << 0)
#define PM_HS_ENABLE            (1U << 5)
#define PM_SOFT_CONN            (1U << 6)
#define PM_LPM_HRWE             (1U << 10)

#define INTR_SUSPEND            (1U << 0)
#define INTR_RESUME             (1U << 1)
#define INTR_RESET              (1U << 2)

/* Endpoint numbers (Composite CDC-ACM + CDC-ECM) */
#define EP_ACM_INT              1U      /* 0x81 IN  Int  16B  */
#define EP_ACM_DATA             2U      /* 0x82 IN / 0x02 OUT Bulk 512B */
#define EP_ECM_INT              3U      /* 0x83 IN  Int  16B  */
#define EP_ECM_DATA             4U      /* 0x84 IN / 0x04 OUT Bulk 512B */

/* ---- USB Descriptors ------------------------------------------------------------------------------- */

struct usb_setup_pkt {
	uint8_t  bmRequestType;
	uint8_t  bRequest;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
} __attribute__((packed));

static const uint8_t usb_dev_desc[18] = {
	18, 0x01,               /* bLength, DEVICE */
	0x00, 0x02,             /* bcdUSB = 2.00 */
	0xef, 0x02, 0x01,       /* Misc / Common Class / IAD (required for macOS composite CDC) */
	64,                     /* bMaxPacketSize0 */
	0x25, 0x05,             /* idVendor  = 0x0525 (Netchip / Linux Gadget) */
	0xaa, 0xa4,             /* idProduct = 0xA4AA (HakiOS ACM+ECM Composite) */
	0x00, 0x01,             /* bcdDevice = 1.00 */
	1, 2, 3,                /* iManufacturer, iProduct, iSerialNumber */
	1,                      /* bNumConfigurations */
};

static const uint8_t usb_qual_desc[10] = {
	10, 0x06,               /* bLength, DEVICE_QUALIFIER */
	0x00, 0x02,             /* bcdUSB = 2.00 */
	0xef, 0x02, 0x01,       /* Misc / Common Class / IAD */
	64,                     /* bMaxPacketSize0 */
	1, 0,
};

/* Offsets inside usb_cfg_desc where Bulk wMaxPacketSize (LE16) live so we can patch 512 vs 64 */
#define CFG_OFF_EP2_IN_MAXP     (9 + 8 + 9 + 5 + 5 + 4 + 5 + 7 + 9 + 4)
#define CFG_OFF_EP2_OUT_MAXP    (CFG_OFF_EP2_IN_MAXP + 7)
#define CFG_OFF_EP4_IN_MAXP     (9 + 66 + 8 + 9 + 5 + 5 + 13 + 7 + 9 + 9 + 4)
#define CFG_OFF_EP4_OUT_MAXP    (CFG_OFF_EP4_IN_MAXP + 7)

static uint8_t usb_cfg_desc[] = {
	/* Configuration Descriptor (9) */
	9, 0x02, 154, 0, 4, 1, 0, 0xc0, 250,

	/* ===== Function 1: CDC-ACM Virtual Serial (Interfaces 0..1, 66 bytes) ===== */
	/* IAD 0 (8) */
	8, 0x0b, 0, 2, 0x02, 0x02, 0x01, 0,
	/* Interface 0: CDC Comm (9) */
	9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 5,
	/* CDC Header (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* CDC Call Management (5) */
	5, 0x24, 0x01, 0x00, 1,
	/* CDC ACM (4): supports Line Coding & Control Line State */
	4, 0x24, 0x02, 0x02,
	/* CDC Union (5): master=0, slave=1 */
	5, 0x24, 0x06, 0, 1,
	/* EP1 IN Interrupt 16B (7) */
	7, 0x05, 0x81, 0x03, 16, 0, 9,
	/* Interface 1: CDC Data (9) */
	9, 0x04, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	/* EP2 IN Bulk 512B (7) */
	7, 0x05, 0x82, 0x02, 0x00, 0x02, 0,
	/* EP2 OUT Bulk 512B (7) */
	7, 0x05, 0x02, 0x02, 0x00, 0x02, 0,

	/* ===== Function 2: CDC-ECM Ethernet (Interfaces 2..3, 79 bytes) ===== */
	/* IAD 1 (8) */
	8, 0x0b, 2, 2, 0x02, 0x06, 0x00, 0,
	/* Interface 2: CDC ECM Control (9) */
	9, 0x04, 2, 0, 1, 0x02, 0x06, 0x00, 6,
	/* CDC Header (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* CDC Union (5): master=2, slave=3 */
	5, 0x24, 0x06, 2, 3,
	/* CDC Ethernet Networking (13): iMACAddress=4, wMaxSegmentSize=1514 (0x05EA) */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,
	/* EP3 IN Interrupt 64B (7): >16B so 16-byte CONNECTION_SPEED_CHANGE is always a short packet */
	7, 0x05, 0x83, 0x03, 64, 0, 9,
	/* Interface 3 Alt 0: CDC ECM Data Idle (9) */
	9, 0x04, 3, 0, 0, 0x0a, 0x00, 0x00, 0,
	/* Interface 3 Alt 1: CDC ECM Data Active (9) */
	9, 0x04, 3, 1, 2, 0x0a, 0x00, 0x00, 0,
	/* EP4 IN Bulk 512B (7) */
	7, 0x05, 0x84, 0x02, 0x00, 0x02, 0,
	/* EP4 OUT Bulk 512B (7) */
	7, 0x05, 0x04, 0x02, 0x00, 0x02, 0,
};

static const char *const usb_strings[] = {
	NULL,                   /* 0: langid 0x0409 */
	"HakiOS",               /* 1: Manufacturer */
	"GT7 iOS Debug+Net",    /* 2: Product */
	"RMX6688-01",           /* 3: Serial */
	"020066880002",         /* 4: Host-side MAC (iOS en0 is 02:00:66:88:00:01) */
	"HakiOS Serial Console",/* 5: ACM interface name */
	"HakiOS USB Ethernet",  /* 6: ECM interface name */
};

/* ---- State ----------------------------------------------------------------------------------------- */

static vm_offset_t u_mac;
static vm_offset_t u_ippc;
static vm_offset_t u_u2phy;
static vm_offset_t u_pio;

enum ep0_phase {
	EP0_SETUP = 0,
	EP0_TX,
	EP0_TX_END,
	EP0_RX,
};

static enum ep0_phase ep0_state;
static uint8_t  ep0_buf[256];
static uint32_t ep0_len;
static uint32_t ep0_pos;
static bool     ep0_zlp;
static uint8_t  ep0_rx_tag;     /* 1 = SET_LINE_CODING */

static uint8_t  usb_speed;      /* 3 = HS, 1 = FS */
static uint16_t usb_bulk_maxp = 512U;
static uint8_t  usb_cfg_val;
static uint8_t  ecm_alt;
static bool     ecm_notify_pending;
static uint8_t  ecm_notify_step;
static uint32_t ecm_notify_rearm_ticks;

/* CDC-ACM state */
static uint8_t  acm_line_coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0x00, 0x00, 0x08 }; /* 115200 8N1 */
static bool     acm_dtr;
static bool     acm_banner_sent;
static uint64_t acm_log_cursor;
static bool     acm_stream_logs = false;

#define ACM_REPLY_CAP 4096U
static char     acm_reply_buf[ACM_REPLY_CAP];
static uint32_t acm_reply_head;
static uint32_t acm_reply_tail;

static char     acm_cmd_buf[192];
static uint32_t acm_cmd_len;

/* CDC-ECM TX/RX rings & stats */
#define ECM_TX_SLOTS    128U
#define ECM_BUF_MAX     1600U
struct ecm_slot {
	uint16_t len;
	uint8_t  data[ECM_BUF_MAX];
};
static LCK_GRP_DECLARE(usb_lck_grp, "hakios-usb-mtk");
static lck_mtx_t        ecm_tx_lock;
static struct ecm_slot  ecm_tx_ring[ECM_TX_SLOTS];
static uint32_t         ecm_tx_prod;
static uint32_t         ecm_tx_cons;
static uint32_t         usb_tx_event;

static uint8_t  ecm_cur_tx[ECM_BUF_MAX];
static uint32_t ecm_cur_tx_len;
static uint32_t ecm_cur_tx_pos;
static bool     ecm_cur_tx_zlp;
static bool     ecm_cur_tx_busy;

static uint8_t  ecm_rx_buf[2048];
static uint32_t ecm_rx_len;

#define ECM_RX_SLOTS    128U
static lck_mtx_t        ecm_rx_lock;
static struct ecm_slot  ecm_rx_ring[ECM_RX_SLOTS];
static uint32_t         ecm_rx_prod;
static uint32_t         ecm_rx_cons;
static uint32_t         ecm_rx_event;
static uint64_t         st_ecm_rx_drops, st_ecm_rx_deliver;

static uint64_t st_resets, st_setups, st_acm_tx, st_acm_rx, st_ecm_tx, st_ecm_rx, st_ecm_drops;

/* ---- Low-level Helpers ----------------------------------------------------------------------------- */

static inline void
u_delay_us(uint32_t us)
{
	uint64_t f = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t t0 = __builtin_arm_rsr64("CNTPCT_EL0");
	uint64_t ticks = (f * (uint64_t)us + 999999ULL) / 1000000ULL;
	while ((__builtin_arm_rsr64("CNTPCT_EL0") - t0) < ticks) {
		__asm__ volatile ("yield");
	}
}

static inline void
u_upd32(vm_offset_t addr, uint32_t clr, uint32_t set)
{
	uint32_t v = rd(addr);
	v = (v & ~clr) | set;
	wr(addr, v);
}

static void
pmif_upd8(uint16_t reg, uint8_t clr, uint8_t set)
{
	uint8_t v = 0;
	if (hakios_pmif_read(MT6379_SID, reg, &v, 1U) == 0) {
		v = (uint8_t)((v & (uint8_t)~clr) | set);
		(void)hakios_pmif_write(MT6379_SID, reg, &v, 1U);
	}
}

static void
pio_set_gpio_out(uint32_t pin, bool high)
{
	uint32_t mshift = (pin % 8U) * 4U;
	uint32_t bit = 1U << (pin % 32U);
	wr(u_pio + GPIO_MODE(pin) + REG_CLR, 0x7U << mshift);
	wr(u_pio + GPIO_DIR(pin) + REG_SET, bit);
	wr(u_pio + GPIO_DOUT(pin) + (high ? REG_SET : REG_CLR), bit);
}

/* ---- FIFO PIO Read / Write (verified against mtu3_gadget_ep0.c & lk_b.img) ------------------------- */

static void
mtu3_fifo_write(uint32_t ep, const uint8_t *src, uint32_t len)
{
	vm_offset_t fifo = u_mac + U3D_FIFOn(ep);
	uint32_t i = 0;

	while (i + 4U <= len) {
		uint32_t w;
		memcpy(&w, src + i, 4U);
		*(volatile uint32_t *)fifo = w;
		i += 4U;
	}
	if ((len - i) >= 2U) {
		uint16_t h;
		memcpy(&h, src + i, 2U);
		*(volatile uint16_t *)fifo = h;
		i += 2U;
	}
	if (i < len) {
		*(volatile uint8_t *)fifo = src[i];
	}
	__asm__ volatile ("dsb sy" : : : "memory");
}

static void
mtu3_fifo_read(uint32_t ep, uint8_t *dst, uint32_t len)
{
	vm_offset_t fifo = u_mac + U3D_FIFOn(ep);
	uint32_t i = 0;

	while (i + 4U <= len) {
		uint32_t w = *(volatile uint32_t *)fifo;
		memcpy(dst + i, &w, 4U);
		i += 4U;
	}
	if (i < len) {
		uint32_t w = *(volatile uint32_t *)fifo;
		memcpy(dst + i, &w, len - i);
	}
}

/* ---- MT6991 Hardware Bring-Up (exact LK lk_b.img 0x9b104 / 0x9bc40 / 0x994dc sequence) ------------- */

static void
mt6991_eusb2_u2phy_power_on(void)
{
	/* Step 1: Toggle GPIO 72 (NXP eUSB2 repeater EN if present; LK 0x9b11c) */
	pio_set_gpio_out(72U, false);
	u_delay_us(10U);
	pio_set_gpio_out(72U, true);
	u_delay_us(3100U);

	/* Step 2: MT6379 SPMI eUSB2 repeater FULL power-on sequence (exact LK 0x9b1a0..0x9bb04) */
	uint8_t rev = 0xffU;
	int perr = hakios_pmif_read(MT6379_SID, 0x0000U, &rev, 1U);
	if (perr == 0) {
		uint8_t chip_rev = rev & 0x0fU;
		/* Clear LP/disable bits (eusb2_repeater_power_on 0xa04) */
		pmif_upd8(0x0d17U, 0x03U, 0x00U);
		/* Phase A: Hold repeater in config/reset while programming settings */
		pmif_upd8(0x0d92U, 0x00U, 0x07U);
		if (chip_rev > 2U) {
			pmif_upd8(0x0d94U, 0x00U, 0x02U);
		}
		pmif_upd8(0x0d8bU, 0x00U, 0x20U);
		pmif_upd8(0x0d03U, 0x00U, 0x01U); /* assert SW reset */
		pmif_upd8(0x0d00U, 0x01U, 0x00U); /* disable repeater while configuring */
		pmif_upd8(0x0d03U, 0x02U, 0x00U); /* disable data path */
		pmif_upd8(0x0d12U, 0x20U, 0x00U);
		u_delay_us(300U);

		/* Common tuning registers (LK 0x9b300..0x9b840) */
		pmif_upd8(0x0d18U, 0xf0U, 0x60U);
		if (chip_rev <= 2U) {
			pmif_upd8(0x0d19U, 0x00U, 0x04U);
			pmif_upd8(0x0da5U, 0x00U, 0x10U);
		} else {
			pmif_upd8(0x0d20U, 0x00U, 0x04U);
			pmif_upd8(0x0d8aU, 0x04U, 0x03U);
		}
		pmif_upd8(0x0d35U, 0x00U, 0x06U);
		pmif_upd8(0x0d24U, 0x00U, 0x10U);

		/* Phase B: ENABLE repeater, release reset & bring up data path (LK 0x9b880..0x9bb04!) */
		pmif_upd8(0x0d12U, 0x00U, 0x20U);
		pmif_upd8(0x0d89U, 0x00U, 0x80U);
		pmif_upd8(0x0d8bU, 0x20U, 0x00U);
		pmif_upd8(0x0d00U, 0x00U, 0x01U); /* ENABLE eUSB2 repeater! */
		u_delay_us(100U);
		pmif_upd8(0x0d03U, 0x01U, 0x00U); /* RELEASE SW reset! */
		u_delay_us(50U);
		pmif_upd8(0x0d34U, 0x00U, 0x01U);
		pmif_upd8(0x0d03U, 0x00U, 0x02U);
		u_delay_us(10U);
		pmif_upd8(0x0d03U, 0x02U, 0x00U);
		u_delay_us(30U);
		pmif_upd8(0x0d34U, 0x01U, 0x00U);
		pmif_upd8(0x0d03U, 0x00U, 0x02U); /* ENABLE eUSB2 data path! */
		u_delay_us(100U);
		pmif_upd8(0x0d89U, 0x80U, 0x00U);

		uint8_t r00 = 0, r03 = 0, r88 = 0;
		(void)hakios_pmif_read(MT6379_SID, 0x0d00U, &r00, 1U);
		(void)hakios_pmif_read(MT6379_SID, 0x0d03U, &r03, 1U);
		(void)hakios_pmif_read(MT6379_SID, 0x0d88U, &r88, 1U);
		say("usb_mtk: MT6379 eUSB2 repeater ON (id=%#04x rev=%u d00=%#04x d03=%#04x d88=%#04x)\n",
		    rev, chip_rev, r00, r03, r88);
	} else {
		say("usb_mtk: MT6379 SPMI read err=%d (continuing with LK PHY state)\n", perr);
	}

	/* Step 3: XSPHY U2PHY0 (0x16730000, bank 0x300) exact LK sequence (0x9bc5c..0x9bd30) */
	u_upd32(u_u2phy + 0x368U, (1U << 26), 0U);
	u_upd32(u_u2phy + 0x36cU, (1U << 16), 0U);
	u_upd32(u_u2phy + 0x320U, 0x00000300U, 0U);
	u_upd32(u_u2phy + 0x318U, (1U << 23), 0U); /* disable BC1.1 */
	u_upd32(u_u2phy + 0x300U, 0U, (1U << 5));  /* RG_INTR_EN */
	u_upd32(u_u2phy + 0x314U, (1U << 11), 0U);
	u_upd32(u_u2phy + 0x368U, 0U, 0x00000008U);
	u_upd32(u_u2phy + 0x368U, 0U, (1U << 18)); /* FORCE_SUSPENDM */
	u_delay_us(2000U);

	u_upd32(u_u2phy + 0x36cU, 0x00000010U, 0U); /* clear SESSEND */
	u_upd32(u_u2phy + 0x36cU, 0U, 0x0000002aU); /* VBUSVALID | AVALID | IDDIG */
	u_upd32(u_u2phy + 0x36cU, 0U, 0x00003a00U); /* FORCE VBUSVALID/AVALID/SESSEND/IDDIG */
	u_upd32(u_u2phy + 0x368U, 0x00003cf4U, 0U);
	u_upd32(u_u2phy + 0x368U, 0x00be0000U, 0U); /* release force bits */
	u_delay_us(2000U);
}

static bool
mtu3_hw_start(void)
{
	/* Step 1: Power on eUSB2 repeater + XSPHY U2PHY BEFORE touching any MAC register! */
	mt6991_eusb2_u2phy_power_on();

	/* Step 2: Reset & enable IPPC device port (exact LK 0x994ec..0x99598 + mtu3.ko) */
	u_upd32(u_ippc + U3D_SSUSB_DEV_RST_CTRL, 0U, SSUSB_DEV_SW_RST);
	u_delay_us(100U);
	u_upd32(u_ippc + U3D_SSUSB_DEV_RST_CTRL, SSUSB_DEV_SW_RST, 0U);

	u_upd32(u_ippc + U3D_SSUSB_IP_PW_CTRL0, SSUSB_IP_SW_RST, 0U);
	u_upd32(u_ippc + U3D_SSUSB_IP_PW_CTRL2, SSUSB_IP_DEV_PDN, 0U);

	/* Clear DIS | PDN | HOST on U3_CTRL_0P & U2_CTRL_0P (exact LK 0x99528..0x99544) */
	u_upd32(u_ippc + U3D_SSUSB_U3_CTRL_0P, 0x7U, 0U);
	u_upd32(u_ippc + U3D_SSUSB_U2_CTRL_0P,
	    SSUSB_U2_PORT_DIS | SSUSB_U2_PORT_PDN | SSUSB_U2_PORT_HOST |
	    SSUSB_U2_PORT_VBUSVALID | SSUSB_U2_PORT_OTG_SEL,
	    SSUSB_U2_PORT_FRC_IDDIG | SSUSB_U2_PORT_RG_IDDIG);

	/* RMX6688 DT mediatek,utmi-width = <16> -> IP_SPAR0 bit 3 (mtu3.ko 0x5f18) */
	u_upd32(u_ippc + U3D_SSUSB_IP_SPAR0_MTK, 0U, (1U << 3));

	/* Poll IPPC clock status registers BEFORE accessing MAC */
	uint32_t sts1 = 0, sts2 = 0;
	for (uint32_t i = 0; i < 200U; i++) {
		sts1 = rd(u_ippc + U3D_SSUSB_IP_PW_STS1);
		sts2 = rd(u_ippc + U3D_SSUSB_IP_PW_STS2);
		if ((sts1 & SSUSB_CLK_STS1_MASK) == SSUSB_CLK_STS1_MASK &&
		    (sts2 & SSUSB_U2_MAC_RST_B_STS) != 0U) {
			break;
		}
		u_delay_us(100U);
	}
	uint32_t hwid = rd(u_ippc + U3D_SSUSB_HW_ID);
	uint32_t epinfo = rd(u_mac + U3D_CAP_EPINFO);
	uint32_t txff = rd(u_mac + U3D_CAP_EPNTXFFSZ);
	uint32_t rxff = rd(u_mac + U3D_CAP_EPNRXFFSZ);
	say("usb_mtk: IPPC hw_id=%#x sts1=%#x sts2=%#x epinfo=%#x txff=%u rxff=%u\n",
	    hwid, sts1, sts2, epinfo, txff, rxff);
	if ((sts2 & SSUSB_U2_MAC_RST_B_STS) == 0U) {
		say("usb_mtk: WARNING: U2_MAC_SYS_RST_B_STS not ready (sts1=%#x sts2=%#x)\n", sts1, sts2);
		return false;
	}

	/* Ensure clean disconnect before configuring MAC */
	u_upd32(u_mac + U3D_POWER_MANAGEMENT, PM_SOFT_CONN | PM_SUSPENDM_EN, 0U);
	u_delay_us(10000U);

	/* Disable & clear all MAC interrupts (mtu3_regs_init) */
	wr(u_mac + U3D_LV1IECR, 0xffffffffU);
	wr(u_mac + U3D_EPIECR, 0xffffffffU);
	wr(u_mac + U3D_QIECR0, 0xffffffffU);
	wr(u_mac + U3D_EPISR, 0xffffffffU);
	wr(u_mac + U3D_COMMON_USB_INTR, 0xffffffffU);
	wr(u_mac + U3D_LTSSM_INTR, 0xffffffffU);
	wr(u_mac + U3D_DEV_LINK_INTR, 0xffffffffU);
	wr(u_mac + U3D_QISAR0, 0xffffffffU);

	/* U2 HS device configuration */
	u_upd32(u_mac + U3D_LINK_RESET_INFO, 0x000f0000U, 0U);
	u_upd32(u_mac + U3D_POWER_MANAGEMENT, 0U, PM_LPM_HRWE);
	wr(u_mac + U3D_DEVICE_CONF, 0U);

	/* Force VBUS toggle (RMX6688 DT mediatek,force-vbus) */
	u_upd32(u_mac + U3D_MISC_CTRL, VBUS_ON | VBUS_FRC_EN, VBUS_FRC_EN);
	u_delay_us(1000U);
	u_upd32(u_mac + U3D_MISC_CTRL, 0U, VBUS_FRC_EN | VBUS_ON);

	/* USB 2.0 High-Speed only (disable USB3 LTSSM) */
	u_upd32(u_mac + U3D_USB3_CONFIG, 1U, 0U);
	u_upd32(u_mac + U3D_POWER_MANAGEMENT, 0U, PM_HS_ENABLE);

	/* Set EP0 max packet size = 64 */
	wr(u_mac + U3D_EP0CSR, 64U);

	/* Enable status flags for polling (EP0, MAC2 reset/suspend/resume, link speed change) */
	wr(u_mac + U3D_LV1IESR, 0x37U); /* EP_CTRL | MAC2 | MAC3 | QMU | BMU (matches LK 0x996d4) */
	wr(u_mac + U3D_COMMON_USB_INTR_EN, INTR_RESET | INTR_RESUME | INTR_SUSPEND);
	wr(u_mac + U3D_DEV_LINK_INTR_EN, 1U);
	wr(u_mac + U3D_EPIESR, EP0ISR | SETUPENDISR);

	/* Prepare eUSB2 repeater D+ pull-up cleanly (mtu3.ko ssusb_dp_pullup_work 0x27c8) */
	pmif_upd8(0x0d88U, 0x48U, 0x48U);
	u_delay_us(50000U);
	pmif_upd8(0x0d88U, 0x48U, 0x00U);

	say("usb_mtk: MTU3 USB2 HS hardware ready (arming soft-connect in worker)\n");
	return true;
}

/* ---- Endpoint Configuration (PIO mode: DMAREQEN = 0) ----------------------------------------------- */

static void
mtu3_ep_reset_toggle(bool is_in, uint32_t ep)
{
	uint32_t bit = EP_RST_BIT(is_in, ep);
	u_upd32(u_mac + U3D_EP_RST, 0U, bit);
	u_delay_us(5U);
	u_upd32(u_mac + U3D_EP_RST, bit, 0U);
}

static void
mtu3_ep_config_tx(uint32_t ep, uint16_t maxp, uint32_t xfer_type, uint32_t fifo_addr, uint8_t binterval, uint32_t slot)
{
	mtu3_ep_reset_toggle(true, ep);
	/* PIO mode: TX_DMAREQEN (bit 29) MUST stay 0! */
	uint32_t csr0 = (uint32_t)(maxp & 0x7ffU);
	/* TYPE at [5:4], SLOT at [13:8] (0=1 slot=512B, 7=8 slots=4KB), BURST=0, MULT=0 */
	uint32_t csr1 = ((xfer_type & 0x3U) << 4) | ((slot & 0x3fU) << 8);
	/* FIFOADDR = bytes >> 4, FIFOSEGSIZE = ilog2(512) = 9 */
	uint32_t csr2 = ((fifo_addr >> 4) & 0x1fffU) | (9U << 16) | ((uint32_t)binterval << 24);
	wr(u_mac + U3D_TXnCSR0(ep), csr0);
	wr(u_mac + U3D_TXnCSR1(ep), csr1);
	wr(u_mac + U3D_TXnCSR2(ep), csr2);
}

static void
mtu3_ep_config_rx(uint32_t ep, uint16_t maxp, uint32_t xfer_type, uint32_t fifo_addr, uint32_t slot)
{
	mtu3_ep_reset_toggle(false, ep);
	/* PIO mode: RX_DMAREQEN (bit 29) MUST stay 0! */
	uint32_t csr0 = (uint32_t)(maxp & 0x7ffU);
	uint32_t csr1 = ((xfer_type & 0x3U) << 4) | ((slot & 0x3fU) << 8);
	uint32_t csr2 = ((fifo_addr >> 4) & 0x1fffU) | (9U << 16);
	wr(u_mac + U3D_RXnCSR0(ep), csr0);
	wr(u_mac + U3D_RXnCSR1(ep), csr1);
	wr(u_mac + U3D_RXnCSR2(ep), csr2);
}

#define ECM_FIFO_ADDR   0x1000U
#define ECM_FIFO_SLOTS  7U      /* 8 x 512B = 4096B hardware FIFO pipeline (txff/rxff = 24576B) */

static void
mtu3_config_all_eps(void)
{
	uint16_t bm = usb_bulk_maxp;
	/* Non-overlapping FIFO ranges: ACM/INT 512B single-slot at 0x200..0x7ff; ECM 4KB 8-slot at 0x1000..0x1fff */
	mtu3_ep_config_tx(EP_ACM_INT,  16U, TYPE_INT,  0x200U, 9U, 0U);
	mtu3_ep_config_tx(EP_ACM_DATA, bm,  TYPE_BULK, 0x400U, 0U, 0U);
	mtu3_ep_config_tx(EP_ECM_INT,  64U, TYPE_INT,  0x600U, 9U, 0U);
	mtu3_ep_config_tx(EP_ECM_DATA, bm,  TYPE_BULK, ECM_FIFO_ADDR, 0U, ECM_FIFO_SLOTS);

	mtu3_ep_config_rx(EP_ACM_DATA, bm,  TYPE_BULK, 0x200U, 0U);
	mtu3_ep_config_rx(EP_ECM_DATA, bm,  TYPE_BULK, ECM_FIFO_ADDR, ECM_FIFO_SLOTS);
}

static bool
mtu3_tx_ready(uint32_t ep)
{
	uint32_t csr = rd(u_mac + U3D_TXnCSR0(ep));
	return (csr & (TX_TXPKTRDY | TX_FIFOFULL)) == 0U;
}

static void
mtu3_ep_flush_tx(uint32_t ep)
{
	uint32_t csr = rd(u_mac + U3D_TXnCSR0(ep));
	if ((csr & TX_TXPKTRDY) != 0U) {
		wr(u_mac + U3D_TXnCSR0(ep), (csr & ~(TX_SENTSTALL | TX_TXPKTRDY)) | TX_FLUSHFIFO);
		for (uint32_t t = 0; t < 50U; t++) {
			if ((rd(u_mac + U3D_TXnCSR0(ep)) & TX_TXPKTRDY) == 0U) {
				break;
			}
			u_delay_us(10U);
		}
	}
}

static void
mtu3_tx_send(uint32_t ep, const uint8_t *data, uint32_t len)
{
	if (len > 0U) {
		mtu3_fifo_write(ep, data, len);
	}
	uint32_t csr = rd(u_mac + U3D_TXnCSR0(ep)) & TX_W1C_BITS;
	wr(u_mac + U3D_TXnCSR0(ep), csr | TX_TXPKTRDY);
}

/* ---- CDC-ACM Reply Buffer & Interactive Live Debugger ---------------------------------------------- */

static void
acm_reply_putc(char c)
{
	uint32_t next = (acm_reply_head + 1U) % ACM_REPLY_CAP;
	if (next != acm_reply_tail) {
		acm_reply_buf[acm_reply_head] = c;
		acm_reply_head = next;
	}
}

static void
acm_reply_puts(const char *s)
{
	while (*s != '\0') {
		if (*s == '\n') {
			acm_reply_putc('\r');
		}
		acm_reply_putc(*s++);
	}
}

static void __printflike(1, 2)
acm_reply_printf(const char *fmt, ...)
{
	char line[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	acm_reply_puts(line);
}

static bool
parse_hex_u64(const char **pp, uint64_t *out)
{
	const char *p = *pp;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		p += 2;
	}
	uint64_t v = 0;
	bool any = false;
	while (*p != '\0' && *p != ' ' && *p != '\t') {
		uint64_t d;
		if (*p >= '0' && *p <= '9') {
			d = (uint64_t)(*p - '0');
		} else if (*p >= 'a' && *p <= 'f') {
			d = (uint64_t)(*p - 'a' + 10);
		} else if (*p >= 'A' && *p <= 'F') {
			d = (uint64_t)(*p - 'A' + 10);
		} else {
			return false;
		}
		v = (v << 4) | d;
		any = true;
		p++;
	}
	if (!any) {
		return false;
	}
	*pp = p;
	*out = v;
	return true;
}

static bool
parse_dec_u32(const char **pp, uint32_t *out)
{
	const char *p = *pp;
	uint32_t v = 0;
	bool any = false;

	while (*p == ' ' || *p == '\t') {
		p++;
	}
	while (*p >= '0' && *p <= '9') {
		v = v * 10U + (uint32_t)(*p - '0');
		any = true;
		p++;
	}
	if (!any) {
		return false;
	}
	*pp = p;
	*out = v;
	return true;
}

/* ---- /dev/hakios-fb: Fast 2x-downscaled RGB24 Framebuffer Screenshot Device (640x1400) ------------- */

#define GT7_FB_PHYS             0xFD6B0000ULL
#define GT7_FB_SRC_W            1280U
#define GT7_FB_SRC_H            2800U
#define GT7_FB_SRC_SIZE         (GT7_FB_SRC_W * GT7_FB_SRC_H * 4U)
#define GT7_FB_OUT_W            (GT7_FB_SRC_W / 2U)
#define GT7_FB_OUT_H            (GT7_FB_SRC_H / 2U)
#define GT7_FB_ROW_BYTES        (GT7_FB_OUT_W * 3U)
#define GT7_FB_HDR_BYTES        16U
#define GT7_FB_TOTAL_BYTES      (GT7_FB_HDR_BYTES + GT7_FB_OUT_H * GT7_FB_ROW_BYTES)

static vm_offset_t fb_cap_va;
static LCK_MTX_DECLARE(fb_cap_lock, &usb_lck_grp);

static int
fb_cap_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
fb_cap_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
fb_cap_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	lck_mtx_lock(&fb_cap_lock);
	if (fb_cap_va == 0) {
		fb_cap_va = ml_io_map((vm_offset_t)GT7_FB_PHYS, GT7_FB_SRC_SIZE);
	}
	vm_offset_t va = fb_cap_va;
	lck_mtx_unlock(&fb_cap_lock);
	if (va == 0) {
		return ENOMEM;
	}

	int error = 0;
	uint8_t rowbuf[GT7_FB_ROW_BYTES];
	while (uio_resid(uio) > 0) {
		off_t off = uio_offset(uio);
		if (off < 0 || (uint64_t)off >= GT7_FB_TOTAL_BYTES) {
			break;
		}
		if ((uint64_t)off < GT7_FB_HDR_BYTES) {
			uint32_t hdr[4] = { 0x42464B48U, GT7_FB_OUT_W, GT7_FB_OUT_H, 1U }; /* "HKFB", w, h, RGB24 */
			uint32_t avail = GT7_FB_HDR_BYTES - (uint32_t)off;
			user_ssize_t n = uio_resid(uio) < (user_ssize_t)avail ? uio_resid(uio) : (user_ssize_t)avail;
			error = uiomove((caddr_t)((uint8_t *)hdr + off), (int)n, uio);
			if (error != 0) {
				break;
			}
			continue;
		}
		uint64_t pix_off = (uint64_t)off - GT7_FB_HDR_BYTES;
		uint32_t out_y = (uint32_t)(pix_off / GT7_FB_ROW_BYTES);
		uint32_t in_row_off = (uint32_t)(pix_off % GT7_FB_ROW_BYTES);
		const uint32_t *src = (const uint32_t *)(va + (size_t)(out_y * 2U) * GT7_FB_SRC_W * 4U);
		for (uint32_t x = 0; x < GT7_FB_OUT_W; x++) {
			uint32_t bgra = src[x * 2U];
			rowbuf[x * 3U + 0U] = (uint8_t)((bgra >> 16) & 0xffU); /* R */
			rowbuf[x * 3U + 1U] = (uint8_t)((bgra >> 8) & 0xffU);  /* G */
			rowbuf[x * 3U + 2U] = (uint8_t)(bgra & 0xffU);         /* B */
		}
		uint32_t avail = GT7_FB_ROW_BYTES - in_row_off;
		user_ssize_t n = uio_resid(uio) < (user_ssize_t)avail ? uio_resid(uio) : (user_ssize_t)avail;
		error = uiomove((caddr_t)(rowbuf + in_row_off), (int)n, uio);
		if (error != 0) {
			break;
		}
	}
	return error;
}

static const struct cdevsw fb_cap_cdevsw = {
	.d_open = fb_cap_open, .d_close = fb_cap_close, .d_read = fb_cap_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static uint32_t
fb_px_to_norm(uint32_t px, uint32_t max_px)
{
	if (px >= max_px) {
		px = max_px - 1U;
	}
	return (uint32_t)(((uint64_t)px * 65535ULL) / (uint64_t)(max_px - 1U));
}

static void
mtu3_poll_ep0(void);

static void
acm_exec_cmd(char *cmd)
{
	/* Trim leading/trailing whitespace */
	while (*cmd == ' ' || *cmd == '\t') {
		cmd++;
	}
	size_t n = strlen(cmd);
	while (n > 0U && (cmd[n - 1U] == ' ' || cmd[n - 1U] == '\t' || cmd[n - 1U] == '\r' || cmd[n - 1U] == '\n')) {
		cmd[--n] = '\0';
	}
	if (n == 0U) {
		acm_reply_puts("hakios> ");
		return;
	}

	if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
		acm_reply_puts(
		    "\n--- HakiOS GT7 Live USB Debug Console ---\n"
		    "  log                  replay full ramoops boot+runtime log from start\n"
		    "  tail [hex_bytes]     replay last N bytes (default 0x4000)\n"
		    "  stream on|off        toggle live kernel log streaming\n"
		    "  audio                dump live AFE/ETDM/GPIO/TFA9873 registers\n"
		    "  beep                 trigger protected dual-speaker test chime now\n"
		    "  i2c6 r <addr> <reg>  read 16-bit TFA9873 reg (hex, e.g. i2c6 r 34 00)\n"
		    "  i2c6 w <a> <r> <val> write 16-bit TFA9873 reg (hex)\n"
		    "  pmif r <sid> <reg>   read 8-bit PMIC SPMI reg (hex, e.g. pmif r e d03)\n"
		    "  net                  show USB speed, ACM/ECM counters, en0/en1 link state\n"
		    "  pwr                  show display power, CPU/GPU clocks, battery temp/mA\n"
		    "  gpuopp <dec_idx>     commit Mali GPU OPP row and measure live MHz\n"
		    "  tap <x> <y> [ms]     inject touch tap at pixel (0..1279, 0..2799)\n"
		    "  swipe x1 y1 x2 y2 [ms] inject smooth touch swipe in pixel coords\n"
		    "  key power|volup|voldown [ms] inject hardware button press\n"
		    "  reboot               cleanly quiesce audio/USB and warm reboot\n"
		    "hakios> ");
		return;
	}
	if (strcmp(cmd, "log") == 0 || strcmp(cmd, "dump") == 0) {
		acm_log_cursor = 0ULL;
		acm_stream_logs = true;
		acm_reply_printf("\n[replaying ramoops from start, total=%llu bytes]\n",
		    (unsigned long long)hakios_ramoops_total());
		return;
	}
	if (strncmp(cmd, "tail", 4) == 0 && (cmd[4] == '\0' || cmd[4] == ' ')) {
		const char *p = cmd + 4;
		uint64_t back = 0x4000ULL;
		(void)parse_hex_u64(&p, &back);
		uint64_t tot = hakios_ramoops_total();
		acm_log_cursor = (tot > back) ? (tot - back) : 0ULL;
		acm_stream_logs = true;
		acm_reply_printf("\n[replaying last %llu bytes of %llu]\n",
		    (unsigned long long)(tot - acm_log_cursor), (unsigned long long)tot);
		return;
	}
	if (strcmp(cmd, "stream off") == 0) {
		acm_stream_logs = false;
		acm_reply_puts("\n[live log streaming paused]\nhakios> ");
		return;
	}
	if (strcmp(cmd, "stream on") == 0) {
		acm_stream_logs = true;
		acm_reply_puts("\n[live log streaming resumed]\nhakios> ");
		return;
	}
	if (strcmp(cmd, "audio") == 0 || strcmp(cmd, "afe") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_diag();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "beep") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_beep_now();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "audio_afe") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_start_afe();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "audio_feed") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_start_feed();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "sgen on") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_sgen(true);
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "sgen off") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_audio_mtk_sgen(false);
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "disp") == 0 || strncmp(cmd, "disp ", 5) == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_panel_gt7_cmd(cmd[4] == ' ' ? cmd + 5 : "");
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strcmp(cmd, "buttons") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_buttons_mtk_diag();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strncmp(cmd, "i2c6 r ", 7) == 0) {
		const char *p = cmd + 7;
		uint64_t a = 0, r = 0;
		uint16_t v = 0;
		if (parse_hex_u64(&p, &a) && parse_hex_u64(&p, &r)) {
			if (hakios_audio_mtk_i2c_rd((uint8_t)a, (uint8_t)r, &v)) {
				acm_reply_printf("\ni2c6[%#02x] reg %#02x = %#06x\nhakios> ",
				    (unsigned)a, (unsigned)r, (unsigned)v);
			} else {
				acm_reply_printf("\ni2c6[%#02x] reg %#02x READ FAILED\nhakios> ",
				    (unsigned)a, (unsigned)r);
			}
		} else {
			acm_reply_puts("\nusage: i2c6 r <hex_addr> <hex_reg>\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "i2c6 w ", 7) == 0) {
		const char *p = cmd + 7;
		uint64_t a = 0, r = 0, val = 0;
		if (parse_hex_u64(&p, &a) && parse_hex_u64(&p, &r) && parse_hex_u64(&p, &val)) {
			bool ok = hakios_audio_mtk_i2c_wr((uint8_t)a, (uint8_t)r, (uint16_t)val);
			acm_reply_printf("\ni2c6[%#02x] reg %#02x <= %#06x: %s\nhakios> ",
			    (unsigned)a, (unsigned)r, (unsigned)(val & 0xffffU), ok ? "OK" : "FAIL");
		} else {
			acm_reply_puts("\nusage: i2c6 w <hex_addr> <hex_reg> <hex_val16>\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "afe r ", 6) == 0) {
		const char *p = cmd + 6;
		uint64_t off = 0;
		uint32_t v = 0;
		if (parse_hex_u64(&p, &off)) {
			bool ok = hakios_audio_mtk_afe_rd((uint32_t)off, &v);
			acm_reply_printf("\nafe[%#06x] = %#010x (%s)\nhakios> ",
			    (unsigned)off, v, ok ? "OK" : "FAIL");
		} else {
			acm_reply_puts("\nusage: afe r <hex_off>\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "pmif r ", 7) == 0) {
		const char *p = cmd + 7;
		uint64_t sid = 0, reg = 0;
		uint8_t v = 0;
		if (parse_hex_u64(&p, &sid) && parse_hex_u64(&p, &reg)) {
			int err = hakios_pmif_read((uint8_t)sid, (uint16_t)reg, &v, 1U);
			acm_reply_printf("\npmif[sid=%#x] reg %#04x = %#04x (err=%d)\nhakios> ",
			    (unsigned)sid, (unsigned)reg, (unsigned)v, err);
		} else {
			acm_reply_puts("\nusage: pmif r <hex_sid> <hex_reg>\nhakios> ");
		}
		return;
	}
	if (strcmp(cmd, "batt") == 0) {
		acm_reply_puts("\n");
		hakios_battery_klimt_dump();
		acm_reply_puts("hakios> ");
		return;
	}
	if (strcmp(cmd, "wifi") == 0 || strncmp(cmd, "wifi ", 5) == 0) {
		acm_reply_puts("\n");
		hakios_mtk_wifi_cmd(cmd[4] == ' ' ? cmd + 5 : "");
		acm_reply_puts("hakios> ");
		return;
	}
	if (strcmp(cmd, "pwr") == 0) {
		acm_log_cursor = hakios_ramoops_total();
		acm_stream_logs = true;
		hakios_cpufreq_mtk_diag();
		hakios_mali_opp_diag();
		hakios_battery_klimt_dump();
		acm_reply_puts("\nhakios> ");
		return;
	}
	if (strncmp(cmd, "gpuopp ", 7) == 0) {
		const char *p = cmd + 7;
		uint32_t idx = 0;
		if (parse_dec_u32(&p, &idx)) {
			acm_log_cursor = hakios_ramoops_total();
			acm_stream_logs = true;
			int32_t rc = hakios_mali_set_opp(idx);
			hakios_mali_opp_diag();
			acm_reply_printf("\ngpuopp %u -> rc=%d\nhakios> ", idx, rc);
		} else {
			acm_reply_puts("\nusage: gpuopp <dec_idx>\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "tap ", 4) == 0) {
		const char *p = cmd + 4;
		uint32_t x = 0, y = 0, ms = 60U;
		if (parse_dec_u32(&p, &x) && parse_dec_u32(&p, &y)) {
			(void)parse_dec_u32(&p, &ms);
			if (ms < 10U) ms = 10U;
			if (ms > 500U) ms = 500U;
			uint32_t nx = fb_px_to_norm(x, GT7_FB_SRC_W);
			uint32_t ny = fb_px_to_norm(y, GT7_FB_SRC_H);
			hakios_touch_post(HAKIOS_TOUCH_DOWN, 0U, nx, ny);
			for (uint32_t t = 0; t < ms; t += 10U) {
				mtu3_poll_ep0();
				sleep_ms(10);
			}
			hakios_touch_post(HAKIOS_TOUCH_UP, 0U, nx, ny);
			acm_reply_printf("\ntap (%u,%u) norm=(%u,%u) %ums OK\nhakios> ", x, y, nx, ny, ms);
		} else {
			acm_reply_puts("\nusage: tap <x> <y> [ms]\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "swipe ", 6) == 0) {
		const char *p = cmd + 6;
		uint32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0, ms = 180U;
		if (parse_dec_u32(&p, &x1) && parse_dec_u32(&p, &y1) &&
		    parse_dec_u32(&p, &x2) && parse_dec_u32(&p, &y2)) {
			(void)parse_dec_u32(&p, &ms);
			if (ms < 40U) ms = 40U;
			if (ms > 600U) ms = 600U;
			const uint32_t steps = 12U;
			uint32_t step_ms = ms / steps;
			if (step_ms < 4U) step_ms = 4U;
			uint32_t nx1 = fb_px_to_norm(x1, GT7_FB_SRC_W);
			uint32_t ny1 = fb_px_to_norm(y1, GT7_FB_SRC_H);
			uint32_t nx2 = fb_px_to_norm(x2, GT7_FB_SRC_W);
			uint32_t ny2 = fb_px_to_norm(y2, GT7_FB_SRC_H);
			hakios_touch_post(HAKIOS_TOUCH_DOWN, 0U, nx1, ny1);
			for (uint32_t s = 1; s <= steps; s++) {
				mtu3_poll_ep0();
				sleep_ms(step_ms);
				uint32_t cx = (uint32_t)(((int64_t)nx1 * (steps - s) + (int64_t)nx2 * s) / steps);
				uint32_t cy = (uint32_t)(((int64_t)ny1 * (steps - s) + (int64_t)ny2 * s) / steps);
				hakios_touch_post(HAKIOS_TOUCH_MOVE, 0U, cx, cy);
			}
			hakios_touch_post(HAKIOS_TOUCH_UP, 0U, nx2, ny2);
			acm_reply_printf("\nswipe (%u,%u)->(%u,%u) %ums OK\nhakios> ", x1, y1, x2, y2, ms);
		} else {
			acm_reply_puts("\nusage: swipe <x1> <y1> <x2> <y2> [ms]\nhakios> ");
		}
		return;
	}
	if (strncmp(cmd, "key ", 4) == 0) {
		const char *p = cmd + 4;
		uint32_t btn = 0U, ms = 120U;
		const char *bname = NULL;
		if (strncmp(p, "power", 5) == 0) {
			btn = HAKIOS_BUTTON_LOCK; bname = "power"; p += 5;
		} else if (strncmp(p, "volup", 5) == 0) {
			btn = HAKIOS_BUTTON_VOLUME_UP; bname = "volup"; p += 5;
		} else if (strncmp(p, "voldown", 7) == 0) {
			btn = HAKIOS_BUTTON_VOLUME_DOWN; bname = "voldown"; p += 7;
		}
		if (bname != NULL) {
			(void)parse_dec_u32(&p, &ms);
			if (ms < 20U) ms = 20U;
			if (ms > 1000U) ms = 1000U;
			hakios_touch_post(HAKIOS_BUTTON_DOWN, btn, 0U, 0U);
			for (uint32_t t = 0; t < ms; t += 10U) {
				mtu3_poll_ep0();
				sleep_ms(10);
			}
			hakios_touch_post(HAKIOS_BUTTON_UP, btn, 0U, 0U);
			acm_reply_printf("\nkey %s %ums OK\nhakios> ", bname, ms);
		} else {
			acm_reply_puts("\nusage: key power|volup|voldown [ms]\nhakios> ");
		}
		return;
	}
	if (strcmp(cmd, "net") == 0) {
		acm_reply_printf(
		    "\nusb_mtk: speed=%u (maxp=%u) cfg=%u dtr=%u ecm_alt=%u resets=%llu setups=%llu\n"
		    "  acm tx=%llu B rx=%llu B | ecm tx=%llu rx=%llu drops=%llu | ramoops=%llu B\nhakios> ",
		    (unsigned)usb_speed, (unsigned)usb_bulk_maxp, (unsigned)usb_cfg_val,
		    acm_dtr ? 1U : 0U, (unsigned)ecm_alt,
		    (unsigned long long)st_resets, (unsigned long long)st_setups,
		    (unsigned long long)st_acm_tx, (unsigned long long)st_acm_rx,
		    (unsigned long long)st_ecm_tx, (unsigned long long)st_ecm_rx,
		    (unsigned long long)st_ecm_drops, (unsigned long long)hakios_ramoops_total());
		return;
	}
	if (strcmp(cmd, "reboot") == 0) {
		acm_reply_puts("\n[saving /private/var, quiescing audio & USB, warm rebooting...]\n");
		hakios_var_save_on_return();
		hakios_audio_mtk_quiesce();
		hakios_usb_mtk_quiesce();
		hakios_klimt_warm_reboot();
		return;
	}
	acm_reply_printf("\nunknown command '%s' (type 'help')\nhakios> ", cmd);
}

/* ---- EP0 Control Transfer Engine (matches mtu3_gadget_ep0.c) --------------------------------------- */

static void
ep0_stall(bool with_setuppktrdy)
{
	uint32_t csr = rd(u_mac + U3D_EP0CSR) & EP0_W1C_BITS;
	csr |= EP0_SENDSTALL | (with_setuppktrdy ? EP0_SETUPPKTRDY : 0U);
	wr(u_mac + U3D_EP0CSR, csr);
	ep0_state = EP0_SETUP;
}

static void
ep0_status_zlp(void)
{
	uint32_t csr = rd(u_mac + U3D_EP0CSR) & EP0_W1C_BITS;
	wr(u_mac + U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DATAEND);
	ep0_state = EP0_SETUP;
}

static void
ep0_tx_next(void)
{
	uint32_t rem = ep0_len - ep0_pos;
	uint32_t cnt = rem > 64U ? 64U : rem;

	if (cnt > 0U) {
		mtu3_fifo_write(0U, ep0_buf + ep0_pos, cnt);
		ep0_pos += cnt;
	}
	if (cnt < 64U || (ep0_pos == ep0_len && !ep0_zlp)) {
		ep0_state = EP0_TX_END;
	}
	uint32_t csr = rd(u_mac + U3D_EP0CSR) & EP0_W1C_BITS;
	wr(u_mac + U3D_EP0CSR, csr | EP0_TXPKTRDY);
}

static void
ep0_start_in(const uint8_t *data, uint32_t data_len, uint16_t wLength)
{
	uint32_t send = data_len < wLength ? data_len : wLength;
	if (send > sizeof(ep0_buf)) {
		send = sizeof(ep0_buf);
	}
	memcpy(ep0_buf, data, send);
	ep0_len = send;
	ep0_pos = 0U;
	ep0_zlp = (send < wLength) && (send > 0U) && ((send % 64U) == 0U);
	ep0_state = EP0_TX;
	ep0_tx_next();
}

static void
ep0_send_string(uint8_t idx, uint16_t wLength)
{
	uint8_t tmp[128];
	if (idx == 0U) {
		tmp[0] = 4U;
		tmp[1] = 0x03U;
		tmp[2] = 0x09U;
		tmp[3] = 0x04U;
		ep0_start_in(tmp, 4U, wLength);
		return;
	}
	if (idx >= (sizeof(usb_strings) / sizeof(usb_strings[0])) || usb_strings[idx] == NULL) {
		ep0_stall(false);
		return;
	}
	const char *s = usb_strings[idx];
	size_t slen = strlen(s);
	if (slen > 60U) {
		slen = 60U;
	}
	tmp[0] = (uint8_t)(2U + slen * 2U);
	tmp[1] = 0x03U;
	for (size_t i = 0; i < slen; i++) {
		tmp[2U + i * 2U] = (uint8_t)s[i];
		tmp[3U + i * 2U] = 0U;
	}
	ep0_start_in(tmp, tmp[0], wLength);
}

static void
ep0_refresh_speed(void)
{
	uint8_t sp = (uint8_t)(rd(u_mac + U3D_DEVICE_CONF) & 0x7U);
	if (sp == 3U) {
		usb_speed = 3U;
		usb_bulk_maxp = 512U;
	} else if (sp == 1U || sp == 2U) {
		usb_speed = sp;
		usb_bulk_maxp = 64U;
	}
}

static void
ep0_patch_cfg_for_speed(bool other_speed)
{
	ep0_refresh_speed();
	bool hs = (usb_speed != 1U && usb_speed != 2U);
	if (other_speed) {
		hs = !hs;
	}
	uint16_t mp = hs ? 512U : 64U;
	usb_cfg_desc[1] = other_speed ? 0x07U : 0x02U;
	usb_cfg_desc[2] = (uint8_t)(sizeof(usb_cfg_desc) & 0xffU);
	usb_cfg_desc[3] = (uint8_t)((sizeof(usb_cfg_desc) >> 8) & 0xffU);
	usb_cfg_desc[CFG_OFF_EP2_IN_MAXP]      = (uint8_t)(mp & 0xffU);
	usb_cfg_desc[CFG_OFF_EP2_IN_MAXP + 1]  = (uint8_t)(mp >> 8);
	usb_cfg_desc[CFG_OFF_EP2_OUT_MAXP]     = (uint8_t)(mp & 0xffU);
	usb_cfg_desc[CFG_OFF_EP2_OUT_MAXP + 1] = (uint8_t)(mp >> 8);
	usb_cfg_desc[CFG_OFF_EP4_IN_MAXP]      = (uint8_t)(mp & 0xffU);
	usb_cfg_desc[CFG_OFF_EP4_IN_MAXP + 1]  = (uint8_t)(mp >> 8);
	usb_cfg_desc[CFG_OFF_EP4_OUT_MAXP]     = (uint8_t)(mp & 0xffU);
	usb_cfg_desc[CFG_OFF_EP4_OUT_MAXP + 1] = (uint8_t)(mp >> 8);
}

static void
ep0_handle_setup(void)
{
	struct usb_setup_pkt s;
	uint32_t cnt = rd(u_mac + U3D_RXCOUNT0) & 0xffffU;
	if (cnt < 8U) {
		ep0_stall(true);
		return;
	}
	mtu3_fifo_read(0U, (uint8_t *)&s, 8U);
	st_setups++;

	/* Tell hardware the data phase direction before clearing SETUPPKTRDY (mtu3_gadget_ep0.c:624) */
	uint32_t csr = rd(u_mac + U3D_EP0CSR) & EP0_W1C_BITS;
	if (s.wLength > 0U) {
		if (s.bmRequestType & 0x80U) {
			wr(u_mac + U3D_EP0CSR, csr | EP0_SETUPPKTRDY | EP0_DPHTX);
		} else {
			wr(u_mac + U3D_EP0CSR, (csr | EP0_SETUPPKTRDY) & ~EP0_DPHTX);
		}
	}

	uint8_t rtype = s.bmRequestType & 0x60U;

	/* ---- Standard USB 2.0 Requests ---- */
	if (rtype == 0x00U) {
		switch (s.bRequest) {
		case 0x00U: { /* GET_STATUS */
			uint8_t st[2] = { 0, 0 };
			if ((s.bmRequestType & 0x1fU) == 0U) {
				st[0] = 0x01U; /* self-powered */
			}
			ep0_start_in(st, 2U, s.wLength);
			return;
		}
		case 0x01U: /* CLEAR_FEATURE */
			if ((s.bmRequestType & 0x1fU) == 2U && s.wValue == 0U) {
				uint32_t ep = s.wIndex & 0x0fU;
				bool is_in = (s.wIndex & 0x80U) != 0U;
				if (ep >= 1U && ep <= 4U) {
					if (is_in) {
						u_upd32(u_mac + U3D_TXnCSR0(ep), TX_SENDSTALL, TX_SENTSTALL);
					} else {
						u_upd32(u_mac + U3D_RXnCSR0(ep), RX_SENDSTALL, RX_SENTSTALL);
					}
					mtu3_ep_reset_toggle(is_in, ep);
				}
			}
			ep0_status_zlp();
			return;
		case 0x03U: /* SET_FEATURE */
			ep0_status_zlp();
			return;
		case 0x05U: { /* SET_ADDRESS */
			uint8_t addr = (uint8_t)(s.wValue & 0x7fU);
			u_upd32(u_mac + U3D_DEVICE_CONF, DEV_ADDR_MSK, DEV_ADDR(addr));
			ep0_status_zlp();
			return;
		}
		case 0x06U: { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(s.wValue >> 8);
			uint8_t didx = (uint8_t)(s.wValue & 0xffU);
			if (dtype == 0x01U) {
				ep0_start_in(usb_dev_desc, sizeof(usb_dev_desc), s.wLength);
			} else if (dtype == 0x02U) {
				ep0_patch_cfg_for_speed(false);
				ep0_start_in(usb_cfg_desc, sizeof(usb_cfg_desc), s.wLength);
			} else if (dtype == 0x03U) {
				ep0_send_string(didx, s.wLength);
			} else if (dtype == 0x06U) {
				ep0_start_in(usb_qual_desc, sizeof(usb_qual_desc), s.wLength);
			} else if (dtype == 0x07U) {
				ep0_patch_cfg_for_speed(true);
				ep0_start_in(usb_cfg_desc, sizeof(usb_cfg_desc), s.wLength);
			} else {
				ep0_stall(false);
			}
			return;
		}
		case 0x08U: { /* GET_CONFIGURATION */
			ep0_start_in(&usb_cfg_val, 1U, s.wLength);
			return;
		}
		case 0x09U: { /* SET_CONFIGURATION */
			usb_cfg_val = (uint8_t)(s.wValue & 0xffU);
			ecm_alt = 0U;
			ep0_refresh_speed();
			if (usb_cfg_val == 1U) {
				mtu3_config_all_eps();
				say("usb_mtk: host configured (speed=%s, maxp=%u)\n",
				    usb_speed == 3U ? "HS-480M" : "FS-12M", (unsigned)usb_bulk_maxp);
			} else {
				hakios_net_link_state_unit(usb_ecm_link.unit, false);
			}
			ep0_status_zlp();
			return;
		}
		case 0x0aU: { /* GET_INTERFACE */
			uint8_t alt = (s.wIndex == 3U) ? ecm_alt : 0U;
			ep0_start_in(&alt, 1U, s.wLength);
			return;
		}
		case 0x0bU: { /* SET_INTERFACE */
			if (s.wIndex == 3U) {
				uint8_t new_alt = (uint8_t)(s.wValue & 0xffU);
				ecm_alt = new_alt;
				if (new_alt == 1U) {
					mtu3_ep_config_tx(EP_ECM_DATA, usb_bulk_maxp, TYPE_BULK, ECM_FIFO_ADDR, 0U, ECM_FIFO_SLOTS);
					mtu3_ep_config_rx(EP_ECM_DATA, usb_bulk_maxp, TYPE_BULK, ECM_FIFO_ADDR, ECM_FIFO_SLOTS);
					ecm_rx_len = 0U;
					ecm_cur_tx_busy = false;
					ecm_notify_pending = true;
					ecm_notify_step = 0U;
					ecm_notify_rearm_ticks = 300U;
					hakios_net_link_state_unit(usb_ecm_link.unit, true);
					say("usb_mtk: CDC-ECM en%u LINK UP (alt=1)\n", usb_ecm_link.unit);
				} else {
					hakios_net_link_state_unit(usb_ecm_link.unit, false);
					say("usb_mtk: CDC-ECM en%u link down (alt=0)\n", usb_ecm_link.unit);
				}
			}
			ep0_status_zlp();
			return;
		}
		default:
			ep0_stall(s.wLength == 0U);
			return;
		}
	}

	/* ---- CDC Class Requests (ACM + ECM) ---- */
	if (rtype == 0x20U) {
		switch (s.bRequest) {
		case 0x20U: /* ACM SET_LINE_CODING (7 bytes OUT) */
			if (s.wLength > 0U && s.wLength <= sizeof(ep0_buf)) {
				ep0_len = s.wLength;
				ep0_pos = 0U;
				ep0_rx_tag = 1U;
				ep0_state = EP0_RX;
			} else {
				ep0_status_zlp();
			}
			return;
		case 0x21U: /* ACM GET_LINE_CODING (7 bytes IN) */
			ep0_start_in(acm_line_coding, sizeof(acm_line_coding), s.wLength);
			return;
		case 0x22U: { /* ACM SET_CONTROL_LINE_STATE (DTR/RTS) */
			bool new_dtr = (s.wValue & 0x03U) != 0U;
			if (!new_dtr) {
				mtu3_ep_flush_tx(EP_ACM_DATA);
				acm_reply_head = 0U;
				acm_reply_tail = 0U;
				acm_stream_logs = false;
			} else if (!acm_dtr) {
				mtu3_ep_flush_tx(EP_ACM_DATA);
				acm_banner_sent = false;
				/* Start at live tail in interactive mode (never auto-flood 756 KB on open) */
				acm_log_cursor = hakios_ramoops_total();
				acm_stream_logs = false;
			}
			acm_dtr = new_dtr;
			ep0_status_zlp();
			return;
		}
		case 0x23U: /* ACM SEND_BREAK */
		case 0x40U: /* ECM SET_ETHERNET_MULTICAST_FILTERS */
		case 0x41U: /* ECM SET_ETHERNET_POWER_MGMT_PATTERN_FILTER */
		case 0x43U: /* ECM SET_ETHERNET_PACKET_FILTER */
			if (s.bRequest == 0x43U && ecm_alt == 1U && !ecm_notify_pending && mtu3_tx_ready(EP_ECM_INT)) {
				ecm_notify_pending = true;
				ecm_notify_step = 0U;
				ecm_notify_rearm_ticks = 250U;
			}
			if (s.wLength > 0U && !(s.bmRequestType & 0x80U)) {
				ep0_len = s.wLength < sizeof(ep0_buf) ? s.wLength : sizeof(ep0_buf);
				ep0_pos = 0U;
				ep0_rx_tag = 0U;
				ep0_state = EP0_RX;
			} else {
				ep0_status_zlp();
			}
			return;
		default:
			ep0_stall(s.wLength == 0U);
			return;
		}
	}

	ep0_stall(s.wLength == 0U);
}

static void
mtu3_poll_ep0(void)
{
	uint32_t episr = rd(u_mac + U3D_EPISR);
	uint32_t ep0_ev = episr & (EP0ISR | SETUPENDISR);
	if (ep0_ev != 0U) {
		wr(u_mac + U3D_EPISR, ep0_ev); /* W1C */
	}
	if ((ep0_ev & SETUPENDISR) != 0U) {
		ep0_state = EP0_SETUP;
	}

	uint32_t csr = rd(u_mac + U3D_EP0CSR);
	if ((csr & EP0_SENTSTALL) != 0U) {
		wr(u_mac + U3D_EP0CSR, ((csr & EP0_W1C_BITS) & ~EP0_SENDSTALL) | EP0_SENTSTALL);
		ep0_state = EP0_SETUP;
		csr = rd(u_mac + U3D_EP0CSR);
	}

	switch (ep0_state) {
	case EP0_SETUP:
		if ((csr & EP0_SETUPPKTRDY) != 0U) {
			ep0_handle_setup();
		}
		break;
	case EP0_TX:
		if ((ep0_ev & EP0ISR) != 0U && (csr & EP0_FIFOFULL) == 0U) {
			ep0_tx_next();
		}
		break;
	case EP0_TX_END:
		if ((ep0_ev & EP0ISR) != 0U) {
			wr(u_mac + U3D_EP0CSR, (csr & EP0_W1C_BITS) | EP0_DATAEND);
			ep0_state = EP0_SETUP;
		}
		break;
	case EP0_RX:
		if ((csr & EP0_RXPKTRDY) != 0U) {
			uint32_t cnt = rd(u_mac + U3D_RXCOUNT0) & 0xffffU;
			uint32_t space = ep0_len - ep0_pos;
			uint32_t take = cnt < space ? cnt : space;
			if (take > 0U) {
				mtu3_fifo_read(0U, ep0_buf + ep0_pos, take);
				ep0_pos += take;
			}
			uint32_t w = (csr & EP0_W1C_BITS) | EP0_RXPKTRDY;
			if (cnt < 64U || ep0_pos >= ep0_len) {
				w |= EP0_DATAEND;
				if (ep0_rx_tag == 1U && ep0_pos >= 7U) {
					memcpy(acm_line_coding, ep0_buf, 7U);
				}
				ep0_state = EP0_SETUP;
			}
			wr(u_mac + U3D_EP0CSR, w);
		}
		break;
	}
}

/* ---- CDC-ECM Link Driver Callbacks (board/net.c -> en0) -------------------------------------------- */

static bool
usb_ecm_transmit(mbuf_t packet, size_t length)
{
	if (usb_leaving || usb_cfg_val != 1U || ecm_alt != 1U || length > ECM_BUF_MAX) {
		st_ecm_drops++;
		return false;
	}
	lck_mtx_lock(&ecm_tx_lock);
	uint32_t next = (ecm_tx_prod + 1U) % ECM_TX_SLOTS;
	if (next == ecm_tx_cons) {
		lck_mtx_unlock(&ecm_tx_lock);
		st_ecm_drops++;
		return false;
	}
	if (mbuf_copydata(packet, 0, length, ecm_tx_ring[ecm_tx_prod].data) != 0) {
		lck_mtx_unlock(&ecm_tx_lock);
		st_ecm_drops++;
		return false;
	}
	bool was_empty = (ecm_tx_prod == ecm_tx_cons);
	ecm_tx_ring[ecm_tx_prod].len = (uint16_t)length;
	ecm_tx_prod = next;
	lck_mtx_unlock(&ecm_tx_lock);
	if (was_empty) {
		thread_wakeup((event_t)&usb_tx_event);
	}
	return true;
}

static struct hakios_net_link usb_ecm_link = {
	.name     = "usb-mtk cdc-ecm",
	.unit     = 0,
	.address  = { 0x02, 0x00, 0x66, 0x88, 0x00, 0x01 },
	.wireless = false,
	.up       = false,
	.transmit = usb_ecm_transmit,
	.poll     = NULL,
};

/* ---- Data Pumps (ACM Serial + ECM Ethernet) -------------------------------------------------------- */

static bool
pump_acm_tx(void)
{
	if (usb_cfg_val != 1U || !acm_dtr || !mtu3_tx_ready(EP_ACM_DATA)) {
		return false;
	}
	if (!acm_banner_sent) {
		acm_banner_sent = true;
		acm_reply_printf(
		    "\n=== HakiOS GT7 (RMX6688) Live USB Serial Console ===\n"
		    "Type 'help' for commands (audio / beep / i2c6 / log / net / reboot).\n"
		    "Streaming ramoops from offset %llu / %llu...\n",
		    (unsigned long long)acm_log_cursor,
		    (unsigned long long)hakios_ramoops_total());
	}

	uint8_t pkt[512];
	uint32_t max_send = (usb_bulk_maxp > 64U) ? (usb_bulk_maxp - 1U) : (usb_bulk_maxp - 1U);
	/* Keep max_send < maxp so every chunk is naturally a short packet (no ZLP needed) */
	uint32_t n = 0U;

	/* Priority 1: interactive command replies */
	while (n < max_send && acm_reply_tail != acm_reply_head) {
		pkt[n++] = (uint8_t)acm_reply_buf[acm_reply_tail];
		acm_reply_tail = (acm_reply_tail + 1U) % ACM_REPLY_CAP;
	}

	/* Priority 2: live ramoops kernel/userland log stream (capped to <=256B paced chunks) */
	if (n == 0U && acm_stream_logs) {
		char raw[120];
		size_t got = hakios_ramoops_read_live(&acm_log_cursor, raw, sizeof(raw));
		for (size_t i = 0; i < got && n + 2U <= 256U; i++) {
			if (raw[i] == '\n') {
				pkt[n++] = '\r';
			}
			pkt[n++] = (uint8_t)raw[i];
		}
	}

	if (n == 0U) {
		return false;
	}
	mtu3_tx_send(EP_ACM_DATA, pkt, n);
	st_acm_tx += n;
	return true;
}

static bool
pump_acm_rx(void)
{
	if (usb_cfg_val != 1U) {
		return false;
	}
	uint32_t csr = rd(u_mac + U3D_RXnCSR0(EP_ACM_DATA));
	if ((csr & RX_RXPKTRDY) == 0U) {
		return false;
	}
	uint32_t cnt = (rd(u_mac + U3D_RXnCSR3(EP_ACM_DATA)) >> 16) & 0x7ffU;
	uint8_t buf[512];
	if (cnt > sizeof(buf)) {
		cnt = sizeof(buf);
	}
	if (cnt > 0U) {
		mtu3_fifo_read(EP_ACM_DATA, buf, cnt);
	}
	wr(u_mac + U3D_RXnCSR0(EP_ACM_DATA), (csr & RX_W1C_BITS) | RX_RXPKTRDY);
	st_acm_rx += cnt;
	acm_dtr = true;

	for (uint32_t i = 0; i < cnt; i++) {
		char c = (char)buf[i];
		if (c == '\r' || c == '\n') {
			acm_cmd_buf[acm_cmd_len] = '\0';
			acm_cmd_len = 0U;
			acm_exec_cmd(acm_cmd_buf);
		} else if (c == 0x7f || c == '\b') {
			if (acm_cmd_len > 0U) {
				acm_cmd_len--;
				acm_reply_puts("\b \b");
			}
		} else if (c >= 32 && c < 127 && acm_cmd_len + 1U < sizeof(acm_cmd_buf)) {
			acm_cmd_buf[acm_cmd_len++] = c;
			acm_reply_putc(c);
		}
	}
	return true;
}

static bool
pump_ecm_notify(void)
{
	if (!ecm_notify_pending || usb_cfg_val != 1U || ecm_alt != 1U || !mtu3_tx_ready(EP_ECM_INT)) {
		return false;
	}
	if (ecm_notify_step == 0U) {
		/* Send CONNECTION_SPEED_CHANGE FIRST so macOS AppleUserECM knows media != IFM_NONE */
		static const uint8_t spd[16] = {
			0xa1, 0x2a, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00,
			0x00, 0x38, 0x9c, 0x1c, 0x00, 0x38, 0x9c, 0x1c, /* 480,000,000 bps */
		};
		mtu3_tx_send(EP_ECM_INT, spd, sizeof(spd));
		ecm_notify_step = 1U;
		return true;
	}
	/* CDC NETWORK_CONNECTION: connected (wValue=1, wIndex=2) */
	static const uint8_t conn[8] = { 0xa1, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00 };
	mtu3_tx_send(EP_ECM_INT, conn, sizeof(conn));
	ecm_notify_pending = false;
	return true;
}

static bool
pump_ecm_tx(void)
{
	if (usb_cfg_val != 1U || ecm_alt != 1U || !mtu3_tx_ready(EP_ECM_DATA)) {
		return false;
	}
	if (!ecm_cur_tx_busy) {
		lck_mtx_lock(&ecm_tx_lock);
		if (ecm_tx_cons == ecm_tx_prod) {
			lck_mtx_unlock(&ecm_tx_lock);
			return false;
		}
		ecm_cur_tx_len = ecm_tx_ring[ecm_tx_cons].len;
		memcpy(ecm_cur_tx, ecm_tx_ring[ecm_tx_cons].data, ecm_cur_tx_len);
		ecm_tx_cons = (ecm_tx_cons + 1U) % ECM_TX_SLOTS;
		lck_mtx_unlock(&ecm_tx_lock);

		ecm_cur_tx_pos = 0U;
		ecm_cur_tx_zlp = (ecm_cur_tx_len > 0U) && ((ecm_cur_tx_len % usb_bulk_maxp) == 0U);
		ecm_cur_tx_busy = true;
	}

	uint32_t rem = ecm_cur_tx_len - ecm_cur_tx_pos;
	if (rem > 0U) {
		uint32_t chunk = rem > usb_bulk_maxp ? usb_bulk_maxp : rem;
		mtu3_tx_send(EP_ECM_DATA, ecm_cur_tx + ecm_cur_tx_pos, chunk);
		ecm_cur_tx_pos += chunk;
		if (ecm_cur_tx_pos >= ecm_cur_tx_len && !ecm_cur_tx_zlp) {
			ecm_cur_tx_busy = false;
			st_ecm_tx++;
		}
		return true;
	}
	if (ecm_cur_tx_zlp) {
		mtu3_tx_send(EP_ECM_DATA, NULL, 0U); /* ZLP marks end of Ethernet frame */
		ecm_cur_tx_zlp = false;
		ecm_cur_tx_busy = false;
		st_ecm_tx++;
		return true;
	}
	ecm_cur_tx_busy = false;
	return false;
}

static bool
pump_ecm_rx(void)
{
	if (usb_cfg_val != 1U || ecm_alt != 1U) {
		return false;
	}
	uint32_t csr = rd(u_mac + U3D_RXnCSR0(EP_ECM_DATA));
	if ((csr & RX_RXPKTRDY) == 0U) {
		return false;
	}
	uint32_t cnt = (rd(u_mac + U3D_RXnCSR3(EP_ECM_DATA)) >> 16) & 0x7ffU;
	uint8_t tmp[512];
	if (cnt > sizeof(tmp)) {
		cnt = sizeof(tmp);
	}
	if (cnt > 0U) {
		mtu3_fifo_read(EP_ECM_DATA, tmp, cnt);
	}
	wr(u_mac + U3D_RXnCSR0(EP_ECM_DATA), (csr & RX_W1C_BITS) | RX_RXPKTRDY);

	if (cnt > 0U) {
		if (ecm_rx_len + cnt <= sizeof(ecm_rx_buf)) {
			memcpy(ecm_rx_buf + ecm_rx_len, tmp, cnt);
			ecm_rx_len += cnt;
		} else {
			ecm_rx_len = 0U; /* oversized frame: drop */
			return true;
		}
	}
	if (cnt < usb_bulk_maxp) {
		/* Short packet or ZLP terminates an Ethernet frame: enqueue to decoupled RX thread */
		if (ecm_rx_len >= 14U && ecm_rx_len <= HAKIOS_NET_FRAME_MAX) {
			bool wake_rx = false;
			lck_mtx_lock(&ecm_rx_lock);
			uint32_t next = (ecm_rx_prod + 1U) % ECM_RX_SLOTS;
			if (next != ecm_rx_cons) {
				wake_rx = (ecm_rx_prod == ecm_rx_cons);
				ecm_rx_ring[ecm_rx_prod].len = (uint16_t)ecm_rx_len;
				memcpy(ecm_rx_ring[ecm_rx_prod].data, ecm_rx_buf, ecm_rx_len);
				ecm_rx_prod = next;
				st_ecm_rx++;
			} else {
				st_ecm_rx_drops++;
			}
			lck_mtx_unlock(&ecm_rx_lock);
			if (wake_rx) {
				thread_wakeup((event_t)&ecm_rx_event);
			}
		}
		ecm_rx_len = 0U;
	}
	return true;
}

static void
usb_ecm_rx_worker(void *arg __unused, wait_result_t wr_res __unused)
{
	uint8_t frame[ECM_BUF_MAX];

	while (!usb_leaving) {
		uint16_t flen = 0U;
		lck_mtx_lock(&ecm_rx_lock);
		if (ecm_rx_cons != ecm_rx_prod) {
			flen = ecm_rx_ring[ecm_rx_cons].len;
			memcpy(frame, ecm_rx_ring[ecm_rx_cons].data, flen);
			ecm_rx_cons = (ecm_rx_cons + 1U) % ECM_RX_SLOTS;
			lck_mtx_unlock(&ecm_rx_lock);
			st_ecm_rx_deliver++;
			hakios_net_input_unit(usb_ecm_link.unit, frame, flen);
		} else {
			uint64_t dl = 0;
			clock_interval_to_deadline(50U, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&ecm_rx_lock, LCK_SLEEP_DEFAULT,
			    (event_t)&ecm_rx_event, THREAD_UNINT, dl);
			lck_mtx_unlock(&ecm_rx_lock);
		}
	}
	thread_terminate(current_thread());
}

/* ---- USB Bus Event & Worker Thread ----------------------------------------------------------------- */

static void
mtu3_poll_bus_events(void)
{
	/* Link speed change */
	uint32_t link_ev = rd(u_mac + U3D_DEV_LINK_INTR);
	if (link_ev != 0U) {
		wr(u_mac + U3D_DEV_LINK_INTR, link_ev);
		if ((link_ev & 1U) != 0U) {
			uint8_t sp = (uint8_t)(rd(u_mac + U3D_DEVICE_CONF) & 0x7U);
			usb_speed = sp;
			usb_bulk_maxp = (sp == 3U) ? 512U : 64U;
			wr(u_mac + U3D_EP0CSR, 64U);
		}
	}

	/* USB 2.0 Reset / Resume / Suspend */
	uint32_t com_ev = rd(u_mac + U3D_COMMON_USB_INTR);
	if (com_ev != 0U) {
		wr(u_mac + U3D_COMMON_USB_INTR, com_ev);
		if ((com_ev & INTR_RESET) != 0U) {
			st_resets++;
			ep0_state = EP0_SETUP;
			usb_cfg_val = 0U;
			if (ecm_alt != 0U) {
				ecm_alt = 0U;
				hakios_net_link_state_unit(usb_ecm_link.unit, false);
			}
			acm_dtr = false;
			ecm_cur_tx_busy = false;
			ecm_rx_len = 0U;
			u_upd32(u_mac + U3D_DEVICE_CONF, DEV_ADDR_MSK, 0U);
			wr(u_mac + U3D_EP0CSR, 64U);
			wr(u_mac + U3D_EPIESR, EP0ISR | SETUPENDISR);
		}
	}
}

static void
usb_mtk_worker(void *arg __unused, wait_result_t wr_res __unused)
{
	uint32_t idle_ticks = 0U;

	/* Assert D+ soft-connect now that the EP0 polling loop is live */
	u_upd32(u_mac + U3D_POWER_MANAGEMENT, 0U, PM_SOFT_CONN | PM_SUSPENDM_EN);
	say("usb_mtk: SOFT_CONN asserted (PM=%#x DEV_CONF=%#x)\n",
	    rd(u_mac + U3D_POWER_MANAGEMENT), rd(u_mac + U3D_DEVICE_CONF));

	while (!usb_leaving) {
		bool active = false;

		mtu3_poll_bus_events();
		mtu3_poll_ep0();

		if (ecm_notify_rearm_ticks > 0U && ecm_alt == 1U) {
			ecm_notify_rearm_ticks--;
			if (ecm_notify_rearm_ticks == 0U && !ecm_notify_pending) {
				ecm_notify_pending = true;
				ecm_notify_step = 0U;
			}
		}
		if (pump_ecm_notify()) {
			active = true;
		}
		/* Burst-drain multi-slot ECM RX/TX FIFOs so HS Bulk runs near wire speed instead of 1 pkt / 400us */
		uint32_t ecm_burst = 0U;
		for (; ecm_burst < 128U; ecm_burst++) {
			bool step = false;
			if (pump_ecm_rx()) {
				step = true;
			}
			if (pump_ecm_tx()) {
				step = true;
			}
			if (!step) {
				break;
			}
			active = true;
		}
		if (pump_acm_rx()) {
			active = true;
		}
		if (pump_acm_tx()) {
			active = true;
		}
		if (active) {
			mtu3_poll_ep0();
		}

		if (ecm_burst == 128U) {
			/* Still saturated: keep pumping without sleeping */
			idle_ticks = 0U;
		} else if (active) {
			/* Brief wait for the next USB 2.0 HS microframe (~12-125us) */
			idle_ticks = 0U;
			u_delay_us(15U);
		} else if (usb_cfg_val == 0U || ep0_state != EP0_SETUP) {
			/* Fast enumeration response without busy-spinning a CPU core */
			sleep_us(250U);
		} else if (idle_ticks < 8U) {
			/* Stay hot for ~120us across one USB 2.0 microframe boundary */
			idle_ticks++;
			u_delay_us(15U);
		} else if (idle_ticks < 48U) {
			/* Warm backoff (~2ms total) before relaxing */
			idle_ticks++;
			sleep_us(50U);
		} else if (idle_ticks < 160U) {
			idle_ticks++;
			sleep_us(400U);
		} else {
			/* Idle sleep: wake instantly on local TX enqueue via usb_tx_event */
			if (usb_leaving) {
				spin_us(2000U);
			} else {
				(void)assert_wait_timeout((event_t)&usb_tx_event, THREAD_UNINT, 2U, NSEC_PER_MSEC);
				(void)thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
	thread_terminate(current_thread());
}

/* ---- Quiesce & Init -------------------------------------------------------------------------------- */

void
hakios_usb_mtk_quiesce(void)
{
	usb_leaving = true;
	thread_wakeup((event_t)&ecm_rx_event);
	thread_wakeup((event_t)&usb_tx_event);
	if (u_mac != 0) {
		u_upd32(u_mac + U3D_POWER_MANAGEMENT, PM_SOFT_CONN | PM_SUSPENDM_EN, 0U);
		wr(u_mac + U3D_LV1IECR, 0xffffffffU);
		wr(u_mac + U3D_EPIECR, 0xffffffffU);
	}
}

void
hakios_usb_mtk_init(void)
{
	uint32_t enabled = 1U;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("usb_mtk", &enabled, sizeof(enabled)) && enabled == 0U) {
		say("usb_mtk: off (usb_mtk=0)\n");
		return;
	}

	u_mac = ml_io_map((vm_offset_t)MTU3_MAC_PHYS, MTU3_MAC_SIZE);
	u_ippc = ml_io_map((vm_offset_t)MTU3_IPPC_PHYS, MTU3_IPPC_SIZE);
	u_u2phy = ml_io_map((vm_offset_t)MTU3_U2PHY_PHYS, MTU3_U2PHY_SIZE);
	u_pio = ml_io_map((vm_offset_t)MTK_PIO_PHYS, MTK_PIO_SIZE);
	if (u_mac == 0 || u_ippc == 0 || u_u2phy == 0 || u_pio == 0) {
		say("usb_mtk: MMIO map failed\n");
		return;
	}

	lck_mtx_init(&ecm_tx_lock, &usb_lck_grp, LCK_ATTR_NULL);
	lck_mtx_init(&ecm_rx_lock, &usb_lck_grp, LCK_ATTR_NULL);

	if (!mtu3_hw_start()) {
		return;
	}

	uint32_t mtk_wifi_en = 0U;
	if (PE_parse_boot_argn("wifi_mt6653", &mtk_wifi_en, sizeof(mtk_wifi_en)) && mtk_wifi_en != 0U) {
		usb_ecm_link.unit = 1U;
	}
	if (!hakios_net_attach(&usb_ecm_link)) {
		say("usb_mtk: WARNING: hakios_net_attach(en%u) failed (already attached?)\n", usb_ecm_link.unit);
	}

	thread_t rx_th = THREAD_NULL;
	if (kernel_thread_start(usb_ecm_rx_worker, NULL, &rx_th) == KERN_SUCCESS) {
		thread_deallocate(rx_th);
	}

	int fb_maj = cdevsw_add(-1, &fb_cap_cdevsw);
	if (fb_maj >= 0 && devfs_make_node(makedev(fb_maj, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0444, "hakios-fb") != NULL) {
		say("usb_mtk: /dev/hakios-fb ready (%ux%u RGB24 screenshot)\n", GT7_FB_OUT_W, GT7_FB_OUT_H);
	}

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(usb_mtk_worker, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		say("usb_mtk: composite gadget thread started (CDC-ACM + CDC-ECM en%u)\n", usb_ecm_link.unit);
	} else {
		say("usb_mtk: failed to start worker thread\n");
	}
}
