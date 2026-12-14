/*
 * p105_uploader.c -- Standalone RP2040 USB Host boot-chain uploader for iPad mini 1 (P105AP).
 *
 * Reads the verified P105BOOT store at flash +1 MiB (store.h / pico-store.py):
 *   ibss   -> iBSS.patched
 *   ibec   -> iBEC.patched.autogo.dfu
 *   bundle / loader       -> primary loader (bare-metal m1n1-stage1)
 *   fb_bundle / fb_loader -> optional fallback loader (slim-kexec; fallback UF2 only)
 *
 * Executes the exact appleusb.py / flash.sh sequence over RP2040 Full-Speed USB Host:
 *   1. DFU (0x1227) with PWND in serial   -> boot_pwned(ibss) -> waits for iBSS re-enum
 *   2. DFU (0x1227) without SRTG (iBSS)   -> send_dfu(ibec) + UFD/CRC + USB bus reset
 *   3. Recovery (0x1280..0x1283) within 60 s of step 2 (= our iBEC)
 *                                         -> send_recovery(bundle), pause 1 s, send_recovery(loader);
 *                                            loader identical to bundle (m1n1-stage1) is NOT sent
 *                                            again: iBEC autogo already jumped to it and stays on
 *                                            USB, unresponsive, until Linux takes the controller
 *
 * Boot flow (this is Slot 1; Slot 0 = 8942_chained pwns stock DFU, then jumps here):
 *   - After step 3 the boot is PENDING. A non-Apple USB device (the Linux gadget,
 *     e.g. 0525:a4aa) = Linux is up: OK. No gadget within 90 s, or the iPad comes
 *     back as stock NAND iBoot Recovery: FAILED.
 *   - A Recovery device WITHOUT a recent iBEC upload is stock NAND iBoot (any SoC
 *     reset lands there on this unit): never upload into it.
 *   - Stock DFU (SRTG, no PWND) can only be handled by Slot 0, so Slot 1 always
 *     watchdog-reboots into Slot 0 (which re-pwns). If the primary boot of this
 *     run is PENDING or FAILED and the store has fb_bundle/fb_loader, it first
 *     plants FALLBACK_MAGIC: the next Slot 1 run sends the fallback loader.
 *     A fallback run never plants it, so: primary fails -> owner does the DFU
 *     combo -> fallback; fallback fails -> next DFU combo -> primary. Every hop
 *     needs a DFU combo; there is no automatic loop.
 *   - Loop guard: after 5 Slot 1 -> Slot 0 hops in a row that never reach a
 *     Recovery upload (e.g. checkm8 keeps failing), stop rebooting and show the
 *     Pico error pattern. Replug the Pico to clear it.
 *
 * Diagnostics: UART0 (GP0 TX / GP1 RX @ 115200 8N1) + onboard LED (GP25):
 *   toggles every 500 ms     = waiting for the iPad
 *   fast flicker             = actively uploading
 *   solid ON                 = loader uploaded (Linux booting or up)
 *   4 quick flashes + pause  = boot FAILED: do the DFU button combo (Power+Home
 *                              ~8 s, release Power, keep Home ~10 s); with the
 *                              fallback UF2 the backup loader is sent next
 *   3 flashes + pause        = Pico-side error: store invalid, USB transfer error,
 *                              or loop guard tripped (replug the Pico)
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/address_mapped.h"
#include "hardware/irq.h"
#include "hardware/structs/usb.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "tusb.h"
#include "host/usbh.h"

#include "sha256.h"
#include "store.h"
#include "p105_blackbox.h"

#define LED_PIN           25

/*
 * C1: store size limit compiled into this image. boards/pico.h says 2 MiB of
 * flash, which once capped the store at 1 MiB and made the 5.1 MiB fallback
 * store unbootable; CMakeLists.txt now builds with PICO_FLASH_SIZE_BYTES=16 MiB.
 * build-pico-uf2.py finds this marker in p105_uploader_slot1.bin and refuses
 * any UF2 whose store is larger than store_max_total. load_and_verify_store()
 * reads the same value, so the builder and the firmware cannot disagree.
 */
_Static_assert(STORE_MAX_TOTAL >= 12u * 1024u * 1024u,
	       "store cap below 12 MiB: build with PICO_FLASH_SIZE_BYTES=16777216");
struct p105_limit_marker {
	char magic[8] __attribute__((nonstring));	/* "P105LIM1", no NUL */
	uint32_t store_max_total;	/* little-endian */
};
__attribute__((used, aligned(4)))
static const struct p105_limit_marker p105_limit = { "P105LIM1", STORE_MAX_TOTAL };

static uint32_t store_cap(void)
{
	/* volatile: keeps the marker in the image (--gc-sections) and uses its value */
	return *(const volatile uint32_t *)&p105_limit.store_max_total;
}

#define APPLE_VID         0x05ACu
#define PID_DFU           0x1227u
#define PID_RECOVERY_MIN  0x1280u
#define PID_RECOVERY_MAX  0x1283u

#define DFU_PACKET        0x800u
#define BULK_CHUNK        4096u
#define FS_BULK_MPS       64u

/* DFU class requests (bmRequestType 0x21 OUT / 0xA1 IN) */
#define DFU_DNLOAD        1u
#define DFU_UPLOAD        2u
#define DFU_GETSTATUS     3u
#define DFU_CLRSTATUS     4u
#define DFU_GETSTATE      5u
#define DFU_ABORT         6u

#define DFU_ST_IDLE       2u
#define DFU_ST_DNLOAD_IDLE 5u
#define DFU_ST_ERROR      10u

static const uint8_t DFU_SUFFIX[12] = {
	0xff, 0xff, 0xff, 0xff, 0xac, 0x05, 0x00, 0x01,
	0x55, 0x46, 0x44, 0x10
};

/* Staging buffers in SRAM for USB transfers (copied from XIP flash). */
static uint8_t usb_buf[BULK_CHUNK] __attribute__((aligned(4)));
static uint8_t ctrl_buf[DFU_PACKET + 16] __attribute__((aligned(4)));
static uint16_t serial_utf16[128] __attribute__((aligned(4)));
static char serial_ascii[128];

/* Parsed store item pointers into XIP flash. */
struct boot_images {
	const uint8_t *ibss;      uint32_t ibss_len;
	const uint8_t *ibec;      uint32_t ibec_len;
	const uint8_t *bundle;    uint32_t bundle_len;
	const uint8_t *loader;    uint32_t loader_len;
	const uint8_t *fb_bundle; uint32_t fb_bundle_len;
	const uint8_t *fb_loader; uint32_t fb_loader_len;
};
static struct boot_images g_img;

/* Attached device state updated by TinyUSB callbacks. */
static volatile bool g_mounted = false;
static volatile uint8_t g_daddr = 0;
static volatile uint16_t g_vid = 0;
static volatile uint16_t g_pid = 0;

/* Async transfer completion state. */
static volatile bool g_xfer_done = false;
static volatile xfer_result_t g_xfer_result = XFER_RESULT_FAILED;
static volatile uint32_t g_xfer_actual = 0;

static void xfer_cb(tuh_xfer_t *xfer)
{
	g_xfer_result = xfer->result;
	g_xfer_actual = xfer->actual_len;
	g_xfer_done = true;
}

void tuh_mount_cb(uint8_t daddr)
{
	uint16_t vid = 0, pid = 0;
	tuh_vid_pid_get(daddr, &vid, &pid);
	printf("[usb] mount daddr=%u vid=%04x pid=%04x\n", daddr, vid, pid);
	g_daddr = daddr;
	g_vid = vid;
	g_pid = pid;
	g_mounted = true;
}

void tuh_umount_cb(uint8_t daddr)
{
	printf("[usb] umount daddr=%u\n", daddr);
	if (daddr == g_daddr) {
		g_mounted = false;
		g_daddr = 0;
		g_vid = 0;
		g_pid = 0;
	}
}

static void pump_ms(uint32_t ms)
{
	absolute_time_t end = make_timeout_time_ms(ms);
	while (!time_reached(end)) {
		tuh_task();
		bb_poll();
		tight_loop_contents();
	}
}

static void led_blink_pattern(int flashes, int on_ms, int off_ms, int pause_ms)
{
	for (int i = 0; i < flashes; i++) {
		gpio_put(LED_PIN, 1);
		pump_ms(on_ms);
		gpio_put(LED_PIN, 0);
		pump_ms(off_ms);
	}
	pump_ms(pause_ms);
}

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & -(c & 1));
	}
	return c;
}

static uint32_t crc32_zlib(const uint8_t *p, size_t n)
{
	return ~crc32_update(0xffffffffu, p, n);
}

static bool load_and_verify_store(void)
{
	const struct store_header *h = (const void *)STORE_XIP_BASE;
	struct store_header copy;

	printf("[store] checking P105BOOT at 0x%08x (limit %.8s %lu bytes)\n",
	       (unsigned)STORE_XIP_BASE, p105_limit.magic, (unsigned long)store_cap());
	if (memcmp(h->magic, STORE_MAGIC, 8) != 0) {
		printf("[store] FAIL: bad magic\n");
		return false;
	}
	memcpy(&copy, h, sizeof(copy));
	copy.hdr_crc32 = 0;
	if (crc32_zlib((const uint8_t *)&copy, sizeof(copy)) != h->hdr_crc32 ||
	    h->version != STORE_VERSION || h->count > STORE_MAX_ITEMS ||
	    h->total < 4096u || h->total > store_cap()) {
		printf("[store] FAIL: bad header\n");
		return false;
	}

	memset(&g_img, 0, sizeof(g_img));
	for (uint32_t i = 0; i < h->count; i++) {
		const struct store_item *it = &h->item[i];
		if (it->offset < 4096u || it->size > h->total || it->offset > h->total - it->size) {
			printf("[store] FAIL: item %lu bounds\n", (unsigned long)i);
			return false;
		}
		const uint8_t *ptr = (const uint8_t *)(STORE_XIP_BASE + it->offset);

		/* Verify SHA-256 of each item before trusting it. */
		sha256_ctx ctx;
		uint8_t md[32];
		sha256_init(&ctx);
		for (uint32_t off = 0; off < it->size; off += 65536u) {
			uint32_t n = (it->size - off < 65536u) ? (it->size - off) : 65536u;
			sha256_update(&ctx, ptr + off, n);
			gpio_xor_mask(1u << LED_PIN);
		}
		sha256_final(&ctx, md);
		if (memcmp(md, it->sha256, 32) != 0) {
			printf("[store] FAIL: sha256 mismatch on %.24s\n", it->name);
			return false;
		}
		printf("[store] OK %-8.24s %lu bytes\n", it->name, (unsigned long)it->size);

		if (strncmp(it->name, "ibss", 24) == 0) {
			g_img.ibss = ptr; g_img.ibss_len = it->size;
		} else if (strncmp(it->name, "ibec", 24) == 0) {
			g_img.ibec = ptr; g_img.ibec_len = it->size;
		} else if (strncmp(it->name, "bundle", 24) == 0) {
			g_img.bundle = ptr; g_img.bundle_len = it->size;
		} else if (strncmp(it->name, "loader", 24) == 0) {
			g_img.loader = ptr; g_img.loader_len = it->size;
		} else if (strncmp(it->name, "fb_bundle", 24) == 0) {
			g_img.fb_bundle = ptr; g_img.fb_bundle_len = it->size;
		} else if (strncmp(it->name, "fb_loader", 24) == 0) {
			g_img.fb_loader = ptr; g_img.fb_loader_len = it->size;
		}
	}

	if (!g_img.ibss || !g_img.ibec || !g_img.bundle || !g_img.loader) {
		printf("[store] FAIL: missing required item\n");
		return false;
	}
	gpio_put(LED_PIN, 0);
	printf("[store] ready (%.40s)\n", h->label);
	return true;
}

static bool usb_ctrl(uint8_t daddr, uint8_t bmReqType, uint8_t bReq,
                     uint16_t wValue, uint16_t wIndex,
                     void *buf, uint16_t len, uint32_t timeout_ms,
                     uint32_t *out_actual)
{
	tusb_control_request_t setup = {
		.bmRequestType = bmReqType,
		.bRequest      = bReq,
		.wValue        = wValue,
		.wIndex        = wIndex,
		.wLength       = len
	};
	tuh_xfer_t xfer = {
		.daddr       = daddr,
		.ep_addr     = 0,
		.setup       = &setup,
		.buffer      = (uint8_t *)buf,
		.complete_cb = xfer_cb,
		.user_data   = 0
	};

	g_xfer_done = false;
	g_xfer_result = XFER_RESULT_FAILED;
	g_xfer_actual = 0;

	if (!tuh_control_xfer(&xfer))
		return false;

	absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
	while (!g_xfer_done) {
		tuh_task();
		if (!g_mounted || time_reached(deadline))
			return false;
		tight_loop_contents();
	}
	if (out_actual)
		*out_actual = g_xfer_actual;
	return g_xfer_result == XFER_RESULT_SUCCESS;
}

static bool read_serial_ascii(uint8_t daddr, char *out, size_t out_sz)
{
	/* Read device descriptor to get iSerialNumber index, then string descriptor. */
	tusb_desc_device_t dev_desc __attribute__((aligned(4)));
	uint32_t got = 0;
	out[0] = '\0';
	if (!usb_ctrl(daddr, 0x80, 6, (uint16_t)(1u << 8), 0, &dev_desc, sizeof(dev_desc), 2000, &got) || got < 18)
		return false;
	if (dev_desc.iSerialNumber == 0)
		return false;

	memset(serial_utf16, 0, sizeof(serial_utf16));
	if (!usb_ctrl(daddr, 0x80, 6, (uint16_t)((3u << 8) | dev_desc.iSerialNumber), 0x0409,
	              serial_utf16, sizeof(serial_utf16), 2000, &got) || got < 2)
		return false;

	uint8_t bLength = serial_utf16[0] & 0xffu;
	if (bLength > got)
		bLength = (uint8_t)got;
	size_t nchars = (bLength > 2) ? (size_t)((bLength - 2) / 2) : 0;
	if (nchars >= out_sz)
		nchars = out_sz - 1;
	for (size_t i = 0; i < nchars; i++) {
		uint16_t ch = serial_utf16[i + 1];
		out[i] = (ch < 128) ? (char)ch : '?';
	}
	out[nchars] = '\0';
	return true;
}

static int dfu_get_status(uint8_t daddr, uint32_t timeout_ms)
{
	uint8_t st[6] __attribute__((aligned(4)));
	uint32_t got = 0;
	if (!usb_ctrl(daddr, 0xA1, DFU_GETSTATUS, 0, 0, st, sizeof(st), timeout_ms, &got) || got != 6)
		return -1;
	return st[4];
}

static void rp2040_usb_bus_reset_and_reinit(void)
{
	printf("[usb] issuing RP2040 bus reset (SE0) and re-init\n");
	hw_set_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_RESET_BUS_BITS);
	sleep_ms(30);
	tuh_deinit(0);
	g_mounted = false;
	g_daddr = 0;
	g_vid = 0;
	g_pid = 0;
	sleep_ms(120);
	tuh_init(0);
}

/* Stage 1: send iBSS to a pwned DFU device (appleusb.py boot_pwned). */
static bool stage_boot_pwned_ibss(uint8_t daddr)
{
	printf("[stage1] boot_pwned iBSS (%lu bytes)\n", (unsigned long)g_img.ibss_len);

	memset(ctrl_buf, 0, 16);
	(void)usb_ctrl(daddr, 0x21, DFU_DNLOAD, 0, 0, ctrl_buf, 16, 2000, NULL);
	(void)usb_ctrl(daddr, 0x21, DFU_DNLOAD, 0, 0, NULL, 0, 1000, NULL);
	for (int i = 0; i < 2; i++)
		(void)dfu_get_status(daddr, 1000);

	for (uint32_t off = 0; off < g_img.ibss_len; off += DFU_PACKET) {
		uint16_t n = (uint16_t)((g_img.ibss_len - off < DFU_PACKET) ? (g_img.ibss_len - off) : DFU_PACKET);
		memcpy(ctrl_buf, g_img.ibss + off, n);
		uint32_t got = 0;
		if (!usb_ctrl(daddr, 0x21, DFU_DNLOAD, 0, 0, ctrl_buf, n, 5000, &got) || got != n) {
			printf("[stage1] FAIL at off=%lu\n", (unsigned long)off);
			return false;
		}
		gpio_xor_mask(1u << LED_PIN);
	}

	/* Trigger execution: UPLOAD wValue=0xFFFF never returns as device jumps to iBSS. */
	printf("[stage1] sending boot trigger (UPLOAD 0xFFFF)\n");
	(void)usb_ctrl(daddr, 0xA1, DFU_UPLOAD, 0xFFFF, 0, NULL, 0, 1500, NULL);

	/* Re-init host controller so re-enumeration of iBSS is always clean. */
	tuh_deinit(0);
	g_mounted = false;
	g_daddr = 0;
	sleep_ms(400);
	tuh_init(0);
	return true;
}

/* Stage 2: send iBEC to iBSS in DFU mode (appleusb.py _send_dfu). */
static bool stage_send_dfu_ibec(uint8_t daddr)
{
	printf("[stage2] send_dfu iBEC (%lu bytes)\n", (unsigned long)g_img.ibec_len);

	uint8_t state = 0xff;
	uint32_t got = 0;
	if (usb_ctrl(daddr, 0xA1, DFU_GETSTATE, 0, 0, &state, 1, 2000, &got) && got == 1) {
		if (state == DFU_ST_ERROR) {
			(void)usb_ctrl(daddr, 0x21, DFU_CLRSTATUS, 0, 0, NULL, 0, 2000, NULL);
			printf("[stage2] cleared DFU error state\n");
		} else if (state != DFU_ST_IDLE) {
			(void)usb_ctrl(daddr, 0x21, DFU_ABORT, 0, 0, NULL, 0, 2000, NULL);
			printf("[stage2] aborted unexpected DFU state %u\n", state);
		}
	}

	/* Compute libirecovery running CRC-32 register (un-inverted) over image + 12-byte suffix. */
	uint32_t crc_reg = crc32_update(0xffffffffu, g_img.ibec, g_img.ibec_len);
	crc_reg = crc32_update(crc_reg, DFU_SUFFIX, sizeof(DFU_SUFFIX));

	uint32_t packets = (g_img.ibec_len + DFU_PACKET - 1u) / DFU_PACKET;
	if (packets == 0)
		packets = 1;

	for (uint32_t i = 0; i < packets; i++) {
		uint32_t off = i * DFU_PACKET;
		uint16_t n = (uint16_t)((g_img.ibec_len - off < DFU_PACKET) ? (g_img.ibec_len - off) : DFU_PACKET);
		memcpy(ctrl_buf, g_img.ibec + off, n);

		if (i + 1 == packets) {
			if (n + 16u > DFU_PACKET) {
				if (!usb_ctrl(daddr, 0x21, DFU_DNLOAD, (uint16_t)i, 0, ctrl_buf, n, 5000, &got) || got != n) {
					printf("[stage2] FAIL split last block %lu\n", (unsigned long)i);
					return false;
				}
				n = 0;
			}
			memcpy(ctrl_buf + n, DFU_SUFFIX, sizeof(DFU_SUFFIX));
			n += sizeof(DFU_SUFFIX);
			ctrl_buf[n + 0] = (uint8_t)(crc_reg & 0xffu);
			ctrl_buf[n + 1] = (uint8_t)((crc_reg >> 8) & 0xffu);
			ctrl_buf[n + 2] = (uint8_t)((crc_reg >> 16) & 0xffu);
			ctrl_buf[n + 3] = (uint8_t)((crc_reg >> 24) & 0xffu);
			n += 4;
		}

		if (!usb_ctrl(daddr, 0x21, DFU_DNLOAD, (uint16_t)i, 0, ctrl_buf, n, 5000, &got) || got != n) {
			printf("[stage2] FAIL block %lu\n", (unsigned long)i);
			return false;
		}

		int st = dfu_get_status(daddr, 5000);
		int tries = 0;
		while (st != (int)DFU_ST_DNLOAD_IDLE && tries < 20) {
			pump_ms(100);
			st = dfu_get_status(daddr, 5000);
			tries++;
		}
		if (st != (int)DFU_ST_DNLOAD_IDLE) {
			printf("[stage2] FAIL DFU status %d at block %lu\n", st, (unsigned long)i);
			return false;
		}
		if ((i & 3u) == 0)
			gpio_xor_mask(1u << LED_PIN);
	}

	/* Finish: ZLP DNLOAD, two GETSTATUS calls, then real USB bus reset. */
	(void)usb_ctrl(daddr, 0x21, DFU_DNLOAD, (uint16_t)packets, 0, NULL, 0, 5000, NULL);
	(void)dfu_get_status(daddr, 5000);
	(void)dfu_get_status(daddr, 5000);
	rp2040_usb_bus_reset_and_reinit();
	return true;
}

/*
 * Direct polled RP2040 EPX bulk OUT transfer (~800-1000 KB/s at Full Speed,
 * vs ~64 KB/s through TinyUSB's 1 ms interrupt-endpoint host pool).
 * Temporarily masks USBCTRL_IRQ so EPX is owned exclusively during the stream.
 */
static bool epx_send_pkt(const uint8_t *data, uint16_t n, uint8_t *pid)
{
	if (n > 0)
		memcpy((void *)&usbh_dpram->epx_data[0], data, n);

	uint32_t bctrl = (uint32_t)n
	               | USB_BUF_CTRL_FULL
	               | USB_BUF_CTRL_LAST
	               | ((*pid) ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID);
	usbh_dpram->epx_buf_ctrl = bctrl;
	busy_wait_at_least_cycles(12);
	usbh_dpram->epx_buf_ctrl = bctrl | USB_BUF_CTRL_AVAIL;

	uint32_t sie = USB_SIE_CTRL_SOF_EN_BITS
	             | USB_SIE_CTRL_KEEP_ALIVE_EN_BITS
	             | USB_SIE_CTRL_PULLDOWN_EN_BITS
	             | USB_SIE_CTRL_EP0_INT_1BUF_BITS
	             | USB_SIE_CTRL_SEND_DATA_BITS;
	usb_hw->sie_ctrl = sie;
	busy_wait_at_least_cycles(12);
	usb_hw->sie_ctrl = sie | USB_SIE_CTRL_START_TRANS_BITS;

	absolute_time_t deadline = make_timeout_time_ms(5000);
	for (;;) {
		uint32_t st = usb_hw->sie_status;
		if (st & USB_SIE_STATUS_TRANS_COMPLETE_BITS) {
			hw_clear_bits(&usb_hw->sie_status,
			              USB_SIE_STATUS_TRANS_COMPLETE_BITS |
			              USB_SIE_STATUS_NAK_REC_BITS);
			usb_hw->buf_status = 1u;
			*pid ^= 1u;
			return true;
		}
		if (st & USB_SIE_STATUS_RX_TIMEOUT_BITS) {
			hw_clear_bits(&usb_hw->sie_status, USB_SIE_STATUS_RX_TIMEOUT_BITS);
		}
		if (st & USB_SIE_STATUS_STALL_REC_BITS) {
			hw_clear_bits(&usb_hw->sie_status, USB_SIE_STATUS_STALL_REC_BITS);
			return false;
		}
		if (!(st & USB_SIE_STATUS_SPEED_BITS)) {
			g_mounted = false;
			return false;
		}
		if (time_reached(deadline)) {
			return false;
		}
	}
}

static bool recovery_send_blob(uint8_t daddr, const char *name, const uint8_t *src, uint32_t len, uint8_t *ep4_pid)
{
	printf("[stage3] recovery EPX upload %s (%lu bytes)\n", name, (unsigned long)len);
	absolute_time_t t0 = get_absolute_time();

	if (!usb_ctrl(daddr, 0x41, 0, 0, 0, NULL, 0, 5000, NULL)) {
		printf("[stage3] FAIL vendor 0x41 prep\n");
		return false;
	}

	irq_set_enabled(USBCTRL_IRQ, false);

	uint32_t saved_epx_ctrl = usbh_dpram->epx_ctrl;
	uint32_t saved_dev_addr = usb_hw->dev_addr_ctrl;
	uint32_t dpram_off = (uint32_t)((uintptr_t)&usbh_dpram->epx_data[0] - USBCTRL_DPRAM_BASE);

	usbh_dpram->epx_buf_ctrl = 0;
	usbh_dpram->epx_ctrl = EP_CTRL_ENABLE_BITS
	                     | EP_CTRL_INTERRUPT_PER_BUFFER
	                     | (TUSB_XFER_BULK << EP_CTRL_BUFFER_TYPE_LSB)
	                     | dpram_off;
	usb_hw->dev_addr_ctrl = (uint32_t)daddr | (4u << USB_ADDR_ENDP_ENDPOINT_LSB);
	hw_clear_bits(&usb_hw->sie_status,
	              USB_SIE_STATUS_TRANS_COMPLETE_BITS |
	              USB_SIE_STATUS_STALL_REC_BITS |
	              USB_SIE_STATUS_RX_TIMEOUT_BITS |
	              USB_SIE_STATUS_DATA_SEQ_ERROR_BITS |
	              USB_SIE_STATUS_NAK_REC_BITS);
	usb_hw->buf_status = 0xFFFFFFFFu;

	bool ok = true;
	uint32_t pkt_cnt = 0;
	for (uint32_t off = 0; off < len; off += FS_BULK_MPS) {
		uint16_t n = (uint16_t)((len - off < FS_BULK_MPS) ? (len - off) : FS_BULK_MPS);
		memcpy(usb_buf, src + off, n);
		if (!epx_send_pkt(usb_buf, n, ep4_pid)) {
			printf("[stage3] FAIL EPX bulk EP04 at off=%lu\n", (unsigned long)off);
			ok = false;
			break;
		}
		if ((++pkt_cnt & 511u) == 0)
			gpio_xor_mask(1u << LED_PIN);
	}

	/* End transfer with a ZLP if total length is a multiple of Full-Speed bulk MPS (64). */
	if (ok && (len % FS_BULK_MPS) == 0) {
		if (!epx_send_pkt(usb_buf, 0, ep4_pid)) {
			/* On iBEC autogo, the final ZLP can immediately trigger jump + disconnect. */
			printf("[stage3] NOTE ZLP ended with disconnect/timeout\n");
		}
	}

	/* Restore EPX state for TinyUSB EP0 control transfers. */
	usbh_dpram->epx_buf_ctrl = 0;
	usbh_dpram->epx_ctrl = saved_epx_ctrl;
	usb_hw->dev_addr_ctrl = saved_dev_addr;
	usb_hw->sie_ctrl = USB_SIE_CTRL_SOF_EN_BITS
	                 | USB_SIE_CTRL_KEEP_ALIVE_EN_BITS
	                 | USB_SIE_CTRL_PULLDOWN_EN_BITS
	                 | USB_SIE_CTRL_EP0_INT_1BUF_BITS;
	hw_clear_bits(&usb_hw->sie_status,
	              USB_SIE_STATUS_TRANS_COMPLETE_BITS |
	              USB_SIE_STATUS_NAK_REC_BITS |
	              USB_SIE_STATUS_RX_TIMEOUT_BITS);
	usb_hw->buf_status = 0xFFFFFFFFu;
	irq_set_enabled(USBCTRL_IRQ, true);

	if (!ok)
		return false;

	int64_t ms = absolute_time_diff_us(t0, get_absolute_time()) / 1000;
	printf("[stage3] %s done in %lld ms (%lld KB/s)\n",
	       name, (long long)ms, ms > 0 ? (long long)(len / (uint64_t)ms) : 0LL);
	return true;
}

/* Stage 3 & 4: send bundle + loader to iBEC in Recovery mode (appleusb.py _send_recovery). */
static bool stage_recovery_boot(uint8_t daddr, uint16_t pid, bool use_fallback)
{
	const uint8_t *bundle = (use_fallback && g_img.fb_bundle) ? g_img.fb_bundle : g_img.bundle;
	uint32_t bundle_len   = (use_fallback && g_img.fb_bundle) ? g_img.fb_bundle_len : g_img.bundle_len;
	const uint8_t *loader = (use_fallback && g_img.fb_loader) ? g_img.fb_loader : g_img.loader;
	uint32_t loader_len   = (use_fallback && g_img.fb_loader) ? g_img.fb_loader_len : g_img.loader_len;

	if (use_fallback && g_img.fb_bundle)
		printf("[stage3] FALLBACK mode: sending slim-kexec bundle (%lu bytes)\n",
		       (unsigned long)bundle_len);

	if (pid > 0x1281u) {
		/* Set interface 1 alternate setting 1 (matches appleusb.py). */
		(void)usb_ctrl(daddr, 0x01, 11, 1, 1, NULL, 0, 2000, NULL);
	}

	uint8_t ep4_pid = 0;
	if (!recovery_send_blob(daddr, "bundle", bundle, bundle_len, &ep4_pid))
		return false;

	/*
	 * m1n1-stage1 stores carry the same image as bundle and loader. iBEC autogo
	 * jumps to it after the first upload but leaves the USB controller attached
	 * and silent until Linux takes it over (~20 s later). Sending it again only
	 * times out a control transfer, which used to leave TinyUSB's EP0 armed: the
	 * Linux gadget's enumeration then hit "ep 80 was already available" and the
	 * Pico froze (black-box log, 2026-12-14).
	 */
	if (loader_len == bundle_len && memcmp(loader, bundle, bundle_len) == 0) {
		printf("[stage3] loader == bundle: iBEC autogo already launched it, not sending it twice\n");
		return true;
	}

	pump_ms(1000);

	if (!g_mounted) {
		printf("[stage3] iBEC left USB after bundle (autogo launched Linux!)\n");
		return true;
	}

	if (!recovery_send_blob(daddr, "loader", loader, loader_len, &ep4_pid)) {
		if (!g_mounted) {
			printf("[stage3] iBEC left USB during loader (autogo launched Linux!)\n");
			return true;
		}
		/* The bundle went through; an unanswered loader most likely means autogo
		 * already ran. Track it as a boot: the 90 s Linux check decides. */
		printf("[stage3] loader not answered after a good bundle: treating as launched\n");
		return true;
	}

	printf("[stage3] boot chain complete! iBEC autogo should launch Linux.\n");
	return true;
}

/* A device is on the port (SIE line state), whether or not TinyUSB mounted it. */
static bool usb_line_attached(void)
{
	return (usb_hw->sie_status & USB_SIE_STATUS_SPEED_BITS) != 0u;
}

/*
 * Restart the USB host stack with nothing attached. A control transfer that a
 * device never answers (iBEC after its autogo jump, an iPad reset mid-transfer)
 * stays armed in TinyUSB's RP2040 HCD, and the next enumeration then panics
 * ("ep 80 was already available"). tuh_init() resets the controller and DPRAM.
 */
static void usb_host_reinit(const char *why)
{
	printf("[usb] host re-init (%s)\n", why);
	tuh_deinit(0);
	g_mounted = false;
	g_daddr = 0;
	g_vid = 0;
	g_pid = 0;
	sleep_ms(20);
	tuh_init(0);
}

/* ======================================================================
 * Boot flow state machine and main loop. Everything from here to the end of
 * the file is compiled verbatim into the host simulator (uplsim), so it only
 * touches hardware through watchdog_hw->scratch[], gpio_*, the stage_*()
 * helpers and the pico time API.
 * ====================================================================== */

/*
 * RP2040 watchdog scratch registers carry state across the Slot 1 -> Slot 0
 * -> Slot 1 hop. Slot 0 (8942_chained) only writes watchdog LOAD (+0x04),
 * scratch[4] (+0x1c) and TICK (+0x2c); the bootrom and watchdog_reboot(0, 0, x)
 * leave scratch[0..3] alone. A power cycle clears them.
 *   scratch[0..1] = FALLBACK_MAGIC, ~FALLBACK_MAGIC: next run sends fb_bundle/fb_loader
 *   scratch[2]    = Slot 1 -> Slot 0 hops since the last Recovery upload
 *   scratch[3]    = HOP_MAGIC (scratch[2] is valid)
 */
#define FALLBACK_MAGIC		0x50313035u
#define HOP_MAGIC		0x484f5031u
#define HOP_LIMIT		5u
#define IBEC_RECENT_US		(60LL * 1000000LL)	/* our iBEC enumerates well within this */
#define BOOT_PENDING_US		(90LL * 1000000LL)	/* no Linux gadget by then = boot failed */

enum boot_state { BOOT_IDLE, BOOT_PENDING, BOOT_OK, BOOT_FAILED };
enum led_mode { LED_WAITING, LED_SOLID, LED_BOOT_FAILED, LED_PICO_ERROR };

/* n flashes of 120 ms on / 120 ms off, then a pause; repeats. */
static bool led_flash_phase(uint32_t ms, uint32_t n)
{
	uint32_t period = n * 240u + 760u;
	uint32_t ph = ms % period;

	return ph < n * 240u && (ph % 240u) < 120u;
}

static void led_update(enum led_mode m)
{
	uint32_t ms = to_ms_since_boot(get_absolute_time());
	bool on;

	switch (m) {
	case LED_SOLID:
		on = true;
		break;
	case LED_BOOT_FAILED:
		on = led_flash_phase(ms, 4);
		break;
	case LED_PICO_ERROR:
		on = led_flash_phase(ms, 3);
		break;
	default:
		on = ((ms / 500u) & 1u) != 0;
		break;
	}
	gpio_put(LED_PIN, on);
}

static bool time_within(absolute_time_t since, int64_t us)
{
	return !is_nil_time(since) && absolute_time_diff_us(since, get_absolute_time()) <= us;
}

int main(void)
{
	/* Disable any watchdog left armed by Slot 0 (8942 enables a 10 s watchdog). */
	hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);

	bool use_fallback = false;
	if (watchdog_hw->scratch[0] == FALLBACK_MAGIC &&
	    watchdog_hw->scratch[1] == ~FALLBACK_MAGIC) {
		use_fallback = true;
	}
	watchdog_hw->scratch[0] = 0;
	watchdog_hw->scratch[1] = 0;
	uint32_t hops = (watchdog_hw->scratch[3] == HOP_MAGIC) ? watchdog_hw->scratch[2] : 0u;
	if (hops > HOP_LIMIT)
		hops = HOP_LIMIT;

	gpio_init(LED_PIN);
	gpio_set_dir(LED_PIN, GPIO_OUT);
	gpio_put(LED_PIN, 0);

	stdio_uart_init();
	bb_init();
	printf("\n== p105_uploader (RP2040 USB Host) built " __DATE__ " " __TIME__ "\n");
	printf("[boot] Slot 1 start: %s loader, %lu Slot 0 hop(s) without a Recovery upload\n",
	       use_fallback ? "FALLBACK" : "primary", (unsigned long)hops);

	if (!load_and_verify_store()) {
		for (;;)
			led_blink_pattern(3, 120, 120, 700);
	}
	if (use_fallback && (!g_img.fb_bundle || !g_img.fb_loader)) {
		printf("[fallback] no fb_bundle/fb_loader in store; using primary\n");
		use_fallback = false;
	}

	tusb_init();
	printf("[usb] host started, waiting for iPad...\n");

	enum boot_state state = BOOT_IDLE;
	absolute_time_t pending_since = nil_time;
	absolute_time_t ibec_sent_at = nil_time;
	bool pico_error = false;	/* USB transfer error, until the next good step */
	bool hop_blocked = false;	/* loop guard tripped, until a power cycle */
	uint8_t handled_daddr = 0;

	bool line_was_attached = false;
	absolute_time_t detached_at = nil_time;
	absolute_time_t hb_at = get_absolute_time();

	for (;;) {
		tuh_task();
		bb_poll();

		/* Whatever was on the port is gone (even if it never mounted): start the
		 * next enumeration from a clean controller, never from stale EP0 state. */
		bool line = usb_line_attached();
		if (line_was_attached && !line)
			detached_at = get_absolute_time();
		if (line)
			detached_at = nil_time;
		line_was_attached = line;
		if (!is_nil_time(detached_at) &&
		    absolute_time_diff_us(detached_at, get_absolute_time()) > 100000) {
			detached_at = nil_time;
			usb_host_reinit("device detached");
			handled_daddr = 0;
			continue;
		}

		if (absolute_time_diff_us(hb_at, get_absolute_time()) > 60000000) {
			hb_at = get_absolute_time();
			printf("[hb] t=%lus state=%d mounted=%d %04x:%04x handled=%u err=%d\n",
			       (unsigned long)(to_ms_since_boot(hb_at) / 1000u), (int)state, g_mounted,
			       g_vid, g_pid, handled_daddr, pico_error);
		}

		if (state == BOOT_PENDING && !time_within(pending_since, BOOT_PENDING_US)) {
			printf("[boot] no Linux USB gadget within 90 s of the upload: boot FAILED"
			       " (do the DFU button combo)\n");
			state = BOOT_FAILED;
		}
		led_update((hop_blocked || pico_error) ? LED_PICO_ERROR :
			   state == BOOT_FAILED ? LED_BOOT_FAILED :
			   (state == BOOT_PENDING || state == BOOT_OK) ? LED_SOLID : LED_WAITING);

		if (!g_mounted) {
			handled_daddr = 0;
			pump_ms(20);
			continue;
		}

		if (g_daddr == handled_daddr) {
			pump_ms(20);
			continue;
		}

		uint8_t daddr = g_daddr;
		uint16_t vid = g_vid;
		uint16_t pid = g_pid;
		if (vid != APPLE_VID) {
			printf("[usb] non-Apple device %04x:%04x = Linux USB gadget\n", vid, pid);
			if (state == BOOT_PENDING || state == BOOT_FAILED) {
				printf("[boot] OK: Linux is up\n");
				state = BOOT_OK;
			}
			handled_daddr = daddr;
			continue;
		}

		if (pid == PID_DFU) {
			read_serial_ascii(daddr, serial_ascii, sizeof(serial_ascii));
			printf("[dfu] serial: %s\n", serial_ascii);

			if (strstr(serial_ascii, "PWND:") != NULL) {
				pico_error = false;
				if (!stage_boot_pwned_ibss(daddr)) {
					pico_error = true;
					handled_daddr = daddr;
				}
			} else if (strstr(serial_ascii, "SRTG:") != NULL) {
				/* Stock SecureROM DFU: only Slot 0 (checkm8) can handle it. */
				if (hops >= HOP_LIMIT) {
					if (!hop_blocked)
						printf("[loop] %lu Slot 0 hops in a row never reached Recovery:"
						       " not rebooting again (replug the Pico)\n",
						       (unsigned long)hops);
					hop_blocked = true;
					handled_daddr = daddr;
					continue;
				}
				bool token = !use_fallback &&
					     (state == BOOT_PENDING || state == BOOT_FAILED) &&
					     g_img.fb_bundle && g_img.fb_loader;
				printf("[dfu] stock DFU: rebooting into Slot 0 to re-pwn (%s)\n",
				       token ? "primary boot failed -> FALLBACK loader next" :
				       use_fallback ? "fallback was used -> primary loader next" :
				       "primary loader");
				watchdog_hw->scratch[2] = hops + 1u;
				watchdog_hw->scratch[3] = HOP_MAGIC;
				if (token) {
					watchdog_hw->scratch[0] = FALLBACK_MAGIC;
					watchdog_hw->scratch[1] = ~FALLBACK_MAGIC;
				}
				bb_flush_now();
				watchdog_reboot(0, 0, 1);
				for (;;)
					tight_loop_contents();
			} else {
				/* iBSS DFU (no SRTG, no PWND) -> upload iBEC. */
				ibec_sent_at = get_absolute_time();
				pico_error = false;
				if (!stage_send_dfu_ibec(daddr)) {
					pico_error = true;
					handled_daddr = daddr;
				}
			}
		} else if (pid >= PID_RECOVERY_MIN && pid <= PID_RECOVERY_MAX) {
			handled_daddr = daddr;
			if (!time_within(ibec_sent_at, IBEC_RECENT_US)) {
				printf("[rec] Recovery 0x%04x without a recent iBEC upload = stock NAND iBoot:"
				       " not uploading\n", pid);
				if (state == BOOT_PENDING) {
					printf("[boot] iPad restarted into stock Recovery: boot FAILED"
					       " (do the DFU button combo)\n");
					state = BOOT_FAILED;
				}
				continue;
			}
			ibec_sent_at = nil_time;
			if (stage_recovery_boot(daddr, pid, use_fallback)) {
				state = BOOT_PENDING;
				pending_since = get_absolute_time();
				pico_error = false;
				hops = 0;
				watchdog_hw->scratch[2] = 0;
				watchdog_hw->scratch[3] = HOP_MAGIC;
			} else {
				pico_error = true;
			}
		} else {
			printf("[usb] Apple device PID 0x%04x (not DFU/Recovery)\n", pid);
			handled_daddr = daddr;
		}
	}
}
