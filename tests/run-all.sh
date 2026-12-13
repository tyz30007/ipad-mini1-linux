#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Run both Tier 1 (host regression tests across PR branches) and Tier 2 (live
# hardware verification & before/after A/B suite on the connected iPad mini 1).
#
# Usage:
#   ./run-all.sh [--host-only | --hw-only] [--target root@10.55.0.2] [--pr-repo /path/to/cascadia-pr]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PR_REPO="${PR_REPO:-$(cd "$SCRIPT_DIR/../.." && pwd)/cascadia-pr}"
MAIN_REPO="${MAIN_REPO:-$(cd "$SCRIPT_DIR/../.." && pwd)/cascadia-main}"
TARGET="${TARGET:-root@10.55.0.2}"
RUN_HOST=1
RUN_HW=1

while [ $# -gt 0 ]; do
    case "$1" in
        --host-only) RUN_HW=0; shift ;;
        --hw-only)   RUN_HOST=0; shift ;;
        --target)    TARGET="$2"; shift 2 ;;
        --pr-repo)   PR_REPO="$2"; shift 2 ;;
        *) echo "usage: $0 [--host-only|--hw-only] [--target user@host] [--pr-repo path]" >&2; exit 2 ;;
    esac
done

TMPDIR="$(mktemp -d -t p105-suite-XXXXXX)"
cleanup() {
    if [ -d "$TMPDIR/wt" ]; then
        git -C "$PR_REPO" worktree remove --force "$TMPDIR/wt" 2>/dev/null || true
    fi
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

run_branch_test() {
    local branch="$1"
    local test_rel="$2"
    local label="$3"
    local workdir="${4:-devices/a5}"
    git -C "$PR_REPO" worktree add --detach "$TMPDIR/wt" "$branch" >/dev/null 2>&1
    echo "--> [$label] $branch : $test_rel"
    (cd "$TMPDIR/wt/$workdir" && python3 "$test_rel")
    git -C "$PR_REPO" worktree remove --force "$TMPDIR/wt" >/dev/null 2>&1
}

if [ "$RUN_HOST" = 1 ]; then
    echo "===================================================================="
    echo "  Tier 1 — Host Regression & Unit Suite ($PR_REPO)"
    echo "===================================================================="
    run_branch_test a5-s2idle-standby tests/test-s2idle-patch.py             "PR #94 "
    run_branch_test a5-s2idle-standby devices/a5/tests/test-p105-standby.py  "PR #94 " "."
    run_branch_test a5-zram-preempt   tests/test-zram-stage2.py              "PR #93 "
    run_branch_test a5-cpufreq-dvfs   tests/test-cpufreq-dwi-cleanup.py      "PR #110"
    run_branch_test a5-m2scaler       tests/test-m2scaler-crop.py            "PR #111"
    run_branch_test a5-m2scaler       tests/test-m2scaler-csc.py             "PR #111"
    run_branch_test a5-m2scaler       tests/test-m2scaler-ratio.py           "PR #111"
    if [ -d "$MAIN_REPO/devices/a5/tests" ]; then
        echo "--> [device] malc-device : tests/test-pmu-charger-faults.py"
        python3 "$MAIN_REPO/devices/a5/tests/test-pmu-charger-faults.py"
        echo "--> [device] malc-device : tests/test-m2scaler-bpl.py"
        python3 "$MAIN_REPO/devices/a5/tests/test-m2scaler-bpl.py"
        echo "--> [device] malc-device : tests/test-apple-mtd-detach.py"
        python3 "$MAIN_REPO/devices/a5/tests/test-apple-mtd-detach.py"
    fi
    echo "--> [resil ] ipad-mini1-linux : tests/test-resilience.py"
    python3 "$SCRIPT_DIR/test-resilience.py"
    echo "  ALL HOST REGRESSION TESTS PASSED"
fi

if [ "$RUN_HW" = 1 ]; then
    echo ""
    echo "--> Generating deterministic H.264 test clips (30 frames each)..."
    CLIPS="$TMPDIR/clips"
    mkdir -p "$CLIPS"
    python3 - "$CLIPS" <<'PY'
import os, subprocess, sys

out_dir = sys.argv[1]

def make_clip(name, w, h, quadrants=True):
    raw = os.path.join(out_dir, f"{name}.rgb")
    mp4 = os.path.join(out_dir, f"{name}.mp4")
    frame = bytearray(w * h * 3)
    y_mid = h // 2
    y_bot = h - (20 if h == 360 else 40)
    x_mid = w // 2
    for y in range(h):
        row = bytearray(w * 3)
        if quadrants:
            if y < y_mid:   cL, cR = (235, 16, 16), (16, 235, 16)
            elif y < y_bot: cL, cR = (16, 16, 235), (235, 235, 16)
            else:           cL, cR = (235, 16, 235), (16, 235, 235)
            row[0 : x_mid * 3] = bytes(cL) * x_mid
            row[x_mid * 3 : w * 3] = bytes(cR) * (w - x_mid)
        else:
            c = (235, 16, 16) if y < y_mid else ((16, 16, 235) if y < y_bot else (235, 16, 235))
            row[:] = bytes(c) * w
        frame[y * w * 3 : (y + 1) * w * 3] = row
    with open(raw, "wb") as f:
        for _ in range(30):
            f.write(frame)
    subprocess.run([
        "ffmpeg", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{w}x{h}", "-r", "30",
        "-i", raw,
        "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p",
        "-c:v", "libx264", "-profile:v", "high", "-crf", "10", "-g", "15",
        "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709", "-color_range", "tv",
        mp4,
    ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.unlink(raw)

make_clip("clip_1280x720", 1280, 720, quadrants=True)
make_clip("clip_768x360",   768, 360, quadrants=False)
make_clip("clip_640x360",   640, 360, quadrants=True)
PY
    cp "$SCRIPT_DIR/p105-hw-verify.py" "$CLIPS/"

    echo "--> Streaming test suite to $TARGET:/tmp/p105-suite and running live..."
    tar -C "$CLIPS" -cf - . | ssh -o ConnectTimeout=5 -o BatchMode=yes "$TARGET" \
        'rm -rf /tmp/p105-suite && mkdir -p /tmp/p105-suite && tar -C /tmp/p105-suite -xf - && python3 /tmp/p105-suite/p105-hw-verify.py --clips-dir /tmp/p105-suite; rc=$?; rm -rf /tmp/p105-suite; exit $rc'
fi
