/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Strictly read-only bare-metal Apple A5 H2FMI PPN PIO reader.
 * Contains ONLY read/id/param/power-state opcodes (no program or erase).
 */
#include <stdint.h>
#include <stddef.h>
#include "ppn_ro.h"

#define FMI0_BASE		0x31200000u
#define FMI1_BASE		0x31300000u
#define AIC_TIME_LO		0x3f200020u /* 24 MHz fixed timer (AIC1_TIME_LO) */

#define F_CONFIG		0x00u
#define F_CONTROL		0x04u
#define F_STATUS		0x0cu
#define F_INT_EN		0x10u
#define F_DATA			0x14u
#define F_DMA_STATUS		0x1cu
#define F_PIO			0x34u
#define F_ECC_INIT		0x80014u

#define FMC_OFF			0x40000u
#define C_ON			(FMC_OFF + 0x00u)
#define C_IF_CTRL		(FMC_OFF + 0x08u)
#define C_CE_CTRL		(FMC_OFF + 0x0cu)
#define C_RW_CTRL		(FMC_OFF + 0x10u)
#define C_CMD			(FMC_OFF + 0x14u)
#define C_ADDR0			(FMC_OFF + 0x18u)
#define C_ADDR1			(FMC_OFF + 0x1cu)
#define C_ADDRNUM		(FMC_OFF + 0x20u)
#define C_DATANUM		(FMC_OFF + 0x24u)
#define C_INT_MASK		(FMC_OFF + 0x40u)
#define C_STATUS		(FMC_OFF + 0x44u)
#define C_NAND_STATUS		(FMC_OFF + 0x48u)
#define C_STATUS_MASK		(FMC_OFF + 0x4cu)

#define CONTROL_RX		3u
#define CONTROL_TX		5u
#define CONTROL_STOP		6u
#define PIO_CONFIG_DATA		5u
#define PIO_CONFIG_ID		0u
#define DMA_READY_BITS		0x18u
#define STATUS_DONE		(1u << 1)
#define STATUS_POLL_DONE	(1u << 8)
#define FMI_ALL_EVENTS		0x10fu
#define FMC_ALL_EVENTS		0x31ffffu

#define RW_CMD1			0x01u
#define RW_CMD2			0x02u
#define RW_ADDR			0x08u
#define RW_POLL			0x50u
#define ST_MATCH		0x20u

#define ON_SDR			1u
#define IF_CTRL_TIMING		0x23210u
#define IF_CTRL_LOW_POWER	0xffffu
#define IF_CTRL_POLL_CLEAR	0x100000u

/* Read-only opcode allowlist (NO OP_PROGRAM / OP_ERASE) */
#define OP_RESET		0xffu
#define OP_READ_ID		0x90u
#define OP_SET_FEAT		0xefu
#define OP_FEAT_CONFIRM		0xe7u
#define OP_PARAM		0x92u
#define OP_PARAM_CONFIRM	0x97u
#define OP_READ			0x0au
#define OP_READ_CONFIRM		0x37u
#define OP_DATA_OUT		0x7au
#define OP_END			0x77u
#define OP_RAW_STATUS		0x7d77u

#define ST_READY		0x40u
#define ST_GENERAL_ERR		0x10u
#define PPN_ST_OK		0x40u
#define PPN_ST_REFRESH		0x42u
#define PPN_ST_RETIRED		0x45u
#define PPN_ST_ERASED		0x49u
#define PPN_READ_RETRIES	3u
#define FEAT_POWER_STATE	0x0180u
#define POWER_STATE_ASYNC	2u

static inline uint32_t rd32(uint32_t base, uint32_t off)
{
	return *(volatile uint32_t *)(uintptr_t)(base + off);
}

static inline void wr32(uint32_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(uintptr_t)(base + off) = v;
}

static void udelay(uint32_t us)
{
	uint32_t start = *(volatile uint32_t *)(uintptr_t)AIC_TIME_LO;
	uint32_t ticks = us * 24u;

	while ((uint32_t)(*(volatile uint32_t *)(uintptr_t)AIC_TIME_LO - start) < ticks)
		;
}

static uint32_t g_if_ctrl[2] = { 0, 0 };

static uint32_t bus_base(unsigned int bus)
{
	return bus ? FMI1_BASE : FMI0_BASE;
}

static void clear_events(unsigned int bus)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_INT_MASK, 0);
	wr32(b, F_INT_EN, 0);
	wr32(b, C_STATUS, FMC_ALL_EVENTS);
	wr32(b, F_STATUS, FMI_ALL_EVENTS);
}

static void bus_soft_reset(unsigned int bus)
{
	uint32_t b = bus_base(bus);

	wr32(b, F_CONTROL, CONTROL_STOP);
	wr32(b, C_ON, ON_SDR);
	wr32(b, C_IF_CTRL, g_if_ctrl[bus]);
}

static void ce_select(unsigned int bus)
{
	wr32(bus_base(bus), C_CE_CTRL, 1u);
}

static void ce_deselect(unsigned int bus)
{
	wr32(bus_base(bus), C_CE_CTRL, 0u);
}

static int wait_phase(unsigned int bus, uint32_t bits)
{
	uint32_t b = bus_base(bus);
	uint32_t t = 500000u;

	while ((rd32(b, C_STATUS) & bits) != bits) {
		if (!t--)
			return -1;
	}
	wr32(b, C_STATUS, bits);
	return 0;
}

static int cmd_only(unsigned int bus, uint32_t op)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_CMD, op);
	wr32(b, C_RW_CTRL, RW_CMD1);
	return wait_phase(bus, RW_CMD1);
}

static void set_addr(unsigned int bus, uint32_t addr, unsigned int nbytes)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_ADDR0, addr);
	wr32(b, C_ADDR1, 0);
	wr32(b, C_ADDRNUM, nbytes - 1u);
}

static int cmd_addr(unsigned int bus, uint32_t op, uint32_t addr, unsigned int nbytes)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_CMD, op);
	set_addr(bus, addr, nbytes);
	wr32(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	return wait_phase(bus, RW_CMD1 | RW_ADDR);
}

static int cmd_addr_cmd(unsigned int bus, uint32_t op1, uint32_t op2,
			uint32_t addr, unsigned int nbytes)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_CMD, op1 | (op2 << 8));
	set_addr(bus, addr, nbytes);
	wr32(b, C_RW_CTRL, RW_CMD1 | RW_ADDR | RW_CMD2);
	return wait_phase(bus, RW_CMD1 | RW_ADDR | RW_CMD2);
}

static int poll_wait(unsigned int bus, uint8_t *status)
{
	uint32_t b = bus_base(bus);
	uint32_t start = *(volatile uint32_t *)(uintptr_t)AIC_TIME_LO;
	uint32_t ticks = 2000000u * 24u;

	clear_events(bus);
	wr32(b, C_IF_CTRL, g_if_ctrl[bus] & ~IF_CTRL_POLL_CLEAR);
	wr32(b, C_STATUS_MASK, 0x4040u);
	wr32(b, C_DATANUM, 0);
	wr32(b, C_INT_MASK, ST_MATCH);
	wr32(b, C_RW_CTRL, RW_POLL);
	while (!(rd32(b, F_STATUS) & STATUS_POLL_DONE)) {
		if ((uint32_t)(*(volatile uint32_t *)(uintptr_t)AIC_TIME_LO - start) >= ticks) {
			wr32(b, C_RW_CTRL, 0);
			wr32(b, C_IF_CTRL, g_if_ctrl[bus]);
			return -1;
		}
	}
	*status = (uint8_t)rd32(b, C_NAND_STATUS);
	wr32(b, F_STATUS, STATUS_POLL_DONE);
	wr32(b, C_RW_CTRL, 0);
	wr32(b, C_IF_CTRL, g_if_ctrl[bus]);
	return 0;
}

static int op_status(unsigned int bus, uint8_t *st)
{
	uint32_t b = bus_base(bus);

	wr32(b, C_CMD, OP_RAW_STATUS);
	wr32(b, C_RW_CTRL, RW_CMD1 | RW_CMD2);
	if (wait_phase(bus, RW_CMD1 | RW_CMD2))
		return -1;
	return poll_wait(bus, st);
}

static int wait_fifo(unsigned int bus)
{
	uint32_t b = bus_base(bus);
	uint32_t t = 500000u;

	while (!(rd32(b, F_DMA_STATUS) & DMA_READY_BITS)) {
		if (!t--)
			return -1;
	}
	return 0;
}

static int rx_burst(unsigned int bus, uint8_t *buf, unsigned int n)
{
	uint32_t b = bus_base(bus);
	uint32_t *dst = (uint32_t *)buf;
	unsigned int words = n / 4u;

	wr32(b, F_CONFIG, PIO_CONFIG_DATA);
	wr32(b, F_PIO, ((n << 8) & 0x7fc00u) | 1u);
	wr32(b, F_CONTROL, CONTROL_RX);
	if (wait_fifo(bus))
		return -1;
	while (words--)
		*dst++ = rd32(b, F_DATA);
	return 0;
}

static int tx_word(unsigned int bus, uint32_t word)
{
	uint32_t b = bus_base(bus);
	uint32_t t = 500000u;

	wr32(b, F_CONFIG, PIO_CONFIG_DATA);
	wr32(b, F_PIO, ((4u << 8) & 0x7fc00u) | 1u);
	wr32(b, F_CONTROL, CONTROL_TX);
	if (wait_fifo(bus))
		return -1;
	wr32(b, F_DATA, word);
	while (!(rd32(b, F_STATUS) & STATUS_DONE)) {
		if (!t--)
			return -1;
	}
	wr32(b, F_STATUS, STATUS_DONE);
	return 0;
}

static int rx_unit(unsigned int bus, uint32_t *data, uint32_t *meta)
{
	uint32_t b = bus_base(bus);
	unsigned int i;

	clear_events(bus);
	wr32(b, F_CONFIG, PIO_CONFIG_DATA);
	wr32(b, F_PIO, (1028u << 8) | 4u);
	wr32(b, F_CONTROL, CONTROL_RX);

	if (wait_fifo(bus))
		return -1;
	for (i = 0; i < 256; i++)
		*data++ = rd32(b, F_DATA);
	*meta++ = rd32(b, F_DATA);

	if (wait_fifo(bus))
		return -1;
	for (i = 0; i < 3; i++)
		*meta++ = rd32(b, F_DATA);
	for (i = 0; i < 254; i++)
		*data++ = rd32(b, F_DATA);

	if (wait_fifo(bus))
		return -1;
	for (i = 0; i < 257; i++)
		*data++ = rd32(b, F_DATA);

	if (wait_fifo(bus))
		return -1;
	for (i = 0; i < 257; i++)
		*data++ = rd32(b, F_DATA);
	return 0;
}

static int read_id(unsigned int bus, uint8_t id[8])
{
	uint32_t b = bus_base(bus);
	uint32_t *p = (uint32_t *)id;
	uint32_t t = 500000u;
	int ret = 0;

	ce_select(bus);
	clear_events(bus);
	wr32(b, C_CMD, OP_READ_ID);
	set_addr(bus, 0, 1);
	wr32(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	if (wait_phase(bus, RW_CMD1 | RW_ADDR)) {
		ret = -1;
		goto out;
	}
	wr32(b, F_CONFIG, PIO_CONFIG_ID);
	wr32(b, F_PIO, (8u << 8) | 1u);
	wr32(b, F_CONTROL, CONTROL_RX);
	while (!(rd32(b, F_STATUS) & STATUS_DONE)) {
		if (!t--) {
			ret = -1;
			goto out;
		}
	}
	p[0] = rd32(b, F_DATA);
	p[1] = rd32(b, F_DATA);
out:
	ce_deselect(bus);
	bus_soft_reset(bus);
	return ret;
}

static int set_power_async(unsigned int bus)
{
	uint8_t st = 0;
	int ret;

	ce_select(bus);
	wr32(bus_base(bus), F_CONTROL, CONTROL_STOP);
	ret = cmd_addr(bus, OP_SET_FEAT, FEAT_POWER_STATE, 2);
	if (!ret) {
		clear_events(bus);
		ret = tx_word(bus, POWER_STATE_ASYNC);
	}
	if (!ret)
		ret = cmd_only(bus, OP_FEAT_CONFIRM);
	if (!ret)
		ret = op_status(bus, &st);
	if (!ret && st != ST_READY)
		ret = -1;
	if (!ret)
		ret = cmd_only(bus, OP_END);
	wr32(bus_base(bus), F_CONTROL, CONTROL_STOP);
	ce_deselect(bus);
	bus_soft_reset(bus);
	return ret;
}

int ppn_ro_init(struct ppn_ro_geo *geo)
{
	/* read as uint32_t below and by read_id(): must be word aligned */
	uint8_t id[8] __attribute__((aligned(4)));
	uint8_t param[512] __attribute__((aligned(4)));
	uint8_t st = 0;
	unsigned int n;

	for (n = 0; n < 2; n++) {
		g_if_ctrl[n] = 0;
		bus_soft_reset(n);
		wr32(bus_base(n), F_ECC_INIT, 0);
	}
	for (n = 0; n < 2; n++) {
		ce_select(n);
		udelay(10);
		if (cmd_only(n, OP_RESET)) {
			ce_deselect(n);
			return -1;
		}
		ce_deselect(n);
		udelay(50000);
		g_if_ctrl[n] = IF_CTRL_LOW_POWER;
		wr32(bus_base(n), C_IF_CTRL, g_if_ctrl[n]);
		if (read_id(n, id) || id[0] != 'P' || id[1] != 'P' || id[2] != 'N')
			return -2;
	}

	/* Read PPN Device Info on bus 0 */
	ce_select(0);
	clear_events(0);
	if (cmd_addr_cmd(0, OP_PARAM, OP_PARAM_CONFIRM, 0, 1)) {
		ce_deselect(0);
		return -0x31;
	}
	if (op_status(0, &st)) {
		ce_deselect(0);
		return -0x32;
	}
	if (st != ST_READY) {
		ce_deselect(0);
		return -(int)(0x3300 | st);
	}
	if (cmd_only(0, OP_DATA_OUT) || rx_burst(0, param, 512) || cmd_only(0, OP_END)) {
		ce_deselect(0);
		return -0x34;
	}
	ce_deselect(0);
	if (param[0] != 'P' || param[1] != 'P' || param[2] != 'N')
		return -0x35;

	geo->blocks     = *(const uint32_t *)(param + 0x18);
	geo->slc_pages  = *(const uint32_t *)(param + 0x24);
	geo->cau_bits   = *(const uint32_t *)(param + 0x14);
	geo->block_bits = *(const uint32_t *)(param + 0x1c);
	geo->page_bits  = *(const uint32_t *)(param + 0x28);

	for (n = 0; n < 2; n++) {
		if (set_power_async(n))
			return -(int)(0x40 + n);
	}
	for (n = 0; n < 2; n++) {
		g_if_ctrl[n] = IF_CTRL_TIMING;
		wr32(bus_base(n), C_IF_CTRL, IF_CTRL_TIMING);
	}
	return 0;
}

static int ppn_ro_read_slc_page_once(const struct ppn_ro_geo *geo, unsigned int bank,
				     unsigned int block, unsigned int page, void *dst_16k)
{
	unsigned int bus = bank & 1u;
	unsigned int cau = bank >> 1;
	uint32_t b = bus_base(bus);
	uint32_t cau_shift = geo->page_bits + geo->block_bits;
	uint32_t row = page | (block << geo->page_bits) | (cau << cau_shift) |
		       (1u << (cau_shift + geo->cau_bits));
	uint32_t meta[4];
	uint32_t *out = (uint32_t *)dst_16k;
	uint8_t st = 0;
	unsigned int u;
	int rc = PPN_ERR_IO;

	bus_soft_reset(bus);
	ce_select(bus);
	clear_events(bus);

	wr32(b, C_CMD, OP_READ | (OP_READ_CONFIRM << 8));
	wr32(b, C_ADDR0, 16448u);
	wr32(b, C_ADDR1, row);
	wr32(b, C_ADDRNUM, 7u);
	wr32(b, C_RW_CTRL, RW_CMD1 | RW_ADDR | RW_CMD2);
	if (wait_phase(bus, RW_CMD1 | RW_ADDR | RW_CMD2))
		goto err;

	if (op_status(bus, &st))
		goto err;
	if (st == PPN_ST_ERASED) {
		rc = PPN_ERR_ERASED;
		goto err;
	}
	if (st == PPN_ST_RETIRED) {
		rc = PPN_ERR_RETIRED;
		goto err;
	}
	if (st != PPN_ST_OK && st != PPN_ST_REFRESH)
		goto err;

	if (cmd_only(bus, OP_DATA_OUT))
		goto err;

	for (u = 0; u < 4; u++) {
		if (rx_unit(bus, out + u * 1024u, meta))
			goto err;
	}

	wr32(b, F_CONTROL, CONTROL_STOP);
	cmd_only(bus, OP_END);
	ce_deselect(bus);
	bus_soft_reset(bus);
	return (st == PPN_ST_REFRESH) ? 1 : 0;

err:
	wr32(b, F_CONTROL, CONTROL_STOP);
	ce_deselect(bus);
	bus_soft_reset(bus);
	return rc;
}

int ppn_ro_read_slc_page(const struct ppn_ro_geo *geo, unsigned int bank,
			 unsigned int block, unsigned int page, void *dst_16k)
{
	unsigned int attempt;
	int rc = PPN_ERR_IO;

	if (!geo || bank >= 4u || block >= geo->blocks || page >= geo->slc_pages)
		return PPN_ERR_RANGE;

	for (attempt = 0; attempt < PPN_READ_RETRIES; attempt++) {
		rc = ppn_ro_read_slc_page_once(geo, bank, block, page, dst_16k);
		if (rc >= 0 || rc == PPN_ERR_ERASED || rc == PPN_ERR_RETIRED)
			return rc;
	}
	return rc;
}
