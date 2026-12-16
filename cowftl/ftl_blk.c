// SPDX-License-Identifier: GPL-2.0
/*
 * cowftl kernel glue: blk-mq disk on top of an MTD device.
 *
 * Load:   modprobe cowftl mtd=<name|index> [format=<same name>] [ro=1]
 * Disk:   /dev/cowftl0, logical block = the volume's sector size (4096 by
 *         default, chosen at format, read back from the superblock), volatile write
 *         cache with FUA: data is durable after REQ_PREFLUSH / REQ_FUA, or at
 *         the latest writeback_ms after it was written.
 *
 * Context rules
 *  - queue_rq() runs in the submission path: it only queues the request on a
 *    spinlock-protected list and kicks the worker. No sleeping, no FTL work.
 *  - All FTL work (I/O, flush, commit, GC, merges) runs in one ordered
 *    WQ_MEM_RECLAIM workqueue under ftl->lock, inside memalloc_noio_save()
 *    so reclaim can never recurse into this device. The FTL itself allocates
 *    nothing after mount.
 *  - Bio pages may be HIGHMEM: data is copied through kmap_local_page() into
 *    and out of the FTL's own kmalloc() DMA buffers; MTD never sees a bio page.
 *
 * The raw page layer is the MTD API. On the iPad that is apple_mtd on
 * apple_ppn (registers, CDMA, ECC status, bad-block table); cowftl does not
 * touch the controller, so there is never a second driver on it.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/mtd/mtd.h>
#include <linux/workqueue.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/jiffies.h>
#include "ftl_core.h"

static char *p_mtd;
module_param_named(mtd, p_mtd, charp, 0444);
MODULE_PARM_DESC(mtd, "MTD device name or number to put the FTL on");

static char *p_format;
module_param_named(format, p_format, charp, 0444);
MODULE_PARM_DESC(format, "Format if there is no valid volume: must repeat the MTD name");

static bool p_ro;
module_param_named(ro, p_ro, bool, 0444);
MODULE_PARM_DESC(ro, "Export the disk read-only");

static unsigned int p_sec_size;
module_param_named(sec_size, p_sec_size, uint, 0444);
MODULE_PARM_DESC(sec_size, "Logical block size for format (default min(4096, page)); an existing volume keeps its own");

static unsigned int p_memdelta = 16384;
module_param_named(memdelta_max, p_memdelta, uint, 0444);
MODULE_PARM_DESC(memdelta_max, "RAM delta entries before a batched commit");

static unsigned int p_op = 7;
module_param_named(op_percent, p_op, uint, 0444);
MODULE_PARM_DESC(op_percent, "Over-provisioning percent (format only)");

static unsigned int p_writeback_ms = 5000;
module_param_named(writeback_ms, p_writeback_ms, uint, 0644);
MODULE_PARM_DESC(writeback_ms, "Max age of unflushed writes before a background flush");

static unsigned int p_node_cap;
module_param_named(node_cap, p_node_cap, uint, 0444);
MODULE_PARM_DESC(node_cap, "B-tree fan-out override (testing, format only)");

static unsigned int p_wl_spread;
module_param_named(wl_spread, p_wl_spread, uint, 0444);
MODULE_PARM_DESC(wl_spread, "Static wear levelling: relocate the least-worn closed block once the erase-count spread exceeds this (0 = 64)");

static unsigned int p_user_sectors;
module_param_named(user_sectors, p_user_sectors, uint, 0444);
MODULE_PARM_DESC(user_sectors, "Exported size override in sectors (testing, format only)");

struct cowftl_dev {
	struct mtd_info *mtd;
	struct ftl *ftl;
	struct gendisk *disk;
	struct blk_mq_tag_set tag_set;
	struct workqueue_struct *wq;
	struct work_struct io_work;
	struct delayed_work bg_work;
	spinlock_t qlock;
	struct list_head queue;
	unsigned long last_io;
	unsigned long dirty_since;
	bool dirty;
	bool stopping;
	u8 *sec_buf;		/* one sector, CPU-only staging */
	struct dentry *dbg;
};

static struct cowftl_dev *cowftl;

/* ---- raw page layer: MTD ------------------------------------------------------ */

/*
 * Test-only power cut on a real MTD: "echo N > .../cut_after" makes the Nth
 * program or erase from now, and every NAND operation after it, fail without
 * reaching the flash, as if the power went between two operations. Only a
 * module reload brings the "power" back. A real cut can also tear the page
 * being programmed; cowftl_simmtd covers that, a real MTD cannot fake it.
 */
static atomic_t cut_left = ATOMIC_INIT(0);	/* 0: disarmed */
static atomic_t cut_dead = ATOMIC_INIT(0);

static int cut_set(const char *val, const struct kernel_param *kp)
{
	int n, ret = kstrtoint(val, 0, &n);

	if (ret)
		return ret;
	if (n < 0)
		return -EINVAL;
	atomic_set(&cut_left, n);
	if (n)
		pr_notice("cowftl: test power cut armed after %d program/erase ops\n", n);
	return 0;
}

static int cut_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d dead=%d\n", atomic_read(&cut_left), atomic_read(&cut_dead));
}

static const struct kernel_param_ops cut_ops = { .set = cut_set, .get = cut_get };
module_param_cb(cut_after, &cut_ops, NULL, 0644);
MODULE_PARM_DESC(cut_after, "Testing: the Nth program/erase from now and all NAND I/O after it fail (power cut)");

static bool mtdb_dead(void)
{
	return atomic_read(&cut_dead);
}

/* true when this program/erase is the one the test power cut stops */
static bool mtdb_cut(void)
{
	if (mtdb_dead())
		return true;
	if (atomic_read(&cut_left) > 0 && atomic_dec_and_test(&cut_left)) {
		atomic_set(&cut_dead, 1);
		pr_notice("cowftl: test power cut: NAND I/O fails from here until reload\n");
		return true;
	}
	return false;
}

static int mtdb_read(void *ctx, u32 page, u32 off, void *buf, u32 len)
{
	struct mtd_info *mtd = ctx;
	size_t retlen = 0;
	int ret;

	if (mtdb_dead())
		return -EIO;
	ret = mtd_read(mtd, (loff_t)page * mtd->writesize + off, len, &retlen, buf);
	if (ret == -EUCLEAN)
		return 1;	/* corrected: the FTL schedules a scrub */
	if (ret)
		return ret;
	return retlen == len ? 0 : -EIO;
}

static int mtdb_prog(void *ctx, u32 page, const void *buf)
{
	struct mtd_info *mtd = ctx;
	size_t retlen = 0;
	int ret;

	if (mtdb_cut())
		return -EIO;
	ret = mtd_write(mtd, (loff_t)page * mtd->writesize, mtd->writesize,
			&retlen, buf);
	if (ret)
		return ret;
	return retlen == mtd->writesize ? 0 : -EIO;
}

static int mtdb_erase(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;
	struct erase_info ei = {
		.addr = (loff_t)blk * mtd->erasesize,
		.len = mtd->erasesize,
	};

	if (mtdb_cut())
		return -EIO;
	return mtd_erase(mtd, &ei);
}

static int mtdb_isbad(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;

	if (mtdb_dead())
		return -EIO;
	return mtd_block_isbad(mtd, (loff_t)blk * mtd->erasesize);
}

static int mtdb_markbad(void *ctx, u32 blk)
{
	struct mtd_info *mtd = ctx;

	if (mtdb_dead())
		return -EIO;	/* a test cut must never mark a real block bad */
	return mtd_block_markbad(mtd, (loff_t)blk * mtd->erasesize);
}

static const struct ftl_nand_ops cowftl_mtd_ops = {
	.read = mtdb_read,
	.prog = mtdb_prog,
	.erase = mtdb_erase,
	.isbad = mtdb_isbad,
	.markbad = mtdb_markbad,
};

/* ---- request processing (worker) -------------------------------------------- */

/*
 * Copy between the request's pages and whole FTL sectors. rq_for_each_segment
 * yields single-page segments, so one kmap_local_page() per piece is enough.
 */
static int cowftl_rw(struct cowftl_dev *dev, struct request *rq, bool write)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	u32 lba = blk_rq_pos(rq) >> (ilog2(sec) - SECTOR_SHIFT);
	struct req_iterator iter;
	struct bio_vec bv;
	u32 fill = 0;
	int ret;

	rq_for_each_segment(bv, rq, iter) {
		u32 done = 0;

		while (done < bv.bv_len) {
			u32 n = min(bv.bv_len - done, sec - fill);
			u8 *p;

			if (!write && !fill) {
				ret = ftl_read_sector(ftl, lba, dev->sec_buf);
				if (ret)
					return ret;
			}
			p = kmap_local_page(bv.bv_page);
			if (write) {
				memcpy(dev->sec_buf + fill, p + bv.bv_offset + done, n);
			} else {
				memcpy(p + bv.bv_offset + done, dev->sec_buf + fill, n);
				flush_dcache_page(bv.bv_page);
			}
			kunmap_local(p);
			fill += n;
			done += n;
			if (fill == sec) {
				if (write) {
					ret = ftl_write_sector(ftl, lba, dev->sec_buf);
					if (ret)
						return ret;
				}
				lba++;
				fill = 0;
			}
		}
	}
	return fill ? -EIO : 0;
}

static blk_status_t cowftl_do_rq(struct cowftl_dev *dev, struct request *rq)
{
	struct ftl *ftl = dev->ftl;
	u32 shift = ilog2(ftl->geo.sec_size) - SECTOR_SHIFT;
	int ret;

	switch (req_op(rq)) {
	case REQ_OP_READ:
		ret = cowftl_rw(dev, rq, false);
		break;
	case REQ_OP_WRITE:
		ret = cowftl_rw(dev, rq, true);
		if (!ret && !dev->dirty) {
			dev->dirty = true;
			dev->dirty_since = jiffies;
		}
		if (!ret && (rq->cmd_flags & REQ_FUA)) {
			ret = ftl_flush(ftl);
			dev->dirty = false;
		}
		break;
	case REQ_OP_FLUSH:
		ret = ftl_flush(ftl);
		if (!ret)
			dev->dirty = false;
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		/* unmapped sectors read back as zeroes */
		ret = ftl_trim(ftl, blk_rq_pos(rq) >> shift,
			       blk_rq_bytes(rq) >> ilog2(ftl->geo.sec_size));
		break;
	default:
		return BLK_STS_NOTSUPP;
	}
	dev->last_io = jiffies;
	return errno_to_blk_status(ret);
}

static void cowftl_io_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(work, struct cowftl_dev, io_work);
	unsigned int noio = memalloc_noio_save();

	for (;;) {
		struct request *rq;
		blk_status_t st;

		spin_lock_irq(&dev->qlock);
		rq = list_first_entry_or_null(&dev->queue, struct request, queuelist);
		if (rq)
			list_del_init(&rq->queuelist);
		spin_unlock_irq(&dev->qlock);
		if (!rq)
			break;
		mutex_lock(&dev->ftl->lock);
		st = cowftl_do_rq(dev, rq);
		mutex_unlock(&dev->ftl->lock);
		blk_mq_end_request(rq, st);
		cond_resched();
	}
	memalloc_noio_restore(noio);
}

/* Submission path: queue and kick, nothing else. */
static blk_status_t cowftl_queue_rq(struct blk_mq_hw_ctx *hctx,
				    const struct blk_mq_queue_data *bd)
{
	struct cowftl_dev *dev = hctx->queue->queuedata;
	unsigned long flags;

	blk_mq_start_request(bd->rq);
	spin_lock_irqsave(&dev->qlock, flags);
	list_add_tail(&bd->rq->queuelist, &dev->queue);
	spin_unlock_irqrestore(&dev->qlock, flags);
	queue_work(dev->wq, &dev->io_work);
	return BLK_STS_OK;
}

static const struct blk_mq_ops cowftl_mq_ops = {
	.queue_rq = cowftl_queue_rq,
};

static const struct block_device_operations cowftl_fops = {
	.owner = THIS_MODULE,
};

/* ---- background: writeback timer, commits, GC, scrub, wear levelling -------- */

static void cowftl_bg_work(struct work_struct *work)
{
	struct cowftl_dev *dev = container_of(to_delayed_work(work),
					      struct cowftl_dev, bg_work);
	unsigned int noio = memalloc_noio_save();
	bool idle = time_after(jiffies, dev->last_io + HZ);
	int ret;

	mutex_lock(&dev->ftl->lock);
	if (dev->dirty &&
	    time_after(jiffies, dev->dirty_since + msecs_to_jiffies(p_writeback_ms))) {
		if (!ftl_flush(dev->ftl))
			dev->dirty = false;
	}
	ret = ftl_maintain(dev->ftl, idle);
	if (ret && ret != -EROFS)
		pr_warn("cowftl: background maintenance: %d\n", ret);
	mutex_unlock(&dev->ftl->lock);
	memalloc_noio_restore(noio);
	if (!READ_ONCE(dev->stopping))
		queue_delayed_work(dev->wq, &dev->bg_work, msecs_to_jiffies(250));
}

/* ---- debugfs ---------------------------------------------------------------- */

static int stats_show(struct seq_file *m, void *v)
{
	struct cowftl_dev *dev = m->private;
	struct ftl *ftl = dev->ftl;
	const struct ftl_stats *s = &ftl->stats;
	u32 b, nbad = 0, ec_min = U32_MAX, ec_max = 0, wear_blk, wear_cold, wear_hi;

	mutex_lock(&ftl->lock);
	for (b = 0; b < ftl->geo.nblocks; b++) {
		if (ftl->bi[b].state == FTL_BS_BAD) {
			nbad++;
			continue;
		}
		ec_min = min(ec_min, ftl->bi[b].ec);
		ec_max = max(ec_max, ftl->bi[b].ec);
	}
	seq_printf(m, "geometry: page %u ppb %u blocks %u sector %u (spp %u)\n",
		   ftl->geo.page_size, ftl->geo.ppb, ftl->geo.nblocks,
		   ftl->geo.sec_size, ftl->geo.spp);
	seq_printf(m, "volume: %08x sectors %u ro %d sb_seq %llu depth %u root %#x\n",
		   ftl->vol_id, ftl->user_sectors, ftl->ro,
		   (unsigned long long)ftl->sb_seq, ftl->depth, ftl->root);
	seq_printf(m, "blocks: free %u reserve %u bad %u ec %u..%u\n",
		   ftl->nfree, ftl->reserve, nbad, ec_min, ec_max);
	seq_printf(m, "memdelta: %u/%u epoch %llu committed %llu log blocks %u\n",
		   ftl->md.n, ftl->md.max, (unsigned long long)ftl->epoch,
		   (unsigned long long)ftl->committed_epoch, ftl->log.nblocks);
	seq_printf(m, "user: reads %llu writes %llu trims %llu flushes %llu\n",
		   s->user_reads, s->user_writes, s->user_trims, s->flushes);
	seq_printf(m, "prog: data %llu gc %llu node %llu log %llu super %llu ec %llu sum %llu fail %llu\n",
		   s->prog_data, s->prog_gc, s->prog_node, s->prog_log,
		   s->prog_super, s->prog_ec, s->prog_sum, s->prog_fail);
	seq_printf(m, "erases %llu (fail %llu) commits %llu gc data %llu node %llu moved %llu walk_p2l %llu\n",
		   s->erases, s->erase_fail, s->commits, s->gc_data_blocks,
		   s->gc_node_blocks, s->gc_moved, s->walk_p2l);
	seq_printf(m, "replayed %llu barriers %llu scrub %llu ncache hit %llu miss %llu\n",
		   s->replayed, s->log_barriers, s->scrub_marks, s->nc_hit, s->nc_miss);
	seq_printf(m, "free-block markers %llu, bad blocks kept from the EC table %llu\n",
		   s->prog_mark, s->bad_kept);
	wear_cold = wear_hi = 0;
	ftl_wear_range(ftl, &wear_blk, &wear_cold, &wear_hi);
	seq_printf(m, "wear levelling: %llu blocks moved, spread limit %u, closed ec %u..%u\n",
		   s->wl_moves, ftl->par.wl_spread, wear_cold, wear_hi);
	mutex_unlock(&ftl->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stats);

/* Full invariant check: tree structure and exact live-unit accounting. */
static int check_show(struct seq_file *m, void *v)
{
	struct cowftl_dev *dev = m->private;
	u32 keys = 0;
	int tree, counts;

	mutex_lock(&dev->ftl->lock);
	tree = ftl_btree_check(dev->ftl, &keys);
	counts = ftl_check_counts(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
	seq_printf(m, "tree %s (%d), %u keys; counts %s (%d)\n",
		   tree ? "BAD" : "ok", tree, keys, counts ? "BAD" : "ok", counts);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(check);

/* ---- setup -------------------------------------------------------------------- */

static struct mtd_info *cowftl_get_mtd(const char *name)
{
	unsigned int num;

	if (!kstrtouint(name, 0, &num))
		return get_mtd_device(NULL, num);
	return get_mtd_device_nm(name);
}

static int cowftl_open_ftl(struct cowftl_dev *dev)
{
	struct mtd_info *mtd = dev->mtd;
	struct ftl_params par = {
		.memdelta_max = p_memdelta,
		.op_percent = p_op,
		.node_cap = p_node_cap,
		.user_sectors = p_user_sectors,
		.wl_spread = p_wl_spread,
		.mark_free = true,
	};
	struct ftl_geo geo;
	u32 sec;
	int ret;

	/* the iPad's UBI root and boot slot: never, whatever the parameters say */
	if (!strcmp(mtd->name, "apple-nand") || !strcmp(mtd->name, "apple-nand-reserved")) {
		pr_err("cowftl: %s is the iPad's UBI root or boot slot: refusing it (use apple-nand-raw)\n",
		       mtd->name);
		return -EPERM;
	}

	if (mtd->type != MTD_NANDFLASH && mtd->type != MTD_MLCNANDFLASH) {
		pr_err("cowftl: %s is not NAND (type %u)\n", mtd->name, mtd->type);
		return -EINVAL;
	}
	if (mtd->type == MTD_MLCNANDFLASH)
		pr_warn("cowftl: %s is MLC: paired-page loss on power cut is not covered\n",
			mtd->name);
	if (!p_ro && !(mtd->flags & MTD_WRITEABLE)) {
		pr_err("cowftl: %s is read-only\n", mtd->name);
		return -EROFS;
	}
	/* an existing volume decides its sector size; format uses the param */
	ret = ftl_peek_sec_size(&cowftl_mtd_ops, mtd, mtd->writesize,
				mtd->erasesize / mtd->writesize, &sec);
	if (ret == -ENODATA)
		sec = p_sec_size ? p_sec_size : min_t(u32, 4096, mtd->writesize);
	else if (ret)
		return ret;
	else if (p_sec_size && p_sec_size != sec)
		pr_warn("cowftl: volume has %u-byte sectors, ignoring sec_size=%u\n",
			sec, p_sec_size);
	if (sec > PAGE_SIZE) {
		pr_err("cowftl: sector size %u > PAGE_SIZE\n", sec);
		return -EINVAL;
	}
	ret = ftl_geo_init(&geo, mtd->writesize, mtd->erasesize / mtd->writesize,
			   mtd_div_by_eb(mtd->size, mtd), sec);
	if (ret) {
		pr_err("cowftl: unsupported geometry: page %u, block %u, size %llu\n",
		       mtd->writesize, mtd->erasesize, (unsigned long long)mtd->size);
		return ret;
	}
	dev->ftl = ftl_create(&geo, &cowftl_mtd_ops, mtd, &par);
	if (!dev->ftl)
		return -ENOMEM;

	mutex_lock(&dev->ftl->lock);
	ret = ftl_mount(dev->ftl);
	if (ret == -ENODATA && p_format && sysfs_streq(p_format, mtd->name)) {
		pr_notice("cowftl: formatting %s\n", mtd->name);
		ret = ftl_format(dev->ftl);
	} else if (ret == -ENODATA) {
		pr_err("cowftl: no cowftl volume on %s (load with format=%s to create one)\n",
		       mtd->name, mtd->name);
	}
	mutex_unlock(&dev->ftl->lock);
	return ret;
}

static int cowftl_add_disk(struct cowftl_dev *dev)
{
	struct ftl *ftl = dev->ftl;
	u32 sec = ftl->geo.sec_size;
	struct queue_limits lim = {
		.logical_block_size = sec,
		.physical_block_size = sec,
		.io_min = ftl->geo.page_size,
		.max_hw_sectors = 512,		/* 256 KiB per request */
		.max_hw_discard_sectors = 2048,	/* 1 MiB: bounded work per request */
		.discard_granularity = sec,
		.max_write_zeroes_sectors = 2048,
		.features = BLK_FEAT_WRITE_CACHE | BLK_FEAT_FUA,
	};
	int ret;

	dev->tag_set.ops = &cowftl_mq_ops;
	dev->tag_set.nr_hw_queues = 1;
	dev->tag_set.queue_depth = 64;
	dev->tag_set.numa_node = NUMA_NO_NODE;
	dev->tag_set.driver_data = dev;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 14, 0)
	dev->tag_set.flags = BLK_MQ_F_SHOULD_MERGE;
#endif
	ret = blk_mq_alloc_tag_set(&dev->tag_set);
	if (ret)
		return ret;
	dev->disk = blk_mq_alloc_disk(&dev->tag_set, &lim, dev);
	if (IS_ERR(dev->disk)) {
		ret = PTR_ERR(dev->disk);
		dev->disk = NULL;
		goto err_tags;
	}
	dev->disk->fops = &cowftl_fops;
	dev->disk->private_data = dev;
	snprintf(dev->disk->disk_name, sizeof(dev->disk->disk_name), "cowftl0");
	set_capacity(dev->disk, (sector_t)ftl->user_sectors << (ilog2(sec) - SECTOR_SHIFT));
	if (p_ro || ftl->ro)
		set_disk_ro(dev->disk, true);
	ret = add_disk(dev->disk);
	if (ret)
		goto err_disk;
	return 0;
err_disk:
	put_disk(dev->disk);
	dev->disk = NULL;
err_tags:
	blk_mq_free_tag_set(&dev->tag_set);
	return ret;
}

static void cowftl_free(struct cowftl_dev *dev)
{
	if (dev->wq)
		destroy_workqueue(dev->wq);
	ftl_destroy(dev->ftl);
	kfree(dev->sec_buf);
	if (dev->mtd)
		put_mtd_device(dev->mtd);
	kfree(dev);
}

static int __init cowftl_init(void)
{
	struct cowftl_dev *dev;
	int ret;

	if (!p_mtd) {
		pr_err("cowftl: mtd=<name|number> is required\n");
		return -EINVAL;
	}
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	spin_lock_init(&dev->qlock);
	INIT_LIST_HEAD(&dev->queue);
	INIT_WORK(&dev->io_work, cowftl_io_work);
	INIT_DELAYED_WORK(&dev->bg_work, cowftl_bg_work);
	dev->last_io = jiffies;

	dev->mtd = cowftl_get_mtd(p_mtd);
	if (IS_ERR(dev->mtd)) {
		ret = PTR_ERR(dev->mtd);
		dev->mtd = NULL;
		pr_err("cowftl: no MTD device %s (%d)\n", p_mtd, ret);
		goto err;
	}
	dev->sec_buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	dev->wq = alloc_ordered_workqueue("cowftl", WQ_MEM_RECLAIM);
	if (!dev->sec_buf || !dev->wq) {
		ret = -ENOMEM;
		goto err;
	}
	ret = cowftl_open_ftl(dev);
	if (ret)
		goto err;
	ret = cowftl_add_disk(dev);
	if (ret)
		goto err_unmount;

	dev->dbg = debugfs_create_dir("cowftl", NULL);
	debugfs_create_file("stats", 0444, dev->dbg, dev, &stats_fops);
	debugfs_create_file("check", 0400, dev->dbg, dev, &check_fops);
	queue_delayed_work(dev->wq, &dev->bg_work, msecs_to_jiffies(250));
	cowftl = dev;
	pr_info("cowftl: %s -> %s, %llu MiB, %u-byte sectors\n", dev->mtd->name,
		dev->disk->disk_name,
		((unsigned long long)dev->ftl->user_sectors * dev->ftl->geo.sec_size) >> 20,
		dev->ftl->geo.sec_size);
	return 0;

err_unmount:
	mutex_lock(&dev->ftl->lock);
	ftl_unmount(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
err:
	cowftl_free(dev);
	return ret;
}

static void __exit cowftl_exit(void)
{
	struct cowftl_dev *dev = cowftl;
	int ret;

	debugfs_remove_recursive(dev->dbg);
	del_gendisk(dev->disk);		/* waits for in-flight requests */
	WRITE_ONCE(dev->stopping, true);
	cancel_delayed_work_sync(&dev->bg_work);
	flush_workqueue(dev->wq);
	mutex_lock(&dev->ftl->lock);
	ret = ftl_unmount(dev->ftl);
	mutex_unlock(&dev->ftl->lock);
	if (ret)
		pr_err("cowftl: final commit failed (%d)\n", ret);
	put_disk(dev->disk);
	blk_mq_free_tag_set(&dev->tag_set);
	cowftl_free(dev);
}

module_init(cowftl_init);
module_exit(cowftl_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Batched delta-logged copy-on-write B-tree FTL");
