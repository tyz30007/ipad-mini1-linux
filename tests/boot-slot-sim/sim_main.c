/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Boot-slot simulator: runs the REAL stage1_main() (m1n1-stage1/stage1.c,
 * built for the host) against fake_ppn.c and an image of /dev/mtd1.
 *
 *   sim MTD1_IMAGE ZIMAGE_A [ZIMAGE_B]
 *
 * Prints the framebuffer text (via stub/fb_text8.h) and one result line:
 *   RESULT BOOT:A      stage1 would jump to Linux with zImage A in RAM
 *   RESULT BOOT:B      ... with zImage B
 *   RESULT BOOT:OTHER  ... with some other kernel image
 *   RESULT PARK        stage1 returned 0 (start.S parks, message on screen)
 * A crash (signal) is a failure of its own: the caller checks the exit code.
 *
 * Physical RAM 0x80000000-0x8a000000 (zImage/DTB/overlay/scratch/stack
 * addresses used by stage1.c) is mapped at the same host address.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

extern uint32_t stage1_main(void);
extern const uint8_t *g_img;
extern size_t g_img_len;
extern unsigned long g_reads, g_bad_addr;

static int same(const char *p)
{
	static uint8_t b[16 << 20];
	FILE *f = fopen(p, "rb");
	size_t n;

	if (!f)
		return 0;
	n = fread(b, 1, sizeof(b), f);
	fclose(f);
	return memcmp((void *)0x80008000u, b, n) == 0 && ((uint8_t *)0x80008000u)[n] == 0;
}

int main(int argc, char **argv)
{
	void *ram;
	struct stat st;
	uint32_t ret;
	const char *who;
	int fd;

	if (argc < 3) {
		fprintf(stderr, "usage: %s MTD1_IMAGE ZIMAGE_A [ZIMAGE_B]\n", argv[0]);
		return 2;
	}
	ram = mmap((void *)0x80000000u, 0x0A000000u, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (ram == MAP_FAILED || ram != (void *)0x80000000u) {
		perror("mmap 0x80000000");
		return 2;
	}
	memset(ram, 0xd0, 0x0A000000u);
	fd = open(argv[1], O_RDONLY);
	if (fd < 0 || fstat(fd, &st) < 0) {
		perror(argv[1]);
		return 2;
	}
	g_img_len = (size_t)st.st_size;
	g_img = mmap(NULL, g_img_len, PROT_READ, MAP_PRIVATE, fd, 0);
	if (g_img == MAP_FAILED) {
		perror("mmap image");
		return 2;
	}

	setvbuf(stdout, NULL, _IONBF, 0);
	ret = stage1_main();
	if (!ret)
		who = "PARK";
	else if (same(argv[2]))
		who = "BOOT:A";
	else if (argc > 3 && same(argv[3]))
		who = "BOOT:B";
	else
		who = "BOOT:OTHER";
	printf("RESULT %s reads=%lu foreign=%lu\n", who, g_reads, g_bad_addr);
	return 0;
}
