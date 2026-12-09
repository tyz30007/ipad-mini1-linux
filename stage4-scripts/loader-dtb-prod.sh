#!/usr/bin/env bash
# The loader's device tree: p105ap-nand-rw.dts with the loader's command line,
# appended to the loader zImage as output/zImage-dtb (run in cascadia-build from devices/a5).
set -euo pipefail
cd "$(dirname "$0")"
Z=output/zImage-dtb; DTB=dtb/p105ap-loader.dtb
mkdir -p dtb
dtc -q -I dts -O dtb -i dts dts/p105ap-nand-rw.dts -o "$DTB"
fdtput -t s "$DTB" /chosen bootargs "rdinit=/init rw console=tty0 quiet loglevel=3 panic=10 apple_ppn.hold_probe=1 apple_ftl.auto_mount=0"
fdtget "$DTB" /chosen linux,initrd-start >/dev/null
cat /loader/zImage "$DTB" > "$Z"
echo "loader DT: $(fdtget "$DTB" /chosen bootargs)"
