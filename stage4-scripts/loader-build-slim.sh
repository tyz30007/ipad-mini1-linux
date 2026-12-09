#!/usr/bin/env bash
# Slim production loader: the production loader's config with every platform but
# ARCH_APPLE_S5L off and no NET/PCI/USB/HID/IIO/RTC.  The Cortex-A9 global timer
# was only on through other platforms' selects: mach-apple/Kconfig selects it here.
# Builds in stage4/loader-slim -> stage4/loader-boot-slim/.  Same init as production.
set -euo pipefail
S=~/ipad-mini1/stage4
A5=~/ipad-mini1/cascadia-main/devices/a5
cd "$S"
[ -d loader-slim ] || cp -a loader-prod loader-slim
cp "$A5/patches/files/drivers/mtd/nand/apple/apple_mtd.c" loader-slim/drivers/mtd/nand/apple/apple_mtd.c
grep -q "lazy bad-block check" loader-slim/drivers/mtd/nand/apple/apple_mtd.c || { echo "lazy apple_mtd.c missing"; exit 1; }
sed -i 's/^\tselect ARM_GLOBAL_TIMER if !SMP$/\tselect ARM_GLOBAL_TIMER/' loader-slim/arch/arm/mach-apple/Kconfig
grep -qP '^\tselect ARM_GLOBAL_TIMER$' loader-slim/arch/arm/mach-apple/Kconfig || { echo "Kconfig select missing"; exit 1; }
rm -rf loader-rootfs-prod && cp -a loader-rootfs loader-rootfs-prod
install -m755 loader-init-prod loader-rootfs-prod/init
# The build id the loader puts on the real kernel's command line (p105_loader.id)
ID=slim-$(date +%Y%m%d-%H%M%S)
mkdir -p loader-rootfs-prod/etc && echo "$ID" > loader-rootfs-prod/etc/p105-loader-id
cp loader-prod/.config loader-slim/.config
rm -f loader-slim/arch/arm/boot/zImage loader-slim/arch/arm/boot/Image
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/s -v "$PWD/loader-slim":/work/build/linux -w /work/build/linux cascadia-build sh -c '
set -e
M="make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j4"
C=scripts/config
for a in $(grep -oE "^CONFIG_ARCH_[A-Z0-9_]+=y" .config | sed "s/^CONFIG_//; s/=y//"); do
  case $a in ARCH_APPLE_S5L|ARCH_MULTI_V7|ARCH_MULTIPLATFORM) ;; *) $C -d $a ;; esac
done
for o in NET PCI USB_SUPPORT INPUT_MOUSE INPUT_KEYBOARD HID MEDIA_SUPPORT IIO RTC_CLASS NFC WLAN; do $C -d $o; done
$C -d KERNEL_GZIP
$C -e KERNEL_XZ
$M olddefconfig >/dev/null 2>&1
for need in KEXEC ARCH_APPLE_S5L ARM_GLOBAL_TIMER CLKSRC_ARM_GLOBAL_TIMER_SCHED_CLOCK APPLE_AIC1 HAVE_ARM_TWD \
            CACHE_L2X0 APPLE_PPN APPLE_PPN_MTD MTD_UBI UBIFS_FS FB_SIMPLE FRAMEBUFFER_CONSOLE SMP HOTPLUG_CPU VFP NEON KERNEL_XZ; do
  grep -q "^CONFIG_$need=y" .config || { echo "MISSING $need"; exit 1; }
done
echo "built-in options: $(grep -c =y .config) (production loader: 2200+)"
$M zImage 2>&1 | grep -E "error|Error|undefined" | head -20 || true
'
ls -l loader-slim/arch/arm/boot/zImage
grep -q "kexec_in_progress" loader-slim/arch/arm/mach-apple/apple_wdt_clkevt.c || { echo "watchdog fix missing"; exit 1; }
# The initramfs inside the kernel must be this init and this build id.
I=loader-slim/usr/initramfs_inc_data
got=$( (xz -dc "$I" | cpio -i --quiet --to-stdout etc/p105-loader-id) 2>/dev/null || true)
[ "$got" = "$ID" ] || { echo "initramfs loader-id '$got', expected $ID"; exit 1; }
(xz -dc "$I" | cpio -i --quiet --to-stdout init) 2>/dev/null | cmp -s - loader-init-prod \
    || { echo "initramfs init is not loader-init-prod"; exit 1; }
echo "initramfs: init = loader-init-prod, id $ID"
cd "$A5"
rm -rf "$S/output-save"; mkdir -p "$S/output-save"; cp -a output/. "$S/output-save/"
cp "$S/loader-dtb-prod.sh" ./.loader-dtb.sh
docker run --rm --user "$(id -u):$(id -g)" -v "$(pwd -P)":/work -v "$S/loader-slim/arch/arm/boot":/loader:ro -w /work cascadia-build sh -c 'bash .loader-dtb.sh && bash build-bundle.sh'
rm -f .loader-dtb.sh
mkdir -p "$S/loader-boot-slim"
python3 scripts/assemble.py output/linux-boot.bin output/zImage-dtb "$S/empty-overlay" "$S/loader-boot-slim/staging-bundle.bin"
cp output/linux-boot.bin "$S/loader-boot-slim/staging-loader.bin"
echo p105 > "$S/loader-boot-slim/board"
echo "$ID" > "$S/loader-boot-slim/loader-id"
(cd "$S/loader-boot-slim" && sha256sum staging-bundle.bin staging-loader.bin > SHA256SUMS && cat SHA256SUMS)
cp -a "$S/output-save/." output/
cmp -s output/staging-bundle.bin "$S/output-save/staging-bundle.bin" && echo "output restored"
ls -l "$S/loader-boot-slim"
echo BUILD-OK
