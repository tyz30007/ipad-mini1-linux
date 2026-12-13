/* SPDX-License-Identifier: GPL-2.0-only */
/* Host stub of m1n1-stage1/fb_text8.h: framebuffer text -> stdout, "[fb row N] text". */
#ifndef FB_TEXT8_H
#define FB_TEXT8_H
#include <stdio.h>
#define FB_TEXT_W 768
#define FB_TEXT_H 1024
typedef unsigned int u32;

static inline void fb_text_fill(int x, int y, int w, int h, unsigned int c)
{
	(void)x; (void)y; (void)w; (void)h; (void)c;
}

static inline void draw_string8(int x, int y, const char *s, unsigned int c, int scale)
{
	(void)c;
	/* 8x8 font at this scale must fit the 768 px wide panel */
	if (x + (int)__builtin_strlen(s) * 8 * scale > FB_TEXT_W)
		printf("  [fb TOO WIDE x=%d] ", x);
	printf("  [fb row %2d col %2d] %s\n", (y - 32) / 20, (x - 8) / (8 * scale), s);
}

static inline void draw_u32_hex8(int x, int y, unsigned int v, unsigned int c, int scale)
{
	(void)c; (void)scale;
	printf("  [fb row %2d col %2d] %08X\n", (y - 32) / 20, (x - 8) / (8 * scale), v);
}
#endif
