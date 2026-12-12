/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PPN_RO_H_
#define _PPN_RO_H_

#include <stdint.h>

struct ppn_ro_geo {
	uint32_t blocks;
	uint32_t slc_pages;
	uint32_t cau_bits;
	uint32_t block_bits;
	uint32_t page_bits;
};

int ppn_ro_init(struct ppn_ro_geo *geo);
int ppn_ro_read_slc_page(const struct ppn_ro_geo *geo, unsigned int bank,
			 unsigned int block, unsigned int page, void *dst_16k);

#endif
