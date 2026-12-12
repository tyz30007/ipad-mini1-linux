# iPad mini 1 (`P105AP`) Comprehensive Performance Evaluation

**Test platform:** Apple A5 (`S5L8942X`, dual-core Cortex-A9 rev 8 @ 1.000 GHz, 1 MiB L2C-310 `r3p2`, PowerVR SGX543MP2 @ 250 MHz, 477 MiB usable LPDDR2, 16 GB Apple PPN NAND on SLC UBIFS `ubi0:rootfs`)  
**Kernel & userspace:** `Linux 6.12.0-dirty #30 SMP armv7l`, `labwc 0.20.3` + `sgx-mesa` (`libgallium-26.1.8.so`), both cores online during tests.

> [!IMPORTANT]
> **Executive Summary — Top 4 Bottlenecks Found**
> 1. **Storage cold reads are 4–5.5× slower than raw NAND (`1.74–2.38 MiB/s` vs `9.55 MiB/s`)** — `apple_mtd.c` has no page read cache, so every 4 KiB UBIFS node read re-fetches the entire 16 KiB NAND page over synchronous CPU PIO (~5× read amplification). Fixing this is ~25 lines of C and will deliver a **3–4.5× cold read & app launch speedup**.
> 2. **DRAM read bandwidth is capped at `407.7 MiB/s` (`memcpy` `320.2 MiB/s`)** — `p105ap.dts` is missing the L2C-310 hardware prefetch properties (`prefetch-data`, `prefetch-instr`, `arm,prefetch-offset = <5>`) that `k93ap.dts` already enables for a **~2–2.5× DRAM streaming read speedup**.
> 3. **Kernel preemption & Spectre-v2 overhead** — `CONFIG_PREEMPT_NONE=y`, `CONFIG_HZ=100`, and `Spectre v2 (BPIALL)` push pipe context-switch latency to **`41.70 µs`** and cause `libinput` 28 ms touch lag during PIO NAND/compression bursts.
> 4. **Swap (`zram0`) uses `zstd` (`12.3 MiB/s` write)** — switching to `lzo-rle` (already built in) speeds up swap-out **2.7× (`33.3 MiB/s`)** and swap-in **1.8× (`57.8 MiB/s`)** at a `2.43×` compression ratio.

---

## 1. CPU Performance

### Benchmark Results (`p105-bench`, both cores online)

| Benchmark | 1 Thread | 2 Threads | SMP Scaling | Notes |
|---|---:|---:|---:|---|
| Integer ALU (`int_work`) | 920.7 Mops/s | 1,841.3 Mops/s | **2.00×** | Full 1.000 GHz rated clock |
| FP32 Scalar (`vfpv3`) | 199.3 MFLOP/s | 396.5 MFLOP/s | **1.99×** | — |
| FP32 SIMD (`NEON vmlaq_f32`) | 398.4 MFLOP/s | 797.6 MFLOP/s | **2.00×** | 2.00× speedup over scalar |
| `getpid()` syscall latency | 230.6 ns/call | — | — | ~231 cycles/syscall |
| Pipe context-switch latency | 41.70 µs/switch | — | — | 83.41 µs RTT (20,000 trips) |

### Evaluation & Findings
- **Compute scaling is textbook:** Both Cortex-A9 cores run at an exact `1,000.0 MHz` (verified via 24 MHz `apple-wdt` calibration) with `2.00×` linear SMP scaling and full `NEON` / `VFPv3` throughput.
- **High context-switch & UI latency (`41.70 µs/switch`):**
  - `CONFIG_HARDEN_BRANCH_PREDICTOR=y` + `CONFIG_HARDEN_BRANCH_HISTORY=y` execute `BPIALL` (full branch predictor flush) on every exception/context switch. On a single-user embedded tablet, disabling Spectre-v2 (`nospectre_v2` on cmdline or turning off `CONFIG_HARDEN_BRANCH_PREDICTOR`) recovers branch-prediction warmth across syscalls and Wayland IPC.
  - `CONFIG_PREEMPT_NONE=y` with `CONFIG_HZ=100` prevents the kernel from preempting long kernel paths (synchronous PIO NAND reads, UBIFS `zstd` compression), directly producing `libinput: client bug: event processing lagging behind by 28ms` in `/tmp/labwc.log`.
- **IRQ routing:** All hardware IRQs (`49–64`) target `CPU0` (`TARGET=CPU0`). Also observed `Err: 6363` spurious AIC1 interrupts over 2 hours uptime (benign but worth auditing).

---

## 2. RAM, Cache Hierarchy & ZRAM

### Memory Bandwidth & Latency (`p105-bench`)

| Level | Working Set | Seq Read | Seq Write (`memset`) | `memcpy` (payload / 2× bus) | Random Pointer-Chase Latency |
|---|---:|---:|---:|---:|---:|
| **L1 D-cache** (32 KiB) | 16 KiB | 3,381.4 MiB/s | 5,472.3 MiB/s | 3,776.2 / 7,552.3 MiB/s | **4.01 ns** (~4 cycles) |
| **L2C-310** (1 MiB, 16-way) | 256 KiB | 1,819.1 MiB/s | 5,367.3 MiB/s | 1,722.4 / 3,444.7 MiB/s | **24.65 ns** (~25 cycles) |
| **LPDDR2 DRAM** | 16 MiB | **407.7 MiB/s** | 3,024.9 MiB/s | **320.2** / 640.4 MiB/s | **152.84 ns** (~153 cycles) |

### Memory Footprint (Idle Desktop)
- **Usable RAM:** `477 MiB` total — `61 MiB` used, `31 MiB` shmem, `99 MiB` page cache, **`376 MiB` available (79% free)**, `0 MiB` swap used.
- **Top RSS processes:** `labwc` (`27.0 MiB`), `waybar` (`27.0 MiB`), `fuzzel` (`8.6 MiB` when open), `swaybg` (`6.9 MiB`), `wvkbd-mobintl` (`3.6 MiB`), `wpa_supplicant` (`2.4 MiB`), `task-killer` (`1.6 MiB`). Our custom C daemons (`p105-keys` `324 KiB`, `p105-osk-auto` `296 KiB`) are negligible.

### ZRAM Algorithm Comparison (16 MiB realistic ELF/library pages)

| Algorithm | Write (Swap-Out) | Read (Swap-In) | Compression Ratio | Compressed Size |
|---|---:|---:|---:|---:|
| `zstd` *(current)* | 12.3 MiB/s (1.30 s) | 32.2 MiB/s (0.50 s) | **3.16×** | 5.06 MiB |
| **`lzo-rle`** | **33.3 MiB/s (0.48 s)** | **57.8 MiB/s (0.28 s)** | 2.43× | 6.57 MiB |
| `lzo` | 33.3 MiB/s (0.48 s) | 55.2 MiB/s (0.29 s) | 2.44× | 6.56 MiB |

### Evaluation & Findings
- **Major bottleneck — L2C-310 hardware prefetch is OFF on P105:**
  - `dmesg` reports `L2C-310: CACHE_ID 0x4100c4c7, AUX_CTRL 0x06470000` (rev `r3p2`). Bits 28 (data prefetch), 29 (instruction prefetch), and 30 (early BRESP) are all `0`.
  - Without L2 prefetch, every sequential cache-line miss from DRAM stalls for the full `152.8 ns` LPDDR2 latency (`64 B / 152.8 ns ≈ 419 MB/s` — matching our measured `407.7 MiB/s` almost to the megabyte!).
  - `k93ap.dts` (iPad 2) already documents and enables `prefetch-data = <1>; prefetch-instr = <1>; arm,prefetch-offset = <5>;` with a measured **2.5–3× DRAM streaming speedup** (`233 → 580–720 MB/s`). Those 3 properties were never copied to `p105ap.dts`.
  - Furthermore, P105's L2C-310 is `r3p2` (`CACHE_ID 0x4100c4c7`), which fixes PL310 erratum 752271 (`r3p0`), so `arm,early-bresp-enable` and double-linefill can also be evaluated safely after enabling prefetch.
- **ZRAM bottleneck under pressure:** `zstd` compresses nicely (`3.16×`) but caps swap-out at `12.3 MiB/s` on Cortex-A9. Switching `zram0` to `lzo-rle` (zero kernel changes) gives **2.7× faster swap-out** and **1.8× faster swap-in**; adding `CONFIG_ZRAM_BACKEND_LZ4=y` would push swap throughput even higher (~45–60 MiB/s write, ~90+ MiB/s read).

---

## 3. GPU & Display Performance (PowerVR SGX543MP2)

### Benchmark Results (`sgx-gl` on `/dev/dri/renderD128`, `labwc` running hardware GLES2)

| Test | Result | Effective Throughput |
|---|---|---|
| `glclock` (N=64 / N=256 FMA) | `53.77 ms` / `205.56 ms` | **249.8–253.1 MHz**, **2.00 G inst/s** (`4.0 GFLOP/s`) |
| `glspeed` 100 quads (`glFinish`) | `4.20 ms`/frame | 23,806 draws/s |
| `glspeed` 100 quads (`glFlush` pipelined) | **`2.70 ms`/frame** | **37,080 draws/s** (1.56× vs sync) |
| `glspeed` 100 textured blended sprites | `5.58–5.61 ms`/frame | 17,825–17,937 draws/s (client arrays ≈ VBO) |
| `glspeed` 20× `768×1024` fill (**opaque**) | **`4.38 ms`/frame** | **3,590 MPix/s** effective (TBDR HSR skips occluded quads) |
| `glspeed` 20× `768×1024` fill (**blended**) | `35.61 ms`/frame | **442 MPix/s** real blended fill (~88% of 500 MPix/s peak) |
| `glverts` 12k indexed grid triangles | `1.21 ms`/frame | **9.93 M indices/s** (~3.3M tris/s) |
| `glverts` 12k unindexed triangles | `1.30 ms`/frame | 9.25 M indices/s |
| `glupload` `1024×1024` RGBA8 upload+draw | **`93.2 ms`** | **42.9 MiB/s** (13/13 correctness tests PASS) |
| `glupload` 64× `16×16` sub-uploads | `84.6 ms` | 1.32 ms/box |

### Evaluation & Findings
- **Hardware 3D & compositing are healthy and near silicon peak:** `labwc` is using hardware SGX543MP2 (`libgallium-26.1.8.so`), running at full **250 MHz**, hitting **88% of theoretical pixel fillrate** (`442 MPix/s` blended) and `37k draws/s` when pipelined.
- **Bottleneck #1 — Slow texture upload (`93.2 ms` for 4 MiB = `42.9 MiB/s`):** Uploading a single `1024×1024` texture drops ~5–6 frames at 60 Hz because CPU Morton twiddling is bottlenecked by both the **407 MiB/s un-prefetched DRAM read speed** and scalar bit-interleaving. Enabling L2C-310 prefetch will help immediately; optimizing Mesa's twiddler with a 256-entry LUT / 4×4 tile blocking or NEON would cut upload latency further.
- **Bottleneck #2 — GPU completion uses `hrtimer` polling (`poll_us = 200` µs):** `/proc/interrupts` shows **0** interrupts on IRQ 50 (`35100000.gpu`), because `apple_sgx_drm.c` polls every `200 µs` while rendering (adding ~0.1 ms latency and up to 5,000 timer interrupts/s under load). Wiring IRQ-driven render completion removes that overhead.
- **UI design takeaway:** Blended full-screen overdraw is **8.1× slower** than opaque surfaces (`35.6 ms` vs `4.38 ms`) because blending defeats SGX's Tile-Based Deferred Rendering Hidden Surface Removal. Keeping apps/terminals opaque preserves effortless 60 FPS.

---

## 4. Storage Performance (Apple PPN NAND + UBIFS)

### UBI Health & Geometry
- `ubi0`: `4,213` eraseblocks (`2,064,384 B` LEB, `16,384 B` min I/O page), **`0` bad PEBs**, **`max_ec = 1`** (near-new flash wear), `450.7 MiB / 7.5 GiB` used (`6%`), mounted `rw,noatime,compr=zstd`.

### Benchmark Results

| Test | Throughput | Time | Notes |
|---|---:|---:|---|
| **Raw `/dev/mtd0` seq read** (16 MiB, 128K bs) | **9.55 MiB/s** | 1.675 s | Direct hardware PIO baseline |
| UBIFS cold read `/boot/zImage` (8.59 MiB XZ) | **1.74 MiB/s** | 4.926 s | **5.5× slower than raw MTD** (cached: `338.8 MiB/s`) |
| UBIFS cold read `libgallium` (16.92 MiB ELF) | **2.38 MiB/s** | 7.105 s | **4.0× slower than raw MTD** (cached: `333.9 MiB/s`) |
| UBIFS write + `fsync` (16 MiB compressible ELF) | **8.52 MiB/s** | 1.88 s | Buffered: `298.9 MiB/s`; cold read-back: `2.18 MiB/s` |
| UBIFS write + `fsync` (16 MiB random) | **6.08 MiB/s** | 2.63 s | Buffered: `299.9 MiB/s`; cold read-back: `1.94 MiB/s` |
| Cold small-file read (200× 4 KiB `.so` files) | 37.0 files/s | 5.404 s | `27.0 ms/file` |
| Small-file create+sync (100× 4 KiB) | 1,233 files/s | 0.081 s | UBIFS journal batches writes efficiently |
| Small-file unlink+sync (100 files) | 459 files/s | 0.218 s | — |

### Evaluation & Findings
- **Massive bottleneck #1 — ~5× Read Amplification in `apple_mtd.c`:**
  - UBIFS writes (`8.52 MiB/s`) are currently **4× faster than UBIFS cold reads (`1.74–2.38 MiB/s`)**!
  - Root cause: physical NAND pages are **16 KiB** (`min_io_size = 16384`), whereas UBIFS reads **4 KiB** data nodes (`~4,144 B` with header, ~4 nodes per page + boundary straddlers). `amtd_read()` has **no page cache**, so reading 16 KiB of sequential UBIFS nodes invokes `apple_ppn_read_page()` **~5 times for the exact same 16 KiB physical page** (`9.55 MiB/s ÷ 5 = 1.91 MiB/s`, matching our `1.94 MiB/s` measurement within 1.5%!).
  - **Fix:** A tiny 1-page (or 4-page) read cache inside `struct amtd` (invalidated on `amtd_write()` and `amtd_erase()` for the modified eraseblock, ~25 lines of C) eliminates ~80% of all NAND PIO reads — boosting UBIFS cold reads **3–4.5×** (`~1.9 → ~7–9 MiB/s`), cutting `libgallium` cold load from `7.1 s → ~1.5–2 s`, and shaving another **~3–4 seconds off kexec boot**!
- **Bottleneck #2 — Synchronous CPU PIO + busy-wait `poll_wait()` in `apple_ppn.c`:**
  - `apple_ppn.c` transfers all NAND data via `ioread32_rep`/`iowrite32_rep` and busy-spins in `poll_wait()` (`cpu_relax()`), capping raw NAND at `9.55 MiB/s` and pegging a CPU core during I/O. Adding FMI DMA (longer-term) would unlock ~25–40+ MiB/s hardware NAND bandwidth with near-zero CPU usage.
- **Bottleneck #3 — UBIFS `compr=zstd` on 4 KiB nodes:**
  - Notice `on_disk=16.00 MiB` (`st_blocks`) on our 16 MiB ELF write; `compr=lzo` cuts write/read CPU cost on a 1 GHz Cortex-A9 with minimal space penalty on a 7.5 GiB volume that is only 6% full.

---

## 5. Prioritized Improvement Roadmap

| Priority | Change | Subsystem | Effort | Expected Gain |
|---|---|---|---|---|
| **P0 (Quick Win)** | Add 1-to-4-page read cache in `apple_mtd.c` (both real kernel & `loader-slim`) | Storage + Boot | Small (~25 LOC) | **3–4.5× faster UBIFS cold reads** (`1.9 → 7–9 MiB/s`), **~3–4 s faster boot**, **3–4× faster cold app launch** |
| **P0 (Quick Win)** | Add `prefetch-data = <1>; prefetch-instr = <1>; arm,prefetch-offset = <5>;` to `p105ap.dts` | RAM + CPU + GPU upload | Tiny (3 lines in DTB!) | **~2× DRAM streaming read & `memcpy` speed** (`408 → ~700–850 MiB/s`), faster texture uploads & Wayland compositing |
| **P1 (Quick Win)** | Switch `zram0` from `zstd` → `lzo-rle` (or enable `CONFIG_ZRAM_BACKEND_LZ4`) in `p105-stage2` | RAM / Swap | Tiny (1 line) | **2.7× faster swap-out**, **1.8× faster swap-in** under memory pressure |
| **P1 (Quick Win)** | Enable `CONFIG_PREEMPT=y`, `CONFIG_HZ=250` (or `300`), and `nospectre_v2` (disable `BPIALL`) | CPU / UI Latency | Small (kernel config) | Cuts `41.7 µs` context-switch latency, eliminates 28 ms `libinput` touch lag during I/O |
| **P2 (Medium)** | Mount UBIFS with `compr=lzo` (or per-inode/default LZO) | Storage / CPU | Tiny (mount opt) | Lower CPU usage during writes & decompression on 1 GHz Cortex-A9 |
| **P2 (Medium)** | Optimize `sgx-mesa` Morton texture twiddler (LUT/block/NEON) & investigate GPU IRQ 49 completion | GPU | Medium | Cuts `93 ms` 1024×1024 texture upload stall & eliminates 5 kHz GPU polling timer |
| **P3 (Larger)** | Implement Apple FMI DMA in `apple_ppn.c` | Storage | Large | Unlocks 25–40+ MiB/s raw NAND with near-zero CPU burn |

---

## 6. Before vs. After Verification (`#30 SMP` → `#34 SMP PREEMPT`)

**Applied P0 + P1 changes (`malc-device` commit `ce22c6d`):**
- 4-slot (64 KiB) zero-copy LRU page read cache in `apple_mtd.c` (invalidated on write/erase, bitflip-safe)
- L2C-310 hardware prefetch enabled in `p105ap.dts` (`AUX_CTRL` `0x06470000` → `0x36470000`, `ID prefetch enabled, offset 6 lines`, early BRESP enabled)
- `CONFIG_PREEMPT=y`, `CONFIG_HZ=250`, Spectre-v2 `BPIALL` disabled (`Spectre V2: workarounds disabled by configuration`)
- `CONFIG_ZRAM_BACKEND_LZ4=y` (`zram0` active on `[lz4]` via `p105-stage2`)

| Metric | Before (`#30`) | After (`#34 PREEMPT`) | Improvement |
|---|---:|---:|---:|
| **UBIFS cold read `libgallium` (16.9 MiB ELF)** | 2.38 MiB/s (`7.11 s`) | **19.75 MiB/s (`0.86 s`)** | **8.30× faster** |
| **UBIFS cold read 16 MiB compressible ELF** | 2.18 MiB/s (`7.35 s`) | **17.37 MiB/s (`0.92 s`)** | **7.97× faster** |
| **UBIFS cold read `/boot/zImage` (8.6 MiB XZ)** | 1.74 MiB/s (`4.93 s`) | **8.69 MiB/s (`0.99 s`)** | **4.99× faster** |
| **UBIFS cold read 16 MiB random** | 1.94 MiB/s (`8.23 s`) | **9.07 MiB/s (`1.77 s`)** | **4.68× faster** (93% of raw MTD) |
| **Cold small-file read (200× 4 KiB `.so`)** | 37.0 files/s (`5.40 s`) | **143.3 files/s (`1.40 s`)** | **3.87× faster** |
| **DRAM sequential read (16 MiB)** | 407.7 MiB/s | **896.6 MiB/s** | **2.20× faster (+120%)** |
| **DRAM `memcpy` (16 MiB)** | 320.2 MiB/s (`640` bus) | **544.9 MiB/s (`1,090` bus)** | **1.70× faster (+70%)** |
| **ZRAM swap-out write (16 MiB ELF)** | 12.3 MiB/s (`zstd`) | **33.9 MiB/s (`lz4`)** | **2.76× faster** |
| **ZRAM swap-in read (16 MiB ELF)** | 32.2 MiB/s (`zstd`) | **62.3 MiB/s (`lz4`)** | **1.93× faster** |
| **GPU `1024×1024` texture upload+draw** | 93.2 ms (`42.9 MiB/s`) | **69.0 ms (`58.0 MiB/s`)** | **26% faster (`-24.2 ms`)** |
| **Real kernel boot (`start → ssh`)** | 17.3 s | **13.4 s** | **−3.9 s** |
| **Loader + kexec (`sent → real kernel start`)** | 15.7 s (`29.0 s` orig) | **11.3 s** | **−4.4 s** (**−17.7 s** vs orig) |
| **Full cold boot (`sent → ssh`)** | 33.0 s (`40.4 s` orig) | **24.7 s** | **−8.3 s** (**−15.7 s** vs orig) |
| **Pipe context switch (`PREEMPT`)** | 41.70 µs | 43.51 µs | Expected +1.8 µs `PREEMPT` tradeoff for low UI jitter |

> [!NOTE]
> Verified end-to-end with `loader-prod-test.sh loader-boot-slim` (`slim-20261209-225503`, `LOADER TEST PASS`, 0 warnings) and flashed to the Pico via `store.uf2`.

---

## 7. UBIFS & Apple PPN NAND Deep Dive (`#34` → `#35/#36`)

Follow-up live storage discovery on the running iPad mini 1 (`P105AP`, `040472P_HYNIX_B_`, `4,213` SLC PEBs, `0` bad PEBs, `max_ec = 1`):

### 7.1 UBIFS Compression & Mount Options
- **`compr=lzo` vs `compr=zstd` vs `compr=none`** (8 MiB slice of `libgallium-26.1.8.so`, `conv=fsync`, cold read after dropping page cache + flushing `amtd_rcache`):

| Mount `compr=` | Write + `fsync` | Kernel CPU ticks | On-disk size | Cold read |
|---|---:|---:|---:|---:|
| `zstd` | 1.48 s (`5.41 MiB/s`) | 145 | 4,476 KiB (`1.83×`) | 0.75 s (`10.67 MiB/s`) |
| **`lzo`** | **0.90 s (`8.89 MiB/s`, +64%)** | **84 (−42%)** | 5,428 KiB (`1.51×`) | **0.69 s (`11.59 MiB/s`, +8.6%)** |
| `none` | 1.07 s (`7.48 MiB/s`) | 100 | 7,844 KiB (`1.04×`) | 0.93 s (`8.60 MiB/s`) |

- **`bulk_read` & `no_chk_data_crc`** (reversible remount cold-read tests):
  - `bulk_read` regressed cold reads by **5–9%** across all workloads (`libgallium` `19.8 → 18.0 MB/s`, `zImage` `8.4 → 7.9 MB/s`, `100× .so` `3.78 → 3.98 s`) because `amtd_rcache` already eliminates sub-page read amplification. Keep `no_bulk_read`.
  - `no_chk_data_crc` gained only **1.2–3.1%** — keep `chk_data_crc` enabled.

### 7.2 `amtd_rcache` Slot Sizing (`0..64` Slots = `0..1 MiB`)
Measured via live-tunable `apple_ftl.mtd_rcache_slots` with `rcache_hits`/`rcache_misses` counters (stock `IF_CTRL = 0x23210`):

| Slots (RAM) | `libgallium` (16.9 MiB) | `libgallium` Hit % | `100× .so` (29.9 MiB) | `100× .so` Hit % |
|---|---:|---:|---:|---:|
| `0` (0 KiB) | 7.09 s (`2.4 MiB/s`) | 0.0% | 14.80 s | 0.0% |
| `1` (16 KiB) | 2.35 s (`7.2 MiB/s`) | 69.3% | 6.34 s | 59.6% |
| `4` (64 KiB, `#34`) | 0.82 s (`20.6 MiB/s`) | 91.5% | 3.69 s | 78.6% |
| `16` (256 KiB) | 0.80 s (`21.2 MiB/s`) | 91.9% | 3.35 s | 81.2% |
| `32` (512 KiB) | 0.82 s (`20.6 MiB/s`) | 91.8% | 3.13 s | 82.6% |
| **`64` (1 MiB)** | **0.81 s (`20.9 MiB/s`)** | **91.8%** | **2.85 s (−23%)** | **84.9%** |

### 7.3 `IF_CTRL` Read-Timing Eye Sweep & Combined UBIFS Cold Reads
Per-phase instrumentation in `apple_ppn.c` showed **85% of every NAND read** at stock `0x23210` was PIO transfer (`avg_tR = 224 µs`, `avg_PIO = 1,348 µs`). Sweeping `dc = 0..5` across `(rs, rh)` pairs via reads-only `apple_ppn.read_if_ctrl` against a **32 MiB golden SHA-256** (and verifying winners over **128 MiB golden SHA-256**, 0 ECC/CRC errors):

| `rs, rh` | Passing `dc` eye | Width | Raw `/dev/mtd0` (`avg_PIO`) | Notes |
|---|---|---:|---:|---|
| `rs=3, rh=2` (`0x23210`, stock) | `0..4` | 5 | `9.41 MiB/s` (`1,348 µs`) | Stock baseline |
| **`rs=0, rh=2` (`0x20210`)** | **`dc=1, 2, 3, 4`** | **4** | **`12.90 MiB/s` (`939 µs`, +37%)** | **Active daily default** (±1–2 step margin, 128 MiB PASS) |
| `rs=1, rh=1` (`0x11110`) | `dc=0, 1, 2` | 3 | `12.85 MiB/s` (`938 µs`, +37%) | Dead-center 3-step eye, 128 MiB PASS |
| `rs=0, rh=1` (`0x20110`/`0x10110`) | `dc=1, 2` | 2 | **`16.24 MiB/s` (`684 µs`, +73%)** | 128 MiB PASS, tighter 2-step eye (opt-in) |
| `rs=0, rh=0` (`0x10010`) | `dc=1` only | 1 | `16.00 MiB/s` | Zero margin — avoid |

**Combined UBIFS cold reads (`64-slot rcache` + `IF_CTRL`):**
- `0x23210` (stock): `libgallium` `0.82 s` (`20.6 MiB/s`), `/boot/zImage` `0.95 s` (`9.1 MiB/s`), `100× .so` `2.83 s`
- **`0x20210` (active default):** `libgallium` **`0.67 s` (`25.3 MiB/s`, 10.6× vs `#30`)**, `/boot/zImage` **`0.71 s` (`12.1 MiB/s`, 6.9× vs `#30`)**, `100× .so` **`2.29 s` (6.5× vs `#30`)**
- `0x20110` (opt-in): `libgallium` **`0.58 s` (`29.2 MiB/s`)**, `/boot/zImage` **`0.55 s` (`15.7 MiB/s`)**, `100× .so` **`1.91 s`**

### 7.4 Dual-Bus Boot Scan (`ubi-fast`), Clean Shutdown & Hardware BBT Polarity
- **Boot attach scan (`apple_ppn_read_batch()` + `mtd_confirm=ubi-fast`):** `apple_mtd` page-0 scan dropped from **`6.48 s` → `0.59 s`** (**11× faster**), cutting real-kernel time to `P105 NAND: full root` from **`13.28 s` → `7.27 s`** (**−6.01 s**).
- **Clean shutdown (`p105_down()`):** Added post-`SIGKILL` settle + 4-retry `mount -o remount,ro /` loop so UBIFS commits cleanly without triggering `UBIFS: recovery needed` (`~1.0 s`) on the next boot.
- **Hardware BBT polarity (`FEAT_BAD_BLOCK`, `0x84 | cau<<8`):** Confirmed **active-low (`1` = good, `0` = bad)** — `0`-bit counts `(2, 3, 0, 1)` across `(bus0/cau0, bus0/cau1, bus1/cau0, bus1/cau1)` match VFL bad blocks 1:1.
- **Bonus stability fix (`apple_sgx_drm.c`, [PR #106](https://github.com/rzxvx/Project-Cascadia/pull/106)):** Fixed a `kref` use-after-free in `sgx_job_push()` / `sgx_ioctl_submit()` where `drm_sched_entity_push_job()` could free `job` & `job->bos` before `dma_resv_add_fence()`, `drm_gem_unlock_reservations()`, and `drm_syncobj_replace_fence()` finished, and moved fallible `dma_resv_reserve_fences()` / `drm_sched_job_add_implicit_dependencies()` before `drm_sched_job_arm()`.

---

## 8. H2FMI CDMA DMA Page Reads (`#37 SMP PREEMPT`)

Inspired by [`OrchardLinux/linux#373`](https://github.com/OrchardLinux/linux/pull/373), implemented guarded Apple CDMA (`cdma-version 3`, `0x37000000`) page reads in `apple_ppn.c` (`apple_ppn.dma=1`) using the static DMA table verified from `iBEC.dec` (`0x9ff42110`):
- **Channel mapping:** `FMI0_DATA` (`0x31200014`) → **ch 5, req 0**; `FMI1_DATA` (`0x31300014`) → **ch 7, req 2** (`CDMA_ATTR_CSR = 0x02`, `CDMA_ATTR_RX = 0x02`, `DAR & 0x00ffffff`, `devm_ioremap` shared cleanly with `s5l-audio`).
- **Auto-verification guard:** First 64 reads per bus cross-checked byte-for-byte against PIO with automatic PIO fallback on mismatch (`128/128` pages verified, `dma_fallbacks=0`, 32 MiB & 64 MiB golden SHA-256 PASS, 0 ECC/CRC errors).

| Workload | PIO (`#36`, `0x20210`) | CDMA DMA (`#37`, `dma=1`, `0x20210`) | Gain |
|---|---:|---:|---:|
| **Raw `/dev/mtd0` 32 MiB read** | 13.11 MiB/s (`939 µs` PIO) | **15.53 MiB/s** (`740 µs` DMA; **18.50 MiB/s** at `0x20110`) | **+18.5% (+63% vs stock PIO)** |
| **UBIFS cold read `libgallium` (16.9 MiB)** | 0.67 s (`25.3 MiB/s`) | **0.64 s (`26.4 MiB/s`)** | **11.1× vs `#30`** |
| **UBIFS cold read `/boot/zImage` (8.6 MiB)** | 0.71 s (`12.1 MiB/s`) | **0.59 s (`14.6 MiB/s`)** | **+20% (8.4× vs `#30`)** |
| **Cold small-file read (`100× .so`, 29.9 MiB)** | 2.29 s | **2.01 s** | **+14% (7.4× vs `#30`)** |

---

## 9. VXD390 Hardware H.264 Decoding (`#38 SMP PREEMPT`)

Ported the `apple-vxd` stateless V4L2 H.264 decoder from [`OrchardLinux/linux#374`](https://github.com/OrchardLinux/linux/pull/374) to `S5L8942X` (`apple,s5l8940x-vxd`, ADT `vxd-version = 2`, `h264-playback-level = 41`):
- **Hardware & clocks:** MMIO `0x38100000` (`0x100000`), AIC IRQ 50, PMGR PS gates `hperf_nrt_ps` (`0x3f10102c`) → `vdec_ps` (`0x3f101030`, parented to `hperf_nrt_ps`), `HPERF-NRT-CLK` (`0x3f100078`) left enabled (`0xa0000013`) by iBoot.
- **Core identity & firmware:** Probed `VXD390: 0x630 0x3039bc7, 0x640 0x30007`; uses `apple/vxd390-fsa.bin` (`REL_1472.1_10__FSA`, 40,960 bytes, SHA-256 `ff9316ce892c5ce31627dcb44963ff9f914d2d664cb4ac06319f76a1866bb82e`) extracted from the A5 iOS 8.4.1 `kernelcache.12H321.macho` (byte-for-byte identical to A6).
- **Verified live on `/dev/video2` + `/dev/media0` (0 errors, 600+ clean AIC IRQ 50 completions, runtime PM drops both PS gates to `0x300` after 1 s idle and cold-boots cleanly on wake):**

| Test Stream | Consumer | Bit-Exact NV12 vs `ffmpeg` | Throughput | Frame Time |
|---|---|---|---:|---:|
| `256×256` Baseline L3.0 (300 frames) | Direct V4L2 stateless | SHA-256 `95561557...8acc3f75` (**MATCH**) | **891.6 fps** | `1.12 ms` |
| `1280×720` High L4.1 IDR (150 frames) | Direct V4L2 stateless | SHA-256 `b57522f8...f5d89be1` (**MATCH**) | **132.7 fps** | `7.53 ms` |
| `1280×720` High L4.1 **I+P+B** (300 frames) | GStreamer `v4l2slh264dec` | MD5 `a8c9348d...5588ee38` (**MATCH**) | **152.0 fps** | `6.58 ms` |
| `1920×1080` High L4.1 IDR (75 frames) | Direct V4L2 stateless | SHA-256 `96f72598...e739296b` (**MATCH**) | **63.3 fps** | `15.80 ms` |
| `1280×720` High L4.1 I+P+B (30 fps) | `v4l2slh264dec ! glimagesink` | Live Wayland playback on SGX543MP2 (`labwc`) | Realtime 720p30 | — |

> [!NOTE]
> Multi-reference 1080p I+P+B clips in GStreamer allocate 8+ contiguous capture + colocated-MB DMA buffers (~40+ MiB aligned), which exceeds the default `64 MiB` CMA pool when SGX is active (~9 MiB used). Passing `cma=96M` on the kernel command line provides headroom for multi-ref 1080p in GStreamer.



