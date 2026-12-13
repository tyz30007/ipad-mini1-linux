/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * p105-stage1: Bare-metal m1n1-style Stage-1 Pico bootloader for iPad mini 1.
 *
 * Replaces the 4.95 MiB slim-Linux kexec stage-1 with a <20 KiB bare-metal
 * ARMv7 loader that reads a SHA-256-verified P105SL01 boot bundle straight
 * from the 6 unused 0xbff0 reserved SLC NAND blocks (12 MiB, zero overlap
 * with ubi0:rootfs), patches /chosen in the DTB, and boots Linux directly.
 */
#include <stdint.h>
#include <stddef.h>
#include "ppn_ro.h"
#include "sha256.h"
#include "fb_text8.h"

#define BG		0xFF102030u
#define FG		0xFFFFFFFFu
#define ACC		0xFF00FF88u
#define ERR		0xFFFF4444u
#define DIM		0xFF808090u
#define SCALE		2
#define LINE		20

#define ZIMAGE_PHYS	0x80008000u
#define DTB_PHYS	0x83000000u
#define OVERLAY_PHYS	0x88000000u
#define SCRATCH_PAGE	0x87fe0000u

#define PAGE_SIZE	16384u
#define SLOT_MAGIC	"P105SL01"
#define MAX_SLOT_BLKS	6u
#define SLOT_FLAG_INLINE_HDR	(1u << 0)

struct slot_block_ref {
	uint16_t bank;
	uint16_t block;
};

struct p105_slot_hdr {
	char     magic[8];          /* "P105SL01" */
	uint32_t version;           /* 1 */
	uint32_t flags;             /* 0 */
	uint32_t zimage_len;
	uint32_t dtb_len;
	uint32_t overlay_len;
	uint32_t cmdline_len;
	uint8_t  payload_sha256[32];/* SHA-256 of zImage || dtb || overlay || cmdline */
	uint32_t num_blocks;        /* <= 6 */
	struct slot_block_ref blocks[MAX_SLOT_BLKS];
	/* offset 0x100: null-terminated cmdline (up to 2048 bytes) */
};

/* Default P105AP 0xbff0 reserved SLC blocks (block-then-bank order, matching apple_mtd.c) */
static const struct slot_block_ref default_slot_blocks[MAX_SLOT_BLKS] = {
	{ 0, 1054 },
	{ 1, 1054 },
	{ 1, 1055 },
	{ 3, 1055 },
	{ 1, 1056 },
	{ 3, 1056 },
};

int raise(int sig)
{
	(void)sig;
	return 0;
}

/* Freestanding memcpy/memset/memcmp */
void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	while (n--)
		*d++ = *s++;
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = dst;

	while (n--)
		*d++ = (uint8_t)c;
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	while (n--) {
		if (*x != *y)
			return (int)*x - (int)*y;
		x++;
		y++;
	}
	return 0;
}

static size_t s_strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

static int s_strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

static void line(int row, const char *s, u32 c)
{
	draw_string8(8, 32 + row * LINE, s, c, SCALE);
}

static void line_hex(int row, const char *lbl, u32 val, u32 c)
{
	line(row, lbl, DIM);
	draw_u32_hex8(8 + (int)(s_strlen(lbl) + 1) * 8 * SCALE, 32 + row * LINE, val, c, SCALE);
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/*
 * Patch /chosen/{linux,initrd-start, linux,initrd-end, bootargs} in DTB.
 * Replaces bootargs in-place (shifting the tail of the FDT cleanly if longer).
 */
static int fdt_patch_chosen(uint8_t *dtb, uint32_t initrd_start, uint32_t initrd_end,
			    const char *cmdline, uint32_t cmdline_len)
{
	uint32_t magic = be32(dtb + 0);
	uint32_t totalsize = be32(dtb + 4);
	uint32_t off_struct = be32(dtb + 8);
	uint32_t off_strings = be32(dtb + 12);
	uint32_t size_struct = be32(dtb + 36);
	uint32_t p = off_struct;
	int depth = 0, in_chosen = 0;

	if (magic != 0xd00dfeedU)
		return -1;

	while (p < off_struct + size_struct) {
		uint32_t tok = be32(dtb + p);

		p += 4;
		if (tok == 1) { /* FDT_BEGIN_NODE */
			const char *name = (const char *)(dtb + p);

			if (depth == 1 && !s_strcmp(name, "chosen"))
				in_chosen = 1;
			depth++;
			p = (p + (uint32_t)s_strlen(name) + 4u) & ~3u;
		} else if (tok == 2) { /* FDT_END_NODE */
			if (depth == 2 && in_chosen)
				in_chosen = 0;
			depth--;
		} else if (tok == 3) { /* FDT_PROP */
			uint32_t len = be32(dtb + p);
			uint32_t nameoff = be32(dtb + p + 4);
			const char *pname = (const char *)(dtb + off_strings + nameoff);
			uint32_t val_off = p + 8;

			if (in_chosen && !s_strcmp(pname, "linux,initrd-start") && len == 4) {
				put_be32(dtb + val_off, initrd_start);
			} else if (in_chosen && !s_strcmp(pname, "linux,initrd-end") && len == 4) {
				put_be32(dtb + val_off, initrd_end);
			} else if (in_chosen && !s_strcmp(pname, "bootargs") && cmdline_len > 0) {
				uint32_t old_aligned = (len + 3u) & ~3u;
				uint32_t new_len = cmdline_len + 1u;
				uint32_t new_aligned = (new_len + 3u) & ~3u;
				int32_t delta = (int32_t)new_aligned - (int32_t)old_aligned;

				if (delta != 0) {
					uint32_t tail_off = val_off + old_aligned;
					uint32_t tail_len = totalsize - tail_off;

					if (delta > 0) {
						for (int32_t i = (int32_t)tail_len - 1; i >= 0; i--)
							dtb[tail_off + (uint32_t)delta + (uint32_t)i] =
								dtb[tail_off + (uint32_t)i];
					} else {
						for (uint32_t i = 0; i < tail_len; i++)
							dtb[tail_off + i + (uint32_t)delta] =
								dtb[tail_off + i];
					}
					totalsize = (uint32_t)((int32_t)totalsize + delta);
					off_strings = (uint32_t)((int32_t)off_strings + delta);
					size_struct = (uint32_t)((int32_t)size_struct + delta);
					put_be32(dtb + 4, totalsize);
					put_be32(dtb + 12, off_strings);
					put_be32(dtb + 36, size_struct);
				}
				put_be32(dtb + p, new_len);
				memset(dtb + val_off, 0, new_aligned);
				memcpy(dtb + val_off, cmdline, cmdline_len);
				len = new_len;
			}
			p = val_off + ((len + 3u) & ~3u);
		} else if (tok == 4) { /* FDT_NOP */
			continue;
		} else if (tok == 9) { /* FDT_END */
			break;
		} else {
			return -2;
		}
	}
	return 0;
}

static int read_stream(const struct ppn_ro_geo *geo, const struct slot_block_ref *blks,
		       uint32_t nblks, uint32_t *cur_page_idx, uint8_t *dst,
		       uint32_t total_bytes, uint8_t *scratch, sha256_ctx *sha,
		       uint32_t *refresh_pages)
{
	uint32_t copied = 0;

	while (copied < total_bytes) {
		uint32_t pidx = *cur_page_idx;
		uint32_t bidx = pidx / geo->slc_pages;
		uint32_t p_in_blk = pidx % geo->slc_pages;
		uint32_t chunk = total_bytes - copied;
		int rc;

		if (bidx >= nblks)
			return PPN_ERR_RANGE;
		if (chunk > PAGE_SIZE)
			chunk = PAGE_SIZE;

		if (chunk == PAGE_SIZE) {
			rc = ppn_ro_read_slc_page(geo, blks[bidx].bank, blks[bidx].block,
						  p_in_blk, dst + copied);
			if (rc < 0)
				return rc;
			if (rc > 0)
				(*refresh_pages)++;
			sha256_update(sha, dst + copied, PAGE_SIZE);
		} else {
			rc = ppn_ro_read_slc_page(geo, blks[bidx].bank, blks[bidx].block,
						  p_in_blk, scratch);
			if (rc < 0)
				return rc;
			if (rc > 0)
				(*refresh_pages)++;
			memcpy(dst + copied, scratch, chunk);
			sha256_update(sha, dst + copied, chunk);
		}
		copied += chunk;
		(*cur_page_idx)++;
	}
	return 0;
}

static int hdr_is_sane(const struct p105_slot_hdr *h, const struct ppn_ro_geo *geo)
{
	uint32_t i;

	if (memcmp(h->magic, SLOT_MAGIC, 8) != 0)
		return 0;
	if (h->version != 1u && h->version != 2u)
		return 0;
	if (h->version == 1u && h->flags != 0u)
		return 0;
	if (h->version == 2u && (h->flags & ~SLOT_FLAG_INLINE_HDR) != 0u)
		return 0;
	if (h->num_blocks == 0u || h->num_blocks > MAX_SLOT_BLKS)
		return 0;
	if (h->zimage_len == 0u || h->dtb_len == 0u || h->cmdline_len >= 2048u)
		return 0;
	for (i = 0; i < h->num_blocks; i++) {
		if (h->blocks[i].bank >= 4u || h->blocks[i].block >= geo->blocks)
			return 0;
	}
	return 1;
}

static u32 fail_reset(int row, const char *msg)
{
	line(row, msg, ERR);
	line(row + 1, "Resetting to DFU in 2.5s...", DIM);
	return 0;
}

u32 stage1_main(void)
{
	struct ppn_ro_geo geo;
	uint8_t *hdr_page = (uint8_t *)SCRATCH_PAGE;
	struct p105_slot_hdr hdr;
	char cmdline[2048];
	sha256_ctx sha;
	uint8_t digest[32];
	uint32_t page_idx = 0;
	uint32_t refresh_pages = 0;
	int found = 0;
	int ret, i;

	fb_text_fill(0, 0, FB_TEXT_W, FB_TEXT_H, BG);
	line(0, "P105 m1n1-stage1 (bare-metal RO)", ACC);

	ret = ppn_ro_init(&geo);
	if (ret) {
		line_hex(2, "PPN INIT ERR", (u32)(-ret), ERR);
		return fail_reset(3, "NAND init failed");
	}
	line_hex(1, "PPN SLC PGS", geo.slc_pages, FG);

	/*
	 * Scan page 0 of all candidate 0xbff0 reserved blocks (trailing block
	 * first so v2 commit-last headers win over any stale v1 block-0 copy).
	 */
	for (i = (int)MAX_SLOT_BLKS - 1; i >= 0; i--) {
		struct p105_slot_hdr cand;

		ret = ppn_ro_read_slc_page(&geo, default_slot_blocks[i].bank,
					   default_slot_blocks[i].block, 0, hdr_page);
		if (ret < 0)
			continue;
		memcpy(&cand, hdr_page, sizeof(cand));
		if (!hdr_is_sane(&cand, &geo))
			continue;
		if (!found || (cand.version > hdr.version)) {
			hdr = cand;
			memcpy(cmdline, hdr_page + 0x100, hdr.cmdline_len);
			cmdline[hdr.cmdline_len] = '\0';
			if (ret > 0)
				refresh_pages++;
			found = 1;
			if (hdr.version == 2u)
				break;
		}
	}

	if (!found) {
		line(2, "NO VALID P105SL01 SLOT", ERR);
		return fail_reset(3, "Run update-boot-slot or fallback");
	}

	page_idx = (hdr.version == 1u || (hdr.flags & SLOT_FLAG_INLINE_HDR)) ? 1u : 0u;

	line_hex(2, "ZIMG", hdr.zimage_len, FG);
	line_hex(3, "DTB ", hdr.dtb_len, FG);
	line_hex(4, "OVL ", hdr.overlay_len, FG);

	sha256_init(&sha);
	if (hdr.version == 2u) {
		/* v2 authenticates header metadata and the physical block list too */
		sha256_update(&sha, (const uint8_t *)&hdr,
			      offsetof(struct p105_slot_hdr, payload_sha256));
		sha256_update(&sha, (const uint8_t *)&hdr.num_blocks, sizeof(hdr.num_blocks));
		sha256_update(&sha, (const uint8_t *)hdr.blocks,
			      hdr.num_blocks * sizeof(hdr.blocks[0]));
	}

	ret = read_stream(&geo, hdr.blocks, hdr.num_blocks, &page_idx,
			  (uint8_t *)ZIMAGE_PHYS, hdr.zimage_len, hdr_page, &sha,
			  &refresh_pages);
	if (!ret)
		ret = read_stream(&geo, hdr.blocks, hdr.num_blocks, &page_idx,
				  (uint8_t *)DTB_PHYS, hdr.dtb_len, hdr_page, &sha,
				  &refresh_pages);
	if (!ret)
		ret = read_stream(&geo, hdr.blocks, hdr.num_blocks, &page_idx,
				  (uint8_t *)OVERLAY_PHYS, hdr.overlay_len, hdr_page, &sha,
				  &refresh_pages);
	if (ret) {
		if (ret == PPN_ERR_ERASED)
			return fail_reset(6, "NAND PAGE ERASED (incomplete write)");
		if (ret == PPN_ERR_RETIRED)
			return fail_reset(6, "NAND BLOCK RETIRED");
		if (ret == PPN_ERR_RANGE)
			return fail_reset(6, "SLOT BLOCK OUT OF RANGE");
		return fail_reset(6, "NAND STREAM READ FAILED");
	}
	sha256_update(&sha, (const uint8_t *)cmdline, hdr.cmdline_len);
	sha256_final(&sha, digest);

	if (memcmp(digest, hdr.payload_sha256, 32) != 0)
		return fail_reset(6, "SHA-256 MISMATCH! ABORTING");

	/* Clear 16 bytes after zImage so CONFIG_ARM_APPENDED_DTB uses r2 DTB */
	memset((uint8_t *)ZIMAGE_PHYS + hdr.zimage_len, 0, 16);
	line(5, "SHA-256 OK", ACC);
	if (refresh_pages > 0)
		line(7, "REFRESH DUE: run update-boot-slot", ERR);

	ret = fdt_patch_chosen((uint8_t *)DTB_PHYS, OVERLAY_PHYS,
			       OVERLAY_PHYS + hdr.overlay_len, cmdline, hdr.cmdline_len);
	if (ret) {
		line_hex(6, "DTB PATCH ERR", (u32)(-ret), ERR);
		return fail_reset(7, "DTB patch failed");
	}

	line(6, "Jumping straight to Linux...", ACC);
	return DTB_PHYS;
}
