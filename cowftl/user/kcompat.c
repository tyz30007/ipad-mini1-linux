// SPDX-License-Identifier: GPL-2.0
/*
 * user/kcompat.c - userspace implementations behind user/kcompat.h.
 *
 * The DMA allocator is deliberately strict: each buffer gets 64-byte red
 * zones on both sides and is listed in a registry. ftl_dma_ok() accepts only
 * a pointer inside a live registered buffer, aligned to FTL_DMA_ALIGN, whose
 * red zones are intact. A stack buffer, a plain malloc() buffer, a buffer
 * that overran its neighbour or a misaligned pointer all fail the check, which
 * is how the harness enforces the "DMA buffers only from the DMA allocator"
 * rule that the kernel build enforces with object_is_on_stack() and friends.
 */
#include "kcompat.h"

int ftl_user_verbose;
unsigned long ftl_user_warnings;

/* ---- crc32_le: bit-reflected 0xedb88320, no pre/post inversion (as lib/crc32.c) */
static u32 crc_table[256];

static void crc_init(void)
{
	u32 i, j, c;

	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = (c & 1) ? (c >> 1) ^ 0xedb88320U : c >> 1;
		crc_table[i] = c;
	}
}

u32 crc32_le(u32 crc, const void *p, size_t len)
{
	const u8 *b = p;

	if (!crc_table[1])
		crc_init();
	while (len--)
		crc = crc_table[(crc ^ *b++) & 0xff] ^ (crc >> 8);
	return crc;
}

/* ---- random: xorshift, seeded by the tests for reproducibility ------------ */
static u32 rnd_state = 0x12345678;

void ftl_user_seed(u32 seed)
{
	rnd_state = seed ? seed : 1;
}

u32 ftl_random_u32(void)
{
	u32 x = rnd_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rnd_state = x;
	return x;
}

void sort(void *base, size_t num, size_t size,
	  int (*cmp)(const void *, const void *), void *swap_fn)
{
	(void)swap_fn;
	qsort(base, num, size, cmp);
}

/* ---- DMA buffers ---------------------------------------------------------- */
#define RZ		64
#define RZ_BYTE		0xa5
#define MAX_DMA_BUFS	256

struct dma_rec {
	u8 *base;	/* start of the left red zone */
	size_t len;	/* usable length */
};

static struct dma_rec dma_bufs[MAX_DMA_BUFS];
static unsigned long dma_live;

static bool rz_intact(const struct dma_rec *r)
{
	size_t i;

	for (i = 0; i < RZ; i++)
		if (r->base[i] != RZ_BYTE || r->base[RZ + r->len + i] != RZ_BYTE)
			return false;
	return true;
}

void *ftl_dma_alloc(size_t len)
{
	size_t alen = ALIGN(len, (size_t)FTL_DMA_ALIGN);
	u8 *base;
	int i;

	base = aligned_alloc(FTL_DMA_ALIGN, alen + 2 * RZ);
	if (!base)
		return NULL;
	memset(base, RZ_BYTE, RZ);
	memset(base + RZ, 0, alen);
	memset(base + RZ + alen, RZ_BYTE, RZ);
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		if (!dma_bufs[i].base) {
			dma_bufs[i].base = base;
			dma_bufs[i].len = alen;
			dma_live++;
			return base + RZ;
		}
	}
	free(base);
	return NULL;
}

void ftl_dma_free(void *p)
{
	int i;

	if (!p)
		return;
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		if (dma_bufs[i].base && dma_bufs[i].base + RZ == p) {
			WARN_ON(!rz_intact(&dma_bufs[i]));
			free(dma_bufs[i].base);
			dma_bufs[i].base = NULL;
			dma_live--;
			return;
		}
	}
	WARN_ON(1);	/* not a DMA buffer */
	free(p);
}

bool ftl_dma_ok(const void *p, size_t len)
{
	const u8 *b = p;
	int i;

	if (!IS_ALIGNED((uintptr_t)b, (uintptr_t)FTL_DMA_ALIGN))
		return false;
	for (i = 0; i < MAX_DMA_BUFS; i++) {
		const struct dma_rec *r = &dma_bufs[i];

		if (!r->base)
			continue;
		if (b >= r->base + RZ && b + len <= r->base + RZ + r->len)
			return rz_intact(r);
	}
	return false;
}

unsigned long ftl_dma_outstanding(void)
{
	return dma_live;
}
