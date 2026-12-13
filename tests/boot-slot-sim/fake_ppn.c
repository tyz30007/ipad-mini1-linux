/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host fake of m1n1-stage1/ppn_ro.c for the boot-slot simulator.
 *
 * NAND = an image of /dev/mtd1 (apple-nand-reserved): mtd eraseblock i is
 * stage1's default_slot_blocks[i] (the P105AP map, "i bank block bad" =
 * 0 0 1054 / 1 1 1054 / 2 1 1055 / 3 3 1055 / 4 1 1056 / 5 3 1056), page p of
 * eraseblock i at byte (i * 128 + p) * 16384.
 *
 * NEWSEM=1 (default): status handling of the current ppn_ro.c: an all-0xFF
 *   page reads as status 0x49 -> PPN_ERR_ERASED; eraseblocks listed in the
 *   env var RETIRED_EBS (e.g. "5") -> PPN_ERR_RETIRED; range checks like the
 *   real reader.
 * NEWSEM=0: the 4c5715d reader (old Pico firmware): 0x49/0x45 have no 0x10
 *   bit, so they read as success with 0xFF data.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ppn_ro.h"

#ifndef NEWSEM
#define NEWSEM 1
#endif

static const unsigned int vfl_order[6][2] = {
	{ 0, 1054 }, { 1, 1054 }, { 1, 1055 }, { 3, 1055 }, { 1, 1056 }, { 3, 1056 },
};
const uint8_t *g_img;
size_t g_img_len;
unsigned long g_reads, g_bad_addr;

int ppn_ro_init(struct ppn_ro_geo *geo)
{
	geo->blocks = 1064;
	geo->slc_pages = 128;
	geo->cau_bits = 4;
	geo->block_bits = 11;
	geo->page_bits = 8;
	return 0;
}

#if NEWSEM
static int retired(unsigned int i)
{
	const char *r = getenv("RETIRED_EBS");
	char k[4];

	if (!r)
		return 0;
	snprintf(k, sizeof(k), "%u", i);
	return strstr(r, k) != NULL;
}
#endif

int ppn_ro_read_slc_page(const struct ppn_ro_geo *geo, unsigned int bank,
			 unsigned int block, unsigned int page, void *dst)
{
	unsigned int i;
	size_t off, k;
	uint8_t *d = dst;
	int allff = 1;

	g_reads++;
#if NEWSEM
	if (bank >= 4u || block >= geo->blocks || page >= geo->slc_pages)
		return PPN_ERR_RANGE;
#else
	(void)geo;
#endif
	for (i = 0; i < 6; i++)
		if (vfl_order[i][0] == bank && vfl_order[i][1] == block)
			break;
	if (i == 6) {
		/* a block outside the reserved map: readable garbage */
		g_bad_addr++;
		memset(dst, 0x5a, 16384);
		return 0;
	}
#if NEWSEM
	if (retired(i))
		return PPN_ERR_RETIRED;
#endif
	off = ((size_t)i * 128 + page) * 16384;
	memset(dst, 0xff, 16384);
	if (off < g_img_len)
		memcpy(dst, g_img + off, (g_img_len - off) < 16384 ? (g_img_len - off) : 16384);
	for (k = 0; k < 16384; k++) {
		if (d[k] != 0xff) {
			allff = 0;
			break;
		}
	}
#if NEWSEM
	if (allff)
		return PPN_ERR_ERASED;
#endif
	(void)allff;
	return 0;
}
