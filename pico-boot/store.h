/* The store's on-flash layout, shared by store_test.c and pico-store.py (keep in step). */
#ifndef P105_STORE_H
#define P105_STORE_H
#include <stdint.h>

#define STORE_FLASH_OFFSET	0x00100000u		/* 1 MiB into the flash */
#define STORE_XIP_BASE		(0x10000000u + STORE_FLASH_OFFSET)
#define STORE_MAGIC		"P105BOOT"
#define STORE_VERSION		1u
#define STORE_MAX_ITEMS		8
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES	(16u * 1024u * 1024u)
#endif
#define STORE_MAX_TOTAL		(PICO_FLASH_SIZE_BYTES - STORE_FLASH_OFFSET)

/* Little-endian, 4096-byte header block, then the items, each 4 KiB aligned. */
struct store_item {
	char name[24];			/* NUL-padded: "ibss", "ibec", "bundle", "loader" */
	uint32_t offset;		/* from the store base */
	uint32_t size;
	uint8_t sha256[32];
};					/* 64 bytes */

struct store_header {
	char magic[8];
	uint32_t version;
	uint32_t count;
	uint32_t total;			/* bytes from the base, header included */
	uint32_t hdr_crc32;		/* CRC-32 (zlib) of this struct with this field 0 */
	char label[40];			/* free text, e.g. the build date */
	struct store_item item[STORE_MAX_ITEMS];
};					/* 64 + 8*64 = 576 bytes */

#endif
