#!/usr/bin/env bash
# The real kernel for /boot (the loader's kexec path), with a slim built-in
# initramfs.  Run after ./cascadia a5 build (disk=ubi): same source tree, same
# config, same overlay and device tree -- only the initramfs differs.
#
# Why: the cable kernel carries the whole RAM root -- 38.8 MB unpacked, 17.8 MB
# gzip, 60% of its 29.4 MB zImage -- so that a boot with no NAND root still has
# a full system.  On a UBI boot the loader reads all of it off the NAND
# (~1.5 MB/s), the kernel unpacks it, and switch_root deletes it seconds later:
# the root has its own userland.  This one keeps what stage 1 runs on the UBI
# path and what it hands the root:
#   /init, sbin/p105-nand-root, sbin/p105-stage2, busybox and its applet links,
#   musl, ubiattach/ubidetach, /etc, lib/firmware, and every file
#   p105_refresh_root copies onto the root at each boot (z2-boot, p105-keys,
#   busybox.static, nandctl, iosnand, the wifi/bluetooth/ios/usb-host scripts,
#   asound.conf ...), so the root still gets those from this image.
# Device-specific files (firmware from the IPSW, ssh keys) come in overlay.cpio,
# as before.  If the UBI root fails, stage 1 falls back to this slim RAM root:
# busybox, the ACM console and the glass shell, no ssh, no NFS.  The full
# cable bundle stays the rescue.
#
# Out:  stage4/realslim/       zImage p105.dtb overlay.cpio cmdline  (the /boot set)
#       stage4/ubi-boot-slim/  a cable bundle of the same kernel (the first boot)
#       stage4/ubi-boot-<N>/   cascadia's own (full) bundle, kept as the rescue
set -euo pipefail
S=~/ipad-mini1/stage4
A5=~/ipad-mini1/cascadia-main/devices/a5
FULL=$A5/build/initramfs-root
R=$S/realslim-rootfs
cd "$S"
NUM=$(cat "$A5/build/linux/.version")
grep -q '^disk=ubi' "$A5/build/install.conf" || { echo "build/install.conf is not disk=ubi"; exit 1; }
[ -s "$A5/dtb/p105ap-ubi.dtb" ] || { echo "no dtb/p105ap-ubi.dtb: run ./cascadia a5 build first"; exit 1; }

# -- 1. the slim root -------------------------------------------------------
rm -rf "$R"; mkdir -p "$R"
keep() { (cd "$FULL" && cp -a --parents "$@" "$R/"); }
keep init sbin/p105-nand-root sbin/p105-stage2 bin/busybox bin/busybox.static \
     lib/ld-musl-armhf.so.1 lib/libc.musl-armhf.so.1 usr/sbin/ubiattach usr/sbin/ubidetach \
     etc lib/firmware
# ssh for the slim RAM root too (a failed UBI boot), when the image has it
[ -x "$FULL/usr/sbin/dropbear" ] && keep usr/sbin/dropbear
# p105_refresh_root's list, read out of /init itself, so it cannot drift
refresh=$(sed -n '/^p105_refresh_root()/,/^}/p' "$FULL/init" \
          | grep -oE '/(sbin|bin|usr/bin|usr/sbin|lib/firmware|etc)/[A-Za-z0-9_.*/-]+' | sort -u)
nref=0
for f in $refresh; do
    for g in $FULL$f; do
        [ -f "$g" ] || continue
        keep "${g#$FULL/}"; nref=$((nref + 1))
    done
done
(cd "$FULL" && find bin sbin usr/bin usr/sbin -type l -lname '*busybox') | while read -r l; do keep "$l"; done
mkdir -p "$R"/proc "$R"/sys "$R"/dev "$R"/tmp "$R"/run "$R"/root "$R"/mnt "$R"/newroot "$R"/var
echo "ubi-slim #$NUM $(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$R/etc/p105-initramfs"
# every ELF's libraries, from the full root, until nothing is missing
for pass in 1 2 3 4; do
    added=0
    for e in $(find "$R" -type f -perm -u+x) $(find "$R" -type f -name '*.so*'); do
        for lib in $(readelf -d "$e" 2>/dev/null | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
            [ -e "$R/lib/$lib" ] || [ -e "$R/usr/lib/$lib" ] && continue
            if [ -e "$FULL/lib/$lib" ]; then keep "lib/$lib"
            elif [ -e "$FULL/usr/lib/$lib" ]; then keep "usr/lib/$lib"
            else echo "MISSING $lib for ${e#$R} (not in the full root either)"; exit 1; fi
            added=1
        done
    done
    [ $added = 0 ] && break
done
for l in $(find "$R/lib" "$R/usr/lib" -type l 2>/dev/null); do
    t=$(readlink "$l"); case $t in /*) p=$t ;; *) p=$(dirname "${l#$R}")/$t ;; esac
    [ -e "$R$p" ] || keep "${p#/}"
done
echo "slim root: $(du -sb "$R" | cut -f1) bytes, $(find "$R" -type f | wc -l) files," \
     "$(find "$R" -type l | wc -l) links, $nref files of the refresh list (full: $(du -sb "$FULL" | cut -f1) bytes)"

# -- 2. the kernel: cascadia's tree, A5-trimmed + XZ + slim initramfs ---------
rsync -a --delete "$A5/build/linux/" real-slim/
# Keep ARM_GLOBAL_TIMER selected even after other ARCH_* are disabled (same as loader-slim)
sed -i 's/^\tselect ARM_GLOBAL_TIMER if !SMP$/\tselect ARM_GLOBAL_TIMER/' real-slim/arch/arm/mach-apple/Kconfig
rm -f real-slim/arch/arm/boot/zImage real-slim/arch/arm/boot/Image
# at the paths cascadia's own build uses (/cascadia/...), so make sees the same
# commands and relinks rather than rebuilding everything
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD/real-slim":/cascadia/build/linux \
    -v "$R":/cascadia/build/initramfs-slim:ro -w /cascadia/build/linux cascadia-build sh -c '
set -e
C=scripts/config
$C --set-str INITRAMFS_SOURCE /cascadia/build/initramfs-slim
# Strip unrelated ARM SoCs (150+ boards from multi_v7_defconfig) and unused subsystems
for a in $(grep -oE "^CONFIG_ARCH_[A-Z0-9_]+=y" .config | sed "s/^CONFIG_//; s/=y//"); do
    case $a in ARCH_APPLE_S5L|ARCH_MULTI_V7|ARCH_MULTIPLATFORM) ;; *) $C -d $a ;; esac
done
for o in PCI ETHERNET BLK_DEV_NBD IPV6_SIT \
         WLAN_VENDOR_ADMTEK WLAN_VENDOR_ATH WLAN_VENDOR_ATMEL WLAN_VENDOR_CISCO \
         WLAN_VENDOR_INTEL WLAN_VENDOR_INTERSIL WLAN_VENDOR_MARVELL WLAN_VENDOR_MEDIATEK \
         WLAN_VENDOR_MICROCHIP WLAN_VENDOR_PURELIFI WLAN_VENDOR_QUANTENNA WLAN_VENDOR_RALINK \
         WLAN_VENDOR_REALTEK WLAN_VENDOR_RSI WLAN_VENDOR_SILABS WLAN_VENDOR_ST \
         WLAN_VENDOR_TI WLAN_VENDOR_ZYDAS \
         DRM_NOUVEAU DRM_RADEON DRM_AMDGPU DRM_EXYNOS DRM_TEGRA DRM_MSM DRM_OMAP \
         DRM_ROCKCHIP DRM_SUN4I DRM_VC4 DRM_LIMA DRM_PANFROST DRM_ETNAVIV DRM_STI \
         DRM_TILCDC DRM_FSL_DCU DRM_IMX DRM_MESON DRM_MEDIATEK DRM_STM DRM_ATMEL_HLCDC \
         DRM_RCAR_DU DRM_ARMADA DRM_HDLCD DRM_MALIDP DRM_KOMEDA DRM_VIRTIO_GPU; do
    $C -d $o
done
# XZ zImage shrinks NAND read time (~1.5 MB/s) during kexec hand-over
$C -d KERNEL_GZIP
$C -e KERNEL_XZ
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- olddefconfig >/dev/null
for need in ARCH_APPLE_S5L APPLE_AIC1 CACHE_L2X0 SMP VFP NEON KERNEL_XZ \
            S5L8940X_PMGR_CLK PINCTRL_S5L8940X_GPIO SPI_S5L8940X I2C_S5L8940X SERIAL_SAMSUNG \
            MFD_APPLE_PMU_I2C REGULATOR_APPLE_PMU_PWRSW TOUCHSCREEN_APPLE_Z2 \
            IIO_ST_ACCEL_I2C_3AXIS BATTERY_APPLE_HDQ CHARGER_APPLE_PMU BACKLIGHT_APPLE_PMU_WLED \
            APPLE_PPN APPLE_SFTL APPLE_PPN_MTD MTD_UBI MTD_UBI_FASTMAP UBIFS_FS UBIFS_FS_ZSTD UBIFS_FS_LZO \
            DRM_APPLE_SGX FB_SIMPLE FRAMEBUFFER_CONSOLE \
            USB_DWC2_PERIPHERAL PHY_APPLE_S5L_USB USB_CDC_COMPOSITE \
            USB_EHCI_HCD_PLATFORM USB_OHCI_HCD_PLATFORM USB_ACM USB_STORAGE \
            CFG80211 BRCMFMAC_USB BT_HCIUART_BCM BT_HIDP UHID CRYPTO_AES \
            SND_SOC_APPLE_S5L_AUDIO SND_SOC_CS35L19 VIDEO_APPLE_H4ISP \
            NFS_FS NFS_V3 SWAP ZRAM ZRAM_BACKEND_ZSTD SUSPEND ARM_APPLE_S5L_CPUIDLE; do
    grep -q "^CONFIG_${need}=y" .config || { echo "MISSING required symbol CONFIG_${need}"; exit 1; }
done
echo "trimmed real kernel options: $(grep -c =y .config) =y (was ~2841)"
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j4 zImage 2>&1 | grep -E "error|Error|undefined" || true
'
[ -s real-slim/arch/arm/boot/zImage ] || { echo "no zImage"; exit 1; }
# the initramfs inside must be the slim one, with this stage 2
I=real-slim/usr/initramfs_inc_data
(gzip -dc "$I" | cpio -i --quiet --to-stdout etc/p105-initramfs) 2>/dev/null | grep -q '^ubi-slim' \
    || { echo "the kernel's initramfs is not the slim one"; exit 1; }
(gzip -dc "$I" | cpio -i --quiet --to-stdout sbin/p105-stage2) 2>/dev/null | cmp -s - "$A5/initramfs/sbin/p105-stage2" \
    || { echo "the kernel's p105-stage2 is not the source's"; exit 1; }
grep -q 'ext4|ubifs) "$B" mount -o remount,ro' "$A5/initramfs/sbin/p105-stage2" || { echo "stage 2 lacks the UBI remount"; exit 1; }
echo "kernel: $(strings real-slim/vmlinux | grep -m1 -o '#[0-9]* SMP .* UTC [0-9]*'), initramfs $(stat -c %s "$I") bytes (full: $(stat -c %s "$A5/build/linux/usr/initramfs_inc_data"))"

# -- 3. the /boot set -----------------------------------------------------------
rm -rf realslim; mkdir -p realslim
cp real-slim/arch/arm/boot/zImage realslim/zImage
cp "$A5/dtb/p105ap-ubi.dtb" realslim/p105.dtb
docker run --rm -v "$S/realslim":/r:ro cascadia-build fdtget /r/p105.dtb /chosen bootargs > realslim/cmdline
grep -q 'root=ubi0:rootfs' realslim/cmdline && grep -q 'mtd_confirm=ubi-only' realslim/cmdline \
    || { echo "unexpected command line: $(cat realslim/cmdline)"; exit 1; }
(cd "$A5" && python3 -c "import sys; sys.path.insert(0, 'scripts'); import assemble
open(sys.argv[1], 'wb').write(assemble.cpio('build/overlay'))" "$S/realslim/overlay.cpio")
(cd realslim && sha256sum zImage p105.dtb overlay.cpio cmdline > SHA256SUMS)

# -- 4. cascadia's full bundle kept; a cable bundle of the slim kernel ----------
mkdir -p "ubi-boot-$NUM"; cp -a "$A5/output/staging-bundle.bin" "$A5/output/staging-loader.bin" "ubi-boot-$NUM/"
cp "$A5/output/zImage-dtb" "ubi-boot-$NUM/"; echo p105 > "ubi-boot-$NUM/board"
rm -rf output-save; mkdir -p output-save; cp -a "$A5/output/." output-save/
cat realslim/zImage realslim/p105.dtb > "$A5/output/zImage-dtb"
(cd "$A5" && docker run --rm --user "$(id -u):$(id -g)" -v "$(pwd -P)":/work -w /work cascadia-build bash build-bundle.sh) | grep -E "DTB_PHYS|bundle" || true
mkdir -p ubi-boot-slim
(cd "$A5" && python3 scripts/assemble.py output/linux-boot.bin output/zImage-dtb build/overlay "$S/ubi-boot-slim/staging-bundle.bin")
cp "$A5/output/linux-boot.bin" ubi-boot-slim/staging-loader.bin; echo p105 > ubi-boot-slim/board
cp -a output-save/. "$A5/output/"
cmp -s "$A5/output/staging-bundle.bin" "ubi-boot-$NUM/staging-bundle.bin" && echo "cascadia's output restored"
ls -l realslim ubi-boot-slim "ubi-boot-$NUM" | grep -v '^total'
echo BUILD-OK
