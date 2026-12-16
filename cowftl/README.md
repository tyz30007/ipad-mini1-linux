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
under qemu), as kernel modules in a KVM guest running this PC's kernel, **on
the iPad** with a RAM-backed simulated NAND of its real SLC geometry, and
**on the iPad's real raw NAND** (2026-12-15, kernel #48): 128 SLC eraseblocks
(256 MiB) split off the UBI root with `apple_ftl.mtd_raw=128`, 126/126 checks
including 20 power cuts (see "On the iPad's real NAND"). Format v2 (extents,
wear levelling under load) on kernel #49, 2026-12-16: RAM run 229/229, real
NAND 126/126. Since kernel #50 (2026-12-17) the iPad loads it at every boot
(see "Installed on the iPad").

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
| `ipad/` | iPad install: `install-ipad.sh`, the boot script `cowftl-boot`, the Cascadia stage2 hook patch |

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
* **Extent leaves** (format v2). A leaf entry is `(lba, ppa, len)`: sectors
  `lba..lba+len-1` live at `ppa..ppa+len-1`, inside one data block. The merge
  splits a run where a delta lands in it (head, the new sector, tail) and joins
  every pair of runs that continue each other, so a sequentially written file
  costs one entry per data block (508 sectors on the iPad) instead of one per
  4 KiB sector: 20,000 sequential sectors fit in one leaf instead of 17.
  memdelta and the log stay per sector; walks expand runs, so accounting and
  GC see sectors as before. 12-byte entries: fan-out 1,362 per 16 KiB node.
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
  block (dynamic wear levelling).
* **Static wear levelling.** When the erase-count spread between the most-worn
  usable block and the least-worn closed block (data or nodes) exceeds
  `wl_spread` (module parameter, default 64), that block is relocated: its data
  through a third write stream that opens the *most*-worn free block (cold data
  lets it rest), and the freed block rejoins the pool. Checked when idle and,
  because a busy device never idles, every 16 erases. The first version ran
  only when idle, and the iPad's power-loss rounds never were: their raw dumps
  showed erase counts 1..176 with one data block stuck at 28 (`ecdump.py`).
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
  cycles. The worst path from a work item is **1088 bytes over 21 frames**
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
3. **Extents in the tree only.** Leaves hold runs; memdelta and the delta log
   stay one entry per sector, where coalescing overwrites matters more than
   size. (Format v1, one leaf entry per sector, is refused at mount with a
   message: reformat.)
4. **Merges happen in the sweep** (absorb the right sibling), in the worker,
   not as a separate pass. **BARRIER/CHECKPOINT_REF are log entry types**, not
   memdelta states. memdelta also has a RAM-only `TOUCH` used by node GC.
5. **Nothing about free space is persisted**. Live counts are rebuilt exactly
   at mount (one tree walk). Only erase counts are stored, in the commit.

## Tests and results (2026-12-15)

`make test` (x86-64, ASan + UBSan + LeakSanitizer): **35 tests, 0 failed,
~21.2 M checks** (11 min on this PC). `make test-arm` runs the same harness as an ARMv7 static
binary under qemu-arm (Cortex-A9 model): all 35 tests pass there too, with the
same 21,218,556 checks (18 min). For the 18 deterministic tests the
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
| anchor_pingpong, wear | 100 commits over both anchors; static WL keeps erase counts within 38..46 after 48 k hot writes (WL called directly) |
| wear_busy | the kernel's view: only the busy worker's `ftl_maintain()`, never idle, cold data everywhere: spread stays within `wl_spread` + 8 (32..42 at 16; before the fix 1..129; cold copies parked on the least-worn block instead: 24..54, fails) |
| wear_range | the range debugfs reports is the one wear levelling acts on (closed data/node blocks vs most worn), not the anchor spares' erase count 1 |
| wear_idle_stream | GC copies, then only already-empty victims: the GC stream's open block idles; every usable block still within `wl_spread` + 8 (37..51; 23..51 before sealing idle stream blocks) |
| ec_after_crash, ec_anchor | after a cut, every block's erase count equals the erases the simulated NAND did: data and log blocks erased since the last commit, and an anchor switched by the last commit |
| ec_crash_long | 80 random cuts with GC and commits: counts never above the NAND's; 37 erases missing (196 without replay counting) |
| extents | 20,000 sequential 4 KiB sectors in **1 leaf** (17 as points), then lone overwrites/trims split runs, a sequential rewrite joins them, remount |
| crash_sweep_wl | power cut at every NAND operation inside the 11 workload steps that moved a cold block (210 cut points, 32 s); a full sweep of the same workload (every op, ~4,900 cut points, 10 min) passed once too |
| crash_sweep_* | **power cut at every one of 1,645 / 2,921 NAND operations** of a workload with commits, GC (data and node), log block switches and an anchor switch; torn op lands nothing, part or all |
| crash_sweep_mount | as above plus a second cut during the recovery mount |
| crash_long_* | 300 cuts each on one volume without reformatting |

**Mutation testing** (`make mutate`): 30 deliberately re-introduced bugs
(erase before log sync, trusting torn or stale log pages, logging before
programming, no anchor switch after mount, count drift, GC resurrecting old
data, marking bad on the first failed erase, never marking it, ...; for
extents: a split run's tail mapped to the wrong sectors, a lookup that ignores
run length, runs joined by lba alone; for wear levelling: only when idle,
cold copies onto the least-worn block, copies without liveness checks, open
blocks counted as movable, idle stream blocks never closed; for erase
counts: replay ignoring page-0 PUTs or new log blocks, counting every page-0
slot (an overcount, caught only by `ec_crash_long`'s never-above-the-NAND
check), the anchor erased after the EC table); the
suite must fail on each: **30/30 caught**. The wear-levelling stream's
program-time liveness check alone is masked by the read-time check it shares
with GC, so that mutation removes both (as for GC). The first round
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
Result: **177/177** with the v2 (extents) module, see `build/vm-results/guest.log`;
177/177 again after the wear-range, idle-stream and erase-count fixes (the
debugfs `wear levelling:` line shows the new `closed ec` range).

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

Format v2 (extents, busy wear levelling) on kernel #49 (#48 + PR #110's
cpufreq driver, ondemand 500/1000 MHz), 2026-12-16: the same script,
**229/229** with CUTS=40 (12 forced; replays up to 5,016 entries, attach
0.02–0.04 s) and 79/79 with the default CUTS=10; no WARN/BUG/Oops; the root
hashed identically (14,112 files, `tests/ipad-roothash.sh`) before and after.
Logs: `build/ipad-ram-v2/`.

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
| 0 | 83.7% | WA 1.02 | WA 6.34 | WA 17.7 |
| **7 (default)** | 77.8% | WA 1.02 | WA 3.65 | WA 13.2 |
| 20 | 67.0% | WA 1.02 | WA 2.10 | WA 11.1 |

(Format v2, extents. The sequential fill now writes 6 tree node pages for
398 MiB, depth 1; with one leaf entry per sector it was 77, depth 2. The
exported size is ~0.7% lower than v1: one more open block for the
wear-levelling stream.)

* RAM: 2.95 MiB at these settings (v1: 2.43; the leaf-level sweep buffers
  hold two extents per delta and entries are 12 bytes), fixed at mount.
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
make test-harness  # power-loss harness refusals + cowftl-boot's decisions, PC only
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

## Installed on the iPad: loads at every boot (2026-12-17)

cowftl is part of the iPad's system now: kernel #50 starts it at boot and
`/dev/cowftl0` appears without anyone logging in. It only attaches the volume;
nothing mounts it.

* **Install / remove** from the PC: `ipad/install-ipad.sh` (or `uninstall`),
  over ssh. It refuses a kernel the module wasn't built for (vermagic plus the
  build number), copies each file as `FILE.new`, checks its sha256 on the iPad,
  then renames it into place. Replaced files are kept in
  `/root/predeploy-cowftl-DATE/`. It installs the module in
  `/lib/modules/$(uname -r)/extra/` with `cowftl.kernel` (the `uname -v` it is
  for), `/usr/local/sbin/cowftl-boot` and `/etc/cascadia/cowftl.conf`, and runs
  depmod, so `modprobe cowftl mtd=apple-nand-raw` works too. Busybox depmod
  needs a `modules.builtin`, which the installer creates. `FOR_KERNEL="#N ..."`
  installs for a kernel that is in the boot slot but not booted yet.
* **The boot hook is in the kernel image**, not on the root: stage 1 copies
  its own `/sbin/p105-stage2` over the root's at every boot, so an edit to the
  root's copy is gone after one reboot. `ipad/p105-stage2-cowftl-hook.patch`
  (Cascadia branch `cowftl-raw`, commit b2c60a2) adds 9 lines to the image's
  stage2. If `cowftl-boot` exists, stage2 starts it in the background. Without
  the module files the hook does nothing.
* **`cowftl-boot` loads nothing, and logs why, when:** the kernel is not
  the one in `cowftl.kernel`, there is no `apple-nand-raw` split, the module is
  missing or already loaded, or `/etc/cascadia/cowftl.off` exists. Create that
  file before a power-loss series, whose verify must do the first attach after
  a cut. Log: `/tmp/cowftl-boot.log`. PC test with a fake root:
  `tests/boot_hook_test.sh`, 10/10.
* **Verified on hardware:** kernel #50 = #49 plus only the hooked stage2. The
  embedded initramfs was compared file by file with `realslim-rootfs`, and the
  kernel sources are unchanged. #50 went into the boot slot first (slot dumps
  before and after; the host simulator boots the new slot with #50 and gives
  `BOOT:OTHER` with #49). A cold boot through the Pico came up on #50 from the
  slot, and `cowftl-boot` attached the volume 25 s into the boot, in 0.17 s
  with nothing to replay. Only then did #50 go into `/boot`, with `zImage.49`
  kept, so the backup loader boots it too. The volume after the reboot:
  `e2fsck -n` clean, 631 entries = round 34's verified `ON_DISK 631`.
  `install-ipad.sh uninstall`, then `install`, ran on the iPad: the
  uninstall made `modprobe` fail with "not found in modules.dep", and the
  reinstall loaded the module again. RAM: about 4 MiB loaded.

## On the iPad's real NAND (2026-12-15)

**Layout.** UBI had every block and no free LEBs (no gluebi either), so the
root was re-created one size smaller: kernel #48's apple_mtd splits the FTL
area with `apple_ftl.mtd_raw=128` into `apple-nand` (eraseblocks 0..4084, the
UBI root) and `apple-nand-raw` (4085..4212, 256 MiB, cowftl). Procedure and
tools: `~/ipad-mini1/stage4/cowftl-raw/` (`runbook.sh` check / backup /
recreate / boot / slot / detach, `verify.py`, `acm.py`). From a RAM-root boot
(#48, NAND read-only): tar + stat/sha256 manifest of the root, verified
IDENTICAL; ubiformat of the 4085-block part, restore, verified IDENTICAL again
(18,473 entries, every owner/mode/mtime/link/hash, plus the one
`security.capability` xattr busybox tar drops); `/boot` and the boot slot carry
the split command line (slot dumped and booted in the host simulator).

**Fastmap is off, on purpose.** The Pico's backup loader attaches the whole
area read-only. With a fastmap from the 4085-block part it falls back to a full
scan, which must erase the stale fastmap anchor, which read-only cannot: the
attach fails (EROFS). The split command line therefore has no
`ubi.fm_autoconvert=1`, and the fastmap was removed with one `ubiattach -f`.
Cost: the root attach at boot is a full scan, 12.0 s instead of 1.3 s. The
loader's view was re-tested on the real NAND afterwards (18 s, `/boot` read).
Never boot a kernel or command line without the split that attaches UBI
read-write: UBI puts blocks without UBI headers on its erase list and would
wipe and absorb cowftl's 128 blocks (reproduced in KVM, `vm-guest.sh` §7).

**Run 1** (`tests/ipad-nand.sh`, CUTS=20, the same script passed in KVM on
nandsim beside a busy UBIFS first): 126 passed, 0 failed.

| | |
|---|---|
| format (128 erases, 117 free-block markers) | 0.8 s, 173 MiB exported |
| raw O_DIRECT, 57 MiB | write+fsync 8.3 MiB/s, read+compare 7.4 MiB/s |
| ext4 fill 87 MiB, detach, attach | attach 0.09 s, e2fsck clean, 33/33 files |
| power cuts under ext4 (`cut_after` hook) | 20/20 recovered, replays 52..9,470 entries, attach 0.10..0.39 s, e2fsck clean, all synced files intact every time (final: 656) |
| kernel log | no WARN/BUG/Oops, no UBI/UBIFS error on the root, 0 blocks marked bad, 0 alignment fixups |

The cuts are cowftl's test hook on the MTD backend (`cut_after=N`: the Nth
program/erase and all NAND I/O after it fail without reaching the flash), so
the power goes between two NAND operations; torn pages are covered by the
simulator only.

**Run 2, format v2** (2026-12-16, kernel #49). A v2 module refuses the old v1
volume and never formats over an existing one, so the region was erased first
with `tests/ipad-erase-raw.sh` (exact `/proc/mtd` lines for the split, cowftl
not loaded, no UBI header, `flash_erase /dev/mtd1 0 0`, then all 256 MiB read
back as 0xff; 30 s). The v1 volume's last state is kept as
`build/ipad-raw/pl/raw-after-verify-16.img` (the partition hashed identical
to it right before the erase). Then the same `ipad-nand.sh`, CUTS=20:
**126 passed, 0 failed**.

| | |
|---|---|
| format (128 erases, 117 free-block markers) | 0.8 s, 171 MiB exported (v1: 173) |
| raw O_DIRECT, 57 MiB | write+fsync 8.3 MiB/s, read+compare 7.0 MiB/s |
| ext4 fill 85 MiB, detach, attach | attach 0.06 s, e2fsck clean, 38/38 files |
| power cuts under ext4 (`cut_after` hook) | 20/20 recovered, replays 636..8,687 entries, attach 0.10..0.35 s, e2fsck clean, all synced files intact every time (final: 656) |
| kernel log | no WARN/BUG/Oops, no UBI/UBIFS error on the root, 0 blocks marked bad, 0 alignment fixups |

The UBI root hashed identically (14,112 files) before the RAM run, after it
and after this run. The partition now holds this run's v2 volume (ext4 with
its files); the power-loss rounds start their next series with `write N
fresh`. Logs: `build/ipad-raw/ipad-nand-run2-v2.log`,
`ipad-nand-kmsg-run2-v2.txt`.

**Real power loss** (`tests/ipad-powerloss.sh`, `pl_drive.py`, `pl_expect.py`):
the iPad writes files to ext4 on cowftl non-stop and streams `SYNCED sha name`
for every file whose fsync (busybox `sync FILE... DIR`) returned. The record lives on the PC, which
fsyncs it before acknowledging any deletion batch, so the iPad never deletes a
file the PC has not recorded as deleted. The owner cuts the power with the DFU
combo (Power + Home until black: a hard SoC reset, the NAND possibly
mid-program); after the Pico boots Linux again, `verify` re-attaches cowftl and
every recorded file must be intact.

| round | cut after | synced / deleted | replayed, attach | result |
|---|---|---|---|---|
| 1 | 45 s | 936 / 800 | 1,766 entries, 0.22 s | 652/652 intact, e2fsck clean |
| 2 | 44 s | (record incomplete) | 3,864, 0.31 s | harness fault, see below; 524/524 checkable intact |
| 4 | 35 s | 660 / 600 | 13,404, 0.76 s | 644/644 intact, e2fsck clean |
| 5 | 8 min, GC-heavy at 72% full | 8,460 / 8,600 | 14,262, 0.79 s | 616/616 intact, e2fsck clean |
| 6 | 50 s, `-o discard` (second attempt; the first, cut at ~30 s, lost its record: see below) | 1,020 / 400 | 8,581, 0.36 s | harness fault: 600 files the first attempt deleted were still listed; every other file intact, e2fsck clean |
| 7 | (clean-stop dry run, fresh volume: baseline for the image check) | 588 / 0 | - | 588/588 |
| 8 | 25 min, discard, 133 deletion batches | 26,628 / 26,600 | 17,799, 0.91 s | 620/620 intact, e2fsck clean |
| 9 | 3 min, discard | 3,684 / 3,600 | 4,398, 0.36 s | 704/704 intact, e2fsck clean |
| 10 | 3 min, discard; started after a backup-loader boot | 3,360 / 3,400 | 3,773, 0.36 s | 664/664 intact, e2fsck clean |
| 11 | 90 s, discard; started after 68 min unplugged on battery | 1,640 / 1,800 | 10,613, 0.37 s | 588/588 intact, e2fsck clean |
| 12 | 12.5 min, discard; started after a backup-loader boot + verify | 13,660 / 13,600 | 17,875, 0.72 s | 648/648 intact, e2fsck clean |
| 13 | 2 h 11 min, discard, 707 deletion batches (~17 GiB written, files 1..256 KiB) | 141,260 / 141,400 | 12,293, 0.96 s | 604/604 intact, e2fsck clean |
| 14 | 85 s, discard | 1,568 / 1,600 | 2,860, 0.29 s | 667/667 intact, e2fsck clean |
| 15 | 8 min, no discard, GC-heavy from 78% full: **retest of round 5** (boot-slot read before verify, as after round 5) | 8,348 / 8,600 | 264, 0.18 s | 603/603 intact, e2fsck clean |
| 16 | 90 s, discard: **retest of round 6** (started 68 min after verify-15, 59 min of it unplugged on battery) | 1,624 / 1,600 | 4,913, 0.28 s | 627/627 intact, e2fsck clean (backup-loader boot) |

Real power loss on format v1 (kernel #48): **15 real cuts in 14 rounds, no
file lost by cowftl.** Two harness faults: round 2 (record incomplete; every
checkable file intact) and round 6 (below).

**Round 6 was a harness fault, not a loss** (explained 2026-12-16; until then
it was listed here as an open loss of 600 files). Round 6 ran twice. The
first attempt started at 12:17:43 on verify-5's boot, 55% full, and was cut
at 12:18:22 after 668 files synced and **600 deletions in 3 batches the PC
had acknowledged**. The agent turn that should have handled that cut failed,
so the cut was never registered. 71 min later the iPad's uptime was taken
for the same boot (it was the boot after the cut), and round 6 was started
again with the same command, whose `rm -f round-6.log` erased the first
attempt's record; the second attempt also numbered its files from `p6_1`
again. Sources: the session history for 12:14-13:32 and the PC's USB journal
(disconnect 12:18:22, stock Recovery 12:18:33, Linux 12:19:45). Every oddity
follows from it:
- the 600 "lost" files `p5_7845..p5_8444` are exactly the first attempt's 3
  batches (the writer deletes the oldest 200 at a time), and the second
  attempt's first deletion began at the next file, `p5_8445`;
- 55% at verify-5 but 67% at the second start: the first attempt's net
  writes (about 688 files on disk; verify-31 shows 674 files at 66%);
- 708 files written before the second attempt's first deletion: it copied
  over the first attempt's same-named `p6_*` files, so the space it used
  came back as it went (the "space freed under the writer").

Not checked: the first attempt's own survivors, which the second attempt
overwrote. Its start found the 16 remaining verify-5 files, and verify-6
found every other file its record listed (e2fsck clean, tree and accounting
exact).

The harness now refuses that sequence at both ends (`make test-harness`, 18
checks; the old harness fails 11 of them). `pl_drive.py` creates the round
log exclusively, keeps an append-only `pl-ledger.txt` of every round started
(a round number is never reused, even if its log is deleted), and refuses
round N unless verify-(N-1) is newer than round N-1 and passed
(`PL_FORCE=1` overrides only that last check). `ipad-powerloss.sh write`
refuses a non-fresh round unless this boot has verified the volume
(`img.verify` in tmpfs, which any reset empties; exit 6).

Before this was found, the hunt for a cause (none reproduced it, as expected
with nothing to reproduce): 16 `repro` cycles of cowftl's `cut_after` on the
real NAND (replays up to 24,789 entries, the device bit-identical across
detach + attach, `build/ipad-raw/pl/repro-*.log`); the simulator's
`crash_cycle_ipad` / `crash_cycle_tight`; the MTD read cache, the trim path
and the boot-route cmdline; `SCAN` lines in every round (5,041 scans in
rounds 8-16, all equal to the record) and whole-device start checks against
the previous verify; and rounds 15-16 and 31-34 replaying the round 5 -> 6
gap (GC-heavy cut, backup-loader boot, boot slot read, big replay, an hour
idle, a reset, the first discard mount). Those steps stay in the harness:
it stops a round at the first missing file, at the mount or at any `SCAN`,
with the volume mounted and cowftl loaded.

**Format v2 (extents, wear levelling under load), kernel #49, 2026-12-16.**
Same harness on the v2 volume left by NAND run 2; round 17 reformatted it
(`write 17 fresh`) as the clean-stop baseline. Rounds alternate plain and
`-o discard` mounts, round 20 repeats round 6's order (discard straight after
plain rounds), and from round 21 a lower `wl_spread` (module parameter via the
script's `KOPTS`) keeps wear levelling moving blocks during the round, so cuts
land while it relocates. Before every verify the whole 256 MiB region was
dumped as the cut left it (`raw-after-cut-N.img`), and again after the verify.

| round | mount, wl_spread | writing before the cut | WL moves | synced / deleted | replayed, attach | result |
|---|---|---|---|---|---|---|
| 17 | discard, 64 | clean-stop dry run, fresh ext4 | 0 | 532 / 0 | -, 0.07 s | 532/532 |
| 18 | discard, 64 | 19 min | 0 | 18,872 / 18,800 | 890, 0.36 s | 608/608 intact, e2fsck clean |
| 19 | plain, 64 | 2 min | 0 | 2,340 / 2,400 | 1,275, 0.18 s | 548/548 intact, e2fsck clean |
| 20 | discard, 64: round 6's order | 18 min | 0 | 18,524 / 18,400 | 16,415, 1.09 s | 672/672 intact, e2fsck clean |
| 21 | plain, 8 | 8 min | 52, moving at the cut | 7,356 / 7,400 | 12,341, 1.05 s | 632/632 intact, e2fsck clean |
| 22 | discard, 8 | 6 min | 17, then converged | 6,396 / 6,400 | 125, 0.13 s | 632/632 intact, e2fsck clean |
| 23 | plain, 2 | 23 min | 153, moving | 21,868 / 21,800 | 3,769, 0.57 s | 704/704 intact, e2fsck clean |
| 24 | discard, 2 | 10 min | 21, then converged | 10,200 / 10,200 | 14,940, 0.85 s | 708/708 intact, e2fsck clean |
| 25 | plain, 2 | 4 min | 18, moving | 4,228 / 4,400 | 158, 0.11 s | 536/536 intact, e2fsck clean |
| 26 | discard, 2 | 9 min | 26, moving | 8,964 / 8,800 | 17,725, 0.97 s | 700/700 intact, e2fsck clean |
| 27 | plain, 2 | 10 min | 54, moving | 9,548 / 9,600 | 1,558, 0.28 s | 648/648 intact, e2fsck clean |
| 28 | discard, 2 | 25 min | 55, then converged | 25,212 / 25,200 | 13,917, 1.00 s | 660/660 intact, e2fsck clean |
| 29 | plain, 2 | 19 min | 117, moving | 17,516 / 17,600 | 9,013, 0.92 s | 580/580 intact, e2fsck clean |
| 30 | discard, 2 | clean stop (writer killed) at 4 min | 14 | 3,596 / 3,600 | 0, 0.07 s | 576/576 intact, e2fsck clean |
| 31 | plain, 64 (module 14e41d8) | clean stop at 35 s, fresh ext4 | 0 | 672 / 0 | 0, 0.08 s | 672/672 intact, e2fsck clean |
| 32 | plain, 64: round 5's role | 8.9 min, GC-heavy from 66% (44 batches) | 0 | 8,732 / 8,800 | 11,819, 1.02 s (backup-loader boot, boot slot read first, no raw dump) | 606/606 intact, e2fsck clean |
| 33 | discard, 64: **round 6's role**, the fresh ext4's first discard mount | 105 s | 0 | 1,792 / 1,800 | 4,444, 0.31 s | 602/602 intact, e2fsck clean |
| 34 | plain, 64: round 5's role again | 10.3 min, GC-heavy from 57% (50 batches) | 0 | 10,024 / 10,000 | 3,064, 0.38 s (backup-loader boot, boot slot read first, no raw dump) | 626/626 intact, e2fsck clean |

Rounds 31-34 retested round 6 with the module from commit 14e41d8 (same v2
format) before round 6 was explained. Round 32 was round 5's GC-heavy cut,
rebooted via the backup loader; the gap to round 33 then had an 83-min idle
on the verify's boot, which `p105-standby` spent in s2idle (it suspends an
unplugged iPad once its screen idles; v1's idle hours were never suspended:
their `KMSG` timestamps equal the `READY` uptime), a hard reset when the
owner's DFU combo woke and then reset it, and 37 min idle with the cable in.
Round 33's start was the volume's first attach on that boot: `IMG SAME`
against verify-32, 610 files and 59% as verify-32 left them, the first
deletion at the oldest file. Round 34 repeated round 5's role, and while it
was being verified the session history showed what round 6 really was, so
the retest stopped there. Erase counts after round 34: closed blocks
152..161 (spread 9).

v2: **15 real cuts, 15 clean**, plus three clean stops; 0 synced files lost
(176,372 files synced over the series). Every round started with `IMG SAME`
against the previous verify. After the verifies with more files on disk than
synced (rounds 20, 21, 22, 23, 28, 30), a read-only listing (`ro,noload`,
checked by the next round's `IMG SAME`) found only the 4 files written after
the last SYNCED line, none ever deleted (round 17 had 4 such files too, on a
volume where nothing had been deleted yet). Tree and accounting exact three
times per verify, 0 bad blocks, no UBI/ECC error, kernel #49 with
`mtd_raw=128` after every reset. The UBI root went through 13 hard resets:
of its 14,112 files only the two test files deliberately replaced and the
boot counter/log (`/var/lib/p105-boots`, now 81) differ from the morning's
hashes. Wear levelling on the 120 data/node blocks (EC table read from the
dumps): spread 35 before round 21, 7 after round 22 (limit 8), 3 after round
23, 2 between closed blocks after round 24 (limit 2); final erase counts
131..141. Round 6 was later found to be a harness fault (v1 section above).

Found in this series, fixed afterwards in the simulator (TDD, see the tests
`wear_range`, `wear_idle_stream`, `ec_after_crash`, `ec_anchor`,
`ec_crash_long`), on the iPad from round 31 (module 14e41d8):
- the debugfs `ec min..max` line included the six spare anchor-area blocks
  (2..7, erase count 1) and open/log blocks, which wear levelling skips by
  design. `ftl_wear_range()` is now the one scan wear levelling and the
  stats line both use; the `wear levelling:` line ends with `closed ec
  cold..max` (what the next move compares), and the harness's `SCAN` lines
  show that range;
- a stream that writes rarely (GC once its victims are already empty, the
  WL stream once the spread is closed) kept a half-full open block for a
  whole round (block 69: 48 pages, erase count 100 while the rest went to
  ~120), outside wear levelling. Reproduced in the simulator (open GC block
  at 23 while the rest reached 51); wear levelling now closes an idle GC/WL
  stream block that lags the most worn by more than `wl_spread` (no summary
  page: GC rebuilds its reverse map by a tree walk, as after a power cut)
  and moves it. 37..51 after the fix; `wear_busy` tightened from 25..46 to
  32..42 as a side effect, it had the same lag;
- erases after the last commit were not in the on-flash EC table, so a cut
  lost them (round 21: 49 live, 48 after). Replay now counts them from the
  log: every log block past the committed tail and its pre-allocated
  successor, and every data block a replayed PUT lands on page 0 of (once
  per run of page-0 PUTs, so a block used twice since the commit counts
  twice). A second, separate loss: the commit erased the other anchor
  after writing its EC table, so a remount right after an anchor switch
  lost that erase for good; the anchor is now switched before the table is
  written. Over 80 random cuts with GC and commits running the counts never
  exceed what the NAND did, and 37 erases stay missing (196 before, 44
  with the anchor order unfixed): the ones the log cannot show (a block
  erased but not yet programmed, page-0 entries still unsynced in RAM,
  node blocks of a commit the cut interrupted). Closing those would need a
  log record per erase, a format change, for under one count per cut.

**The same rounds, many times, in KVM** (`tests/vm-powerloss.sh`, run as
`GUEST=vm-powerloss.sh SEED=n tests/vmtest.sh ROUNDS`). The guest runs
`ipad-powerloss.sh` itself, under the iPad's own userland (Alpine's busybox
1.37 and e2fsprogs, chrooted), on an MTD named `apple-nand-raw` with the
iPad's geometry (16 KiB pages, 128-page blocks, 128 blocks), with the same
write/verify/start-check sequence and `pl_expect.py` record. The cut:
`cowftl_simmtd` stops every NAND operation after a random 300..80,000
program/erase ops (log-uniform, ~35 s to ~8 min of the iPad's writing),
tearing the one in flight. Histories: fresh volume, 1..6 rounds without
discard, then 1..3 with discard (each history's first discard round is
round 6's "first discard mount after non-discard rounds"). Result with the
v1 module that ran on the iPad: **40/40 rounds clean** over 7 histories
(26 plain, 14 discard), 0 lost files, all 33 non-fresh start checks SAME. With
the v2 module (extents, wear levelling under load), another seed: **40/40**
over 7 histories (24 plain, 16 discard), 38,344 files synced, 0 lost, 33/33
start checks SAME, no kernel warnings. What KVM does
not have: the iPad's driver stack (`apple_mtd`, its read cache, `apple_ppn`)
and a real reset of the SoC and NAND. Its first run also found a harness bug:
busybox's `sync -f` ignores `syncfs()` errors, so after a cut the writer
could still record files as SYNCED. The writer now fsyncs each new file and
the directory (busybox `sync FILE...`), which reports errors. (Round 6 was
a different harness fault, see the v1 section.)

Rounds 0 and 3 were clean-stop dry runs of the harness (512/512, 580/580).
Every round: tree and accounting exact, no UBI/UBIFS error on the root (it
needed and completed its own UBIFS recovery each time), 0 bad blocks, erase
counts 1..176 after round 16. Round 2's 208 "missing" files were the harness's: the
USB link goes quiet a few seconds before the screen goes black, the writer kept
going, and its "delete the oldest 200 by mtime" picked round-2 files (no RTC:
the clock restarts below the previous round's timestamps) in two batches the PC
never heard of. The disk showed it (p2_673..1072 gone, p2_1073..1156 present:
a rollback removes the newest files, not a middle range). Fixed by the
acknowledged deletions and name-ordered victims.

Round 5's reboot came through the Pico's **backup loader** (the slot was
bit-identical to `slot-48split.img` afterwards and boots in the host simulator,
so the primary route's miss was transient): a live run of the fallback the
fastmap decision protects, with whole-area read-only UBI attach 19.5 s, `/boot`
read, kexec of #48 with the split. Logs: `build/ipad-raw/ipad-nand-run1.log`,
`ipad-nand-kmsg-run1.txt`; slot images `slot-before.img` (#47),
`slot-48split.img`.
