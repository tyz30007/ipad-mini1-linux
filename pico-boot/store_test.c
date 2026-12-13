/*
 * P105 boot-store TEST firmware (RP2040).  Read-only: it never writes flash
 * and never talks to an iPad.  Plugged into a PC it shows up as a USB serial
 * port and reports the store pico-store.py wrote at 1 MiB:
 *   - the header (magic, version, CRC-32) and the item table,
 *   - each item's SHA-256, computed from flash, against the table,
 *   - the raw flash read rate (the Pico must later stream the ~11 MB bundle
 *     to the iPad's iBEC at USB full speed, ~1 MB/s at best).
 * Keys on the serial port: v = verify again, b = reboot into BOOTSEL
 * (to put the checkm8 UF2 back without pressing the button).
 * LED: slow blink = waiting for the PC, fast blink = working,
 * solid = all OK, short double flashes = a failure.
 */
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "sha256.h"
#include "store.h"

#define LED 25

static uint32_t crc32_zlib(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & -(c & 1));
	}
	return ~c;
}

static void hex(const uint8_t *p, int n)
{
	while (n--)
		printf("%02x", *p++);
}

static int verify(void)
{
	const struct store_header *h = (const void *)STORE_XIP_BASE;
	struct store_header copy;
	int bad = 0;

	printf("\n== P105 boot store at flash +0x%06x (XIP 0x%08x)\n", STORE_FLASH_OFFSET, STORE_XIP_BASE);
	if (memcmp(h->magic, STORE_MAGIC, 8)) {
		printf("no store: magic is ");
		hex((const uint8_t *)h->magic, 8);
		printf("\nRESULT: FAIL (empty)\n");
		return 1;
	}
	memcpy(&copy, h, sizeof(copy));
	copy.hdr_crc32 = 0;
	uint32_t crc = crc32_zlib((const uint8_t *)&copy, sizeof(copy));
	printf("version %lu, %lu items, %lu bytes, label \"%.40s\", header CRC %s\n",
	       (unsigned long)h->version, (unsigned long)h->count, (unsigned long)h->total,
	       h->label, crc == h->hdr_crc32 ? "ok" : "BAD");
	if (crc != h->hdr_crc32 || h->version != STORE_VERSION || h->count > STORE_MAX_ITEMS ||
	    h->total < 4096u || h->total > STORE_MAX_TOTAL) {
		printf("RESULT: FAIL (header)\n");
		return 1;
	}
	for (uint32_t i = 0; i < h->count; i++) {
		const struct store_item *it = &h->item[i];
		const uint8_t *p = (const uint8_t *)(STORE_XIP_BASE + it->offset);
		uint8_t md[32];
		sha256_ctx c;
		absolute_time_t t0 = get_absolute_time();

		if (it->offset < 4096u || it->size > h->total || it->offset > h->total - it->size) {
			printf("  %-8.24s bad bounds\n", it->name);
			bad++;
			continue;
		}
		sha256_init(&c);
		for (uint32_t off = 0; off < it->size; off += 65536) {
			uint32_t n = it->size - off < 65536 ? it->size - off : 65536;
			sha256_update(&c, p + off, n);
			gpio_xor_mask(1u << LED);
		}
		sha256_final(&c, md);
		int64_t us = absolute_time_diff_us(t0, get_absolute_time());
		int ok = !memcmp(md, it->sha256, 32);
		printf("  %-8.24s %9lu bytes @+0x%07lx  sha256 ", it->name,
		       (unsigned long)it->size, (unsigned long)it->offset);
		hex(md, 8);
		printf("...  %s  (%lu ms)\n", ok ? "OK" : "MISMATCH", (unsigned long)(us / 1000));
		bad += !ok;
	}

	/* raw read rate: sum 4 MiB (or the whole store) through the XIP window */
	uint32_t span = h->total < 4u * 1024 * 1024 ? h->total : 4u * 1024 * 1024;
	const volatile uint32_t *w = (const volatile uint32_t *)STORE_XIP_BASE;
	uint32_t sum = 0;
	absolute_time_t t0 = get_absolute_time();
	for (uint32_t i = 0; i < span / 4; i++)
		sum += w[i];
	int64_t us = absolute_time_diff_us(t0, get_absolute_time());
	printf("flash read: %lu KiB in %lu ms = %lu KiB/s (sum %08lx)\n", (unsigned long)(span / 1024),
	       (unsigned long)(us / 1000), (unsigned long)((uint64_t)span * 1000000 / 1024 / (us ? us : 1)),
	       (unsigned long)sum);
	printf("RESULT: %s\n", bad ? "FAIL" : "PASS");
	return bad;
}

int main(void)
{
	gpio_init(LED);
	gpio_set_dir(LED, GPIO_OUT);
	stdio_init_all();

	while (!stdio_usb_connected()) {
		gpio_xor_mask(1u << LED);
		sleep_ms(500);
	}
	sleep_ms(300);
	printf("\np105 store test firmware, built " __DATE__ " " __TIME__ "\n");
	int bad = verify();

	for (;;) {
		gpio_put(LED, !bad);
		int ch = getchar_timeout_us(bad ? 150000 : 1000000);
		if (bad) {
			gpio_put(LED, 1); sleep_ms(80); gpio_put(LED, 0);
		}
		if (ch == 'v')
			bad = verify();
		else if (ch == 'b') {
			printf("rebooting into BOOTSEL\n");
			sleep_ms(100);
			reset_usb_boot(1u << LED, 0);
		}
	}
}
