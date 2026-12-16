/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cowftl: batched delta-logged copy-on-write B-tree FTL.
 *
 * Address units
 *   sector  FTL logical block, geo.sec_size bytes (4 KiB on the iPad).
 *   lba     logical sector number exported to the block layer.
 *   ppa     physical sector address: (page << sec_shift) | slot, where
 *           page = blk * ppb + page_in_blk and slot < spp (sectors per page).
 *           Metadata pages (node, log, EC, summary, superblock) use slot 0.
 *
 * Layers (top to bottom)
 *   ftl_io.c     sector read/write/trim/flush, write buffers (streams)
 *   ftl_delta.c  memdelta (bounded RAM delta table) + on-flash delta log
 *   ftl_btree.c  copy-on-write B-tree: lookup, batched sweep flush, walk
 *   ftl_meta.c   blocks, allocation, ping-pong superblock commit, mount,
 *                crash recovery, garbage collection
 *   ftl_nand_ops raw page layer (MTD in the kernel, ftl_sim.c in tests)
 *
 * On-flash structures are only accessed through get/put_unaligned_le*():
 * no struct is ever cast onto a flash or DMA buffer.
 *
 * Locking: one mutex (ftl->lock) serialises everything. All entry points in
 * this header except ftl_create()/ftl_destroy() expect it to be held; the
 * kernel glue takes it in workqueue context only, never in the submission
 * path or in atomic context.
 */
#ifndef FTL_CORE_H
#define FTL_CORE_H

#include "ftl_compat.h"

#define FTL_FORMAT_VERSION	2	/* 2: extent leaves (12-byte node entries) */
#define FTL_PPA_NONE		0xffffffffU
#define FTL_LBA_NONE		0xffffffffU
#define FTL_BLK_NONE		0xffffffffU
#define FTL_KEY_END		0x100000000ULL	/* exclusive end of key space */
#define FTL_MAX_TREE_DEPTH	6
#define FTL_MAX_SPP		16
#define FTL_ANCHOR_SCAN		8	/* anchors = first 2 good blocks of 0..7 */
#define FTL_MAX_EC_PAGES	32
#define FTL_MAX_LOG_BLOCKS	64
#define FTL_HDR_SIZE		32
#define FTL_LOG_ENT_SIZE	16
#define FTL_NODE_ENT_SIZE	12

/* ---- on-flash page header (32 bytes, little endian) ----------------------
 *  0 magic   4 crc32 (page with this field zeroed)   8 vol_id   12 w0
 * 16 seq (u64)   24 w1   28 w2
 */
#define FTL_MAGIC_SUPER		0x42534643U	/* "CFSB" */
#define FTL_MAGIC_LOG		0x474c4643U	/* "CFLG" */
#define FTL_MAGIC_NODE		0x444e4643U	/* "CFND" */
#define FTL_MAGIC_EC		0x43454643U	/* "CFEC" */
#define FTL_MAGIC_SUM		0x4d534643U	/* "CFSM" */
#define FTL_MAGIC_FREE		0x52464643U	/* "CFFR": page 0 of a free block */

/* An erase-count table entry with this bit set: the block is bad (kept here
 * because some MTD drivers forget markbad at the next attach). */
#define FTL_EC_BAD		0x80000000U
/* A block whose page 0 starts with this belongs to UBI: never format over it. */
#define FTL_UBI_EC_MAGIC	0x23494255U	/* "UBI#" */

enum {
	FTL_H_MAGIC = 0,
	FTL_H_CRC = 4,
	FTL_H_VOL = 8,
	FTL_H_W0 = 12,
	FTL_H_SEQ = 16,
	FTL_H_W1 = 24,
	FTL_H_W2 = 28,
};

/*
 * Per type:
 *  SUPER seq=sb_seq w0=format version; payload below
 *  LOG   seq=log_seq w0=prev_log_ppa w1=entry_count w2=next_log_blk
 *  NODE  seq=sb_seq of the commit that wrote it, w0 = level | nkeys << 16;
 *        payload nkeys x (le32 key, le32 val, le32 len): leaves map the run
 *        [key, key + len) to [val, val + len) (len >= 1, one data block),
 *        internal entries have len 0
 *  EC    seq=sb_seq w0=first block w1=count; payload le32 erase counts
 *  SUM   seq=sb_seq at block open w0=blk w1=nslots w2=stream; payload le32 lba
 */
enum {
	FTL_SB_PAGE_SIZE = 32,
	FTL_SB_PPB = 36,
	FTL_SB_NBLOCKS = 40,
	FTL_SB_SEC_SIZE = 44,
	FTL_SB_USER_SECTORS = 48,
	FTL_SB_ROOT = 52,
	FTL_SB_DEPTH = 56,
	FTL_SB_NODE_CAP = 60,
	FTL_SB_COMMITTED = 64,		/* u64 committed_epoch */
	FTL_SB_LOG_TAIL = 72,
	FTL_SB_LOG_NEXT_BLK = 76,
	FTL_SB_LOG_TAIL_SEQ = 80,	/* u64 */
	FTL_SB_LOG_TAIL_PREV = 88,
	FTL_SB_ANCHOR0 = 92,
	FTL_SB_ANCHOR1 = 96,
	FTL_SB_NR_EC = 100,
	FTL_SB_EC_PPA = 104,		/* FTL_MAX_EC_PAGES x le32 */
	FTL_SB_END = FTL_SB_EC_PPA + 4 * FTL_MAX_EC_PAGES,
};

/* Delta log entry: le32 lba, le32 ppa, le64 (type << 56 | epoch). */
enum ftl_dtype {
	FTL_D_PUT = 1,		/* lba -> ppa */
	FTL_D_TRIM = 2,		/* lba unmapped */
	FTL_D_BARRIER = 3,	/* REQ_PREFLUSH point */
	FTL_D_CKPT_REF = 4,	/* first entry after a commit: lba = sb_seq */
	FTL_D_TOUCH = 5,	/* RAM only: force a CoW rewrite of lba's path */
};
#define FTL_EPOCH_MASK	((1ULL << 56) - 1)

/* ---- geometry and raw page layer ---------------------------------------- */
struct ftl_geo {
	u32 page_size;	/* NAND page (MTD writesize) */
	u32 ppb;	/* pages per eraseblock */
	u32 nblocks;	/* eraseblocks */
	u32 sec_size;	/* FTL sector */
	u32 spp;	/* sectors per page */
	u32 sec_shift;	/* log2(spp) */
};

/*
 * Raw page layer. Return 0 on success, >0 when the read succeeded but needed
 * ECC correction (scrub hint), <0 errno. Buffers are always ftl_dma_alloc()
 * buffers (checked before the call). Reads may cover a sub-range of a page.
 */
struct ftl_nand_ops {
	int (*read)(void *ctx, u32 page, u32 off, void *buf, u32 len);
	int (*prog)(void *ctx, u32 page, const void *buf);
	int (*erase)(void *ctx, u32 blk);
	int (*isbad)(void *ctx, u32 blk);
	int (*markbad)(void *ctx, u32 blk);
};

struct ftl_params {
	u32 memdelta_max;	/* memdelta entries (0 = default) */
	u32 node_cap;		/* B-tree fan-out override for tests (0 = page) */
	u32 ncache;		/* node cache pages (0 = default) */
	u32 log_max_blocks;	/* commit when the log spans this many blocks */
	u32 op_percent;		/* over-provisioning on top of metadata reserve */
	u32 user_sectors;	/* exported size override for tests (0 = auto) */
	u32 wl_spread;		/* static wear levelling: move the coldest block
				 * once the erase-count spread exceeds this
				 * (0 = default) */
	bool mark_free;		/* format: erase every free block and program a
				 * marker into its page 0, so no free block of
				 * the volume reads blank (see ftl_format) */
};

/* ---- RAM structures ------------------------------------------------------ */
struct ftl_delta {
	u32 lba;
	u32 ppa;
	u64 epoch;	/* epoch_seq of the newest mutation of this lba */
	u8 type;	/* FTL_D_PUT, FTL_D_TRIM or FTL_D_TOUCH */
};

struct ftl_memdelta {
	struct ftl_delta *ent;	/* dense array */
	u32 *hash;		/* open addressing, value = index + 1, 0 = empty */
	u32 n, max, hmask, hshift;
};

struct ftl_log {
	u8 *buf;		/* pending log page (DMA buffer) */
	u32 nent, max_ent;
	u32 cur_blk;		/* block being appended */
	u32 next_page;		/* next page in cur_blk */
	u32 next_blk;		/* pre-allocated successor (named in headers) */
	u64 seq;		/* seq of the next page written */
	u32 prev_ppa;		/* last page written */
	u32 blocks[FTL_MAX_LOG_BLOCKS + 4];	/* blocks since the durable tail */
	u32 nblocks;
	bool need_commit;	/* a log page failed to program */
	bool need_ckpt_ref;	/* next page starts with a CKPT_REF entry */
};

struct ftl_wslot {
	u32 lba;
	u32 old_ppa;		/* GC stream: mapping that must still hold */
};

enum { FTL_ST_USER = 0, FTL_ST_GC = 1, FTL_ST_WL = 2, FTL_NR_STREAMS = 3 };

/* default erase-count spread before static wear levelling moves cold data */
#define FTL_WL_SPREAD_DEFAULT	64
/* the busy (non-idle) background worker checks the spread every this many erases */
#define FTL_WL_INTERVAL		16

struct ftl_stream {
	u32 blk;		/* open data block or FTL_BLK_NONE */
	u32 next_page;
	u8 *buf;		/* one page of sectors (DMA buffer) */
	struct ftl_wslot slot[FTL_MAX_SPP];
	u32 nslots;
	u32 *p2l;		/* (ppb - 1) * spp lbas of the open block */
};

enum ftl_bstate {
	FTL_BS_FREE = 0,
	FTL_BS_OPEN,
	FTL_BS_CLOSED,
	FTL_BS_LOG,
	FTL_BS_ANCHOR,
	FTL_BS_BAD,
};

enum ftl_bkind { FTL_BK_NONE = 0, FTL_BK_DATA, FTL_BK_NODE };

#define FTL_BF_SCRUB	0x01	/* ECC-corrected read: relocate soon */
#define FTL_BF_RETIRE	0x02	/* program failed: relocate, then mark bad */
#define FTL_BF_NOGC	0x04	/* unreadable sectors: never pick as victim */

struct ftl_blkinfo {
	u32 ec;		/* erase count */
	u32 valid;	/* live sectors (data) or live pages (node) */
	u8 state;
	u8 kind;
	u8 flags;
};

struct ftl_kv {
	u32 key;
	u32 val;
	u32 len;	/* leaves: run length (extent); internal nodes: 0 */
};

/*
 * Working-node capacities, in entries. A leaf merge can turn each delta into
 * up to two more extents (it splits a run in three), so the leaf level and
 * the merge buffer need twice the memdelta on top of two nodes' worth.
 */
static inline u32 ftl_wcap_leaf(u32 node_cap, u32 md_max)
{
	return 2 * node_cap + 2 * md_max + 8;
}

static inline u32 ftl_wcap_inner(u32 node_cap, u32 md_max)
{
	return 2 * node_cap + md_max + 8;
}

/* One level of the batched sweep: an opened node rewritten in RAM. */
struct ftl_ws {
	bool open;
	bool dirty;
	u64 low, high;		/* key range [low, high) */
	u32 n;
	struct ftl_kv *kv;	/* capacity ftl->wcap */
	u32 pfirst, pcount;	/* parent entries this node replaces */
	u32 src;		/* ppa it was loaded from, FTL_PPA_NONE if new */
};

struct ftl_ncache_ent {
	u32 ppa;
	u32 stamp;
	u8 *page;		/* DMA buffer: node pages are read into it */
};

struct ftl_stats {
	u64 user_reads, user_writes, user_trims, flushes;
	u64 prog_data, prog_gc, prog_node, prog_log, prog_super, prog_ec, prog_sum;
	u64 reads, erases, commits, gc_data_blocks, gc_node_blocks, gc_moved;
	u64 replayed, log_barriers, scrub_marks, prog_fail, erase_fail;
	u64 nc_hit, nc_miss, walk_p2l;
	u64 prog_mark, bad_kept;	/* free-block markers; bad blocks from the EC table */
	u64 wl_moves;			/* blocks relocated by static wear levelling */
};

struct ftl {
	struct ftl_geo geo;
	const struct ftl_nand_ops *ops;
	void *ctx;
	struct ftl_params par;
	struct mutex lock;

	bool mounted;
	bool replaying;		/* mount: counts are upper bounds until recount */
	bool ro;
	int ro_err;
	u32 vol_id;
	u32 user_sectors;

	/* tree */
	u32 root;
	u32 depth;		/* 0 = empty tree; leaves are level 0 */
	u32 node_cap;
	u64 epoch;		/* last epoch handed out */
	u64 committed_epoch;
	u64 commit_seq;		/* sb_seq of the commit in progress (node hdrs) */

	/* ping-pong superblock */
	u64 sb_seq;
	u32 sb_ppa;		/* newest durable superblock */
	u32 anchor[2];
	u32 sb_cur;		/* anchor index being appended */
	u32 sb_next_page;

	struct ftl_memdelta md;
	u32 md_hiwat;		/* commit when md.n reaches this */
	struct ftl_log log;
	struct ftl_stream st[FTL_NR_STREAMS];
	u32 nst_blk, nst_next_page;	/* node stream */

	struct ftl_blkinfo *bi;
	u32 nfree;
	u32 reserve;		/* free blocks kept back for GC and commits */
	u32 wl_erases;		/* erases since the last wear-levelling check */
	u32 ec_ppa[FTL_MAX_EC_PAGES];
	u32 nr_ec_pages;

	/* sweep */
	struct ftl_ws ws[FTL_MAX_TREE_DEPTH + 1];
	struct ftl_kv *merge_kv;
	u32 wcap;		/* entries in ws[1..].kv */
	u32 wcap0;		/* entries in ws[0].kv and merge_kv */

	/* buffers (all DMA buffers, one page each) */
	u8 *pg_a;		/* node writes, superblock, EC, summaries */
	u8 *pg_b;		/* data reads, GC page reads, mount scans */
	u8 *walk_pg[FTL_MAX_TREE_DEPTH];
	u32 *gc_p2l;		/* ppb * spp */

	struct ftl_ncache_ent *nc;
	u32 nc_n, nc_clock;

	struct ftl_stats stats;
};

/* ---- small helpers ------------------------------------------------------- */
static inline u32 ftl_ppa_page(const struct ftl *ftl, u32 ppa)
{
	return ppa >> ftl->geo.sec_shift;
}

static inline u32 ftl_ppa_slot(const struct ftl *ftl, u32 ppa)
{
	return ppa & (ftl->geo.spp - 1);
}

static inline u32 ftl_ppa_blk(const struct ftl *ftl, u32 ppa)
{
	return ftl_ppa_page(ftl, ppa) / ftl->geo.ppb;
}

static inline u32 ftl_page_ppa(const struct ftl *ftl, u32 page)
{
	return page << ftl->geo.sec_shift;
}

static inline u32 ftl_blk_page(const struct ftl *ftl, u32 blk, u32 pg)
{
	return blk * ftl->geo.ppb + pg;
}

/* header helpers (ftl_meta.c) */
void ftl_hdr_init(const struct ftl *ftl, u8 *pg, u32 magic, u64 seq,
		  u32 w0, u32 w1, u32 w2);
void ftl_hdr_seal(const struct ftl *ftl, u8 *pg);
bool ftl_hdr_check(const struct ftl *ftl, const u8 *pg, u32 magic);

/* ---- raw page layer wrappers (ftl_meta.c) -------------------------------- */
int ftl_nand_read(struct ftl *ftl, u32 page, u32 off, void *buf, u32 len);
int ftl_nand_prog(struct ftl *ftl, u32 page, const void *buf);
int ftl_nand_erase(struct ftl *ftl, u32 blk);

/* ---- blocks (ftl_meta.c) ------------------------------------------------- */
int ftl_blk_alloc(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		  u32 *out);
int ftl_blk_alloc_worn(struct ftl *ftl, u8 state, u8 kind, bool may_use_reserve,
		       u32 *out);
void ftl_blk_release(struct ftl *ftl, u32 blk);
void ftl_valid_inc(struct ftl *ftl, u32 ppa);
void ftl_valid_dec(struct ftl *ftl, u32 ppa);
void ftl_set_ro(struct ftl *ftl, int err, const char *why);
int ftl_node_page_alloc(struct ftl *ftl, u32 *page);

/* ---- memdelta + log (ftl_delta.c) ---------------------------------------- */
int ftl_md_init(struct ftl_memdelta *md, u32 max);
void ftl_md_free(struct ftl_memdelta *md);
void ftl_md_reset(struct ftl_memdelta *md);
struct ftl_delta *ftl_md_find(struct ftl_memdelta *md, u32 lba);
void ftl_md_sort(struct ftl_memdelta *md);
int ftl_md_touch(struct ftl *ftl, u32 lba);
int ftl_map_lookup(struct ftl *ftl, u32 lba, u32 *ppa);
int ftl_map_update(struct ftl *ftl, u32 lba, u32 ppa, u8 type, bool log);
int ftl_log_init(struct ftl *ftl);
void ftl_log_free(struct ftl *ftl);
int ftl_log_append(struct ftl *ftl, u8 type, u32 lba, u32 ppa, u64 epoch);
int ftl_log_sync(struct ftl *ftl);
int ftl_log_open_fresh(struct ftl *ftl);
void ftl_log_after_commit(struct ftl *ftl);
u32 ftl_log_tail_ppa(const struct ftl *ftl);
int ftl_log_replay(struct ftl *ftl, u32 tail_ppa, u64 tail_seq, u32 tail_prev,
		   u32 next_blk);

/* ---- B-tree (ftl_btree.c) ------------------------------------------------ */
int ftl_btree_init(struct ftl *ftl);
void ftl_btree_free(struct ftl *ftl);
int ftl_btree_lookup(struct ftl *ftl, u32 lba, u32 *ppa);
int ftl_btree_flush(struct ftl *ftl, const struct ftl_delta *d, u32 m, u64 seq);
typedef int (*ftl_walk_fn)(struct ftl *ftl, void *arg, u32 level, u32 node_ppa,
			   u32 key, u32 val);
int ftl_btree_walk(struct ftl *ftl, ftl_walk_fn fn, void *arg);
int ftl_btree_node_live(struct ftl *ftl, u32 ppa, u32 level, u32 key,
			bool *live);
void ftl_nc_invalidate_blk(struct ftl *ftl, u32 blk);
int ftl_btree_check(struct ftl *ftl, u32 *nr_keys);

/* ---- commit, mount, GC (ftl_meta.c) -------------------------------------- */
struct ftl *ftl_create(const struct ftl_geo *geo, const struct ftl_nand_ops *ops,
		       void *ctx, const struct ftl_params *par);
void ftl_destroy(struct ftl *ftl);
int ftl_format(struct ftl *ftl);
int ftl_mount(struct ftl *ftl);
int ftl_unmount(struct ftl *ftl);
int ftl_commit(struct ftl *ftl);
int ftl_gc_one(struct ftl *ftl);
int ftl_gc_block(struct ftl *ftl, u32 victim);
int ftl_wear_level(struct ftl *ftl, u32 spread);
void ftl_wear_range(struct ftl *ftl, u32 *cold_blk, u32 *cold_ec, u32 *max_ec);
int ftl_ensure_free(struct ftl *ftl);
int ftl_geo_init(struct ftl_geo *geo, u32 page_size, u32 ppb, u32 nblocks,
		 u32 sec_size);
int ftl_check_counts(struct ftl *ftl);
int ftl_peek_sec_size(const struct ftl_nand_ops *ops, void *ctx, u32 page_size,
		      u32 ppb, u32 *sec_size);

/* ---- sector I/O (ftl_io.c) ----------------------------------------------- */
int ftl_read_sector(struct ftl *ftl, u32 lba, void *dst);
int ftl_write_sector(struct ftl *ftl, u32 lba, const void *src);
int ftl_trim(struct ftl *ftl, u32 lba, u32 n);
int ftl_flush(struct ftl *ftl);
int ftl_maintain(struct ftl *ftl, bool idle);
int ftl_stream_program(struct ftl *ftl, int sid);
int ftl_stream_add(struct ftl *ftl, int sid, u32 lba, const void *src,
		   u32 old_ppa);
bool ftl_stream_pending(const struct ftl *ftl);
bool ftl_need_commit(const struct ftl *ftl);

#endif /* FTL_CORE_H */
