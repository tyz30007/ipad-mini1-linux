// SPDX-License-Identifier: GPL-2.0
/*
 * Sector-level data path.
 *
 * Writes are staged in a one-page write buffer per stream (user, GC). A
 * sector rewritten while still staged is overwritten in place. When a page is
 * full (or on flush) it is programmed, and only then are its (lba -> ppa)
 * mappings applied and logged, so a log page can never refer to data that
 * is not on flash yet. A program failure retires the block and simply
 * re-programs the same buffer elsewhere: no mapping pointed at it yet.
 *
 * Each data block keeps its last page for a summary (lba of every slot)
 * written when the block fills; GC reads it to find what to move.
 *
 * Reads check the staging buffer, then memdelta, then the tree; unmapped
 * sectors read as zeroes. Data is read into a DMA bounce page and copied out,
 * so the caller's buffer may be a kmap_local_page() of a HIGHMEM bio page.
 */
#include "ftl_core.h"

static int stream_find(const struct ftl_stream *s, u32 lba)
{
	u32 i;

	for (i = 0; i < s->nslots; i++)
		if (s->slot[i].lba == lba)
			return i;
	return -1;
}

bool ftl_stream_pending(const struct ftl *ftl)
{
	int i;

	for (i = 0; i < FTL_NR_STREAMS; i++)
		if (ftl->st[i].nslots)
			return true;
	return false;
}

bool ftl_need_commit(const struct ftl *ftl)
{
	return ftl->md.n >= ftl->md_hiwat || ftl->log.need_commit ||
	       ftl->log.nblocks >= ftl->par.log_max_blocks;
}

/* Last page of a full data block: the reverse map GC uses. */
static void stream_close_block(struct ftl *ftl, int sid)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 n = (g->ppb - 1) * g->spp, i;
	u8 *pg = ftl->pg_a;

	memset(pg, 0, g->page_size);
	ftl_hdr_init(ftl, pg, FTL_MAGIC_SUM, ftl->sb_seq, s->blk, n, sid);
	for (i = 0; i < n; i++)
		put_unaligned_le32(s->p2l[i], pg + FTL_HDR_SIZE + 4 * i);
	ftl_hdr_seal(ftl, pg);
	if (ftl_nand_prog(ftl, ftl_blk_page(ftl, s->blk, g->ppb - 1), pg) < 0) {
		/* data is intact; GC falls back to a tree walk for this block */
		ftl->stats.prog_fail++;
		ftl->bi[s->blk].flags |= FTL_BF_RETIRE;
	} else {
		ftl->stats.prog_sum++;
	}
	ftl->bi[s->blk].state = FTL_BS_CLOSED;
	s->blk = FTL_BLK_NONE;
}

/*
 * User data may not dip into the reserve; GC copies may. GC itself never runs
 * from here: ftl_user_space() makes room before the user stream programs, so
 * the call graph has no stream_program -> GC -> stream_program cycle. The
 * wear-levelling stream takes the most worn free block: what it carries is
 * cold, so that block gets to rest.
 */
static int stream_open_block(struct ftl *ftl, int sid)
{
	struct ftl_stream *s = &ftl->st[sid];
	u32 i, n = (ftl->geo.ppb - 1) * ftl->geo.spp;
	int ret;

	if (sid == FTL_ST_WL)
		ret = ftl_blk_alloc_worn(ftl, FTL_BS_OPEN, FTL_BK_DATA, true, &s->blk);
	else
		ret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_DATA,
				    sid != FTL_ST_USER, &s->blk);
	if (ret) {
		s->blk = FTL_BLK_NONE;
		return ret;
	}
	s->next_page = 0;
	for (i = 0; i < n; i++)
		s->p2l[i] = FTL_LBA_NONE;
	return 0;
}

/* Program the staged page and apply its mappings. */
int ftl_stream_program(struct ftl *ftl, int sid)
{
	struct ftl_stream *s = &ftl->st[sid];
	const struct ftl_geo *g = &ftl->geo;
	u32 i, page, tries = 0;
	int ret;

	if (!s->nslots)
		return 0;
	if (ftl->ro)
		return -EROFS;
	if (ftl_need_commit(ftl)) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	for (i = s->nslots; i < g->spp; i++)
		memset(s->buf + i * g->sec_size, 0, g->sec_size);

	for (;;) {
		if (s->blk == FTL_BLK_NONE || s->next_page >= g->ppb - 1) {
			if (s->blk != FTL_BLK_NONE)
				stream_close_block(ftl, sid);
			ret = stream_open_block(ftl, sid);
			if (ret)
				return ret;
		}
		page = ftl_blk_page(ftl, s->blk, s->next_page);
		ret = ftl_nand_prog(ftl, page, s->buf);
		if (ret >= 0)
			break;
		ftl->stats.prog_fail++;
		ftl->bi[s->blk].flags |= FTL_BF_RETIRE;
		ftl->bi[s->blk].state = FTL_BS_CLOSED;	/* GC moves what it holds */
		s->blk = FTL_BLK_NONE;
		if (++tries > 4) {
			ftl_set_ro(ftl, ret, "data program");
			return ret;
		}
	}
	if (sid == FTL_ST_USER)
		ftl->stats.prog_data++;
	else
		ftl->stats.prog_gc++;

	for (i = 0; i < s->nslots; i++) {
		u32 lba = s->slot[i].lba;
		u32 ppa = ftl_page_ppa(ftl, page) | i;
		u32 idx = s->next_page * g->spp + i;

		if (sid != FTL_ST_USER) {
			u32 cur;

			/* a newer write or trim since GC read it wins */
			ret = ftl_map_lookup(ftl, lba, &cur);
			if (ret)
				goto fail;
			if (cur != s->slot[i].old_ppa)
				continue;
		}
		ret = ftl_map_update(ftl, lba, ppa, FTL_D_PUT, true);
		if (ret)
			goto fail;
		s->p2l[idx] = lba;
	}
	s->next_page++;
	s->nslots = 0;
	return 0;
fail:
	/* data is on flash but not mapped: the volume can no longer be trusted */
	ftl_set_ro(ftl, ret, "mapping update");
	return ret;
}

int ftl_stream_add(struct ftl *ftl, int sid, u32 lba, const void *src,
		   u32 old_ppa)
{
	struct ftl_stream *s = &ftl->st[sid];
	u32 sec = ftl->geo.sec_size;
	int i, ret;

	if (sid == FTL_ST_USER) {
		i = stream_find(s, lba);
		if (i >= 0) {
			memcpy(s->buf + i * sec, src, sec);	/* coalesce */
			return 0;
		}
	}
	if (s->nslots == ftl->geo.spp) {
		ret = ftl_stream_program(ftl, sid);
		if (ret)
			return ret;
	}
	i = s->nslots++;
	s->slot[i].lba = lba;
	s->slot[i].old_ppa = old_ppa;
	memcpy(s->buf + i * sec, src, sec);
	if (s->nslots == ftl->geo.spp)
		return ftl_stream_program(ftl, sid);
	return 0;
}

/* ---- block-layer facing entry points (ftl->lock held) --------------------- */

/*
 * Before anything may program the user stream: if that program could need a
 * fresh block, run GC first until one can be taken without the reserve.
 */
static int ftl_user_space(struct ftl *ftl)
{
	const struct ftl_stream *s = &ftl->st[FTL_ST_USER];

	if (s->blk != FTL_BLK_NONE && s->next_page < ftl->geo.ppb - 1)
		return 0;
	return ftl_ensure_free(ftl);
}

int ftl_write_sector(struct ftl *ftl, u32 lba, const void *src)
{
	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (lba >= ftl->user_sectors)
		return -EINVAL;
	ftl->stats.user_writes++;
	if (ftl->st[FTL_ST_USER].nslots + 1 >= ftl->geo.spp) {
		int ret = ftl_user_space(ftl);	/* this add programs a page */

		if (ret)
			return ret;
	}
	return ftl_stream_add(ftl, FTL_ST_USER, lba, src, FTL_PPA_NONE);
}

int ftl_read_sector(struct ftl *ftl, u32 lba, void *dst)
{
	const struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	u32 sec = ftl->geo.sec_size, ppa;
	int i, ret;

	lockdep_assert_held(&ftl->lock);
	if (lba >= ftl->user_sectors)
		return -EINVAL;
	ftl->stats.user_reads++;
	i = stream_find(s, lba);
	if (i >= 0) {
		memcpy(dst, s->buf + i * sec, sec);
		return 0;
	}
	ret = ftl_map_lookup(ftl, lba, &ppa);
	if (ret)
		return ret;
	if (ppa == FTL_PPA_NONE) {
		memset(dst, 0, sec);
		return 0;
	}
	ret = ftl_nand_read(ftl, ftl_ppa_page(ftl, ppa),
			    ftl_ppa_slot(ftl, ppa) * sec, ftl->pg_b, sec);
	if (ret < 0)
		return -EIO;
	memcpy(dst, ftl->pg_b, sec);
	return 0;
}

int ftl_trim(struct ftl *ftl, u32 lba, u32 n)
{
	struct ftl_stream *s = &ftl->st[FTL_ST_USER];
	u32 sec = ftl->geo.sec_size, end, cur;
	int i, ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (lba >= ftl->user_sectors || n > ftl->user_sectors - lba)
		return -EINVAL;
	for (end = lba + n; lba < end; lba++) {
		ftl->stats.user_trims++;
		i = stream_find(s, lba);
		if (i >= 0) {
			/* drop the staged copy, keep the buffer packed */
			s->nslots--;
			if ((u32)i != s->nslots) {
				s->slot[i] = s->slot[s->nslots];
				memcpy(s->buf + i * sec, s->buf + s->nslots * sec, sec);
			}
		}
		ret = ftl_map_lookup(ftl, lba, &cur);
		if (ret)
			return ret;
		if (cur == FTL_PPA_NONE)
			continue;
		if (ftl_need_commit(ftl)) {
			ret = ftl_commit(ftl);
			if (ret)
				return ret;
		}
		ret = ftl_map_update(ftl, lba, FTL_PPA_NONE, FTL_D_TRIM, true);
		if (ret)
			return ret;
	}
	return 0;
}

/* REQ_PREFLUSH / FUA: everything written so far becomes durable. */
int ftl_flush(struct ftl *ftl)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return ftl->ro_err ? ftl->ro_err : -EROFS;
	ftl->stats.flushes++;
	if (ftl->st[FTL_ST_USER].nslots) {
		ret = ftl_user_space(ftl);
		if (ret)
			return ret;
		ret = ftl_stream_program(ftl, FTL_ST_USER);
		if (ret)
			return ret;
	}
	if (ftl->log.need_commit)
		return ftl_commit(ftl);
	if (!ftl->log.nent)
		return 0;	/* nothing new since the last sync */
	ret = ftl_log_append(ftl, FTL_D_BARRIER, 0, 0, ++ftl->epoch);
	if (ret)
		return ret;
	return ftl_log_sync(ftl);
}

/*
 * Background work (flush worker): commit at the watermarks, keep the free
 * pool above the reserve, relocate scrub/retired blocks, and static wear
 * levelling: when idle, and every FTL_WL_INTERVAL erases while busy (a
 * device that is never idle must not let cold data pin its blocks). Bounded
 * work per call.
 */
int ftl_maintain(struct ftl *ftl, bool idle)
{
	u32 b, rounds;
	int ret = 0;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro || !ftl->mounted)
		return 0;
	if (ftl_need_commit(ftl)) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	for (rounds = 0; rounds < 2 && ftl->nfree <= ftl->reserve + 4; rounds++) {
		ret = ftl_gc_one(ftl);
		if (ret)
			return ret == -ENOSPC ? 0 : ret;
	}
	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_CLOSED &&
		    (ftl->bi[b].flags & (FTL_BF_SCRUB | FTL_BF_RETIRE)) &&
		    !(ftl->bi[b].flags & FTL_BF_NOGC)) {
			ret = ftl_gc_block(ftl, b);
			break;
		}
	}
	if (!ret && (idle || ftl->wl_erases >= FTL_WL_INTERVAL)) {
		ftl->wl_erases = 0;
		ret = ftl_wear_level(ftl, ftl->par.wl_spread);
	}
	return ret;
}
