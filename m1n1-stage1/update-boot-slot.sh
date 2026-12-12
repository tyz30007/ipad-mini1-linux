#!/bin/sh
# Sync /boot/{zImage,p105.dtb,overlay.cpio,cmdline} into the 6 unused 0xbff0
# reserved SLC NAND blocks (/dev/mtd1, 12 MiB, zero overlap with ubi0:rootfs),
# then read back and verify SHA-256 bit-for-bit.
set -eu

PACK=/usr/local/bin/pack-boot-slot.py
TMP=/tmp/p105-slot.bin
RB=/tmp/p105-slot-readback.bin

[ -x "$PACK" ] || { echo "missing $PACK"; exit 1; }

python3 "$PACK" \
  --zimage /boot/zImage \
  --dtb /boot/p105.dtb \
  --overlay /boot/overlay.cpio \
  --cmdline /boot/cmdline \
  -o "$TMP"

SZ=$(wc -c < "$TMP")
WANT=$(sha256sum "$TMP" | awk '{print $1}')

# Attach the 0xbff0 reserved SLC blocks as /dev/mtd1 (never touches mtd0 / ubi0:rootfs)
if [ "$(cat /sys/module/apple_ftl/parameters/mtd_reserved)" != "1" ]; then
  echo 1 > /sys/module/apple_ftl/parameters/mtd_reserved
fi

MTD_DEV=""
for d in /sys/class/mtd/mtd*; do
  [ -f "$d/name" ] || continue
  if [ "$(cat "$d/name")" = "apple-nand-reserved" ]; then
    MTD_DEV="/dev/$(basename "$d")"
    break
  fi
done
[ -n "$MTD_DEV" ] || { echo "apple-nand-reserved MTD not found!"; exit 1; }

echo "Erasing $MTD_DEV (apple-nand-reserved, 6 x 2 MiB SLC blocks)..."
flash_erase -q "$MTD_DEV" 0 0
echo "Writing $SZ bytes to $MTD_DEV..."
nandwrite -p "$MTD_DEV" "$TMP"

echo "Reading back $SZ bytes for bit-exact SHA-256 verification..."
dd if="$MTD_DEV" of="$RB" bs=16384 count=$((SZ / 16384)) status=none
GOT=$(sha256sum "$RB" | awk '{print $1}')
rm -f "$TMP" "$RB"

if [ "$WANT" != "$GOT" ]; then
  echo "ERROR: readback SHA-256 mismatch! want=$WANT got=$GOT"
  exit 1
fi
echo "OK: $MTD_DEV verified bit-exact (SHA-256 $GOT, $SZ bytes)"
echo 0 > /sys/module/apple_ftl/parameters/mtd_reserved
