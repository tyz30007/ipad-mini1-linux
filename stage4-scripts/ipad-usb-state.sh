# Sourced by loader-prod-test.sh and test-ipad-usb-state.sh: what the iPad is
# doing on this PC's USB, from sysfs and the kernel log (no root needed).
#
#   usb_state                  pwned-dfu | dfu | recovery | linux | none
#   stuck_dfu SINCE [UNTIL]    true if a DFU iPad stopped answering (USB error
#                              -110): the Pico's checkm8 stopped half-way
#   watch_for_pwned TIMEOUT_S  wait for pwned DFU; returns
#                              0 pwned | 1 timeout | 10 came up in Recovery |
#                              11 DFU but not pwned | 12 DFU stuck
#
# For the self-test: SYSFS_USB (a fake /sys/bus/usb/devices), JOURNAL_FILE (a
# saved kernel log instead of journalctl), POLL_S, DFU_GRACE_S.

usb_state() {
    local d vp s st=none
    for d in "${SYSFS_USB:-/sys/bus/usb/devices}"/*; do
        [ -f "$d/idVendor" ] || continue
        vp=$(cat "$d/idVendor"):$(cat "$d/idProduct" 2>/dev/null)
        case $vp in
            05ac:1227)
                s=$(cat "$d/serial" 2>/dev/null)
                case $s in *'PWND:[checkm8]'*) echo pwned-dfu; return 0 ;; esac
                st=dfu ;;
            05ac:1281) st=recovery ;;
            0525:a4aa) [ "$st" = none ] && st=linux ;;
        esac
    done
    echo "$st"
}

journal_since() {
    if [ -n "${JOURNAL_FILE:-}" ]; then
        cat "$JOURNAL_FILE"
    else
        # _TRANSPORT=kernel, not -k: -k means "this boot only" and would hide
        # the kernel log from before the PC last restarted.
        journalctl _TRANSPORT=kernel -q --no-pager -o cat --since "$1" ${2:+--until "$2"} 2>/dev/null
    fi
}

# The last Apple DFU device (05ac:1227) seen on a port, then two or more
# descriptor time-outs on that port with no successful enumeration after them.
# Seen 2026-12-04 21:14: "can't read configurations, error -110", then
# "device descriptor read/8, error -110" again and again.
stuck_dfu() {
    journal_since "$@" | awk '
        /New USB device found/ && /idVendor=05ac, idProduct=1227/ {
            if (match($0, /^usb [0-9]+-[0-9.]+:/)) { port = substr($0, RSTART, RLENGTH); bad = 0 }
            next
        }
        /New USB device found/ && port != "" && index($0, port) == 1 { port = ""; bad = 0; next }
        port != "" && index($0, port) == 1 && /Product: Apple/ { bad = 0; next }
        port != "" && index($0, port) == 1 && /error -110|can.t read configurations|unable to read config/ { bad++ }
        END { exit !(bad >= 2) }'
}

watch_for_pwned() {
    local timeout=$1 poll=${POLL_S:-5} grace=${DFU_GRACE_S:-20}
    local since start now st seen_other=0 dfu_t=0 last_linux=0
    since=$(date '+%F %T')
    start=$(date +%s)
    # Recovery already showing when the wait starts is where the DFU dance
    # begins; only Recovery coming up AGAIN means the dance missed.
    [ "$(usb_state)" = recovery ] || seen_other=1
    while :; do
        st=$(usb_state)
        now=$(date +%s)
        [ "$st" = linux ] && last_linux=$now
        case $st in
            pwned-dfu)
                echo "STATE: pwned DFU at $(date +%T)"
                return 0 ;;
            recovery)
                # Linux powered off on USB power comes straight back up, and
                # with no iOS it stops in Recovery (2026-12-05: 5 s after the
                # gadget left, on the same cable).  Nobody has tried the DFU
                # dance yet: that is a starting point, not a miss.
                if [ "$seen_other" = 1 ] && [ "$last_linux" != 0 ] && [ $((now - last_linux)) -le 20 ]; then
                    echo "STATE: Linux went down and the iPad restarted into Recovery by itself (USB power): waiting for the DFU dance"
                    seen_other=0
                    last_linux=0
                elif [ "$seen_other" = 1 ]; then
                    echo "STATE: the iPad came up in Recovery (the iTunes screen), not DFU: Power was let go too late"
                    return 10
                fi ;;
            dfu)
                [ "$dfu_t" = 0 ] && dfu_t=$now
                if [ $((now - dfu_t)) -ge "$grace" ]; then
                    echo "STATE: DFU, but not pwned for ${grace} s: it reached the PC without the Pico's checkm8"
                    return 11
                fi ;;
        esac
        [ "$st" = recovery ] || seen_other=1
        [ "$st" = dfu ] || dfu_t=0
        if [ "$st" = none ] && stuck_dfu "$since"; then
            echo "STATE: a DFU iPad that does not answer (USB error -110): checkm8 stopped half-way, DFU again on the Pico"
            return 12
        fi
        if [ $((now - start)) -ge "$timeout" ]; then
            echo "STATE: no pwned DFU in $((timeout / 60)) min (last seen: $st)"
            return 1
        fi
        sleep "$poll"
    done
}
