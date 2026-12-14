/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * p105_blackbox: keep the uploader's console output in flash, so a Pico that
 * hangs or crashes can be read back afterwards with no serial adapter: hold
 * BOOTSEL, plug the Pico into the PC and run blackbox-read.py.
 *
 * Log region: 256 KiB at flash offset 0xC0000 (XIP 0x100C0000), between the
 * end of Slot 1 (uploader at 0x10040000, capped at 512 KiB by memmap_slot1.ld)
 * and the boot store at 0x10100000. UF2 flashing never touches it (only written
 * sectors are erased). Each 256-byte page = { "BBX1", seq, len, boot,
 * text[244] }; blackbox-read.py reads the region over PICOBOOT (no picotool) and
 * prints it in seq order. panic() and HardFault write their reason, blink the
 * LED fast for 3 s, then reboot into Slot 0 (checkm8) so the Pico still answers
 * the next DFU; watchdog scratch[0..3] (fallback token, hop count) survive.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/stdio/driver.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"
#include "p105_blackbox.h"

#define BB_OFF		0x000C0000u
#define BB_SIZE		0x00040000u
#define BB_PAGES	(BB_SIZE / FLASH_PAGE_SIZE)
#define BB_MAGIC	0x31584242u	/* "BBX1" */
#define BB_TEXT		244u
#define BB_LED		25

struct bb_page {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t boot;
	char text[BB_TEXT];
};
_Static_assert(sizeof(struct bb_page) == FLASH_PAGE_SIZE, "page layout");

static char ring[4096];
static volatile uint32_t r_len;		/* bytes waiting in ring[] */
static uint32_t next_page, seq;
static uint16_t boot_id;
static bool bb_ok;
static absolute_time_t last_flush;

static const struct bb_page *page_at(uint32_t i)
{
	return (const struct bb_page *)(XIP_BASE + BB_OFF + i * FLASH_PAGE_SIZE);
}

static bool page_erased(const struct bb_page *p)
{
	const uint32_t *w = (const uint32_t *)p;

	for (unsigned i = 0; i < FLASH_PAGE_SIZE / 4; i++)
		if (w[i] != 0xffffffffu)
			return false;
	return true;
}

static void erase_range(uint32_t off, uint32_t len)
{
	uint32_t s = save_and_disable_interrupts();

	flash_range_erase(off, len);
	restore_interrupts(s);
}

static void bb_append(const char *buf, int len)
{
	uint32_t s = save_and_disable_interrupts();

	while (len-- > 0 && r_len < sizeof(ring))
		ring[r_len++] = *buf++;
	restore_interrupts(s);
}

static void bb_out_chars(const char *buf, int len)
{
	bb_append(buf, len);
}

static stdio_driver_t bb_driver = {
	.out_chars = bb_out_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
	.crlf_enabled = false,
#endif
};

void bb_init(void)
{
	uint32_t first_free = BB_PAGES, max_seq = 0, max_boot = 0;
	bool garbage = false, any = false;

	for (uint32_t i = 0; i < BB_PAGES; i++) {
		const struct bb_page *p = page_at(i);

		if (p->magic == BB_MAGIC && p->len <= BB_TEXT) {
			any = true;
			if (p->seq >= max_seq) {
				max_seq = p->seq;
				first_free = i + 1;	/* append after the newest page */
			}
			if (p->boot > max_boot)
				max_boot = p->boot;
		} else if (!page_erased(p)) {
			garbage = true;
		}
	}
	if (garbage || !any) {
		erase_range(BB_OFF, BB_SIZE);
		first_free = 0;
		max_seq = 0;
		max_boot = 0;
	}
	if (first_free >= BB_PAGES)
		first_free = 0;
	next_page = first_free;
	seq = max_seq + 1;
	boot_id = (uint16_t)(max_boot + 1);
	bb_ok = true;
	last_flush = get_absolute_time();
	stdio_set_driver_enabled(&bb_driver, true);
}

static void program_page(const char *text, uint32_t len)
{
	static struct bb_page pg;
	uint32_t off;
	uint32_t s;

	if (next_page >= BB_PAGES)
		next_page = 0;
	off = BB_OFF + next_page * FLASH_PAGE_SIZE;
	if ((off % FLASH_SECTOR_SIZE) == 0 || !page_erased(page_at(next_page)))
		erase_range(off & ~(FLASH_SECTOR_SIZE - 1u), FLASH_SECTOR_SIZE);
	memset(&pg, 0, sizeof(pg));
	pg.magic = BB_MAGIC;
	pg.seq = seq++;
	pg.len = (uint16_t)len;
	pg.boot = boot_id;
	memcpy(pg.text, text, len);
	s = save_and_disable_interrupts();
	flash_range_program(off, (const uint8_t *)&pg, sizeof(pg));
	restore_interrupts(s);
	next_page++;
}

void bb_flush_now(void)
{
	static char chunk[BB_TEXT];

	if (!bb_ok)
		return;
	while (r_len) {
		uint32_t n, s;

		s = save_and_disable_interrupts();
		n = r_len < BB_TEXT ? r_len : BB_TEXT;
		memcpy(chunk, ring, n);
		memmove(ring, ring + n, r_len - n);
		r_len -= n;
		restore_interrupts(s);
		program_page(chunk, n);
	}
	last_flush = get_absolute_time();
}

void bb_poll(void)
{
	if (r_len >= BB_TEXT ||
	    (r_len && absolute_time_diff_us(last_flush, get_absolute_time()) > 300000))
		bb_flush_now();
}

static void __attribute__((noreturn)) crash_reboot(void)
{
	gpio_init(BB_LED);
	gpio_set_dir(BB_LED, GPIO_OUT);
	for (int i = 0; i < 30; i++) {
		gpio_xor_mask(1u << BB_LED);
		busy_wait_us_32(100000);
	}
	watchdog_reboot(0, 0, 10);	/* flash boot = Slot 0; scratch[0..3] kept */
	for (;;)
		tight_loop_contents();
}

void __attribute__((noreturn)) bb_panic(const char *fmt, ...)
{
	char msg[160];
	va_list ap;
	int n;

	(void)save_and_disable_interrupts();
	n = snprintf(msg, sizeof(msg), "\n*** PANIC t=%lums: ",
		     (unsigned long)to_ms_since_boot(get_absolute_time()));
	bb_append(msg, n);
	va_start(ap, fmt);
	n = vsnprintf(msg, sizeof(msg), fmt ? fmt : "(null)", ap);
	va_end(ap);
	if (n > (int)sizeof(msg) - 1)
		n = sizeof(msg) - 1;
	bb_append(msg, n);
	bb_append("\n", 1);
	bb_flush_now();
	crash_reboot();
}

void __attribute__((noreturn, used)) bb_hardfault_c(const uint32_t *frame)
{
	char msg[128];
	int n;

	n = snprintf(msg, sizeof(msg), "\n*** HARDFAULT t=%lums pc=%08lx lr=%08lx r0=%08lx r1=%08lx\n",
		     (unsigned long)to_ms_since_boot(get_absolute_time()),
		     (unsigned long)frame[6], (unsigned long)frame[5],
		     (unsigned long)frame[0], (unsigned long)frame[1]);
	bb_append(msg, n);
	bb_flush_now();
	crash_reboot();
}

void __attribute__((naked)) isr_hardfault(void)
{
	__asm volatile(
		"movs r0, #4\n"
		"mov r1, lr\n"
		"tst r0, r1\n"
		"beq 1f\n"
		"mrs r0, psp\n"
		"b 2f\n"
		"1: mrs r0, msp\n"
		"2: ldr r2, =bb_hardfault_c\n"
		"bx r2\n"
		".ltorg\n");
}
