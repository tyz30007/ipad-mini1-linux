# P105AP Verification & Improvement Test Suite

Two tiers covering this repository and the upstream PR fixes (`#93`, `#94`, `#108`, `#110`, `#111`): host tests
(default, read-only) and an opt-in live hardware tier. The hardware tier was last run on kernel `#44`; the iPad now
runs `#46` (Linux 6.12.0, built 13 Dec) and the hardware tier has not been re-run on it.

## Usage

```bash
# Host tests only (default; no iPad needed, nothing written into any repository)
./run-all.sh

# Host tests, then the live hardware tier on the iPad (default target root@10.55.0.2)
./run-all.sh --hw --target root@10.55.0.2

# Hardware tier only
./run-all.sh --hw-only --target root@10.55.0.2
```

`run-all.sh` keeps going after a failure and prints a summary (passed / failed / skipped, with the reason for every
skip); it exits non-zero if anything failed. Other options: `--pr-repo PATH`, `--main-repo PATH` (defaults:
`../../cascadia-pr`, `../../cascadia-main`). `--host-only` is still accepted; it is the default.

**The hardware tier changes device state while it runs:** it switches the cpufreq governor/frequency
(`500 ↔ 1000 MHz`), toggles the DWI Buck 0 voltage control (`dwi_voltage` `Y → N → Y`) and exercises the VXD390 and
M2Scaler drivers. It only runs with `--hw` or `--hw-only`.

## What It Verifies

### Tier 1 — Host Tests

How they run: this repository's working tree is copied to a temporary directory (`tar`, without `.git`) and every
`tests/test-*.py` and `tests/*.sh` (except `run-all.sh`) runs from that copy, so new tests are picked up
automatically. The Cascadia branches are exported with `git archive BRANCH | tar -x` into the same temporary
directory (no `git worktree`, no checkout). The temporary directory is removed on exit.

This repository (`tests/`):
- **`test-resilience.py`**: stage1 host simulation and `pack-boot-slot.py` checks; Pico store bounds (u32 wrap);
  `p105-sync` quoting, MIME guard and option-like names (`-rf`, `--`, trailing newline) with `ssh` replaced by a
  logger; `p105-theme` temp-file handling through the real install path under `P105_THEME_ROOT` (the temp file must
  appear while stdin is open and be gone afterwards); `p105-taskmgr.c` built with `-DP105_TASKMGR_TEST` and run on a
  fake `/proc` with setsid-orphaned apps (PPID 1 + `WAYLAND_DISPLAY`), a rescue shell, a getty, a login session, a
  dropbear session and a focused app: session allow-list, `pause-bg`, blank, the CRITICAL victim, paused-list
  pruning, pressure-only auto-resume, the single-instance daemon lock and the startup thaw. In that build every
  signal goes to a test hook that only edits the fake tree. `P105_TEST_SYNC_SCRIPT`, `P105_TEST_THEME_SCRIPT` and
  `P105_TEST_TASKMGR_SRC` point these tests at another copy (used to show that they fail on older commits).
- any other `tests/test-*.py` / `tests/*.sh` present (for example the boot-slot updater test).

Project Cascadia PR branches (`cascadia-pr`, from `git archive`):
- **`test-s2idle-patch.py`** (`PR #94`): `0014-cpuidle-apple-s5l-s2idle.patch` apply/reverse byte-identical round-trip against Linux v6.12 + `p105ap.config` contradiction check.
- **`test-p105-standby.py`** (`PR #94`): 9 regression cases on `p105-standby` (duplicate `enter`, CPU1 state preservation, stale wake workers, busy-lock timeout).
- **`test-zram-stage2.py`** (`PR #93`): 10 POSIX `sh` cases on the live zram block from `p105-stage2` (failure logging, guarded reset on idle device, untouched active/pre-initialized devices, unreadable `/proc/swaps`, injected `awk` exit-code failures).
- **`test-cpufreq-dwi-cleanup.py`** (`PR #110`): 11 mocked C probe/remove/timeout cases under `-Wall -Wextra -Werror` verifying original `D1946_DWI_BUCK0_EN` restoration and post-send DWI timeout safety.
- **`test-m2scaler-crop.py`** (`PR #111`): 28,908 extent requests and V4L2 OUTPUT selection contract checks.
- **`test-m2scaler-csc.py`** (`PR #111`): 8 Q3.9 CSC matrices (2,040 samples + full 0..255 gray ramp) against V4L2 Rec. 601 / Rec. 709 reference equations (`max_err <= 1`).
- **`test-m2scaler-ratio.py`** (`PR #111`): checks 19-bit ratio overflow rejection (`-ERANGE`) in both `STREAMON` orders including padded crop.

Integration branch (`cascadia-main` `malc-device`, from `git archive`): `test-pmu-charger-faults.py`,
`test-m2scaler-bpl.py`, `test-apple-mtd-detach.py`. A missing repository, branch or test file is reported as SKIP.

### Tier 2 — Live Hardware Verification & A/B Suite (`p105-hw-verify.py`, opt-in)
1. **Kernel & Driver Health:** verifies `apple-vxd`, `apple-m2scaler`, `apple-s5l8940x-cpufreq`, and active LZ4 `zram0`.
2. **M2Scaler CSC Accuracy:** verifies `NV12 → BGRX` full-range BT.709 (`Y=223, Cb=128, Cr=0` → `R=22`, `dR=+1` vs. `+4` before) and `BGRX → NV12` full-range BT.709 ramp (`0..255 → 0..255` vs. `218` before) + RGB primaries.
3. **M2Scaler Padded CMA DMABUF Crop A/B Demo:** contrasts old uncropped `S_FMT(640×360)` (UV 6,144 B early / corrupted chroma) and `S_FMT(640×368)` (poisoned padding bleed) against `S_FMT(640×368, bpl=768)` + `VIDIOC_S_SELECTION(640×360)` at both `640×360` and `320×180` (0 chroma shift, 0 padding bleed).
4. **Live VXD390 → M2Scaler Zero-Copy DMABUF Pipeline:** verifies `1280×720` control, `768×360` height-padded with automatic GStreamer `S_SELECTION` crop, and `640×360` VXD decode accuracy + fps.
5. **CPUFreq + DWI Buck 0 DVFS:** verifies `500 ↔ 1000 MHz` transitions and runtime `dwi_voltage` standby toggle (`Y → N → Y`).
