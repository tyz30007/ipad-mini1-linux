# iPad mini 1 (`P105AP` / `S5L8942X`) Standalone Linux Extras & Benchmarks

> **Note for new users:** This repository contains **optional, advanced tooling for dedicated Linux-only iPad mini 1 units** (erases iOS in favor of a UBIFS NAND root, booted via a Raspberry Pi Pico checkm8 dongle or PC).  
> If you want to keep iOS intact and try Linux safely without erasing NAND or using extra hardware, start with upstream **[rzxvx/Project-Cascadia](https://github.com/rzxvx/Project-Cascadia)**.

All **iOS-safe, general-purpose improvements** from this work have been submitted upstream as independent pull requests against `rzxvx/Project-Cascadia`:

- **[PR #92](https://github.com/rzxvx/Project-Cascadia/pull/92)** — `a5 dts`: Enable L2C-310 hardware prefetch on P105 (**2.20×** DRAM read, **1.70×** `memcpy`, **−26%** SGX texture upload)
- **[PR #93](https://github.com/rzxvx/Project-Cascadia/pull/93)** — `a5`: LZ4 `zram0` swap, `CONFIG_PREEMPT` + `HZ=250`, and gated NFS-only `p105-stage2` hooks
- **[PR #94](https://github.com/rzxvx/Project-Cascadia/pull/94)** — `a5`: `s2idle` suspend/resume (ported from `OrchardLinux/linux#161`), `p105-standby`, and idle auto-dim/blank
- **[PR #95](https://github.com/rzxvx/Project-Cascadia/pull/95)** — `a5 desktop`: Zero-fork C `autorotate`, Home button `uinput` (`XF86HomePage`), bottom-edge swipe-up OSK, and zero-dependency Wayland `zwp_input_method_v2` auto-OSK (`osk-auto.c`)
- **[PR #106](https://github.com/rzxvx/Project-Cascadia/pull/106)** — `a5/sgx`: Fix `apple_sgx_job` `kref` use-after-free and `drm_sched_job_arm()` ordering in `apple_sgx_drm.c`
- **[PR #108](https://github.com/rzxvx/Project-Cascadia/pull/108)** — `a5`: Port `apple-vxd` VXD390 stateless V4L2 H.264 decoder to `S5L8942X` (from `OrchardLinux/linux#374`; **152 fps** 720p I+P+B, **63 fps** 1080p, bit-exact)
- **[PR #109](https://github.com/rzxvx/Project-Cascadia/pull/109)** — `a5 ppn`: Guarded opt-in H2FMI CDMA DMA page reads (`apple_ppn.dma=1`, ch5/req0 + ch7/req2, 64-page/bus PIO cross-check)
- **[PR #110](https://github.com/rzxvx/Project-Cascadia/pull/110)** — `a5`: S5L8940X/S5L8942X `cpufreq` + DWI Buck 0 hardware DVFS driver (`500/1000 MHz`, `900/1125 mV`, **−67% / −930 mW** CPU draw at 500 MHz)
- **[PR #111](https://github.com/rzxvx/Project-Cascadia/pull/111)** — `a5`: `apple-m2scaler` V4L2 M2M hardware CSC & polyphase scaler (**135.9 fps** 720p→720p BGRx, **168.8 fps** 720p→576p, **93.7 fps** zero-copy DMABUF H.264 decode+convert)

---

## What's in This Repo

| Directory | Contents |
|---|---|
| [`docs/performance-evaluation.md`](docs/performance-evaluation.md) | Full CPU, SGX543MP2 GPU, RAM/cache, ZRAM, and Apple PPN NAND/UBIFS benchmark methodology and verified before/after results (`docs/p105-bench.c` included). |
| [`patches/apple_mtd-perf.patch`](patches/apple_mtd-perf.patch) | Guarded H2FMI CDMA DMA page reads (`apple_ppn.dma=1`, ch5/req0 + ch7/req2, 64-page/bus PIO cross-check, inspired by `OrchardLinux/linux#373`), dual-bus overlapped `apple_ppn_read_batch()`, reads-only `IF_CTRL` timing override (`0x20210`), `mtd_confirm=ubi-fast` (`6.48 s → 0.59 s` boot scan), and 64-slot (`1 MiB`) tunable LRU page read cache for `apple_mtd.c` (**up to 11.1× faster UBIFS cold reads**). |
| [`patches/apple-vxd-a5-wiring.patch`](patches/apple-vxd-a5-wiring.patch) | Apple A5 (`S5L8942X`) device-tree (`hperf_nrt_ps` `0xf10102c`, `vdec_ps` `0xf101030`, `vxd@8100000` IRQ 50), Kconfig/Makefile, and `apple,s5l8940x-vxd` variant delta for porting [`OrchardLinux/linux#374`](https://github.com/OrchardLinux/linux/pull/374) `apple-vxd` VXD390 stateless V4L2 H.264 decoder (**152 fps 720p I+P+B**, **63 fps 1080p**, bit-exact NV12). |
| [`patches/apple_mtd-reserved.patch`](patches/apple_mtd-reserved.patch) | Opt-in `apple_ftl.mtd_reserved=1` support in `apple_mtd.c` exposing the 6 unused `0xbff0` VFL reserved SLC blocks (`12 MiB`, zero overlap with `ubi0:rootfs`) as secondary `/dev/mtd1` (`"apple-nand-reserved"`) for on-device boot-slot updates. |
| [`patches/apple_mtd-raw.patch`](patches/apple_mtd-raw.patch) | `apple_ftl.mtd_raw=N` in `apple_mtd.c` (applies after `apple_mtd-reserved.patch`): splits the last N eraseblocks of the FTL area off the UBI root as a separate MTD, `"apple-nand-raw"` (`N=128` = `256 MiB` here), for [`cowftl`](cowftl/). It includes host tests (`test-apple-mtd-raw.py`). |
| [`cowftl/`](cowftl/) | **cowftl, a flash translation layer for the raw NAND** (out-of-tree module, GPL-2.0, with its full git history): a copy-on-write B-tree map on the flash, with recent changes batched in RAM and an append-only log. It includes a simulated NAND, a KVM bench, mutation tests, a power-loss harness, and the iPad installer plus boot hook. |
| [`m1n1-stage1/`](m1n1-stage1/) | **Bare-metal `m1n1`-style ARMv7 stage-1 bootloader (`8.6 KiB`):** Replaces the `4.95 MiB` slim-Linux `kexec` loader with a strictly read-only H2FMI PPN PIO loader (`start.S`, `stage1.c`, `ppn_ro.c`, `sha256.c`), boot-slot packer/updater (`pack-boot-slot.py`, `update-boot-slot.sh`), and unified Pico UF2 builder (`build-pico-uf2.py`: the primary `p105_unified_m1n1.uf2` fits a 2 MiB Pico; the optional fallback UF2 needs a 16 MiB Pico and has not been tested on hardware). |
| [`stage4-scripts/`](stage4-scripts/) | Slim kexec loader (`loader-build-slim.sh`, 4.7 MiB XZ), trimmed real kernel (`realslim-build.sh`, 8.6 MiB XZ), and automated end-to-end boot timing harness (`loader-prod-test.sh`). |
| [`pico-boot/`](pico-boot/) | **PC-less single-Pico (`RP2040`, 16 MiB flash) boot firmware & packager:** TinyUSB Host + direct RP2040 `EPX` bulk OUT uploader (`p105_uploader.c`, ~6 s `4.95 MiB` upload), `+256 KiB` slot linker script (`memmap_slot1.ld`), unified 3-part UF2 packager + simulator (`pico-unified.py`), and `5.1 MiB` flash-store packager (`pico-store.py`). |
| [`labwc-touch-ui/`](labwc-touch-ui/) | Touch-friendly `labwc` + `waybar` (58 px) + `fuzzel` + `foot` + `wvkbd-mobintl` UI layer (`p105-theme` with Omarchy `colors.toml` support, `p105-sync`, `p105-menu`, `p105-osk-auto.c`, `p105-taskmgr.c`, `p105-taskmgr-ui`, and XBM titlebar buttons). |

### Omarchy `colors.toml` Themes, Matching Wallpapers & Host Sync (`p105-theme` + `p105-sync`)

- **`labwc-touch-ui/p105-theme`** parses standard Omarchy `colors.toml` palettes (both semantic keys and classic `color0`–`color15`) from `/etc/cascadia/theme/themes/<slug>/colors.toml` or a direct path, falling back to 8 built-in themes. Switching themes automatically applies that theme's matching wallpaper from `/etc/cascadia/theme/themes/<slug>/backgrounds/` (remembering your last-picked wallpaper per theme, with `next-wallpaper` cycling and `wallpaper-menu` integrated into `p105-menu`).
- **`labwc-touch-ui/p105-sync`** runs on a Linux/Omarchy laptop over USB-ECM or Wi-Fi SSH (`root@10.55.0.2` by default) to sync the active Omarchy theme + matching wallpaper (`p105-sync theme`), bulk-sync all Omarchy themes and their matching wallpapers (`p105-sync themes`, with `--all-wallpapers` or `--no-wallpaper`), convert `.webp`/large desktop backgrounds to iPad-sized `1024x1024>` JPEGs for `swaybg`, push files to `/root/Downloads` (`p105-sync push`), or query iPad status (`p105-sync status`).

### Touch Task Manager & Memory-Pressure Watchdog (`p105-taskmgr`)

`labwc-touch-ui/p105-taskmgr.c` (inspired by [`avillagran/omarchy-task-manager`](https://github.com/avillagran/omarchy-task-manager)) is a POSIX/Linux C daemon with no library dependencies (it reads `/proc/meminfo` every 2 s), paired with a touch `fuzzel` UI (`p105-taskmgr-ui`) for the iPad mini 1's 477 MiB RAM budget:

- **Focus-aware Wayland tracking:** Speaks raw `zwlr_foreign_toplevel_manager_v1` (no `libwayland`) so the active app is never auto-frozen and tapping/unminimizing a paused app in Waybar's taskbar automatically resumes it.
- **Process-family freeze/resume:** Uses `pidfd_open` + `pidfd_send_signal` (verified against `/proc/<pid>/stat` starttime to prevent PID-reuse races) to freeze whole app process trees so idle pages compress cleanly into LZ4 `zram0`.
- **What it may touch automatically:** labwc and `p105-menu` start apps through `setsid`, so apps end up as children of PID 1, not of labwc. The automatic actions (watchdog, `pause-bg`, freeze on minimize/blank) take an app if it is a labwc descendant, or if its `/proc/<pid>/environ` has `WAYLAND_DISPLAY`, it started after labwc, and it is not under getty, login, dropbear/sshd, a rescue shell or a `p105-*`/`omarchy-*` helper. A process whose environment cannot be read is left alone. A fixed list of session and system daemons (labwc, waybar, the keyboard, sshd, …) is never touched.
- **Automatic memory-pressure watchdog:** After 4 s of critical RAM it freezes the largest unfocused session app family (at least 12 MiB). After 10 s of healthy RAM it resumes one family at a time, and in it only the processes it froze for pressure: processes you paused by hand stay paused. As a last resort it kills the largest family when both RAM and swap are below 32 MiB for 4 s. The paused list drops a process as soon as it runs again (e.g. after an external `kill -CONT`).
- **Optional auto-freeze on minimize & screen blank (`p105-taskmgr freeze-idle on|off`):** Opt-in mode (also toggleable from `p105-taskmgr-ui`) that freezes apps 3 s after all of their windows are minimized (e.g. Home-button iconify) and freezes session apps when the backlight blanks (`bl_power != 0`), thawing them automatically on unminimize/unblank without disturbing manual or RAM-pressure pauses.
- **One daemon at a time:** `p105-taskmgr daemon` holds a non-blocking `flock` on `/run/p105-taskmgr/daemon.pid`; a second daemon prints the first one's PID and exits before it thaws or changes anything. On start the daemon thaws automatic pauses left by a previous daemon; on `SIGTERM`/`SIGINT`/`SIGHUP` it thaws its automatic pauses before exiting.
- **Event-driven Waybar status:** Updates `#custom-taskmgr` via `SIGRTMIN+9` (musl `35+9 = 44`, guarded by `/proc/<pid>/status` `SigCgt` so `waybar` is never signaled before it finishes registering its RT signal handler at cold boot).
- **Tested on a simulated `/proc` only** (`tests/test-resilience.py`, `TaskmgrTests`): the process tree of the iPad's session (PPIDs, environments) has not been checked on the device with this version.

### PC-less Single-Pico Cold Boot (`pico-boot/p105_uploader.c` + `pico-unified.py`)

Verified live on `iPad2,5` (`P105AP`) with a single 16 MiB RP2040 Pico, Y-cable, and zero PC:

- **Flash layout on one 16 MiB RP2040:**
  - **`0x10000000` (Slot 0, `40 KiB`):** `8942.uf2` (`picom8`), patched at `0x10001078` (`bl 0x10009c00`) to a 120-byte ARMv6-M handoff stub that disables the 10 s RP2040 watchdog, halts Core 1 (`PSM->FRCE_OFF`), resets `USBCTRL`, clears SysTick/NVIC, points `SCB->VTOR` to `0x10040100`, and boots Slot 1 as soon as `checkm8` is detected in the DFU serial string.
  - **`0x10040000` (Slot 1, `40 KiB`):** `p105_uploader_slot1` (`memmap_slot1.ld`) — verifies header CRC-32 and per-item SHA-256 of the `+1 MiB` store, runs `boot_pwned(iBSS)` → `send_dfu(iBEC)` (with 12-byte `UFD` suffix, un-inverted CRC-32, and real RP2040 SE0 bus reset via `USB_SIE_CTRL_RESET_BUS_BITS`) → Recovery bulk upload on EP `0x04`.
  - **`0x10100000` (Store, `5.1 MiB`):** `P105BOOT` store (`iBSS.patched`, `iBEC.patched.autogo.dfu`, `loader-boot-slim/staging-bundle.bin`, `staging-loader.bin`).
- **Fast RP2040 `EPX` bulk OUT (~14× speedup):** TinyUSB's RP2040 host controller routes non-EP0 bulk endpoints through the 1 ms interrupt-endpoint engine (`64 KB/s`, ~75 s for `4.95 MiB`). `p105_uploader.c` drives EP `0x04` directly via RP2040 `EPX` (`SIE_CTRL_START_TRANS`), streaming `4.95 MiB` in **~6 seconds** before `iBEC` `autogo` launches the slim `kexec` loader and UBIFS Linux root.

### Bare-Metal `m1n1`-Style Stage-1 Bootloader (`m1n1-stage1/`)

Live-boot verified on `iPad2,5` (`P105AP`) — eliminates the `4.95 MiB` slim-Linux `kexec` intermediate kernel completely:

- **`8.6 KiB` (`8,824 B`) read-only ARMv7 loader (`p105-stage1.bin`):** `iBEC` `autogo` jumps straight to `0x80000000` after a single `<32 KiB` USB transfer from the Pico. `ppn_ro.c` contains only read/ID/param/power-state PPN opcodes (no program/erase opcodes exist in the binary).
- **~0.9 MiB unified Pico UF2 (`build-pico-uf2.py`):** Shrinks the 3-part unified Pico image (`8942_chained` + `p105_uploader_slot1` + `iBSS` + `iBEC` + `p105-stage1.bin`) from **`11 MiB` → ~0.9 MiB (12× smaller)**. The `P105BOOT` store is `384 KiB`, so this primary UF2 (`p105_unified_m1n1.uf2`) fits a 2 MiB Pico. The fallback UF2 (`p105_unified_m1n1_fallback.uf2`, which adds the `5.1 MiB` slim-kexec loader) needs a 16 MiB Pico and has **not** been flashed or tested on hardware yet.
- **SHA-256-verified `P105SL01` v2 boot slot in unused `0xbff0` SLC blocks:** Reads `zImage`, `p105.dtb`, `overlay`, and `cmdline` (`9.41 MiB`) straight from the 6 unused `0xbff0` VFL reserved SLC blocks (`12 MiB`, completely outside `ubi0:rootfs`), authenticates header metadata + physical block list + payload via SHA-256 before jumping, patches `/chosen` (`bootargs`, `linux,initrd-start`, `linux,initrd-end`), flushes L1 + PL310 L2 caches, and boots Linux directly (UBIFS root mounted `6.32 s` after kernel start on kernel `#46`, one sample). On a fatal slot error the stage1 on the Pico today (12 Dec firmware) shows the diagnostic and stops; there is no automatic fallback on the device yet.
- **Planned recovery path (being implemented, not deployed):** the new stage1 tries every valid slot header (v2 first, then the legacy v1 header on eb0) and, only if all of them fail, shows the error and waits; the owner holds Power+Home to enter DFU; the Pico, with new firmware, then boots the backup slim-kexec loader stored on the same Pico. This needs the fallback UF2 on a 16 MiB Pico. Pico LED in that design: blinking every 500 ms = waiting, solid = loader uploaded, 4 quick flashes = boot failed (do the DFU button combo), 3 flashes = error on the Pico side.
- **On-device kernel updates (verified, not fail-safe):** Updating `/boot` and running `/usr/local/bin/update-boot-slot` takes an exclusive `flock`, attaches `/dev/mtd1` (`apple_ftl.mtd_reserved=1`, protected against concurrent detach via `-EBUSY`), validates `zImage`/`DTB`/`/chosen`/geometry against the kernel's `mtd_reserved_map`, writes the payload blocks and verifies their SHA-256 by read-back before writing the header block last, and detaches `/dev/mtd1` on exit. There is only one slot and it is erased and rewritten in place, so a power loss or crash during the ~1 minute write leaves it unbootable until it is written again.

### cowftl: an FTL for the Raw NAND (`cowftl/`)

NAND can't overwrite a page in place, so something has to keep track of where each sector currently lives. That is what a flash translation layer (FTL) does. `cowftl` keeps that map in a copy-on-write B-tree on the flash. Recent changes are held in RAM and in a small append-only log, then folded into the tree in sorted batches. Details, design and every result: [`cowftl/README.md`](cowftl/README.md).

- **Where it runs:** the last 128 SLC eraseblocks (`256 MiB`), split off the UBI root by `apple_ftl.mtd_raw=128` ([`patches/apple_mtd-raw.patch`](patches/apple_mtd-raw.patch)), appear as `/dev/cowftl0` (ext4 on top in the tests).
- **Tested:** 35/35 simulator tests (21.2 million checks, x86-64 and ARMv7 under qemu), 30/30 mutants caught, 177/177 kernel-module checks in KVM (including 20 power cuts under ext4), and real power loss on the iPad. That means pulling power with the DFU button combo while it writes: 15 real cuts on format v1 and 15 on format v2, with no flushed file lost. Two early "losses" turned out to be faults in the test harness, now guarded against.
- **Loads at every boot** (kernel `#50`, 2026-12-17): `cowftl/ipad/install-ipad.sh` installs the module and its boot script, and a 9-line hook in the initramfs stage2 (`cowftl/ipad/p105-stage2-cowftl-hook.patch`) starts it. The boot script refuses a kernel the module wasn't built for, and `/etc/cascadia/cowftl.off` turns it off. Verified with a cold boot from the boot slot: attached in `0.17 s`, about `4 MiB` of RAM.
- **Not yet:** the iPad's root is still UBIFS. cowftl holds a test volume, not your files.

---

## Headline Verified Results (`iPad2,5` / `P105AP`)

| Metric | Baseline (`#30`) | Optimized (`#46 SMP PREEMPT` + DVFS + M2Scaler + Bare-Metal Stage-1) | Gain |
|---|---:|---:|---:|
| **Stage-1 Pico payload / Unified UF2** | `4.95 MiB` slim-Linux / `11 MiB` UF2 | **`8.6 KiB` bare-metal / ~0.9 MiB UF2** (primary UF2 fits a 2 MiB Pico) | **560× / 12× smaller** |
| **A5 CPU power @ 500 MHz (DWI DVFS)** | `331 mA` (`1.39 W` @ 1000 MHz / 1125 mV) | **`109 mA` (`0.46 W` @ 500 MHz / 900 mV)** | **−67% (−930 mW)** |
| **Raw `/dev/mtd0` seq read** | 9.55 MiB/s (PIO `0x23210`) | **15.53 MiB/s** (`dma=1` `0x20210`, **18.50 MiB/s** at `0x20110`) | **+63% (+94% at `0x20110`)** |
| **UBIFS cold read (`libgallium` 16.9 MiB ELF)** | 2.38 MiB/s (`7.11 s`) | **26.4 MiB/s (`0.64 s`)** | **11.1× faster** |
| **UBIFS cold read (`/boot/zImage` 8.6 MiB XZ)** | 1.74 MiB/s (`4.93 s`) | **14.6 MiB/s (`0.59 s`)** | **8.4× faster** |
| **Cold small-file read (`100× .so`, 29.9 MiB)** | 14.80 s | **2.01 s** | **7.4× faster** |
| **UBIFS write + `fsync` (8 MiB ELF, `zstd` → `lzo`)** | 5.41 MiB/s (`1.48 s`) | **8.89 MiB/s (`0.90 s`, −42% CPU)** | **+64% faster** |
| **Real-kernel `apple_mtd` attach scan (`ubi-fast`)** | 6.48 s | **0.59 s** | **11.0× faster (−5.9 s)** |
| **Kernel time to mounted `ubi0:rootfs`** | 13.28 s (`#34` via slim kexec) | **6.32 s** (`#46`, direct bare-metal boot, zero kexec; one sample) | **−7.0 s (+ no kexec)** |
| **VXD390 H.264 HW decode (`720p` High L4.1 I+P+B)** | Software only | **152.0 fps** (`v4l2slh264dec`, bit-exact NV12 MD5) | **5.1× realtime 720p30** |
| **VXD390 H.264 HW decode (`1080p` High L4.1)** | Software only | **63.3 fps** (`15.80 ms/frame`, bit-exact NV12 SHA-256) | **2.1× realtime 1080p30** |
| **M2Scaler HW CSC + polyphase scale (`NV12 → BGRx`)** | CPU/SGX shader | **135.9 fps** (`720p→720p`), **168.8 fps** (`720p→576p`), **85.2 fps** (`1080p→576p`) | **Zero CPU/SGX CSC** |
| **Zero-copy DMABUF H.264 + CSC (`720p60` pipeline)** | CPU/SGX | **93.7 fps** (`fakesink`), **`5.002 s` / `5.000 s`** live `waylandsink` | **0 dropped frames** |
| **DRAM sequential read (16 MiB)** | 407.7 MiB/s | **896.6 MiB/s** | **2.20× faster** |
| **DRAM `memcpy` (16 MiB)** | 320.2 MiB/s | **544.9 MiB/s** | **1.70× faster** |
| **SGX543MP2 `1024×1024` texture upload+draw** | 93.2 ms | **69.0 ms** | **−26%** |
| **ZRAM swap (`zstd` → `lz4`)** | 12.3 / 32.2 MiB/s | **33.9 / 62.3 MiB/s** | **2.76× / 1.93×** |
| **Idle desktop load average** | 0.56 | **~0.01–0.05** | **~10× lower** |

See [`docs/performance-evaluation.md`](docs/performance-evaluation.md) for the complete breakdown.

## License

GPL-2.0-only; the full text is in [`LICENSE`](LICENSE). The glyph table in `m1n1-stage1/font8x8.h` is public domain (Daniel Hepper's [font8x8](https://github.com/dhepper/font8x8)); see the provenance note in that file.
