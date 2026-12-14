# CLAUDE.md — Batched Delta-Logged CoW B-Tree NAND FTL (Apple A5 / ARMv7-A)

## Goal
Implement a Linux kernel **batched delta-logged copy-on-write (CoW) B-tree Flash Translation Layer (FTL)** for **32-bit ARMv7-A (Apple A5, ~512 MB RAM class)** raw NAND storage. Keep **95%+ in clean C** (`blk-mq` / `gendisk` block interface and/or MTD integration + simulator backend). Only write small, AAPCS-compliant ARMv7 `.S` routines if genuinely hot or low-level—never put B-tree logic, GC, or kernel glue in assembly.

## Architecture & Dataflow
- **NAND Controller / Raw Page Layer:** Drives A5 flash controller registers, DMA/IRQ transfers, raw page read/write/erase, ECC/OOB, and bad blocks. Keep L2P translation out of this layer.
- **In-Memory Delta Buffer (`memdelta`):** Bounded RAM structure keyed by `lba` storing `(lba, ppa, epoch_seq, flags)` (`PUT`, `TRIM`, `BARRIER`, `CHECKPOINT_REF`). Coalesces overwrites in RAM before touching B-tree nodes.
- **On-Flash Delta Log (`log_stream`):** Append-only NAND eraseblock stream packing delta entries per page with header (`log_seq`, `entry_count`, `prev_log_ppa`, `page_crc32`).
- **Batched CoW B-Tree:** Consolidated `(lba, ppa)` / extent mappings in 1-page nodes (`level == 0` leaf, `level > 0` internal). Flush batches sorted by `lba` on watermark, barrier/flush, or log GC: apply all updates per touched leaf, split full nodes iteratively without recursion, propagate new PPAs bottom-up to a new `root_ppa`, and commit a ping-pong superblock anchor with `committed_epoch`.
- **Crash Recovery & GC:** On mount, load newest valid superblock (`root_ppa`, `committed_epoch`), scan forward from `log_tail` over CRC-valid pages, and replay `entry.epoch_seq > committed_epoch` into `memdelta`. Track erase counts, valid pages, and obsolete CoW/log pages for background GC.

## 32-Bit ARMv7-A Kernel Rules
- **No unaligned struct casts:** Use `get_unaligned()` / `put_unaligned()` and explicit endianness helpers (`le32_to_cpu()`, `cpu_to_le32()`, etc.) on flash/OOB buffers.
- **Non-coherent DMA & `HIGHMEM`:** Allocate DMA/page buffers from `kmalloc(..., GFP_KERNEL)`, `kmem_cache`, or `mempool_t` (never stack buffers or raw `vmalloc`), aligned and isolated from CPU-written fields sharing a cache line. Use `dma_map_single()` / `dma_unmap_single()` with `DMA_TO_DEVICE` (write) and `DMA_FROM_DEVICE` (read), stop/reset DMA before unmapping on errors/timeouts, and map `HIGHMEM` pages safely via `kmap_local_page()` / `kunmap_local()`.
- **~8 KB stack limit & no recursion:** Keep B-tree search, insert, split, and CoW updates iterative using a fixed-depth path array (`MAX_TREE_DEPTH = 6`) and `kmem_cache` node allocations. Defer merges and GC to `alloc_workqueue()` workers—never sleep or do heavy allocations in atomic/IRQ/submission paths.
- **Safe testing first:** Build a simulated NAND/MTD harness first with overwrite/trim coalescing, full-node splits, DMA/alignment checks, and power-cut fault injection before touching live NAND.

## Deliverables
1. `ftl_core.h`, `ftl_delta.c`, `ftl_btree.c`, `ftl_io.c` (and optional `ftl_sim.c` / Kbuild).
2. Iterative bottom-up CoW B-tree update + split + batch flush + ping-pong superblock commit + crash replay + GC.
3. Tests covering random overwrites, trims, node splits, torn-tail power loss, and DMA/alignment rules.