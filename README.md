# cowftl: batched delta-logged copy-on-write B-tree FTL

A Linux flash translation layer for raw NAND on 32-bit ARMv7-A (Apple A5,
iPad mini 1 class, ~512 MB RAM), written to the spec in `CLAUDE.md`.

In plain words: NAND can't overwrite a page in place, and a whole block has to
be erased before any of its pages can be written again. An FTL hides that.
It writes every new sector to a fresh spot, remembers where each sector now
lives, and cleans up blocks that are full of old copies. cowftl keeps that
"where is sector N" map in a B-tree stored on the flash itself. Recent changes
are kept in RAM and in a small append-only log, and are folded into the tree
in sorted batches. A power cut at any moment loses nothing that was flushed.

**Status:** built and tested on the simulator (userspace, x86-64 and ARMv7
under qemu), as kernel modules in a KVM guest running this PC's kernel, and
**on the iPad itself** (its own 6.12 kernel, build #47) with a RAM-backed
simulated NAND of the iPad's real SLC geometry. It has not written the iPad's
NAND: that needs a separate go-ahead (see "Getting onto the iPad").

## Files

| file | what |
|---|---|
| `ftl_core.h` | types, on-flash layouts (byte offsets), all prototypes |
| `ftl_delta.c` | memdelta (bounded RAM delta table) + on-flash delta log + replay |
| `ftl_btree.c` | CoW B+tree: lookup, batched sweep flush (split/merge), walk, checker |
| `ftl_meta.c` | blocks + allocation, ping-pong superblock commit, format, mount/recovery, GC, wear levelling |
| `ftl_io.c` | sector read/write/trim/flush, write buffers, background maintenance |
| `ftl_blk.c` | kernel glue: blk-mq gendisk, MTD raw page backend, workqueues, debugfs |
| `ftl_sim.c/.h` | simulated raw NAND with rule checks and fault injection |
| `ftl_simmtd.c` | the simulator as an MTD device (`cowftl_simmtd.ko`), power-cut switch in sysfs |
| `ftl_compat.h`, `user/` | the only kernel/userspace difference (shim for the test harness) |
| `Kbuild` | `cowftl.ko`, `cowftl_simmtd.ko` |
| `tests/` | harness, benchmark, mutation tester, call-graph checker, KVM bench |

The core (`ftl_delta/btree/meta/io/sim.c`) is the same C in the kernel and in
the harness. There is no assembly: nothing here is CPU-bound enough to need it
(NAND programs take milliseconds), and CRC32 is the kernel's `crc32_le()`.

## Design

```
 blk-mq queue_rq ──list──▶ ordered WQ_MEM_RECLAIM worker (ftl->lock, memalloc_noio)
                              │
     ftl_io.c   write buffer per stream (user, GC): one NAND page of sectors
                              │ page programmed ─▶ only then: map update + log entry
     ftl_delta.c  memdelta (hash, ≤ memdelta_max)  ──▶  delta log pages (CRC chain)
                              │ watermark / log budget / unmount / node GC
     ftl_btree.c  sorted sweep: merge runs into leaves, split/absorb, CoW bottom-up
                              │
     ftl_meta.c   EC table pages ─▶ superblock (ping-pong anchors) = commit point
                              │
     MTD: apple_mtd → apple_ppn on the iPad, cowftl_simmtd / nandsim in tests
```

* **Addresses.** Sector = 4 KiB (the volume's own setting, stored in the
  superblock). `ppa = (page << log2(sectors per page)) | slot`, 32-bit.
* **Write path.** Sectors are staged in a one-page buffer (a rewrite of a
  staged sector replaces it in RAM). When the page is full or on flush it is
  programmed, and only then are its `(lba → ppa)` updates applied and logged.
  A log page can never refer to data that is not on flash. The last page of
  every data block is a summary (the lba of each slot) that GC reads.
* **memdelta.** A fixed hash over a dense entry array, `(lba, ppa, epoch_seq,
  type)`, one entry per lba, so overwrites and trims coalesce. No allocation
  after mount.
* **Delta log.** Page header: magic, CRC32, volume id, `log_seq`,
  `prev_log_ppa`, `entry_count`, `next_log_blk` (pre-allocated and erased
  before it is named). 16-byte entries `PUT`, `TRIM`, `BARRIER` (per
  REQ_PREFLUSH), `CHECKPOINT_REF` (first entry after a commit; names the
  superblock it follows).
* **Batched CoW sweep.** memdelta is sorted and swept left to right with one
  working node per level (`ws[]`, a fixed path array, depth ≤ 6). Each run of
  entries that falls in one leaf is merged in a single linear pass. A node is
  closed when the sweep leaves its range. Closing writes it as one or more
  evenly filled pieces (split) and replaces its entry in the parent's working
  copy, so new PPAs propagate bottom-up. An underfull node absorbs its right
  sibling while still open (merge); empty nodes disappear; the root splits
  upward or collapses. No recursion anywhere (checked, see below).
* **Commit.** Sweep → erase-count table pages → one superblock page
  (`root_ppa`, `depth`, `committed_epoch`, log tail/seq/prev, next log block,
  EC page list). Superblocks are appended to one of two anchor blocks (first
  two good blocks of 0..7). When it fills, the other is erased and used. The
  first commit after every mount always switches anchors.
* **Mount / recovery.** Newest CRC-valid superblock → replay the log from its
  tail while CRC, seq and prev chain hold, applying `epoch > committed_epoch`
  into memdelta (no tree reads) → one in-order walk of the committed tree
  counts live nodes and every leaf entry memdelta doesn't override, plus the
  replayed PUTs (exact per-block counts) → blocks with nothing live are free →
  fresh log block + recovery commit. Blocks that were open at the cut are
  simply closed; nothing is ever programmed behind a page that may be torn.
* **GC.** Greedy by live fraction; retired (program failure) and scrub
  (ECC-corrected read) blocks first; erase count breaks ties. Data blocks:
  summary (or, for a block that was open at a power cut, a tree walk) gives
  the reverse map, live sectors are copied through the GC stream with a
  conditional remap, the log is synced, then the block is released. Node
  blocks: live nodes are found by their first key and re-written by forcing
  their paths into the next sweep. Allocation always takes the least-worn free
  block (dynamic wear levelling); idle maintenance moves cold data whose
  block lags the most-worn one (static wear levelling).
* **Bad blocks.** A program failure retires the block (its data is moved by
  GC first). A failed erase only makes the block a suspect: it is marked bad
  on flash once a later erase succeeds, proving the device works. Three
  failures in a row mean the device or controller, not the blocks (a PPN
  wedged until a reset, a dead supply): the FTL goes read-only and marks
  nothing, so a controller fault can never burn good blocks for good.
* **Erase safety (the rule everything hangs on).** A data block is released
  only after the log entries that emptied it are durable. A node block is
  released only after the commit that superseded its nodes. Released blocks
  are erased when allocated.

### 32-bit ARM rules, and where they are enforced

* No struct is ever cast onto a flash/DMA buffer. Every on-flash field goes
  through `get/put_unaligned_le*()`. The ARM objects build with
  `-mno-unaligned-access` and come out with no `Tag_CPU_unaligned_access`.
  The harness builds with `-Wcast-align=strict` and UBSan alignment checks,
  and the userspace shim's helpers are byte-wise.
* No 64-bit division (the first ARM build caught two `__aeabi_uldivmod`s;
  both fixed). No HIGHMEM page ever reaches MTD: bio data is copied with
  `kmap_local_page()` into the FTL's own `kmalloc()` buffers.
* DMA buffers: every buffer handed to the raw page layer comes from
  `ftl_dma_alloc()` (kmalloc, `ARCH_DMA_MINALIGN`, whole cache lines, its own
  allocation). `ftl_dma_ok()` checks it on every call: not on the stack, not
  vmalloc, lowmem, aligned. The `dma_map_single()`/unmap and stop-before-unmap
  rules from the spec belong to the controller driver (`apple_ppn`), which is
  the one doing DMA.
* Context: `queue_rq()` only links the request onto a spinlocked list.
  Everything else runs in one ordered `WQ_MEM_RECLAIM` workqueue inside
  `memalloc_noio_save()`. Nothing is allocated after mount.
* Stack: GCC's own call graph of the ARM modules (`make callgraph`) has no
  cycles. The worst path from a work item is **1016 bytes over 20 frames**
  (write → GC → log sync → commit → split → allocation → erase), leaving ~7 KB
  for MTD and the driver below.

## Deliberate departures from CLAUDE.md

1. **No new NAND controller driver.** The spec's bottom layer is "drives A5
   flash controller registers, DMA/IRQ". On this iPad that layer already
   exists and is proven: `apple_ppn` (PPN commands, CDMA, status/ECC) under
   `apple_mtd` (MTD, SLC mode, bad blocks from the VFL table). A second driver
   on the same controller is exactly the 16 Nov incident. So cowftl's raw page
   layer is the `ftl_nand_ops` seam over MTD. That device has `oobsize = 0`,
   so all FTL metadata is in-band (summaries, headers), never in OOB.
2. **REQ_PREFLUSH syncs the log, it doesn't fold the tree.** Durability is the
   same (log entries are durable). The tree is folded at the memdelta
   watermark, at the log budget (`log_max_blocks`), for node GC and at
   unmount. Folding on every ext4 flush would throw the batching away.
3. **Point mappings, not extents.** Leaves hold `(lba, ppa)` pairs, 2044 per
   16 KiB node. Extents would shrink the tree for sequential data and are the
   obvious next step.
4. **Merges happen in the sweep** (absorb the right sibling), in the worker,
   not as a separate pass. **BARRIER/CHECKPOINT_REF are log entry types**, not
   memdelta states. memdelta also has a RAM-only `TOUCH` used by node GC.
5. **Nothing about free space is persisted**. Live counts are rebuilt exactly
   at mount (one tree walk). Only erase counts are stored, in the commit.

## Tests and results (2026-12-15)

`make test` (x86-64, ASan + UBSan + LeakSanitizer): **23 tests, 0 failed,
~12.6 M checks**. `make test-arm` runs the same harness as an ARMv7 static
binary under qemu-arm (Cortex-A9 model). For the 18 deterministic tests the
op-by-op NAND trace (946,578 reads/programs/erases, each with the CRC of the
data) is byte-identical between x86-64 and ARMv7.

Every test checks: data (each sector carries its lba and a version, so
misplaced, stale or torn data is caught), B-tree invariants, exact per-block
live counts against a recount, zero simulator rule violations (program twice,
out-of-order program, program after torn erase) and zero WARNs.

| test | covers |
|---|---|
| basic, coalesce | round trips, unmapped = zeroes, 1000 rewrites = 0 programs + 1 memdelta entry |
| splits | fan-out 8: depth 5, ~5,260 node writes, then trim everything back to an empty tree |
| random_* | 40–60 k mixed ops (write/trim/read/flush/remount) on 3 geometries incl. 16 KiB/4 KiB |
| gc_fill | fill to 100%, overwrite 5× at 7% OP: 1,300+ data and 170+ node GC blocks |
| torn_tail, torn_contents | torn log page (header intact, CRC catches it); torn superblock falls back |
| reuse_before_sync | emptied block reused before its overwrites were durable, then cut |
| stale_log_page | CRC-valid page that doesn't continue the chain ends replay |
| bad_blocks, read_errors | factory bad blocks incl. block 0, 8 program failures, erase failure (marked once another erase works), ECC-corrected → scrub, uncorrectable → -EIO |
| wedged_erase | every erase fails: read-only after 3, **no block marked bad**; fine again on the next mount |
| dma_rules, unaligned | stack/heap/misaligned/overrun buffers refused; parsing at offsets 0–7 |
| anchor_pingpong, wear | 100 commits over both anchors; static WL keeps erase counts within 84..92 after 54 k hot writes |
| crash_sweep_* | **power cut at every one of 1,645 / 2,921 NAND operations** of a workload with commits, GC (data and node), log block switches and an anchor switch; torn op lands nothing, part or all |
| crash_sweep_mount | as above plus a second cut during the recovery mount |
| crash_long_* | 300 cuts each on one volume without reformatting |

**Mutation testing** (`make mutate`): 14 deliberately re-introduced bugs
(erase before log sync, trusting torn or stale log pages, logging before
programming, no anchor switch after mount, count drift, GC resurrecting old
data, marking bad on the first failed erase, never marking it, ...); the suite
must fail on each: **14/14 caught**. The first round
caught 9/15. Two misses were real test gaps, now closed by
`reuse_before_sync` and `stale_log_page`. Two were equivalent mutations (the
B-tree routing clamps, so they only cost work) and were dropped. Two GC
liveness checks each masked the other's removal, so they are now one mutation.
A later round missed the CRC mutation because torn-contents coverage was
random, which is why `torn_contents` exists.

**Kernel** (`make vmtest`, this PC's 7.3.6 kernel in KVM, nothing on the host
touched): on `cowftl_simmtd` shaped like the iPad (16 KiB pages, 64-page
blocks, 4 KiB sectors): ext4 round trip, detach/attach + e2fsck, fio random
4K writes at QD16 with crc32c verify (again after re-attach), 4 concurrent fio
jobs, blkdiscard → zeroes, a wedged controller (every erase fails: read-only,
nothing marked bad, fsync'd data intact after re-attach). Then **20 power
cuts under ext4**, each one
checked: the cut fired, the FTL recovered, exact accounting, ext4 journal
replay, `e2fsck -fn` clean, every file synced before any cut still matches its
sha256. Same on the kernel's own `nandsim` (2 KiB pages, OOB, ECC). No
WARN/BUG/hung task in a kernel log that is checked not to have wrapped.
Result: **135/135**, see `build/vm-results/guest.log`.

**On the iPad** (`tests/ipad-run.sh`, 2026-12-15, kernel #47, nothing written
to NAND): `cowftl_simmtd` in RAM with the real SLC geometry (16 KiB pages,
128-page blocks, 48 blocks = 96 MiB, 31 MiB disk), cowftl on top, files in
tmpfs. The script refuses to load cowftl unless the simulated device exists
and is not `mtd0` (the UBI root). Result of the final run: **229/229**:
format/attach, 16 MiB O_DIRECT round trip, ext4 + detach/attach + `e2fsck`,
discard, the wedged-controller check, and **40 power cuts under ext4** (all
fired; 10 forced at 85% full), each followed by recovery (attach 0.02–0.05 s
on the A5 with up to 5,007 log entries to replay), exact accounting, journal
replay, a clean `e2fsck -fn` and every synced file matching its sha256. Zero
NAND rule violations, zero kernel alignment fixups (`/proc/cpu/alignment`),
no WARN/BUG/Oops in the run's complete kernel log (followed via `/dev/kmsg`,
sequence numbers gap-free, because the ring buffer wraps during a run). The
UBI root hashed identically (14,090 files) before and after.

That run is also where the bad-block rule above came from. The first iPad run
logged two "block N marked bad" per cut: after the cut every erase failed, and
the FTL marked two good blocks bad before its three-strikes rule went
read-only. In the simulator those marks were RAM-only, but on real NAND a
wedged controller would have burnt good blocks. The fix, a test, two
mutations and a wedged-controller switch (`fail_erase_all`) on
`cowftl_simmtd` followed; the final iPad run logged no marks.

**Numbers** (`build/ftl_bench`, simulator, 16 KiB pages, 128-page SLC blocks,
512 MiB, memdelta_max 16384; WA = NAND bytes programmed / user bytes, random
writes over the whole, full volume):

| op_percent | exported | seq. fill | random 4K, fsync/64 | random 4K, fsync/1 |
|---|---|---|---|---|
| 0 | 84.1% | WA 1.03 | WA 6.65 | WA 17.9 |
| **7 (default)** | 78.5% | WA 1.03 | WA 3.74 | WA 13.1 |
| 20 | 68.2% | WA 1.03 | WA 2.16 | WA 10.9 |

* RAM: 2.43 MiB at these settings (most of it sweep buffers), fixed at mount.
* fsync per 4 KiB write is the worst case: each flush programs a 16 KiB page
  for one 4 KiB sector plus a log page (the iPad's MTD has no OOB to
  piggy-back metadata on). ext4 with `discard` lowers the GC share.
* Mount after a crash with 11,994 entries to replay (op 0): 465 page reads
  (7.3 MiB). The first version looked every replayed entry up in the tree:
  7,039 reads (110 MiB) for the same volume. That is now one in-order walk.

## Build and run

```
make test          # userspace harness (ASan/UBSan)          TESTS="basic splits" to pick
make test-arm      # ARMv7 build in the cascadia-build container, run under qemu-arm
make bench         # WA / RAM / recovery numbers   BENCH_ARGS="256 16384 7" = blocks memdelta op%
make kmod          # modules for this PC's kernel  -> build/kmod-host/
make kmod-arm      # modules for stage4/real-slim  -> build/kmod-arm/ (tree mounted read-only)
make vmtest        # KVM bench (root-free)          tests/vmtest.sh N = N power cuts
make callgraph     # ARM call graph: no recursion + worst-case stack
make mutate        # mutation testing
```

On the iPad (RAM only): copy `build/kmod-arm/*.ko` and `tests/ipad-run.sh` to
`/tmp/cowftl/` (tmpfs), run `CUTS=40 setsid sh /tmp/cowftl/ipad-run.sh
</dev/null >/dev/null 2>&1 &` and read `/tmp/cowftl/run.log`. 96 MiB of RAM
while it runs.

Kernel use: `insmod cowftl.ko mtd=<name|number> [format=<same name>]`.
Without a volume and without `format=` repeating the MTD name, it refuses to
touch the device. `/sys/kernel/debug/cowftl/{stats,check}` (`check` runs the
full tree + accounting check). Parameters: `memdelta_max`, `op_percent`
(format), `sec_size` (format), `writeback_ms` (max age of unflushed writes),
`ro`.

## Getting onto the iPad (not done: needs a go-ahead naming the NAND write)

The iPad's whole former FTL area is the UBI root (`ubi0:rootfs`), and the
`mtd_area=reserved` area is 6 blocks, too small (cowftl needs ≥ 16 + its
reserve). Ways to run it there, least invasive first:

1. **On a UBI volume via gluebi.** Rebuild the kernel with
   `CONFIG_MTD_UBI_GLUEBI=y` (currently not set), create a small volume, run
   cowftl on its MTD. The existing root is untouched, but it still writes NAND
   (through UBI), so it needs the go-ahead. UBI already does wear levelling and
   bad blocks, so this tests the code on the real CPU, memory and kernel, not
   the raw-NAND path.
2. **A raw MTD region.** Shrink or relocate part of the UBI area so apple_mtd
   can expose a dedicated range. That is a partition-layout change on the
   only system the iPad has: a separate, explicit decision.

Done before either: the ARM kernel build of the code on the iPad's own kernel
with RAM-backed NAND (above). What that cannot show is the real controller:
apple_ppn's timing, its error statuses (0x42 scrub, 0x61, 0x51 after an
abandoned write) as cowftl sees them through apple_mtd, and real power loss.
