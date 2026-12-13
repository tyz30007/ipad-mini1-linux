#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Test runner for this repo and the Project Cascadia branches it depends on.
#
# Tier 1 (default, host only, read-only):
#   - every tests/test-*.py and tests/*.sh (except this script) in this repo,
#     run from a snapshot copy of the working tree;
#   - the PR-branch tests of cascadia-pr and the malc-device tests of
#     cascadia-main, run from `git archive` exports.
#   Nothing is written into any repository: all work happens under one
#   temporary directory that is removed on exit.
#
# Tier 2 (opt-in, needs the iPad on USB/ssh): p105-hw-verify.py on the device.
#   WARNING: it CHANGES DEVICE STATE while it runs: it switches the cpufreq
#   governor/frequency (500 <-> 1000 MHz) and toggles the DWI Buck 0 voltage
#   control (dwi_voltage Y -> N -> Y), and it runs the VXD/M2Scaler drivers.
#   Run it only on purpose, with --hw or --hw-only.
#
# Usage:
#   ./run-all.sh                       host tier only (default)
#   ./run-all.sh --hw [--target root@10.55.0.2]      host tier, then hardware tier
#   ./run-all.sh --hw-only [--target root@10.55.0.2] hardware tier only
#   options: --pr-repo PATH  --main-repo PATH  (defaults: ../../cascadia-pr, ../../cascadia-main)
#   --host-only is accepted for compatibility (it is the default).
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
PR_REPO="${PR_REPO:-$(cd "$REPO_DIR/.." && pwd)/cascadia-pr}"
MAIN_REPO="${MAIN_REPO:-$(cd "$REPO_DIR/.." && pwd)/cascadia-main}"
MAIN_BRANCH="${MAIN_BRANCH:-malc-device}"
TARGET="${TARGET:-root@10.55.0.2}"
RUN_HOST=1
RUN_HW=0

usage() {
    awk 'NR > 2 && /^#/ { sub(/^# ?/, ""); print; next } NR > 2 { exit }' "$0"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --host-only) RUN_HOST=1; RUN_HW=0; shift ;;
        --hw|--with-hw) RUN_HW=1; shift ;;
        --hw-only)   RUN_HOST=0; RUN_HW=1; shift ;;
        --target)    [ $# -ge 2 ] || { usage >&2; exit 2; }; TARGET="$2"; shift 2 ;;
        --pr-repo)   [ $# -ge 2 ] || { usage >&2; exit 2; }; PR_REPO="$2"; shift 2 ;;
        --main-repo) [ $# -ge 2 ] || { usage >&2; exit 2; }; MAIN_REPO="$2"; shift 2 ;;
        -h|--help)   usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done

WORK="$(mktemp -d -t p105-suite-XXXXXX)"
cleanup() { rm -rf -- "$WORK"; }
trap cleanup EXIT
trap 'exit 130' INT TERM

# Never write bytecode caches into a repository.
export PYTHONDONTWRITEBYTECODE=1

PASSED=()
FAILED=()
SKIPPED=()

run_one() {
    # run_one LABEL DIR CMD...   (runs CMD inside DIR, records the result)
    local label="$1" dir="$2"
    shift 2
    echo "--> [$label]"
    if (cd "$dir" && "$@"); then
        PASSED+=("$label")
    else
        FAILED+=("$label")
        echo "    FAILED: $label" >&2
    fi
}

skip() {
    SKIPPED+=("$1: $2")
    echo "--> SKIP [$1]: $2" >&2
}

export_branch() {
    # export_branch REPO BRANCH DEST: read-only snapshot via git archive
    local repo="$1" branch="$2" dest="$3"
    [ -d "$dest" ] && return 0
    mkdir -p "$dest"
    git -C "$repo" archive "$branch" | tar -x -C "$dest"
}

run_branch_test() {
    # run_branch_test BRANCH TEST_REL LABEL [WORKDIR inside the export]
    local branch="$1" test_rel="$2" label="$3" workdir="${4:-devices/a5}"
    local dest="$WORK/pr/$branch"
    if [ ! -d "$PR_REPO" ]; then
        skip "$label $branch $test_rel" "PR repo $PR_REPO not found"; return
    fi
    if ! git -C "$PR_REPO" rev-parse --verify --quiet "$branch^{commit}" >/dev/null; then
        skip "$label $branch $test_rel" "branch $branch not in $PR_REPO"; return
    fi
    if ! export_branch "$PR_REPO" "$branch" "$dest"; then
        FAILED+=("$label $branch (git archive)"); return
    fi
    if [ ! -f "$dest/$workdir/$test_rel" ]; then
        skip "$label $branch $test_rel" "test file not on that branch"; return
    fi
    run_one "$label $branch : $test_rel" "$dest/$workdir" python3 "$test_rel"
}

if [ "$RUN_HOST" = 1 ]; then
    echo "===================================================================="
    echo "  Tier 1 - host tests (read-only; scratch dir $WORK)"
    echo "===================================================================="

    # This repo: snapshot of the working tree (uncommitted edits included).
    # Tests that look for ../stage4 (e.g. the iPad's BusyBox) find it through
    # a symlink beside the snapshot; they only read from it.
    SELF="$WORK/ipad-mini1-linux"
    mkdir -p "$SELF"
    tar -C "$REPO_DIR" --exclude=.git --exclude=__pycache__ -cf - . | tar -x -C "$SELF"
    if [ -d "$REPO_DIR/../stage4" ]; then
        ln -s "$(cd "$REPO_DIR/../stage4" && pwd)" "$WORK/stage4"
    fi
    found=0
    for t in "$SELF"/tests/test-*.py "$SELF"/tests/*.sh; do
        [ -f "$t" ] || continue
        [ "$(basename -- "$t")" = "run-all.sh" ] && continue
        found=$((found + 1))
        name="tests/$(basename -- "$t")"
        case "$t" in
            *.py) run_one "repo  $name" "$SELF" python3 "$t" ;;
            *.sh) run_one "repo  $name" "$SELF" bash "$t" ;;
        esac
    done
    [ "$found" -gt 0 ] || skip "repo tests" "no tests/test-*.py or tests/*.sh found"

    # cascadia-pr branches (upstream PRs)
    run_branch_test a5-s2idle-standby tests/test-s2idle-patch.py            "PR #94 "
    run_branch_test a5-s2idle-standby devices/a5/tests/test-p105-standby.py "PR #94 " "."
    run_branch_test a5-zram-preempt   tests/test-zram-stage2.py             "PR #93 "
    run_branch_test a5-cpufreq-dvfs   tests/test-cpufreq-dwi-cleanup.py     "PR #110"
    run_branch_test a5-m2scaler       tests/test-m2scaler-crop.py           "PR #111"
    run_branch_test a5-m2scaler       tests/test-m2scaler-csc.py            "PR #111"
    run_branch_test a5-m2scaler       tests/test-m2scaler-ratio.py          "PR #111"

    # cascadia-main integration branch
    MAIN_TESTS="test-pmu-charger-faults.py test-m2scaler-bpl.py test-apple-mtd-detach.py"
    if [ ! -d "$MAIN_REPO" ]; then
        for t in $MAIN_TESTS; do skip "device $t" "main repo $MAIN_REPO not found"; done
    elif ! git -C "$MAIN_REPO" rev-parse --verify --quiet "$MAIN_BRANCH^{commit}" >/dev/null; then
        for t in $MAIN_TESTS; do skip "device $t" "branch $MAIN_BRANCH not in $MAIN_REPO"; done
    elif export_branch "$MAIN_REPO" "$MAIN_BRANCH" "$WORK/main"; then
        for t in $MAIN_TESTS; do
            if [ -f "$WORK/main/devices/a5/tests/$t" ]; then
                run_one "device $MAIN_BRANCH : devices/a5/tests/$t" "$WORK/main/devices/a5" python3 "tests/$t"
            else
                skip "device $t" "not on $MAIN_BRANCH"
            fi
        done
    else
        FAILED+=("device $MAIN_BRANCH (git archive)")
    fi
fi

if [ "$RUN_HW" = 1 ]; then
    echo ""
    echo "===================================================================="
    echo "  Tier 2 - HARDWARE tests on $TARGET"
    echo "  This changes device state while it runs: cpufreq governor and"
    echo "  frequency, and the DWI Buck 0 voltage control (Y -> N -> Y)."
    echo "===================================================================="
    echo "--> Generating deterministic H.264 test clips (30 frames each)..."
    CLIPS="$WORK/clips"
    mkdir -p "$CLIPS"
    if python3 - "$CLIPS" <<'PY'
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
    then
        cp "$SCRIPT_DIR/p105-hw-verify.py" "$CLIPS/"
        echo "--> Streaming test suite to $TARGET:/tmp/p105-suite and running live..."
        if tar -C "$CLIPS" -cf - . | ssh -o ConnectTimeout=5 -o BatchMode=yes "$TARGET" \
            'rm -rf /tmp/p105-suite && mkdir -p /tmp/p105-suite && tar -C /tmp/p105-suite -xf - && python3 /tmp/p105-suite/p105-hw-verify.py --clips-dir /tmp/p105-suite; rc=$?; rm -rf /tmp/p105-suite; exit $rc'; then
            PASSED+=("hardware p105-hw-verify.py on $TARGET")
        else
            FAILED+=("hardware p105-hw-verify.py on $TARGET")
        fi
    else
        FAILED+=("hardware: clip generation (ffmpeg/libx264)")
    fi
fi

echo ""
echo "===================================================================="
echo "  Summary: ${#PASSED[@]} passed, ${#FAILED[@]} failed, ${#SKIPPED[@]} skipped"
echo "===================================================================="
for s in "${SKIPPED[@]+"${SKIPPED[@]}"}"; do echo "  SKIP  $s"; done
for f in "${FAILED[@]+"${FAILED[@]}"}"; do echo "  FAIL  $f"; done
[ "$RUN_HW" = 1 ] || echo "  (hardware tier not run; it is opt-in: --hw / --hw-only)"
[ "${#FAILED[@]}" -eq 0 ]
