#!/bin/sh
# Sync /boot/{zImage,p105.dtb,overlay.cpio,cmdline} into the 6 unused 0xbff0
# reserved SLC NAND blocks (/dev/mtd1, 12 MiB, zero overlap with ubi0:rootfs),
# writing the P105SL01 v2 header LAST (in its own trailing eraseblock when a
# spare good block is available) after bit-exact SHA-256 readback verification.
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
ERASED_ANY=0
SLOT_VERIFIED=0

cleanup() {
    rc=$?
    rm -rf "$WORK"
    if [ "$ATTACHED_BY_US" = 1 ] && [ -w "$SYS_FTL/mtd_reserved" ]; then
        if ! echo 0 > "$SYS_FTL/mtd_reserved" 2>/dev/null; then
            sleep 1
            echo 0 > "$SYS_FTL/mtd_reserved" 2>/dev/null || \
                echo "WARNING: failed to detach mtd_reserved=0 (device still busy?)" >&2
        fi
    fi
    if [ "$SLOT_VERIFIED" != 1 ] && [ "$ERASED_ANY" = 1 ]; then
        echo "" >&2
        echo "========================================================================" >&2
        echo "CRITICAL: Boot slot update FAILED after erasing NAND!" >&2
        echo "PC-less stage-1 boot is currently UNBOOTABLE." >&2
        echo "Re-run update-boot-slot before rebooting (or rely on Pico slim-kexec" >&2
        echo "fallback / PC recovery)." >&2
        echo "========================================================================" >&2
    fi
    exit "$rc"
}
trap cleanup EXIT HUP INT TERM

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

MAP_ARG=""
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

# Pack & validate /boot BEFORE erasing any NAND block.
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

write_and_verify_once() {
    if [ "$MODE" = "separate" ]; then
        # Erase header block first so an interrupted write never leaves a stale v2 header.
        ERASED_ANY=1
        flash_erase -q "$MTD_DEV" $((HDR_EB * ERASESIZE)) 1 || return 1
        for eb in $PAYLOAD_EBS; do
            flash_erase -q "$MTD_DEV" $((eb * ERASESIZE)) 1 || return 1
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
        ERASED_ANY=1
        for eb in $PAYLOAD_EBS; do
            flash_erase -q "$MTD_DEV" $((eb * ERASESIZE)) 1 || return 1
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

echo "Updating $MTD_DEV (mode=$MODE, hdr=eb$HDR_EB, payload EBs=[$PAYLOAD_EBS], $PAYLOAD_BYTES bytes)..."
if ! write_and_verify_once; then
    echo "WARNING: first write/verify attempt failed; retrying once..." >&2
    if ! write_and_verify_once; then
        echo "ERROR: boot-slot update failed on retry!" >&2
        exit 1
    fi
fi

SLOT_VERIFIED=1
echo "OK: $MTD_DEV verified bit-exact (mode=$MODE, slot_sha256=$SLOT_DIGEST, payload=$PAYLOAD_BYTES bytes)"
