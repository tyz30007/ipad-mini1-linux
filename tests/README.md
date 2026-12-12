# P105AP Verification & Improvement Test Suite

Two-tier test suite covering the upstream PR fixes (`#93`, `#94`, `#108`, `#110`, `#111`) and live hardware verification on kernel `#44`:

## Usage

```bash
# Run both host regression tests (Tier 1) and live iPad mini hardware tests (Tier 2)
./run-all.sh

# Host-only (no iPad needed)
./run-all.sh --host-only

# Hardware-only against connected iPad mini (default: root@10.55.0.2)
./run-all.sh --hw-only --target root@10.55.0.2
```

## What It Verifies

### Tier 1 — Host Regression Tests (in `Project-Cascadia/devices/a5/tests/`)
- **`test-s2idle-patch.py`** (`PR #94`): `0014-cpuidle-apple-s5l-s2idle.patch` apply/reverse byte-identical round-trip against Linux v6.12 + `p105ap.config` contradiction check.
- **`test-p105-standby.py`** (`PR #94`): 9 regression cases on `p105-standby` (duplicate `enter`, CPU1 state preservation, stale wake workers, busy-lock timeout).
- **`test-zram-stage2.py`** (`PR #93`): 10 POSIX `sh` cases on the live zram block from `p105-stage2` (failure logging, guarded reset on idle device, untouched active/pre-initialized devices, unreadable `/proc/swaps`, injected `awk` exit-code failures).
- **`test-cpufreq-dwi-cleanup.py`** (`PR #110`): 11 mocked C probe/remove/timeout cases under `-Wall -Wextra -Werror` verifying original `D1946_DWI_BUCK0_EN` restoration and post-send DWI timeout safety.
- **`test-m2scaler-crop.py`** (`PR #111`): 28,908 extent requests and V4L2 OUTPUT selection contract checks.
- **`test-m2scaler-csc.py`** (`PR #111`): 8 Q3.9 CSC matrices (2,040 samples + full 0..255 gray ramp) against V4L2 Rec. 601 / Rec. 709 reference equations (`max_err <= 1`).
- **`test-m2scaler-ratio.py`** (`PR #111`): checks 19-bit ratio overflow rejection (`-ERANGE`) in both `STREAMON` orders including padded crop.

### Tier 2 — Live Hardware Verification & A/B Suite (`p105-hw-verify.py`)
1. **Kernel & Driver Health:** verifies `apple-vxd`, `apple-m2scaler`, `apple-s5l8940x-cpufreq`, and active LZ4 `zram0`.
2. **M2Scaler CSC Accuracy:** verifies `NV12 → BGRX` full-range BT.709 (`Y=223, Cb=128, Cr=0` → `R=22`, `dR=+1` vs. `+4` before) and `BGRX → NV12` full-range BT.709 ramp (`0..255 → 0..255` vs. `218` before) + RGB primaries.
3. **M2Scaler Padded CMA DMABUF Crop A/B Demo:** contrasts old uncropped `S_FMT(640×360)` (UV 6,144 B early / corrupted chroma) and `S_FMT(640×368)` (poisoned padding bleed) against `S_FMT(640×368, bpl=768)` + `VIDIOC_S_SELECTION(640×360)` at both `640×360` and `320×180` (0 chroma shift, 0 padding bleed).
4. **Live VXD390 → M2Scaler Zero-Copy DMABUF Pipeline:** verifies `1280×720` control, `768×360` height-padded with automatic GStreamer `S_SELECTION` crop, and `640×360` VXD decode accuracy + fps.
5. **CPUFreq + DWI Buck 0 DVFS:** verifies `500 ↔ 1000 MHz` transitions and runtime `dwi_voltage` standby toggle (`Y → N → Y`).
