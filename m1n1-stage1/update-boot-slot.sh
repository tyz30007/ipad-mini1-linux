#!/bin/sh
# Sync /boot/{zImage,p105.dtb,overlay.cpio,cmdline} into the 6 unused 0xbff0
# reserved SLC NAND blocks (/dev/mtd1, 12 MiB, zero overlap with ubi0:rootfs),
# writing the P105SL01 v2 header LAST (in its own trailing eraseblock when a
# spare good block is available) after bit-exact SHA-256 readback verification.
#
# Tools (as on the iPad): BusyBox 1.37 ash/dd/sha256sum/awk/flock, BusyBox
# nandwrite (only [-np] [-s ADDR]) and mtd-utils flash_erase.
# tests/test-update-boot-slot.py runs this script unmodified against strict
# mocks of both, with fault injection, and boots the result in a host build
# of stage1.
#
# Refuses BEFORE erasing anything when:
#   - pack-boot-slot.py picks a block stage1 does not scan (other unit/map);
#   - the layout has no legacy v1 header at eb0 (with a ~9.4 MiB slot, any
#     bad block among the six forces the v2-only inline layout). The stage1
#     in Pico firmware older than 2026-12-13 reads only v1 headers. After
#     reflashing the Pico, allow it with P105_ALLOW_NO_V1=1;
#   - the set splits the flash differently from the running kernel
#     (apple_ftl.mtd_raw= in its cmdline). Started with too small a number, UBI
#     takes the blocks behind its own part for free ones and erases them, and
#     cowftl's volume with them. When the flash is about to be split anew,
#     allow it with P105_ALLOW_OTHER_SPLIT=1.
#
# Exit status: 0 = new slot written and verified bit-exact; 1 = failed or
# refused (the last lines say what stage1 will boot now); 129/130/143 =
# stopped by SIGHUP/SIGINT/SIGTERM (same report).
set -eu

PACK=/usr/local/bin/pack-boot-slot.py
LOCK=/run/update-boot-slot.lock
SYS_FTL=/sys/module/apple_ftl/parameters
ERASESIZE=2097152
PAGESIZE=16384

[ -x "$PACK" ] || { echo "ERROR: missing $PACK" >&2; exit 1; }
for bin in flash_erase nandwrite dd sha256sum python3; do
    command -v "$bin" >/dev/null 2>&1 || { echo "ERROR: missing $bin" >&2; exit 1; }
done

# Serialize concurrent runs (defense alongside kernel -EBUSY on detach).
if command -v flock >/dev/null 2>&1; then
    mkdir -p "$(dirname "$LOCK")" 2>/dev/null || true
    exec 9>"$LOCK"
    if ! flock -n 9; then
        echo "ERROR: another update-boot-slot is already running ($LOCK)" >&2
        exit 1
    fi
fi

WORK=$(mktemp -d /tmp/p105-slot.XXXXXX)
ATTACHED_BY_US=0
TOUCHED_NAND=0      # 1 once an erase or write was started
ERASED_ANY=0        # 1 once an erase SUCCEEDED
SLOT_VERIFIED=0
CLEANED_UP=0
MTD_DEV=""
MAP_ARG=""

# Tell the owner what stage1 will boot now, from what is really on NAND.
report_state() {
    if [ "$TOUCHED_NAND" != 1 ]; then
        echo "Boot slot update did not finish, but no NAND block was erased or written:" >&2
        echo "the previous boot slot is unchanged." >&2
        return 0
    fi
    PROBE_RESULT=unknown
    PROBE_CAND=""
    PROBE_REASON="could not read the slot back"
    # shellcheck disable=SC2086
    if python3 "$PACK" probe --dev "$MTD_DEV" $MAP_ARG --meta "$WORK/meta.sh" \
            > "$WORK/probe.sh" 2>/dev/null; then
        # shellcheck source=/dev/null
        . "$WORK/probe.sh"
    fi
    case "$PROBE_RESULT" in
    new)
        echo "WARNING: boot slot update did not finish cleanly (see above), but reading NAND" >&2
        echo "back shows stage1 will boot the NEW kernel from the $PROBE_CAND header." >&2
        echo "Re-run update-boot-slot to complete it (v2 header, auth)." >&2
        ;;
    previous)
        echo "Boot slot update FAILED: the new kernel was NOT committed. Reading NAND back" >&2
        echo "shows stage1 will still boot the PREVIOUS kernel from the $PROBE_CAND header." >&2
        echo "Re-run update-boot-slot." >&2
        ;;
    *)
        if [ "$ERASED_ANY" != 1 ] && [ "$PROBE_RESULT" = unknown ]; then
            echo "Boot slot update FAILED; no erase succeeded, so the previous slot is most" >&2
            echo "likely unchanged (could not read it back to confirm)." >&2
            return 0
        fi
        echo "" >&2
        echo "========================================================================" >&2
        echo "CRITICAL: Boot slot update FAILED after modifying NAND." >&2
        echo "PC-less stage-1 boot is currently UNBOOTABLE ($PROBE_REASON)." >&2
        echo "Re-run update-boot-slot before rebooting. If the iPad reboots first," >&2
        echo "stage1 stops with 'BOOT SLOT UNUSABLE': do the DFU button combo and the" >&2
        echo "Pico fallback UF2 boots slim-kexec (or recover from a PC)." >&2
        echo "========================================================================" >&2
        ;;
    esac
}

# Runs once, on EXIT only. Signals just set the exit status (trap below), so
# a killed run exits non-zero and the report is printed exactly once.
cleanup() {
    rc=$?
    set +e
    trap '' HUP INT TERM
    [ "$CLEANED_UP" = 1 ] && exit "$rc"
    CLEANED_UP=1
    if [ "$SLOT_VERIFIED" != 1 ] && [ "$rc" != 0 ]; then
        report_state
    fi
    rm -rf "$WORK"
    if [ "$ATTACHED_BY_US" = 1 ] && [ -w "$SYS_FTL/mtd_reserved" ]; then
        if ! echo 0 > "$SYS_FTL/mtd_reserved" 2>/dev/null; then
            sleep 1
            echo 0 > "$SYS_FTL/mtd_reserved" 2>/dev/null || \
                echo "WARNING: failed to detach mtd_reserved=0 (device still busy?)" >&2
        fi
    fi
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Attach the 0xbff0 reserved SLC blocks as apple-nand-reserved (never touches mtd0).
if [ "$(cat "$SYS_FTL/mtd_reserved")" != "1" ]; then
    echo 1 > "$SYS_FTL/mtd_reserved"
    ATTACHED_BY_US=1
fi

MTD_SYS=""
MTD_DEV=""
for d in /sys/class/mtd/mtd*; do
    [ -f "$d/name" ] || continue
    if [ "$(cat "$d/name")" = "apple-nand-reserved" ]; then
        MTD_SYS="$d"
        MTD_DEV="/dev/$(basename "$d")"
        break
    fi
done
[ -n "$MTD_DEV" ] || { echo "ERROR: apple-nand-reserved MTD not found!" >&2; exit 1; }

# Geometry pre-check BEFORE erasing anything.
MTD_SIZE=$(cat "$MTD_SYS/size")
MTD_ESZ=$(cat "$MTD_SYS/erasesize")
[ "$MTD_ESZ" = "$ERASESIZE" ] || {
    echo "ERROR: unexpected erasesize $MTD_ESZ (expected $ERASESIZE); aborting before erase" >&2
    exit 1
}

if [ -r "$SYS_FTL/mtd_reserved_map" ] && [ -s "$SYS_FTL/mtd_reserved_map" ]; then
    cp "$SYS_FTL/mtd_reserved_map" "$WORK/mtd_reserved_map"
    MAP_ARG="--map-file $WORK/mtd_reserved_map"
else
    # Legacy kernel without mtd_reserved_map: require exact 12 MiB and 0 bad blocks.
    MTD_BAD=$(cat "$MTD_SYS/bad_blocks" 2>/dev/null || echo 0)
    if [ "$MTD_SIZE" != "12582912" ] || [ "$MTD_BAD" != "0" ]; then
        echo "ERROR: mtd_reserved_map unavailable and geometry is size=$MTD_SIZE bad=$MTD_BAD (need 12582912 and 0); aborting before erase" >&2
        exit 1
    fi
fi

# Pack & validate /boot BEFORE erasing any NAND block. pack refuses blocks that
# stage1 does not scan.
# shellcheck disable=SC2086
python3 "$PACK" \
    --zimage /boot/zImage \
    --dtb /boot/p105.dtb \
    --overlay /boot/overlay.cpio \
    --cmdline /boot/cmdline \
    $MAP_ARG \
    --payload-out "$WORK/payload.bin" \
    --hdr-out "$WORK/hdr.bin" \
    --meta-out "$WORK/meta.sh"

# shellcheck source=/dev/null
. "$WORK/meta.sh"

if [ "${V1_HDR:-0}" != 1 ] && [ "${P105_ALLOW_NO_V1:-0}" != 1 ]; then
    echo "ERROR: refusing to write: this layout (mode=$MODE, $GOOD_BLOCKS good blocks) has no" >&2
    echo "legacy v1 header at eb0. The stage1 inside Pico firmware older than 2026-12-13" >&2
    echo "reads ONLY v1 headers, so that Pico could not boot this slot. Reflash the Pico" >&2
    echo "with the new p105_unified_m1n1*.uf2 first, then re-run with P105_ALLOW_NO_V1=1." >&2
    exit 1
fi

if [ -r "$SYS_FTL/mtd_raw" ]; then
    raw_now=$(cat "$SYS_FTL/mtd_raw")
    raw_set=0
    set -f
    for w in $(cat /boot/cmdline); do
        case "$w" in apple_ftl.mtd_raw=*) raw_set=${w#*=} ;; esac
    done
    set +f
    if [ "$raw_set" != "$raw_now" ] && [ "${P105_ALLOW_OTHER_SPLIT:-0}" != 1 ]; then
        echo "ERROR: refusing to write: this set leaves the last $raw_set blocks of the flash to cowftl" >&2
        echo "(apple_ftl.mtd_raw), the running kernel $raw_now. UBI would erase what lies behind its own" >&2
        echo "part. Put the right number into the set's cmdline." >&2
        exit 1
    fi
fi

erase_eb() {
    TOUCHED_NAND=1
    flash_erase -q "$MTD_DEV" $(($1 * ERASESIZE)) 1 || return 1
    ERASED_ANY=1
}

write_and_verify_once() {
    if [ "$MODE" = "separate" ]; then
        # Erase header block first so an interrupted write never leaves a stale v2 header.
        erase_eb "$HDR_EB" || return 1
        for eb in $PAYLOAD_EBS; do
            erase_eb "$eb" || return 1
        done

        # Write payload blocks strictly sequentially (page 0 upward within each block).
        idx=0
        rem=$PAYLOAD_BYTES
        for eb in $PAYLOAD_EBS; do
            chunk=$ERASESIZE
            [ "$rem" -lt "$chunk" ] && chunk=$rem
            dd if="$WORK/payload.bin" of="$WORK/blk.bin" bs=$PAGESIZE \
                skip=$((idx * 128)) count=$((chunk / PAGESIZE)) status=none || return 1
            nandwrite -p -s $((eb * ERASESIZE)) "$MTD_DEV" "$WORK/blk.bin" >/dev/null || return 1
            idx=$((idx + 1))
            rem=$((rem - chunk))
        done

        # Read back every payload block from real NAND and verify SHA-256 BEFORE writing header.
        : > "$WORK/rb_payload.bin"
        rem=$PAYLOAD_BYTES
        for eb in $PAYLOAD_EBS; do
            chunk=$ERASESIZE
            [ "$rem" -lt "$chunk" ] && chunk=$rem
            dd if="$MTD_DEV" bs=$PAGESIZE skip=$((eb * 128)) count=$((chunk / PAGESIZE)) \
                status=none >> "$WORK/rb_payload.bin" || return 1
            rem=$((rem - chunk))
        done
        GOT_PAYLOAD=$(sha256sum "$WORK/rb_payload.bin" | awk '{print $1}')
        if [ "$GOT_PAYLOAD" != "$PAYLOAD_SHA" ]; then
            echo "ERROR: payload readback SHA-256 mismatch (want=$PAYLOAD_SHA got=$GOT_PAYLOAD)" >&2
            return 1
        fi

        # Payload verified bit-exact -> commit header page LAST in its dedicated trailing block.
        nandwrite -p -s $((HDR_EB * ERASESIZE)) "$MTD_DEV" "$WORK/hdr.bin" >/dev/null || return 1
        dd if="$MTD_DEV" of="$WORK/rb_hdr.bin" bs=$PAGESIZE skip=$((HDR_EB * 128)) count=1 status=none || return 1
        GOT_HDR=$(sha256sum "$WORK/rb_hdr.bin" | awk '{print $1}')
        if [ "$GOT_HDR" != "$HDR_SHA" ]; then
            echo "ERROR: header readback SHA-256 mismatch (want=$HDR_SHA got=$GOT_HDR)" >&2
            return 1
        fi
    else
        # Degraded inline mode (5 good blocks): write combined image sequentially across good EBs.
        for eb in $PAYLOAD_EBS; do
            erase_eb "$eb" || return 1
        done
        idx=0
        rem=$PAYLOAD_BYTES
        for eb in $PAYLOAD_EBS; do
            chunk=$ERASESIZE
            [ "$rem" -lt "$chunk" ] && chunk=$rem
            dd if="$WORK/payload.bin" of="$WORK/blk.bin" bs=$PAGESIZE \
                skip=$((idx * 128)) count=$((chunk / PAGESIZE)) status=none || return 1
            nandwrite -p -s $((eb * ERASESIZE)) "$MTD_DEV" "$WORK/blk.bin" >/dev/null || return 1
            idx=$((idx + 1))
            rem=$((rem - chunk))
        done
        : > "$WORK/rb_payload.bin"
        rem=$PAYLOAD_BYTES
        for eb in $PAYLOAD_EBS; do
            chunk=$ERASESIZE
            [ "$rem" -lt "$chunk" ] && chunk=$rem
            dd if="$MTD_DEV" bs=$PAGESIZE skip=$((eb * 128)) count=$((chunk / PAGESIZE)) \
                status=none >> "$WORK/rb_payload.bin" || return 1
            rem=$((rem - chunk))
        done
        GOT_PAYLOAD=$(sha256sum "$WORK/rb_payload.bin" | awk '{print $1}')
        if [ "$GOT_PAYLOAD" != "$PAYLOAD_SHA" ]; then
            echo "ERROR: inline slot readback SHA-256 mismatch (want=$PAYLOAD_SHA got=$GOT_PAYLOAD)" >&2
            return 1
        fi
    fi
    return 0
}

echo "Updating $MTD_DEV (mode=$MODE, hdr=eb$HDR_EB, payload EBs=[$PAYLOAD_EBS], v1 header=${V1_HDR:-?}, $PAYLOAD_BYTES bytes)..."
if ! write_and_verify_once; then
    echo "WARNING: first write/verify attempt failed; retrying once..." >&2
    if ! write_and_verify_once; then
        echo "ERROR: boot-slot update failed on retry!" >&2
        exit 1
    fi
fi

SLOT_VERIFIED=1
echo "OK: $MTD_DEV verified bit-exact (mode=$MODE, slot_sha256=$SLOT_DIGEST, payload=$PAYLOAD_BYTES bytes)"
