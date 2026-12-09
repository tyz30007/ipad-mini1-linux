#!/usr/bin/env bash
# Loader test over the cable, for the loaders with no shell and no USB of their
# own (slim and production).  Waits for the iPad in pwned DFU, sends the loader
# bundle with cascadia, then expects the REAL kernel's ssh by itself and checks:
#   - the loader's marker on the command line, p105_loader.id = this bundle's
#     loader-id: proves the boot went through THIS loader's kexec
#   - the rest of the command line = /boot/cmdline; a fresh boot; root
#     ubi0:rootfs rw; 2 CPUs; no corrupted PEBs; no oops;
#     /boot/zImage = stage4/realboot/zImage
#   - the same boot 20 s later (no watchdog reset)
# and times the stages: sent -> real kernel start -> ssh, plus the loader's own
# marks.  The iPad states that need a person (Recovery, DFU without the Pico, a
# stuck DFU) stop the wait at once, with what to do.
#
#   loader-prod-test.sh [BUNDLE_DIR under stage4, default loader-boot-slim]
# Exit: 0 PASS | 1 no iPad in 30 min | 2 no bundle | 5 no real-kernel ssh
#       6 a check failed | 10 Recovery, not DFU | 11 DFU, not pwned
#       12 DFU stuck (-110) | 13 sending failed
set -u
S=~/ipad-mini1/stage4
DIR=${1:-loader-boot-slim}
B=$S/$DIR
LOGS=~/ipad-mini1/logs
. "$S/ipad-usb-state.sh"
L=$LOGS/$DIR-test-$(date +%Y%m%d-%H%M%S).log
ln -sfn "$(basename "$L")" "$LOGS/$DIR-test.log"
exec > >(tee "$L") 2>&1
IP=root@10.55.0.2
SSH=(ssh -o ConnectTimeout=5 -o BatchMode=yes)
fnow() { date +%s.%N; }
fsub() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.1f", a - b }'; }

[ -s "$B/staging-bundle.bin" ] && [ -s "$B/staging-loader.bin" ] || { echo "no bundle in $B"; exit 2; }
want_id=$(cat "$B/loader-id" 2>/dev/null || true)
echo "$DIR: watch start $(date '+%F %T')"
echo "bundle    $(sha256sum "$B/staging-bundle.bin" | cut -c1-64)  $(stat -c %s "$B/staging-bundle.bin") bytes"
echo "loader-id ${want_id:-(none: built before the marker)}"
BOOTSET=${BOOTSET:-$S/realslim}
want_zimage=$(sha256sum "$BOOTSET/zImage" | cut -c1-64)
echo "expects /boot = ${BOOTSET#$S/} (zImage ${want_zimage:0:12}...)"

watch_for_pwned "${WAIT_S:-1800}"
rc=$?
[ $rc = 0 ] || { echo "LOADER TEST STOPPED (exit $rc)"; exit $rc; }

out=$(mktemp)
T_SEND0=$(date +%s)
(cd ~/ipad-mini1/cascadia-main && FLASH_OUT=$B timeout 240 ./cascadia a5 flash --no-link --no-uart < /dev/null > "$out" 2>&1)
frc=$?
tr '\r' '\n' < "$out" | grep -E '^==>' | tail -6
if [ $frc != 0 ]; then
    echo "SENDING FAILED: cascadia exit $frc"
    tr '\r' '\n' < "$out" | grep -vE '^\s+[0-9]+%$' | tail -12
    echo "LOADER TEST STOPPED (exit 13)"; exit 13
fi
T_SEND=$(fnow)
echo "sent $(date +%T) (the chain took $(( ${T_SEND%.*} - T_SEND0 )) s); waiting for the real kernel"

T_SSH=
while [ $(( $(date +%s) - ${T_SEND%.*} )) -lt 240 ]; do
    if timeout 8 "${SSH[@]}" -o ConnectTimeout=3 $IP true 2>/dev/null; then T_SSH=$(fnow); break; fi
    sleep 2
done
if [ -z "$T_SSH" ]; then
    echo "no real-kernel ssh 240 s after sending: the iPad's screen says why"
    echo "  (\"loader: FAILED ...\", or stuck at \"Jumping...\")"
    echo "USB now: $(usb_state)"
    journal_since "@$T_SEND0" | grep -E '^usb [0-9]+-[0-9.]+: (New USB device found|Product:|USB disconnect)' | tail -6
    echo "LOADER TEST FAIL (no ssh)"; exit 5
fi
echo "real kernel ssh up $(fsub "$T_SSH" "$T_SEND") s after sending"

# When the real kernel started, on this PC's clock: its uptime, read in a short
# session, against the middle of that session.
t0=$(fnow); up=$("${SSH[@]}" $IP 'cut -d" " -f1 /proc/uptime' 2>/dev/null); t1=$(fnow)
T_REAL=$(awk -v a="$t0" -v b="$t1" -v u="${up:-0}" 'BEGIN { printf "%.2f", (a + b) / 2 - u }')

facts=$("${SSH[@]}" $IP sh -s 2>/dev/null <<'EOF'
echo "uptime=$(cut -d' ' -f1 /proc/uptime)"
echo "boot_id=$(cat /proc/sys/kernel/random/boot_id)"
echo "uname=$(uname -v)"
echo "cmdline=$(cat /proc/cmdline)"
echo "bootcmdline=$(cat /boot/cmdline)"
echo "root=$(awk '$2 == "/" { r = $1 " " $3 " " $4 } END { print r }' /proc/mounts)"
echo "nproc=$(nproc)"
echo "bad_peb=$(cat /sys/class/ubi/ubi0/bad_peb_count 2>/dev/null)"
echo "corrupted=$(dmesg | sed -n 's/.*corrupted PEBs: \([0-9]*\).*/\1/p' | tail -1)"
echo "oops=$(dmesg | grep -cE 'Internal error: Oops|BUG: |Kernel panic|Unable to handle kernel')"
echo "ubifs_recovery=$(dmesg | grep -c 'UBIFS.*recovery needed')"
echo "zimage=$(sha256sum /boot/zImage | cut -c1-64)"
EOF
)
get() { printf '%s\n' "$facts" | sed -n "s/^$1=//p" | head -1; }

fails=0 warns=0
ok()   { echo "  ok    $*"; }
bad()  { echo "  FAIL  $*"; fails=$((fails + 1)); }
warn() { echo "  warn  $*"; warns=$((warns + 1)); }
echo "checks:"
set -f
cmd=$(get cmdline)
id=$(printf '%s\n' $cmd | sed -n 's/^p105_loader\.id=//p')
lt=$(printf '%s\n' $cmd | sed -n 's/^p105_loader\.t=//p')
rest=$(printf '%s\n' $cmd | grep -v '^p105_loader\.' | tr '\n' ' ')
bootcmd=$(printf '%s\n' $(get bootcmdline) | tr '\n' ' ')
set +f
if [ -z "$facts" ]; then
    bad "could not read the real kernel's state over ssh"
elif [ -z "$id" ]; then
    bad "no p105_loader.id on the command line: this boot did not come through a marking loader"
elif [ -n "$want_id" ] && [ "$id" != "$want_id" ]; then
    bad "loader marker $id, but this bundle is $want_id"
else
    ok "loader marker $id${want_id:+ (this bundle)}"
fi
[ -n "$facts" ] && { [ "$rest" = "$bootcmd" ] && ok "command line = /boot/cmdline + the marker" \
                                               || bad "command line is not /boot/cmdline + the marker"; }
u=$(get uptime)
awk -v u="${u:-1e9}" -v s="$(fsub "$(fnow)" "$T_SEND")" 'BEGIN { exit !(u < s) }' \
    && ok "fresh boot (up ${u} s, sent $(fsub "$(fnow)" "$T_SEND") s ago)" \
    || bad "uptime ${u:-?} s is older than the send"
read -r rdev rfs ropts <<< "$(get root)"
[ "$rdev" = ubi0:rootfs ] && [ "$rfs" = ubifs ] && [ "${ropts%%,*}" = rw ] \
    && ok "root ubi0:rootfs, ubifs, rw" || bad "root is '$(get root)'"
[ "$(get nproc)" = 2 ] && ok "2 CPUs" || bad "CPUs: $(get nproc)"
[ "$(get corrupted)" = 0 ] && ok "UBI: no corrupted PEBs" || bad "UBI corrupted PEBs: '$(get corrupted)'"
[ "$(get bad_peb)" = 0 ] && ok "UBI: no bad PEBs" || warn "UBI bad PEBs: '$(get bad_peb)'"
[ "$(get oops)" = 0 ] && ok "no oops or panic in dmesg" || bad "$(get oops) oops/panic lines in dmesg"
[ "$(get zimage)" = "$want_zimage" ] && ok "/boot/zImage = ${BOOTSET#$S/}/zImage" \
    || bad "/boot/zImage is not ${BOOTSET#$S/}/zImage (${want_zimage:0:12}...): $(get zimage | cut -c1-12)"
[ "$(get ubifs_recovery)" = 0 ] || echo "  note  UBIFS needed recovery at mount: the last shutdown left the root dirty"
# The desktop starts at the end of stage 2, ~24 s up -- after the first ssh
# (~21 s) -- so it is looked for in the second round.
sleep 20
read -r b2 u2 l2 <<< "$("${SSH[@]}" $IP 'cat /proc/sys/kernel/random/boot_id; cut -d" " -f1 /proc/uptime; pidof labwc >/dev/null && echo yes || echo no' 2>/dev/null | tr '\n' ' ')"
[ -n "${b2:-}" ] && [ "$b2" = "$(get boot_id)" ] && ok "the same boot 20 s on (up ${u2} s): no reset" \
    || bad "20 s on: the boot changed or ssh was lost"
[ "${l2:-}" = yes ] && ok "the desktop (labwc) is running (up ${u2} s)" \
    || warn "the desktop (labwc) is not running at ${u2:-?} s up"

echo "timing:"
echo "  sent -> real kernel start      $(fsub "$T_REAL" "$T_SEND") s   (iBEC jump + the loader)"
echo "  real kernel start -> ssh       $(fsub "$T_SSH" "$T_REAL") s"
if [ -n "$lt" ]; then
    load=$(printf '%s\n' "$lt" | tr ',' '\n' | sed -n 's/^load://p')
    echo "  loader's own uptime marks      $lt"
    [ -n "$load" ] && echo "  so kexec -l + the hand-over    ~$(fsub "$(fsub "$T_REAL" "$T_SEND")" "$load") s   (plus the jump into the loader kernel)"
fi
echo "real kernel: $(get uname)"
if [ $fails = 0 ]; then
    echo "LOADER TEST PASS ($warns warnings)"; exit 0
else
    echo "LOADER TEST FAIL ($fails failed, $warns warnings)"; exit 6
fi
