#!/usr/bin/env bash
# Store test, end to end, on a Pico plugged into the PC in BOOTSEL:
#  1. copy out/test-all.uf2 (test firmware + the 11.4 MiB boot store at +1 MiB)
#  2. read the test firmware's report over USB serial (RESULT: PASS/FAIL)
#  3. 'b' -> back to BOOTSEL, put the pinned checkm8 8942.uf2 back.
# The store stays in flash above 1 MiB; checkm8 (40 KB at 0) never reads it.
L=~/ipad-mini1/logs/pico-store-test.log
exec > >(tee "$L") 2>&1
P=~/ipad-mini1/pico-boot
T=~/ipad-mini1/transition
wait_drive() {
    for i in $(seq 1 "$1"); do
        d=$(lsblk -nlo PATH,LABEL | awk '$2=="RPI-RP2"{print $1}' | head -1)
        if [ -n "$d" ]; then
            m=$(findmnt -nlo TARGET -S "$d")
            [ -z "$m" ] && udisksctl mount -b "$d" >/dev/null 2>&1 && m=$(findmnt -nlo TARGET -S "$d")
            [ -n "$m" ] && grep -q "Board-ID: RPI-RP2" "$m/INFO_UF2.TXT" 2>/dev/null && { echo "$m"; return 0; }
        fi
        sleep 1
    done
    return 1
}
echo "start $(date +%T): waiting for a Pico in BOOTSEL (RPI-RP2)"
M=$(wait_drive 900) || { echo "no RPI-RP2 drive in 15 min"; exit 1; }
echo "RPI-RP2 at $M; copying test-all.uf2 ($(du -h $P/out/test-all.uf2 | cut -f1))"
t0=$(date +%s); cp "$P/out/test-all.uf2" "$M/" && sync; echo "copy took $(( $(date +%s) - t0 )) s"
for i in $(seq 1 180); do
    TTY=$(ls /dev/serial/by-id/*Raspberry_Pi_Pico* 2>/dev/null | head -1); [ -n "$TTY" ] && break; sleep 1
done
[ -n "$TTY" ] || { echo "test firmware's serial port never appeared"; lsusb | grep -i 2e8a; exit 2; }
echo "serial: $TTY"
python3 - "$TTY" <<'PY'
import os, sys, termios, time
fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
a = termios.tcgetattr(fd); a[3] = 0; a[0] = 0; a[1] = 0; a[6][termios.VMIN] = 0; a[6][termios.VTIME] = 5
termios.tcsetattr(fd, termios.TCSANOW, a)
buf, end = b"", time.time() + 300
while time.time() < end and b"RESULT: PASS" not in buf and b"RESULT: FAIL" not in buf:
    buf += os.read(fd, 4096)
time.sleep(0.5); buf += os.read(fd, 4096)
sys.stdout.write(buf.decode(errors="replace")); sys.stdout.flush()
os.write(fd, b"b"); time.sleep(0.5); os.close(fd)
PY
echo "asked the test firmware for BOOTSEL; restoring checkm8"
M=$(wait_drive 60) || { echo "the Pico did not come back as RPI-RP2"; exit 3; }
U=$T/vendor/checkm8-pico/8942.uf2
want=$(awk '$2=="8942.uf2"{print $1}' $T/pins.sha256); got=$(sha256sum "$U" | cut -d' ' -f1)
[ "$want" = "$got" ] || { echo "8942.uf2 hash mismatch, NOT flashing"; exit 4; }
cp "$U" "$M/" && sync && echo "8942.uf2 (pinned $want) copied back"
sleep 4; lsusb | grep -i 2e8a || echo "Pico now runs checkm8 (no USB device on the PC side, as before)"
grep -q "RESULT: PASS" "$L" && { echo "STORE TEST PASS"; exit 0; } || { echo "STORE TEST FAIL"; exit 5; }
