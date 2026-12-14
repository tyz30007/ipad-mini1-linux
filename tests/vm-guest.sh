#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# tests/vm-guest.sh - runs as PID 1 inside the vmtest.sh guest.
# Every line that matters starts with PASS/FAIL/INFO; SUMMARY ends the run.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp
mkdir -p /out /mnt/c
mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 out /out
mount -t debugfs none /sys/kernel/debug
ln -sf /proc/self/fd /dev/fd
exec > >(tee -a /out/guest.log) 2>&1
RANDOM=4242
S=$COWFTL_SRC
CUTS=${CUTS:-10}
SIMP=/sys/module/cowftl_simmtd/parameters
DBG=/sys/kernel/debug/cowftl
P=0
F=0

pass() { echo "PASS $*"; P=$((P + 1)); }
fail() { echo "FAIL $*"; F=$((F + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
info() { echo "INFO $*"; }

ftl_check() {
    local r; r=$(cat $DBG/check)
    info "check: $r"
    [[ $r == "tree ok"*"counts ok"* ]]
}
load_ftl() {
    insmod "$S/cowftl.ko" "$@" || return 1
    for _ in $(seq 50); do [ -b /dev/cowftl0 ] && return 0; sleep 0.1; done
    return 1
}
stats() { sed 's/^/INFO   /' $DBG/stats; }
no_kernel_warnings() { ! dmesg | grep -E 'WARNING:|BUG:|Oops|general protection|INFO: task .* blocked'; }

info "kernel $(uname -r), $(nproc) cpus"
modprobe mtd || fail "modprobe mtd"

# ---- 1. iPad-shaped NAND: 16 KiB pages, 64 pages/block, 4 KiB sectors -------
check "load cowftl_simmtd (16K pages x 64 x 160 blocks)" \
    insmod "$S/cowftl_simmtd.ko" page_size=16384 ppb=64 nblocks=160
check "no volume: refuses to load without format=" \
    bash -c "! insmod $S/cowftl.ko mtd=cowftl-sim 2>/dev/null"
check "format + attach" load_ftl mtd=cowftl-sim format=cowftl-sim memdelta_max=4096
info "disk $(($(cat /sys/block/cowftl0/size) / 2048)) MiB, lbs $(cat /sys/block/cowftl0/queue/logical_block_size)," \
     "wc $(cat /sys/block/cowftl0/queue/write_cache), fua $(cat /sys/block/cowftl0/queue/fua)"

# ---- 2. ext4 round trip, clean detach/attach, fsck -------------------------------
check "mkfs.ext4" mkfs.ext4 -q -F /dev/cowftl0
mount /dev/cowftl0 /mnt/c
mkdir -p /tmp/src
for i in $(seq 1 24); do head -c $(( (RANDOM % 4096 + 64) * 1024 )) /dev/urandom > /tmp/src/f$i; done
cp /tmp/src/* /mnt/c/
(cd /tmp/src && sha256sum f*) > /tmp/sums
sync
umount /mnt/c
check "tree + exact accounting after ext4 fill" ftl_check
stats
check "detach (final commit)" rmmod cowftl
check "attach (mount)" load_ftl mtd=cowftl-sim
check "e2fsck clean after re-attach" e2fsck -fn /dev/cowftl0
mount /dev/cowftl0 /mnt/c
check "24 files intact after re-attach" bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/sums"
umount /mnt/c

# ---- 3. fio: random 4K writes at QD16 with verification, again after re-attach --
FIO="fio --filename=/dev/cowftl0 --ioengine=libaio --direct=1 --bs=4k --verify=crc32c --verify_fatal=1 --randseed=1234"
check "fio randwrite QD16 + verify" $FIO --name=w --rw=randwrite --iodepth=16 \
    --offset=64M --size=48M --do_verify=1 --output=/out/fio-write.txt
info "$(grep -E 'WRITE:|READ:' /out/fio-write.txt | tr -s ' ')"
rmmod cowftl && load_ftl mtd=cowftl-sim
check "fio data verifies after re-attach" $FIO --name=w --rw=randwrite --iodepth=16 \
    --offset=64M --size=48M --verify_only --output=/out/fio-verify.txt
check "fio 4 jobs randrw + verify" $FIO --name=m --rw=randrw --iodepth=8 --numjobs=4 \
    --offset=0 --size=12M --offset_increment=12M --do_verify=1 --group_reporting \
    --output=/out/fio-mixed.txt
check "accounting after concurrent I/O" ftl_check

# ---- 4. discard ---------------------------------------------------------------------
check "blkdiscard whole device" blkdiscard /dev/cowftl0
check "discarded device reads zero" cmp -n $((32 << 20)) /dev/cowftl0 /dev/zero
check "accounting after discard" ftl_check
stats

# ---- 4b. wedged controller: every erase fails, nothing may be marked bad --------
# (conv=fsync: only flushed writes are promised to survive a failure)
head -c $((4 << 20)) /dev/urandom > /tmp/a
check "write 4 MiB + fsync before the wedge" \
    dd if=/tmp/a of=/dev/cowftl0 bs=256k oflag=direct conv=fsync status=none
n0=$(dmesg | wc -l)
echo 1 > $SIMP/fail_erase_all
check "writes fail once every erase fails" bash -c \
    "! dd if=/dev/urandom of=/dev/cowftl0 bs=256k seek=16 count=64 oflag=direct conv=fsync status=none 2>/dev/null"
check "wedged erases: FTL went read-only" \
    bash -c "dmesg | tail -n +$((n0 + 1)) | grep -q 'going read-only after repeated erase'"
check "wedged erases: no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0
echo 0 > $SIMP/fail_erase_all
check "detach the read-only volume" rmmod cowftl
check "attach once erases work again" load_ftl mtd=cowftl-sim
check "data written before the wedge is intact" \
    bash -c "dd if=/dev/cowftl0 bs=256k count=16 iflag=direct status=none | cmp -s - /tmp/a"
check "accounting after the wedge" ftl_check
check "still no block marked bad" test "$(cat $SIMP/bad_blocks)" = 0

# ---- 5. power cuts under ext4 -----------------------------------------------------
# Files are recorded as "synced" only after syncfs() succeeded. After each cut
# the FTL must recover, ext4 must replay its journal and fsck clean, and every
# synced file from every earlier round must still match.
mkfs.ext4 -q -F /dev/cowftl0
: > /tmp/synced
for it in $(seq 1 "$CUTS"); do
    mount /dev/cowftl0 /mnt/c || { fail "mount before cut $it"; break; }
    # keep the file system below ~60% so every round really writes
    if [ "$(df --output=pcent /mnt/c | tail -1 | tr -dc 0-9)" -gt 60 ]; then
        half=$(( $(wc -l < /tmp/synced) / 2 ))
        head -n "$half" /tmp/synced | while read -r _ f; do rm -f "/mnt/c/$f"; done
        tail -n +"$((half + 1))" /tmp/synced > /tmp/synced.new
        mv /tmp/synced.new /tmp/synced
        sync -f /mnt/c
        info "deleted $half old files before cut $it"
    fi
    cut=$(( (RANDOM * 32768 + RANDOM) % 4000 + 10 ))
    echo $cut > $SIMP/cut_after
    : > /tmp/pending
    j=0
    while ! grep -q 'dead=1' $SIMP/cut_after && [ $j -lt 3000 ]; do
        j=$((j + 1))
        head -c $(( (RANDOM % 128 + 1) * 1024 )) /dev/urandom > /tmp/w
        cp /tmp/w /mnt/c/c${it}_$j 2>/dev/null || break
        echo "$(sha256sum < /tmp/w | cut -d' ' -f1)  c${it}_$j" >> /tmp/pending
        if (( j % 5 == 0 )) && sync -f /mnt/c 2>/dev/null &&
           ! grep -q 'dead=1' $SIMP/cut_after; then
            cat /tmp/pending >> /tmp/synced
            : > /tmp/pending
        fi
    done
    umount /mnt/c 2>/dev/null || umount -l /mnt/c
    rmmod cowftl
    # the cut may land while writing, during umount or in the final commit
    check "power cut $it fired" grep -q 'dead=1' $SIMP/cut_after
    echo 1 > $SIMP/power_on
    if ! load_ftl mtd=cowftl-sim; then fail "recover after cut $it ($cut ops)"; break; fi
    replayed=$(grep -o 'replayed [0-9]*' $DBG/stats | head -1)
    pass "recover after cut $it ($cut ops, $j files, $replayed)"
    check "accounting after cut $it" ftl_check
    mount /dev/cowftl0 /mnt/c && umount /mnt/c	# ext4 journal replay
    check "e2fsck clean after cut $it" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 /mnt/c
    check "all $(wc -l < /tmp/synced) synced files intact after cut $it" \
        bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/synced"
    umount /mnt/c
done
check "zero NAND rule violations (16K sim)" test "$(cat $SIMP/violations)" = 0
stats
rmmod cowftl
rmmod cowftl_simmtd

# ---- 6. the kernel's own NAND stack: nandsim (2 KiB pages, OOB, ECC) -------------
if modprobe nandsim first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 fourth_id_byte=0x15; then
    idx=$(grep -m1 NAND /proc/mtd | sed 's/^mtd\([0-9]*\):.*/\1/')
    name=$(sed -n "s/^mtd$idx: [0-9a-f]* [0-9a-f]* \"\(.*\)\"/\1/p" /proc/mtd)
    info "nandsim: mtd$idx \"$name\""
    check "format + attach on nandsim (2 KiB sectors)" \
        load_ftl mtd=$idx "format=\"$name\"" sec_size=2048
    check "mkfs.ext4 on nandsim" mkfs.ext4 -q -F -b 4096 /dev/cowftl0
    mount /dev/cowftl0 /mnt/c && cp /tmp/src/* /mnt/c/ && umount /mnt/c
    rmmod cowftl
    check "re-attach on nandsim picks the 2 KiB sector size up from the volume" \
        load_ftl mtd=$idx
    check "nandsim disk reports 2048-byte sectors" \
        test "$(cat /sys/block/cowftl0/queue/logical_block_size)" = 2048
    check "e2fsck clean on nandsim" e2fsck -fn /dev/cowftl0
    mount /dev/cowftl0 /mnt/c
    check "files intact on nandsim" bash -c "cd /mnt/c && sha256sum -c --quiet /tmp/sums"
    umount /mnt/c
    check "accounting on nandsim" ftl_check
    stats
    rmmod cowftl
    rmmod nandsim
else
    fail "modprobe nandsim"
fi

check "kernel log complete (ring buffer did not wrap)" \
    bash -c "dmesg | head -1 | grep -qE '^\[ *0\.000000\]'"
check "no WARN/BUG/hung task in dmesg" no_kernel_warnings
dmesg > /out/dmesg.txt
echo "SUMMARY pass=$P fail=$F"
sync
sleep 1
echo o > /proc/sysrq-trigger
sleep 30
