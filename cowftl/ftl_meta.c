// SPDX-License-Identifier: GPL-2.0
/*
 * Space management, ping-pong superblock commit, mount and
 * crash recovery, garbage collection.
 *
 * Durable state = newest valid superblock (root_ppa, committed_epoch, log
 * tail) + the delta log chain behind its tail. A commit makes RAM durable in
 * this order: sweep memdelta into new CoW nodes, write the erase-count (EC)
 * table pages, then append one superblock page to the current anchor block.
 * The anchors are the first two good blocks of 0..7; when one fills, the
 * other is erased and used (ping-pong), and the first commit after every
 * mount always switches anchors so nothing is ever appended behind a page
 * that might be torn.
 *
 * Nothing about free space is persisted. Mount replays the log into
 * memdelta, then walks the committed tree once, counting live node pages and
 * every leaf entry memdelta does not override, adds the replayed PUTs, treats
 * every block with no live content as free, and commits once (fresh log
 * block, other anchor). A block that was open
 * when power failed is simply closed: it is never programmed again before an
 * erase.
 *
 * Erase safety: a data block is released only after the log entries that
 * emptied it are durable, and a node block only after the commit that
 * superseded its nodes. Released blocks are erased when they are allocated.
 */
#include "ftl_core.h"

/* ---- page headers --------------------------------------------------------- */

static u32 crc_page(const u8 *pg, u32 page_size)
{
	static const u8 zero[4];
	u32 c;

	c = crc32_le(~0U, pg, FTL_H_CRC);
	c = crc32_le(c, zero, sizeof(zero));
	c = crc32_le(c, pg + FTL_H_CRC + 4, page_size - FTL_H_CRC - 4);
	return ~c;
}

static u32 page_crc(const struct ftl *ftl, const u8 *pg)
{
	return crc_page(pg, ftl->geo.page_size);
}

void ftl_hdr_init(const struct ftl *ftl, u8 *pg, u32 magic, u64 seq,
		  u32 w0, u32 w1, u32 w2)
{
	put_unaligned_le32(magic, pg + FTL_H_MAGIC);
	put_unaligned_le32(0, pg + FTL_H_CRC);
	put_unaligned_le32(ftl->vol_id, pg + FTL_H_VOL);
	put_unaligned_le32(w0, pg + FTL_H_W0);
	put_unaligned_le64(seq, pg + FTL_H_SEQ);
	put_unaligned_le32(w1, pg + FTL_H_W1);
	put_unaligned_le32(w2, pg + FTL_H_W2);
}

void ftl_hdr_seal(const struct ftl *ftl, u8 *pg)
{
	put_unaligned_le32(page_crc(ftl, pg), pg + FTL_H_CRC);
}

static bool hdr_valid(const struct ftl *ftl, const u8 *pg, u32 magic,
		      bool check_vol)
{
	if (get_unaligned_le32(pg + FTL_H_MAGIC) != magic)
		return false;
	if (check_vol && get_unaligned_le32(pg + FTL_H_VOL) != ftl->vol_id)
		return false;
	return get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);
}

bool ftl_hdr_check(const struct ftl *ftl, const u8 *pg, u32 magic)
{
	return hdr_valid(ftl, pg, magic, true);
}

/* ---- raw page layer wrappers ---------------------------------------------- */

int ftl_nand_read(struct ftl *ftl, u32 page, u32 off, void *buf, u32 len)
{
	int ret;

	if (!ftl_dma_ok(buf, len) || off + len > ftl->geo.page_size)
		return -EINVAL;
	ret = ftl->ops->read(ftl->ctx, page, off, buf, len);
	ftl->stats.reads++;
	if (ret > 0) {
		u32 blk = page / ftl->geo.ppb;

		if (!(ftl->bi[blk].flags & FTL_BF_SCRUB)) {
			ftl->bi[blk].flags |= FTL_BF_SCRUB;
			ftl->stats.scrub_marks++;
		}
		ret = 0;
	}
	return ret;
}

int ftl_nand_prog(struct ftl *ftl, u32 page, const void *buf)
{
	if (!ftl_dma_ok(buf, ftl->geo.page_size))
		return -EINVAL;
	return ftl->ops->prog(ftl->ctx, page, buf);
}

int ftl_nand_erase(struct ftl *ftl, u32 blk)
{
	int ret;

	ftl_nc_invalidate_blk(ftl, blk);
	ret = ftl->ops->erase(ftl->ctx, blk);
	ftl->stats.erases++;
	ftl->bi[blk].ec++;
	ftl->wl_erases++;
	return ret;
}

void ftl_set_ro(struct ftl *ftl, int err, const char *why)
{
	if (ftl->ro)
		return;
	pr_err("going read-only after %s failure (%d)\n", why, err);
	ftl->ro = true;
	ftl->ro_err = err;
}

/* ---- blocks ----------------------------------------------------------------- */

static void blk_mark_bad(struct ftl *ftl, u32 blk)
{
	if (ftl->ops->markbad)
		ftl->ops->markbad(ftl->ctx, blk);
	ftl->bi[blk].state = FTL_BS_BAD;
	ftl->bi[blk].kind = FTL_BK_NONE;
	ftl->bi[blk].valid = 0;
	pr_warn("block %u marked bad\n", blk);
}

/*
 * Allocate (and erase) a free block: the least worn one, or with @worn the
 * most worn one (static wear levelling parks cold data there, so the block
 * rests while the rest of the pool catches up).
 *
 * A failed erase only makes the block a suspect. It is marked bad on flash
 * once a later erase succeeds, which shows the device itself works. Three
 * failures in a row are the device or controller (e.g. wedged until a
 * reset), not the blocks: go read-only and mark nothing, so a controller
 * fault never turns good blocks bad for good.
 */
static int blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		     bool worn, u32 *out)
{
	u32 b, best, i, failures = 0, suspect[3];
	int ret;

	for (;;) {
		if (!ftl->nfree ||
		    (!may_use_reserve && ftl->nfree <= ftl->reserve))
			return -ENOSPC;
		best = FTL_BLK_NONE;
		for (b = 0; b < ftl->geo.nblocks; b++) {
			if (ftl->bi[b].state != FTL_BS_FREE)
				continue;
			if (best == FTL_BLK_NONE ||
			    (worn ? ftl->bi[b].ec > ftl->bi[best].ec :
				    ftl->bi[b].ec < ftl->bi[best].ec))
				best = b;
		}
		if (WARN_ON(best == FTL_BLK_NONE))
			return -ENOSPC;
		ftl->nfree--;
		ret = ftl_nand_erase(ftl, best);
		if (ret) {
			ftl->stats.erase_fail++;
			ftl->bi[best].state = FTL_BS_BAD;	/* RAM only, for now */
			suspect[failures++] = best;
			if (failures == ARRAY_SIZE(suspect)) {
				for (i = 0; i < failures; i++) {
					ftl->bi[suspect[i]].state = FTL_BS_FREE;
					ftl->nfree++;
				}
				ftl_set_ro(ftl, ret, "repeated erase");
				return ret;
			}
			continue;
		}
		/* this erase worked, so the earlier failures were the blocks */
		for (i = 0; i < failures; i++)
			blk_mark_bad(ftl, suspect[i]);
		ftl->bi[best].state = state;
		ftl->bi[best].kind = kind;
		ftl->bi[best].valid = 0;
		ftl->bi[best].flags = 0;
		*out = best;
		return 0;
	}
}

int ftl_blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		  u32 *out)
{
	return blk_alloc(ftl, state, kind, may_use_reserve, false, out);
}

int ftl_blk_alloc_worn(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		       u32 *out)
{
	return blk_alloc(ftl, state, kind, may_use_reserve, true, out);
}

void ftl_blk_release(struct ftl *ftl, u32 blk)
{
	struct ftl_blkinfo *bi = &ftl->bi[blk];

	WARN_ON(bi->valid);
	if (bi->flags & FTL_BF_RETIRE) {
		blk_mark_bad(ftl, blk);
		return;
	}
	bi->state = FTL_BS_FREE;
	bi->kind = FTL_BK_NONE;
	bi->valid = 0;
	bi->flags = 0;
	ftl->nfree++;
}

void ftl_valid_inc(struct ftl *ftl, u32 ppa)
{
	ftl->bi[ftl_ppa_blk(ftl, ppa)].valid++;
}

void ftl_valid_dec(struct ftl *ftl, u32 ppa)
{
	struct ftl_blkinfo *bi = &ftl->bi[ftl_ppa_blk(ftl, ppa)];

	if (!WARN_ON(!bi->valid))
		bi->valid--;
}

int ftl_node_page_alloc(struct ftl *ftl, u32 *page)
{
	int ret;

	if (ftl->nst_blk == FTL_BLK_NONE || ftl->nst_next_page >= ftl->geo.ppb) {
		if (ftl->nst_blk != FTL_BLK_NONE)
			ftl->bi[ftl->nst_blk].state = FTL_BS_CLOSED;
		ret = ftl_blk_alloc(ftl, FTL_BS_OPEN, FTL_BK_NODE, true,
				    &ftl->nst_blk);
		if (ret) {
			ftl->nst_blk = FTL_BLK_NONE;
			return ret;
		}
		ftl->nst_next_page = 0;
	}
	*page = ftl_blk_page(ftl, ftl->nst_blk, ftl->nst_next_page++);
	return 0;
}

/* ---- commit --------------------------------------------------------------- */

static u32 ec_per_page(const struct ftl *ftl)
{
	return (ftl->geo.page_size - FTL_HDR_SIZE) / 4;
}

/* Write a metadata page into the node stream (retrying past bad pages). */
static int meta_page_write(struct ftl *ftl, const u8 *pg, u32 *ppa)
{
	u32 page;
	int ret = -EIO, tries;

	for (tries = 0; tries < 4; tries++) {
		ret = ftl_node_page_alloc(ftl, &page);
		if (ret)
			return ret;
		ret = ftl_nand_prog(ftl, page, pg);
		if (ret >= 0) {
			*ppa = ftl_page_ppa(ftl, page);
			ftl_valid_inc(ftl, *ppa);
			return 0;
		}
		ftl->stats.prog_fail++;
		ftl->bi[ftl->nst_blk].flags |= FTL_BF_RETIRE;
		ftl->nst_next_page = ftl->geo.ppb;
	}
	return ret;
}

static int write_ec_pages(struct ftl *ftl, u64 seq)
{
	u32 per = ec_per_page(ftl);
	u32 n = DIV_ROUND_UP(ftl->geo.nblocks, per);
	u32 newp[FTL_MAX_EC_PAGES];
	u32 i, j;
	int ret;

	for (i = 0; i < n; i++) {
		u32 first = i * per;
		u32 cnt = min_t(u32, per, ftl->geo.nblocks - first);
		u8 *pg = ftl->pg_a;

		memset(pg, 0, ftl->geo.page_size);
		ftl_hdr_init(ftl, pg, FTL_MAGIC_EC, seq, first, cnt, 0);
		for (j = 0; j < cnt; j++)
			put_unaligned_le32((ftl->bi[first + j].ec & ~FTL_EC_BAD) |
					   (ftl->bi[first + j].state == FTL_BS_BAD ?
					    FTL_EC_BAD : 0),
					   pg + FTL_HDR_SIZE + 4 * j);
		ftl_hdr_seal(ftl, pg);
		ret = meta_page_write(ftl, pg, &newp[i]);
		if (ret)
			return ret;
		ftl->stats.prog_ec++;
	}
	for (i = 0; i < ftl->nr_ec_pages; i++)
		if (ftl->ec_ppa[i] != FTL_PPA_NONE)
			ftl_valid_dec(ftl, ftl->ec_ppa[i]);
	for (i = 0; i < n; i++)
		ftl->ec_ppa[i] = newp[i];
	ftl->nr_ec_pages = n;
	return 0;
}

static void build_super(struct ftl *ftl, u8 *pg, u64 seq)
{
	const struct ftl_log *l = &ftl->log;
	u32 i;

	memset(pg, 0, ftl->geo.page_size);
	ftl_hdr_init(ftl, pg, FTL_MAGIC_SUPER, seq, FTL_FORMAT_VERSION, 0, 0);
	put_unaligned_le32(ftl->geo.page_size, pg + FTL_SB_PAGE_SIZE);
	put_unaligned_le32(ftl->geo.ppb, pg + FTL_SB_PPB);
	put_unaligned_le32(ftl->geo.nblocks, pg + FTL_SB_NBLOCKS);
	put_unaligned_le32(ftl->geo.sec_size, pg + FTL_SB_SEC_SIZE);
	put_unaligned_le32(ftl->user_sectors, pg + FTL_SB_USER_SECTORS);
	put_unaligned_le32(ftl->root, pg + FTL_SB_ROOT);
	put_unaligned_le32(ftl->depth, pg + FTL_SB_DEPTH);
	put_unaligned_le32(ftl->node_cap, pg + FTL_SB_NODE_CAP);
	put_unaligned_le64(ftl->epoch, pg + FTL_SB_COMMITTED);
	put_unaligned_le32(ftl_log_tail_ppa(ftl), pg + FTL_SB_LOG_TAIL);
	put_unaligned_le32(l->next_blk, pg + FTL_SB_LOG_NEXT_BLK);
	put_unaligned_le64(l->seq, pg + FTL_SB_LOG_TAIL_SEQ);
	put_unaligned_le32(l->prev_ppa, pg + FTL_SB_LOG_TAIL_PREV);
	put_unaligned_le32(ftl->anchor[0], pg + FTL_SB_ANCHOR0);
	put_unaligned_le32(ftl->anchor[1], pg + FTL_SB_ANCHOR1);
	put_unaligned_le32(ftl->nr_ec_pages, pg + FTL_SB_NR_EC);
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		put_unaligned_le32(i < ftl->nr_ec_pages ? ftl->ec_ppa[i] : FTL_PPA_NONE,
				   pg + FTL_SB_EC_PPA + 4 * i);
	ftl_hdr_seal(ftl, pg);
}

/*
 * Erase the other anchor now if the current one is full, so that erase is in
 * the EC table this commit writes (write_super would do it after the table).
 * The current anchor keeps the newest valid superblock until the new one is
 * programmed, so a cut in between finds that one, as before. On failure
 * write_super retries the erase.
 */
static void prepare_anchor(struct ftl *ftl)
{
	u32 other = ftl->sb_cur ^ 1;

	if (ftl->sb_next_page < ftl->geo.ppb)
		return;
	if (ftl_nand_erase(ftl, ftl->anchor[other]))
		return;
	ftl->sb_cur = other;
	ftl->sb_next_page = 0;
}

/* Append the superblock to the current anchor; switch anchors when full. */
static int write_super(struct ftl *ftl, u64 seq)
{
	u32 page;
	int ret = -EIO, tries;

	build_super(ftl, ftl->pg_a, seq);
	for (tries = 0; tries < 3; tries++) {
		if (ftl->sb_next_page >= ftl->geo.ppb) {
			u32 other = ftl->sb_cur ^ 1;

			/* the current anchor still holds the newest valid copy */
			ret = ftl_nand_erase(ftl, ftl->anchor[other]);
			if (ret)
				continue;
			ftl->sb_cur = other;
			ftl->sb_next_page = 0;
		}
		page = ftl_blk_page(ftl, ftl->anchor[ftl->sb_cur],
				    ftl->sb_next_page++);
		ret = ftl_nand_prog(ftl, page, ftl->pg_a);
		if (ret >= 0) {
			ftl->sb_ppa = ftl_page_ppa(ftl, page);
			ftl->stats.prog_super++;
			return 0;
		}
		ftl->stats.prog_fail++;
		ftl->sb_next_page = ftl->geo.ppb;
	}
	return ret;
}

/*
 * Make everything in memdelta durable: batched CoW sweep, EC table, then the
 * superblock. Pending (unwritten) log entries are dropped: the tree now holds
 * them. On any failure the volume goes read-only with RAM still consistent
 * (root only changes once the whole sweep succeeded, memdelta is kept).
 */
int ftl_commit(struct ftl *ftl)
{
	u64 seq = ftl->sb_seq + 1;
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;

	ftl->log.nent = 0;
	memset(ftl->log.buf, 0, ftl->geo.page_size);
	if (ftl->log.next_blk == FTL_BLK_NONE) {
		ret = ftl_blk_alloc(ftl, FTL_BS_LOG, FTL_BK_NONE, true,
				    &ftl->log.next_blk);
		if (ret)
			goto fail;
	}

	ftl_md_sort(&ftl->md);
	ret = ftl_btree_flush(ftl, ftl->md.ent, ftl->md.n, seq);
	if (ret)
		goto fail;
	prepare_anchor(ftl);
	ret = write_ec_pages(ftl, seq);
	if (ret)
		goto fail;
	ret = write_super(ftl, seq);
	if (ret)
		goto fail;

	ftl->sb_seq = seq;
	ftl->committed_epoch = ftl->epoch;
	ftl_md_reset(&ftl->md);
	ftl_log_after_commit(ftl);
	ftl->log.need_ckpt_ref = true;
	ftl->stats.commits++;
	return 0;
fail:
	ftl_set_ro(ftl, ret, "commit");
	return ret;
}

/* ---- sizing ----------------------------------------------------------------- */

/*
 * Exported size: what is left after the anchors, a reserve big enough for the
 * worst-case commit plus GC working blocks, room for the tree (with garbage
 * headroom), the log budget and the open blocks, minus op_percent.
 */
static int size_volume(struct ftl *ftl, u32 good, u32 *user)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 units = (g->ppb - 1) * g->spp;
	u32 half = max_t(u32, 2, ftl->node_cap / 2);
	u32 want = ftl->par.user_sectors;
	u32 guess = want ? want : good * units;
	u32 i, leaves, commit_pages, nodes, overhead, data_blocks = 0;

	for (i = 0; i < 4; i++) {
		leaves = DIV_ROUND_UP(guess, half) + 1;
		commit_pages = 2 * min_t(u32, ftl->md.max, leaves) +
			       2 * FTL_MAX_TREE_DEPTH + FTL_MAX_EC_PAGES + 8;
		ftl->reserve = DIV_ROUND_UP(commit_pages, g->ppb) + 4;
		nodes = DIV_ROUND_UP(leaves + leaves / 4 + 4, g->ppb) * 2 + 1;
		/* + open blocks (log cur/next; user, GC, WL and node streams) +
		 * spares for blocks that go bad in service */
		overhead = ftl->reserve + nodes + ftl->par.log_max_blocks + 2 + 4 +
			   good / 50 + 2;
		data_blocks = good > overhead ? good - overhead : 0;
		if (want)
			break;
		guess = data_blocks * units / 100 * (100 - ftl->par.op_percent);
	}
	if (want && (u64)data_blocks * units < want)
		return -ENOSPC;
	if (!guess || data_blocks < 4)
		return -ENOSPC;
	*user = guess;
	return 0;
}

/* ---- create / destroy --------------------------------------------------------- */

int ftl_geo_init(struct ftl_geo *geo, u32 page_size, u32 ppb, u32 nblocks,
		 u32 sec_size)
{
	if (!is_power_of_2(page_size) || !is_power_of_2(sec_size) ||
	    sec_size < 512 || sec_size > page_size || page_size < 512 ||
	    page_size / sec_size > FTL_MAX_SPP || ppb < 4 ||
	    nblocks < FTL_ANCHOR_SCAN + 8)
		return -EINVAL;
	geo->page_size = page_size;
	geo->ppb = ppb;
	geo->nblocks = nblocks;
	geo->sec_size = sec_size;
	geo->spp = page_size / sec_size;
	geo->sec_shift = ilog2(geo->spp);
	/* ppa must fit in 32 bits with FTL_PPA_NONE left over */
	if ((u64)nblocks * ppb * geo->spp >= FTL_PPA_NONE)
		return -EINVAL;
	/* one summary page must hold the lba of every data slot */
	if ((u64)(ppb - 1) * geo->spp * 4 > page_size - FTL_HDR_SIZE)
		return -EINVAL;
	return 0;
}

struct ftl *ftl_create(const struct ftl_geo *geo, const struct ftl_nand_ops *ops,
		       void *ctx, const struct ftl_params *par)
{
	struct ftl *ftl;
	u32 min_md, i;

	ftl = ftl_vzalloc(sizeof(*ftl));
	if (!ftl)
		return NULL;
	ftl->geo = *geo;
	ftl->ops = ops;
	ftl->ctx = ctx;
	if (par)
		ftl->par = *par;
	if (!ftl->par.memdelta_max)
		ftl->par.memdelta_max = 16384;
	if (!ftl->par.ncache)
		ftl->par.ncache = 32;
	if (!ftl->par.log_max_blocks)
		ftl->par.log_max_blocks = 8;
	ftl->par.log_max_blocks = min_t(u32, ftl->par.log_max_blocks,
					FTL_MAX_LOG_BLOCKS - 2);
	if (ftl->par.op_percent > 50)
		ftl->par.op_percent = 50;
	if (!ftl->par.wl_spread)
		ftl->par.wl_spread = FTL_WL_SPREAD_DEFAULT;
	mutex_init(&ftl->lock);

	ftl->node_cap = (geo->page_size - FTL_HDR_SIZE) / FTL_NODE_ENT_SIZE;
	if (ftl->par.node_cap && ftl->par.node_cap < ftl->node_cap)
		ftl->node_cap = max_t(u32, 4, ftl->par.node_cap);
	/* GC must be able to relocate a full block without a commit */
	min_md = 2 * geo->ppb * geo->spp + 64;
	ftl->par.memdelta_max = max(ftl->par.memdelta_max, min_md);
	ftl->md_hiwat = ftl->par.memdelta_max - geo->ppb * geo->spp - 2 * geo->spp;
	ftl->nc_n = ftl->par.ncache;
	if (DIV_ROUND_UP(geo->nblocks, ec_per_page(ftl)) > FTL_MAX_EC_PAGES)
		goto err;

	if (ftl_md_init(&ftl->md, ftl->par.memdelta_max))
		goto err;
	if (ftl_log_init(ftl))
		goto err;
	if (ftl_btree_init(ftl))
		goto err;
	ftl->bi = ftl_vzalloc(sizeof(*ftl->bi) * geo->nblocks);
	ftl->pg_a = ftl_dma_alloc(geo->page_size);
	ftl->pg_b = ftl_dma_alloc(geo->page_size);
	ftl->gc_p2l = ftl_vzalloc(sizeof(u32) * geo->ppb * geo->spp);
	if (!ftl->bi || !ftl->pg_a || !ftl->pg_b || !ftl->gc_p2l)
		goto err;
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		ftl->st[i].buf = ftl_dma_alloc(geo->page_size);
		ftl->st[i].p2l = ftl_vzalloc(sizeof(u32) * (geo->ppb - 1) * geo->spp);
		if (!ftl->st[i].buf || !ftl->st[i].p2l)
			goto err;
		ftl->st[i].blk = FTL_BLK_NONE;
	}
	ftl->nst_blk = FTL_BLK_NONE;
	ftl->root = FTL_PPA_NONE;
	return ftl;
err:
	ftl_destroy(ftl);
	return NULL;
}

void ftl_destroy(struct ftl *ftl)
{
	u32 i;

	if (!ftl)
		return;
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		ftl_dma_free(ftl->st[i].buf);
		ftl_vfree(ftl->st[i].p2l);
	}
	ftl_vfree(ftl->gc_p2l);
	ftl_dma_free(ftl->pg_a);
	ftl_dma_free(ftl->pg_b);
	ftl_vfree(ftl->bi);
	ftl_btree_free(ftl);
	ftl_log_free(ftl);
	ftl_md_free(&ftl->md);
	mutex_destroy(&ftl->lock);
	ftl_vfree(ftl);
}

static void reset_ram_state(struct ftl *ftl)
{
	u32 i;

	memset(ftl->bi, 0, sizeof(*ftl->bi) * ftl->geo.nblocks);
	ftl_md_reset(&ftl->md);
	for (i = 0; i < ftl->nc_n; i++)
		ftl->nc[i].ppa = FTL_PPA_NONE;
	for (i = 0; i < FTL_NR_STREAMS; i++) {
		ftl->st[i].blk = FTL_BLK_NONE;
		ftl->st[i].nslots = 0;
	}
	ftl->nst_blk = FTL_BLK_NONE;
	ftl->nst_next_page = 0;
	ftl->log.nent = 0;
	ftl->log.nblocks = 0;
	ftl->log.cur_blk = FTL_BLK_NONE;
	ftl->log.next_blk = FTL_BLK_NONE;
	ftl->log.next_page = 0;
	ftl->log.need_commit = false;
	ftl->log.need_ckpt_ref = false;
	memset(ftl->log.buf, 0, ftl->geo.page_size);
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		ftl->ec_ppa[i] = FTL_PPA_NONE;
	ftl->nr_ec_pages = 0;
	ftl->root = FTL_PPA_NONE;
	ftl->depth = 0;
	ftl->ro = false;
	ftl->ro_err = 0;
	ftl->mounted = false;
	memset(&ftl->stats, 0, sizeof(ftl->stats));
}

/* Bad blocks; every good block in 0..7 is reserved for the anchors. */
static int scan_blocks(struct ftl *ftl, u32 *good)
{
	u32 b, na = 0;

	*good = 0;
	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->ops->isbad && ftl->ops->isbad(ftl->ctx, b) > 0) {
			ftl->bi[b].state = FTL_BS_BAD;
			continue;
		}
		if (b < FTL_ANCHOR_SCAN) {
			ftl->bi[b].state = FTL_BS_ANCHOR;
			if (na < 2)
				ftl->anchor[na++] = b;
			continue;
		}
		ftl->bi[b].state = FTL_BS_FREE;
		(*good)++;
	}
	return na == 2 ? 0 : -ENODEV;
}

/*
 * Before an ftl exists: find the newest superblock on a device and report the
 * sector size it was formatted with (so the caller can size the volume
 * without being told). Returns -ENODATA when there is none.
 */
int ftl_peek_sec_size(const struct ftl_nand_ops *ops, void *ctx, u32 page_size,
		      u32 ppb, u32 *sec_size)
{
	u8 *pg = ftl_dma_alloc(page_size);
	u64 best_seq = 0;
	u32 b, i;
	int ret = -ENODATA;

	if (!pg)
		return -ENOMEM;
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		if (ops->isbad && ops->isbad(ctx, b) > 0)
			continue;
		for (i = 0; i < ppb; i++) {
			if (ops->read(ctx, b * ppb + i, 0, pg, page_size) < 0 ||
			    get_unaligned_le32(pg + FTL_H_MAGIC) != FTL_MAGIC_SUPER ||
			    get_unaligned_le32(pg + FTL_H_CRC) != crc_page(pg, page_size))
				break;
			if (ret || get_unaligned_le64(pg + FTL_H_SEQ) > best_seq) {
				best_seq = get_unaligned_le64(pg + FTL_H_SEQ);
				*sec_size = get_unaligned_le32(pg + FTL_SB_SEC_SIZE);
				ret = 0;
			}
		}
	}
	ftl_dma_free(pg);
	return ret;
}

/* ---- format ------------------------------------------------------------------- */

/*
 * Never format over UBI: a block whose page 0 holds a UBI erase-counter
 * header means this is somebody's UBI device (on the iPad: the root), not a
 * raw region. The region has to be erased explicitly first.
 */
static int check_not_ubi(struct ftl *ftl)
{
	u32 b;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_BAD)
			continue;
		if (ftl_nand_read(ftl, b * ftl->geo.ppb, 0, ftl->pg_a,
				  ftl->geo.page_size) < 0)
			continue;	/* torn or unreadable: not a UBI header */
		if (get_unaligned_le32(ftl->pg_a) == FTL_UBI_EC_MAGIC) {
			pr_err("block %u holds a UBI header: refusing to format over UBI (erase the region first)\n",
			       b);
			return -EEXIST;
		}
	}
	return 0;
}

/*
 * After the format commit: erase every free block and put a marker page in
 * its page 0. The allocator erases before every use anyway; what this buys is
 * that no block of the volume reads blank. On the iPad that makes a kernel
 * without the raw split (whose UBI guard samples page 0 across the whole
 * area) refuse to write, instead of UBI taking blank blocks of this volume.
 * A cut in here leaves a valid volume with some blocks unmarked.
 */
static int mark_free_blocks(struct ftl *ftl)
{
	u32 b;
	int ret;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		u8 *pg = ftl->pg_a;

		if (ftl->bi[b].state != FTL_BS_FREE)
			continue;
		ret = ftl_nand_erase(ftl, b);
		if (!ret) {
			memset(pg, 0xff, ftl->geo.page_size);
			ftl_hdr_init(ftl, pg, FTL_MAGIC_FREE, ftl->sb_seq, b, 0, 0);
			ftl_hdr_seal(ftl, pg);
			ret = ftl_nand_prog(ftl, b * ftl->geo.ppb, pg);
		}
		if (ret) {
			pr_err("marking free block %u failed (%d)\n", b, ret);
			return ret;
		}
		ftl->stats.prog_mark++;
	}
	return 0;
}

int ftl_format(struct ftl *ftl)
{
	u32 good, b;
	int ret;

	lockdep_assert_held(&ftl->lock);
	reset_ram_state(ftl);
	ret = scan_blocks(ftl, &good);
	if (ret)
		return ret;
	ret = check_not_ubi(ftl);
	if (ret)
		return ret;
	ret = size_volume(ftl, good, &ftl->user_sectors);
	if (ret)
		return ret;
	ftl->vol_id = ftl_random_u32() | 1;
	ftl->nfree = good;
	/* no stale superblock may survive in the anchor area */
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		if (ftl->bi[b].state != FTL_BS_ANCHOR)
			continue;
		ret = ftl_nand_erase(ftl, b);
		if (ret && (b == ftl->anchor[0] || b == ftl->anchor[1]))
			return ret;
	}
	ftl->epoch = 0;
	ftl->committed_epoch = 0;
	ftl->sb_seq = 0;
	ftl->sb_cur = 0;
	ftl->sb_next_page = 0;
	ftl->log.seq = 1;
	ftl->log.prev_ppa = FTL_PPA_NONE;
	ret = ftl_log_open_fresh(ftl);
	if (ret)
		return ret;
	ret = ftl_commit(ftl);
	if (ret)
		return ret;
	if (ftl->par.mark_free) {
		ret = mark_free_blocks(ftl);
		if (ret)
			return ret;
	}
	ftl->mounted = true;
	pr_info("formatted: %u sectors of %u bytes, vol %08x, reserve %u blocks\n",
		ftl->user_sectors, ftl->geo.sec_size, ftl->vol_id, ftl->reserve);
	return 0;
}

/* ---- mount -------------------------------------------------------------------- */

struct sb_found {
	u64 seq;
	u32 page;
	u32 anchor_idx;
};

static int find_super(struct ftl *ftl, struct sb_found *best)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 b, pg;
	int ret;

	best->seq = 0;
	best->page = FTL_PPA_NONE;
	best->anchor_idx = 0;
	for (b = 0; b < FTL_ANCHOR_SCAN; b++) {
		if (ftl->bi[b].state != FTL_BS_ANCHOR)
			continue;
		for (pg = 0; pg < g->ppb; pg++) {
			u32 page = ftl_blk_page(ftl, b, pg);
			u64 seq;

			ret = ftl_nand_read(ftl, page, 0, ftl->pg_b, g->page_size);
			if (ret < 0 || !hdr_valid(ftl, ftl->pg_b, FTL_MAGIC_SUPER, false))
				break;	/* written in order: first gap ends it */
			seq = get_unaligned_le64(ftl->pg_b + FTL_H_SEQ);
			if (best->page == FTL_PPA_NONE || seq > best->seq) {
				best->seq = seq;
				best->page = page;
				best->anchor_idx = b;
			}
		}
	}
	if (best->page == FTL_PPA_NONE)
		return -ENODATA;
	ret = ftl_nand_read(ftl, best->page, 0, ftl->pg_a, g->page_size);
	return ret < 0 ? ret : 0;
}

static int load_ec_pages(struct ftl *ftl)
{
	u32 i, j;

	for (i = 0; i < ftl->nr_ec_pages; i++) {
		const u8 *pg = ftl->pg_b;
		u32 first, cnt;

		if (ftl->ec_ppa[i] == FTL_PPA_NONE ||
		    ftl_ppa_blk(ftl, ftl->ec_ppa[i]) >= ftl->geo.nblocks)
			return -EUCLEAN;
		ftl_valid_inc(ftl, ftl->ec_ppa[i]);
		ftl->bi[ftl_ppa_blk(ftl, ftl->ec_ppa[i])].kind = FTL_BK_NODE;
		if (ftl_nand_read(ftl, ftl_ppa_page(ftl, ftl->ec_ppa[i]), 0,
				  ftl->pg_b, ftl->geo.page_size) < 0 ||
		    !ftl_hdr_check(ftl, pg, FTL_MAGIC_EC)) {
			pr_warn("erase-count page %u unreadable, wear data lost\n", i);
			continue;
		}
		first = get_unaligned_le32(pg + FTL_H_W0);
		cnt = get_unaligned_le32(pg + FTL_H_W1);
		for (j = 0; j < cnt && first + j < ftl->geo.nblocks; j++) {
			struct ftl_blkinfo *bi = &ftl->bi[first + j];
			u32 v = get_unaligned_le32(pg + FTL_HDR_SIZE + 4 * j);

			bi->ec = max(bi->ec, v & ~FTL_EC_BAD);
			/* marked bad by this FTL earlier (only ever a free block) */
			if ((v & FTL_EC_BAD) && bi->state == FTL_BS_FREE) {
				bi->state = FTL_BS_BAD;
				ftl->stats.bad_kept++;
			}
		}
	}
	return 0;
}

static int mount_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
			 u32 key, u32 val)
{
	struct ftl_delta *e;
	u32 blk;

	if (key == FTL_LBA_NONE && val == FTL_PPA_NONE) {
		blk = ftl_ppa_blk(ftl, node);
		ftl->bi[blk].valid++;
		ftl->bi[blk].kind = FTL_BK_NODE;
		return 0;
	}
	e = ftl_md_find(&ftl->md, key);
	if (e && e->type != FTL_D_TOUCH)
		return 0;	/* superseded since the commit: not live */
	blk = ftl_ppa_blk(ftl, val);
	if (key >= ftl->user_sectors || blk >= ftl->geo.nblocks ||
	    ftl->bi[blk].state == FTL_BS_ANCHOR || ftl->bi[blk].state == FTL_BS_BAD ||
	    ftl->bi[blk].kind == FTL_BK_NODE)
		return -EUCLEAN;
	ftl->bi[blk].valid++;
	ftl->bi[blk].kind = FTL_BK_DATA;
	return 0;
}

int ftl_mount(struct ftl *ftl)
{
	const struct ftl_geo *g = &ftl->geo;
	struct sb_found sb;
	const u8 *p = ftl->pg_a;
	u32 good, b, i, tail, tail_prev, next_blk;
	u64 tail_seq;
	int ret;

	lockdep_assert_held(&ftl->lock);
	reset_ram_state(ftl);
	ret = scan_blocks(ftl, &good);
	if (ret)
		return ret;
	ret = find_super(ftl, &sb);
	if (ret)
		return ret;

	if (get_unaligned_le32(p + FTL_H_W0) == 1) {
		pr_err("format v1 volume (one leaf entry per sector): this build reads v%u (extents) only, reformat\n",
		       FTL_FORMAT_VERSION);
		return -EINVAL;
	}
	if (get_unaligned_le32(p + FTL_H_W0) != FTL_FORMAT_VERSION ||
	    get_unaligned_le32(p + FTL_SB_PAGE_SIZE) != g->page_size ||
	    get_unaligned_le32(p + FTL_SB_PPB) != g->ppb ||
	    get_unaligned_le32(p + FTL_SB_NBLOCKS) != g->nblocks ||
	    get_unaligned_le32(p + FTL_SB_SEC_SIZE) != g->sec_size) {
		pr_err("superblock geometry/version mismatch\n");
		return -EINVAL;
	}
	ftl->vol_id = get_unaligned_le32(p + FTL_H_VOL);
	ftl->sb_seq = sb.seq;
	ftl->sb_ppa = ftl_page_ppa(ftl, sb.page);
	ftl->user_sectors = get_unaligned_le32(p + FTL_SB_USER_SECTORS);
	ftl->root = get_unaligned_le32(p + FTL_SB_ROOT);
	ftl->depth = get_unaligned_le32(p + FTL_SB_DEPTH);
	ftl->node_cap = get_unaligned_le32(p + FTL_SB_NODE_CAP);
	ftl->committed_epoch = get_unaligned_le64(p + FTL_SB_COMMITTED);
	ftl->epoch = ftl->committed_epoch;
	tail = get_unaligned_le32(p + FTL_SB_LOG_TAIL);
	next_blk = get_unaligned_le32(p + FTL_SB_LOG_NEXT_BLK);
	tail_seq = get_unaligned_le64(p + FTL_SB_LOG_TAIL_SEQ);
	tail_prev = get_unaligned_le32(p + FTL_SB_LOG_TAIL_PREV);
	ftl->anchor[0] = get_unaligned_le32(p + FTL_SB_ANCHOR0);
	ftl->anchor[1] = get_unaligned_le32(p + FTL_SB_ANCHOR1);
	ftl->nr_ec_pages = get_unaligned_le32(p + FTL_SB_NR_EC);
	if (ftl->depth > FTL_MAX_TREE_DEPTH || ftl->nr_ec_pages > FTL_MAX_EC_PAGES ||
	    ftl->node_cap < 4 ||
	    ftl->node_cap > (g->page_size - FTL_HDR_SIZE) / FTL_NODE_ENT_SIZE ||
	    ftl->anchor[0] >= FTL_ANCHOR_SCAN || ftl->anchor[1] >= FTL_ANCHOR_SCAN ||
	    ftl->anchor[0] == ftl->anchor[1] ||
	    (ftl->depth && ftl_ppa_blk(ftl, ftl->root) >= g->nblocks) ||
	    ftl_ppa_page(ftl, tail) / g->ppb >= g->nblocks) {
		pr_err("superblock fields out of range\n");
		return -EUCLEAN;
	}
	if (ftl_wcap_leaf(ftl->node_cap, ftl->md.max) > ftl->wcap0 ||
	    ftl_wcap_inner(ftl->node_cap, ftl->md.max) > ftl->wcap) {
		pr_err("node_cap %u does not fit this build's buffers\n", ftl->node_cap);
		return -EINVAL;
	}
	for (i = 0; i < FTL_MAX_EC_PAGES; i++)
		ftl->ec_ppa[i] = get_unaligned_le32(p + FTL_SB_EC_PPA + 4 * i);
	for (i = 0; i < 2; i++)
		if (ftl->bi[ftl->anchor[i]].state != FTL_BS_ANCHOR)
			return -EUCLEAN;
	ftl->sb_cur = sb.anchor_idx == ftl->anchor[1] ? 1 : 0;
	ftl->sb_next_page = g->ppb;	/* next commit erases and uses the other */

	ret = load_ec_pages(ftl);
	if (ret)
		return ret;
	/* everything since the commit, into memdelta (no tree reads) */
	ftl->replaying = true;
	ret = ftl_log_replay(ftl, tail, tail_seq, tail_prev, next_blk);
	ftl->replaying = false;
	if (ret)
		return ret;
	/*
	 * Exact live counts in one in-order walk: every node page, every leaf
	 * entry memdelta does not override, then every replayed PUT.
	 */
	ret = ftl_btree_walk(ftl, mount_walk_fn, NULL);
	if (ret) {
		pr_err("tree walk failed (%d)\n", ret);
		return ret;
	}
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];

		if (e->type != FTL_D_PUT)
			continue;
		if (ftl->bi[ftl_ppa_blk(ftl, e->ppa)].kind == FTL_BK_NODE)
			return -EUCLEAN;
		ftl_valid_inc(ftl, e->ppa);
		ftl->bi[ftl_ppa_blk(ftl, e->ppa)].kind = FTL_BK_DATA;
	}

	ftl->nfree = 0;
	for (b = 0; b < g->nblocks; b++) {
		struct ftl_blkinfo *bi = &ftl->bi[b];

		if (bi->state != FTL_BS_FREE)
			continue;
		if (bi->valid) {
			bi->state = FTL_BS_CLOSED;	/* open ones are crash-closed */
		} else {
			bi->kind = FTL_BK_NONE;
			ftl->nfree++;
		}
	}
	/* size_volume() only recomputes the reserve here */
	i = ftl->par.user_sectors;
	ftl->par.user_sectors = ftl->user_sectors;
	size_volume(ftl, good, &b);
	ftl->par.user_sectors = i;

	/* new log after the replayed one; tail block may hold a torn page */
	ret = ftl_log_open_fresh(ftl);
	if (ret)
		return ret;
	ret = ftl_commit(ftl);
	if (ret)
		return ret;
	ftl->mounted = true;
	pr_info("mounted vol %08x: sb %llu, depth %u, %u free blocks, %llu replayed\n",
		ftl->vol_id, (unsigned long long)ftl->sb_seq, ftl->depth,
		ftl->nfree, (unsigned long long)ftl->stats.replayed);
	return 0;
}

int ftl_unmount(struct ftl *ftl)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (!ftl->mounted)
		return 0;
	ret = ftl_flush(ftl);
	if (!ret)
		ret = ftl_commit(ftl);
	ftl->mounted = false;
	return ret;
}

/* ---- garbage collection ------------------------------------------------------- */

static u32 blk_units(const struct ftl *ftl, u8 kind)
{
	return kind == FTL_BK_DATA ? (ftl->geo.ppb - 1) * ftl->geo.spp :
				     ftl->geo.ppb;
}

/* Greedy by live fraction; retired and scrub blocks first; wear breaks ties. */
static u32 pick_victim(struct ftl *ftl)
{
	u32 b, best = FTL_BLK_NONE;
	u64 best_score = ~0ULL;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &ftl->bi[b];
		u32 units;
		u64 score;

		if (bi->state != FTL_BS_CLOSED || (bi->flags & FTL_BF_NOGC))
			continue;
		units = blk_units(ftl, bi->kind);
		if (bi->flags & (FTL_BF_RETIRE | FTL_BF_SCRUB))
			score = 0;
		else if (bi->valid >= units)
			continue;	/* nothing to gain */
		else	/* u32 math: no 64-bit division helpers on 32-bit ARM */
			score = bi->valid * 1024U / units;
		score = (score << 32) | bi->ec;
		if (score < best_score) {
			best_score = score;
			best = b;
		}
	}
	return best;
}

static bool load_summary(struct ftl *ftl, u32 blk)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 n = (g->ppb - 1) * g->spp, i;
	const u8 *pg = ftl->pg_b;

	if (ftl_nand_read(ftl, ftl_blk_page(ftl, blk, g->ppb - 1), 0, ftl->pg_b,
			  g->page_size) < 0 ||
	    !ftl_hdr_check(ftl, pg, FTL_MAGIC_SUM) ||
	    get_unaligned_le32(pg + FTL_H_W0) != blk ||
	    get_unaligned_le32(pg + FTL_H_W1) != n)
		return false;
	for (i = 0; i < n; i++)
		ftl->gc_p2l[i] = get_unaligned_le32(pg + FTL_HDR_SIZE + 4 * i);
	for (; i < g->ppb * g->spp; i++)
		ftl->gc_p2l[i] = FTL_LBA_NONE;
	return true;
}

static u32 p2l_index(const struct ftl *ftl, u32 ppa)
{
	return (ftl_ppa_page(ftl, ppa) % ftl->geo.ppb) * ftl->geo.spp +
	       ftl_ppa_slot(ftl, ppa);
}

static int p2l_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
		       u32 key, u32 val)
{
	u32 victim = *(u32 *)arg;
	struct ftl_delta *e;

	if (key == FTL_LBA_NONE || ftl_ppa_blk(ftl, val) != victim)
		return 0;
	e = ftl_md_find(&ftl->md, key);
	if (e && e->type != FTL_D_TOUCH)
		return 0;	/* memdelta overrides this tree entry */
	ftl->gc_p2l[p2l_index(ftl, val)] = key;
	return 0;
}

/* No summary (block was open at a power cut): rebuild its reverse map. */
static int p2l_by_walk(struct ftl *ftl, u32 victim)
{
	u32 i;
	int ret;

	for (i = 0; i < ftl->geo.ppb * ftl->geo.spp; i++)
		ftl->gc_p2l[i] = FTL_LBA_NONE;
	ret = ftl_btree_walk(ftl, p2l_walk_fn, &victim);
	if (ret)
		return ret;
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];

		if (e->type == FTL_D_PUT && ftl_ppa_blk(ftl, e->ppa) == victim)
			ftl->gc_p2l[p2l_index(ftl, e->ppa)] = e->lba;
	}
	ftl->stats.walk_p2l++;
	return 0;
}

static int gc_data_block(struct ftl *ftl, u32 victim, int sid)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 pg, s;
	int ret;

	if (ftl->md.n + (g->ppb - 1) * g->spp + g->spp >= ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	if (!load_summary(ftl, victim)) {
		ret = p2l_by_walk(ftl, victim);
		if (ret)
			return ret;
	}
	for (pg = 0; pg < g->ppb - 1; pg++) {
		bool have_page = false;

		for (s = 0; s < g->spp; s++) {
			u32 lba = ftl->gc_p2l[pg * g->spp + s];
			u32 ppa = ftl_page_ppa(ftl, ftl_blk_page(ftl, victim, pg)) | s;
			u32 cur;

			if (lba == FTL_LBA_NONE || lba >= ftl->user_sectors)
				continue;
			ret = ftl_map_lookup(ftl, lba, &cur);
			if (ret)
				return ret;
			if (cur != ppa)
				continue;	/* overwritten or trimmed since */
			if (!have_page) {
				ret = ftl_nand_read(ftl, ftl_blk_page(ftl, victim, pg),
						    0, ftl->pg_b, g->page_size);
				if (ret < 0) {
					pr_err("GC: unreadable page %u of block %u\n",
					       pg, victim);
					ftl->bi[victim].flags |= FTL_BF_NOGC;
					return ret;
				}
				have_page = true;
			}
			ret = ftl_stream_add(ftl, sid, lba,
					     ftl->pg_b + s * g->sec_size, ppa);
			if (ret)
				return ret;
			ftl->stats.gc_moved++;
		}
	}
	if (ftl->st[sid].nslots) {
		ret = ftl_stream_program(ftl, sid);
		if (ret)
			return ret;
	}
	/* the remaps must be durable before the block can be erased */
	ret = ftl_log_sync(ftl);
	if (ret)
		return ret;
	if (WARN_ON(ftl->bi[victim].valid)) {
		ftl->bi[victim].flags |= FTL_BF_NOGC;
		return -EUCLEAN;
	}
	ftl_blk_release(ftl, victim);
	ftl->stats.gc_data_blocks++;
	return 0;
}

static int gc_node_block(struct ftl *ftl, u32 victim)
{
	const struct ftl_geo *g = &ftl->geo;
	u32 pg;
	int ret;

	if (ftl->md.n + g->ppb + 8 >= ftl->md.max) {
		ret = ftl_commit(ftl);
		if (ret)
			return ret;
	}
	for (pg = 0; pg < g->ppb; pg++) {
		const u8 *p = ftl->pg_b;
		u32 page = ftl_blk_page(ftl, victim, pg);
		u32 w0, n;
		bool live;

		if (ftl_nand_read(ftl, page, 0, ftl->pg_b, g->page_size) < 0 ||
		    !ftl_hdr_check(ftl, p, FTL_MAGIC_NODE))
			continue;	/* EC pages are rewritten by every commit */
		w0 = get_unaligned_le32(p + FTL_H_W0);
		n = w0 >> 16;
		if (!n || n > ftl->node_cap)
			continue;
		ret = ftl_btree_node_live(ftl, ftl_page_ppa(ftl, page), w0 & 0xff,
					  get_unaligned_le32(p + FTL_HDR_SIZE), &live);
		if (ret)
			return ret;
		if (live) {
			ret = ftl_md_touch(ftl, get_unaligned_le32(p + FTL_HDR_SIZE));
			if (ret)
				return ret;
		}
	}
	ret = ftl_commit(ftl);	/* rewrites every touched path elsewhere */
	if (ret)
		return ret;
	if (WARN_ON(ftl->bi[victim].valid)) {
		ftl->bi[victim].flags |= FTL_BF_NOGC;
		return -EUCLEAN;
	}
	ftl_blk_release(ftl, victim);
	ftl->stats.gc_node_blocks++;
	return 0;
}

/* Relocate everything live in @victim (data goes to stream @sid), then free it. */
static int gc_block(struct ftl *ftl, u32 victim, int sid)
{
	int ret;

	lockdep_assert_held(&ftl->lock);
	if (ftl->ro)
		return -EROFS;
	if (ftl->bi[victim].state != FTL_BS_CLOSED)
		return -EINVAL;
	if (!ftl->bi[victim].valid) {
		/* entries that emptied a data block must be durable first */
		if (ftl->bi[victim].kind == FTL_BK_DATA) {
			ret = ftl_log_sync(ftl);
			if (ret)
				return ret;
		}
		ftl_blk_release(ftl, victim);
		return 0;
	}
	if (ftl->bi[victim].kind == FTL_BK_DATA)
		ret = gc_data_block(ftl, victim, sid);
	else
		ret = gc_node_block(ftl, victim);
	if (ret && ret != -EROFS && !ftl->ro)
		pr_warn("GC of block %u failed (%d)\n", victim, ret);
	return ret;
}

int ftl_gc_block(struct ftl *ftl, u32 victim)
{
	return gc_block(ftl, victim, FTL_ST_GC);
}

int ftl_gc_one(struct ftl *ftl)
{
	u32 victim = pick_victim(ftl);

	if (ftl->ro)
		return -EROFS;
	if (victim == FTL_BLK_NONE)
		return -ENOSPC;
	return ftl_gc_block(ftl, victim);
}

/* ---- wear levelling --------------------------------------------------------- */

/*
 * What static wear levelling compares: the least-worn block it may move (a
 * closed data or node block that is not NOGC) against the most worn usable
 * block. Anchor-area blocks are outside both: the spares are erased once at
 * format and never again.
 */
void ftl_wear_range(struct ftl *ftl, u32 *cold_blk, u32 *cold_ec, u32 *max_ec)
{
	u32 b, cold = FTL_BLK_NONE, hi = 0;

	for (b = 0; b < ftl->geo.nblocks; b++) {
		const struct ftl_blkinfo *bi = &ftl->bi[b];

		if (bi->state == FTL_BS_BAD || bi->state == FTL_BS_ANCHOR)
			continue;
		hi = max(hi, bi->ec);
		if (bi->state == FTL_BS_CLOSED && bi->kind != FTL_BK_NONE &&
		    !(bi->flags & FTL_BF_NOGC) &&
		    (cold == FTL_BLK_NONE || bi->ec < ftl->bi[cold].ec))
			cold = b;
	}
	*cold_blk = cold;
	*cold_ec = cold == FTL_BLK_NONE ? 0 : ftl->bi[cold].ec;
	*max_ec = hi;
}

/*
 * Static wear levelling: allocation already prefers the least-worn free
 * block, but cold data pins its blocks. When the spread between the most
 * worn usable block and the least worn closed block (data or tree nodes)
 * exceeds @spread, relocate that block: its data goes to the wear-levelling
 * stream, which writes into the most worn free block, and the freed block
 * rejoins the pool. One block per call, and only with free blocks to spare
 * beyond what GC and commits keep back.
 */
/*
 * A stream that rarely writes (GC when victims are already empty, the WL
 * stream once the spread is closed) can keep its open block for a long time,
 * and open blocks are outside wear levelling. Once such a block lags the most
 * worn by more than @spread, close it where it is: no summary page, so GC
 * rebuilds its reverse map by a tree walk, as for a block a power cut left
 * open. GC and WL program every staged page before returning, so outside
 * them these streams hold nothing in RAM; the user stream never idles long
 * while blocks are being erased.
 */
static bool seal_idle_streams(struct ftl *ftl, u32 spread, u32 max_ec)
{
	static const int sids[] = { FTL_ST_GC, FTL_ST_WL };
	bool sealed = false;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(sids); i++) {
		struct ftl_stream *s = &ftl->st[sids[i]];

		if (s->blk == FTL_BLK_NONE || s->nslots ||
		    max_ec - ftl->bi[s->blk].ec <= spread)
			continue;
		ftl->bi[s->blk].state = FTL_BS_CLOSED;
		s->blk = FTL_BLK_NONE;
		sealed = true;
	}
	return sealed;
}

int ftl_wear_level(struct ftl *ftl, u32 spread)
{
	u32 cold, cold_ec, max_ec, rounds;
	int ret;

	ftl_wear_range(ftl, &cold, &cold_ec, &max_ec);
	if (seal_idle_streams(ftl, spread, max_ec))
		ftl_wear_range(ftl, &cold, &cold_ec, &max_ec);
	if (cold == FTL_BLK_NONE || max_ec - cold_ec <= spread)
		return 0;
	/* room for the move without touching what GC and commits keep back */
	for (rounds = 0; ftl->nfree <= ftl->reserve + 2; rounds++) {
		if (rounds == 4)
			return 0;
		ret = ftl_gc_one(ftl);
		if (ret)
			return ret == -ENOSPC ? 0 : ret;
		if (ftl->bi[cold].state != FTL_BS_CLOSED)
			return 0;	/* GC took the cold block itself */
	}
	ret = gc_block(ftl, cold, FTL_ST_WL);
	if (!ret)
		ftl->stats.wl_moves++;
	return ret;
}

/* Keep more than the reserve free before user data takes a new block. */
int ftl_ensure_free(struct ftl *ftl)
{
	u32 rounds = 0;
	int ret;

	while (ftl->nfree <= ftl->reserve + 1) {
		if (++rounds > 4 * ftl->geo.nblocks)
			return -ENOSPC;
		ret = ftl_gc_one(ftl);
		if (ret)
			return ret;
	}
	return 0;
}

/* ---- accounting self-check (tests) -------------------------------------------- */

static int count_walk_fn(struct ftl *ftl, void *arg, u32 level, u32 node,
			 u32 key, u32 val)
{
	u32 *cnt = arg;

	if (key == FTL_LBA_NONE && val == FTL_PPA_NONE)
		cnt[ftl_ppa_blk(ftl, node)]++;
	else
		cnt[ftl_ppa_blk(ftl, val)]++;
	return 0;
}

/*
 * Recount live units per block from the tree, memdelta and EC pages and
 * compare with the running counters. Returns the number of mismatching
 * blocks (0 = exact), or <0 on error.
 */
int ftl_check_counts(struct ftl *ftl)
{
	u32 *cnt, i, bad = 0;
	int ret;

	cnt = ftl_vzalloc(sizeof(u32) * ftl->geo.nblocks);
	if (!cnt)
		return -ENOMEM;
	ret = ftl_btree_walk(ftl, count_walk_fn, cnt);
	if (ret)
		goto out;
	for (i = 0; i < ftl->md.n; i++) {
		const struct ftl_delta *e = &ftl->md.ent[i];
		u32 tree;

		if (e->type == FTL_D_TOUCH)
			continue;
		ret = ftl_btree_lookup(ftl, e->lba, &tree);
		if (ret)
			goto out;
		if (tree != FTL_PPA_NONE)
			cnt[ftl_ppa_blk(ftl, tree)]--;
		if (e->type == FTL_D_PUT)
			cnt[ftl_ppa_blk(ftl, e->ppa)]++;
	}
	for (i = 0; i < ftl->nr_ec_pages; i++)
		cnt[ftl_ppa_blk(ftl, ftl->ec_ppa[i])]++;
	for (i = 0; i < ftl->geo.nblocks; i++) {
		if (cnt[i] != ftl->bi[i].valid) {
			if (bad < 8)
				pr_err("block %u: counted %u, tracked %u (state %u kind %u)\n",
				       i, cnt[i], ftl->bi[i].valid, ftl->bi[i].state,
				       ftl->bi[i].kind);
			bad++;
		}
	}
	ret = bad;
out:
	ftl_vfree(cnt);
	return ret;
}
