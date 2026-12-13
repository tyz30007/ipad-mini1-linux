#!/usr/bin/env python3
"""
Standalone libusb-1.0 ctypes uploader to test-boot the 8.5 KiB bare-metal
p105-stage1.bin on an iPad mini 1 (P105AP) in pwned DFU / iBSS / iBEC Recovery.
Zero external Python packages required (uses host /usr/lib/libusb-1.0.so.0).
"""
import argparse, ctypes, os, struct, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
# Defaults (each overridable by environment or command line, "~" expanded):
#   firmware dir: $P105_FIRMWARE_DIR, else the Project Cascadia checkout next to
#                 this repository (../../Project-Cascadia/build/firmware)
#   stage1:       $P105_STAGE1, else p105-stage1.bin built here by `make`
DEFAULT_FW_DIR = os.environ.get(
    "P105_FIRMWARE_DIR",
    os.path.join(HERE, os.pardir, os.pardir, "Project-Cascadia", "build", "firmware"))
DEFAULT_STAGE1 = os.environ.get("P105_STAGE1", os.path.join(HERE, "p105-stage1.bin"))
IBSS = IBEC = STAGE1 = None  # set by parse_args()


def parse_args(argv=None):
    global IBSS, IBEC, STAGE1
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--firmware-dir", default=DEFAULT_FW_DIR,
                    help="directory holding iBSS.patched and iBEC.patched.autogo.dfu "
                         "(default: %(default)s)")
    ap.add_argument("--ibss", help="patched iBSS (default: FIRMWARE_DIR/iBSS.patched)")
    ap.add_argument("--ibec", help="patched iBEC (default: FIRMWARE_DIR/iBEC.patched.autogo.dfu)")
    ap.add_argument("--stage1", default=DEFAULT_STAGE1,
                    help="p105-stage1.bin to upload (default: %(default)s)")
    args = ap.parse_args(argv)
    fw = os.path.expanduser(args.firmware_dir)
    IBSS = os.path.expanduser(args.ibss or os.path.join(fw, "iBSS.patched"))
    IBEC = os.path.expanduser(args.ibec or os.path.join(fw, "iBEC.patched.autogo.dfu"))
    STAGE1 = os.path.expanduser(args.stage1)
    missing = [f for f in (IBSS, IBEC, STAGE1) if not os.path.isfile(f)]
    if missing:
        ap.error("missing input file(s): " + ", ".join(missing))
    return args


APPLE_VID = 0x05AC
PID_DFU = 0x1227
PIDS_REC = (0x1280, 0x1281, 0x1282, 0x1283)
DFU_SUFFIX = bytes([0xff,0xff,0xff,0xff,0xac,0x05,0x00,0x01,0x55,0x46,0x44,0x10])

lib = ctypes.CDLL("libusb-1.0.so.0")
lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
lib.libusb_exit.argtypes = [ctypes.c_void_p]
lib.libusb_open_device_with_vid_pid.argtypes = [ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16]
lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p
lib.libusb_close.argtypes = [ctypes.c_void_p]
lib.libusb_get_device.argtypes = [ctypes.c_void_p]
lib.libusb_get_device.restype = ctypes.c_void_p
lib.libusb_get_device_descriptor.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
lib.libusb_get_string_descriptor_ascii.argtypes = [ctypes.c_void_p, ctypes.c_uint8, ctypes.c_char_p, ctypes.c_int]
lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.libusb_set_interface_alt_setting.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
lib.libusb_reset_device.argtypes = [ctypes.c_void_p]
lib.libusb_control_transfer.argtypes = [
    ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint16,
    ctypes.c_uint16, ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint
]
lib.libusb_bulk_transfer.argtypes = [
    ctypes.c_void_p, ctypes.c_uint8, ctypes.c_void_p, ctypes.c_int,
    ctypes.POINTER(ctypes.c_int), ctypes.c_uint
]

def ctrl(h, bm, req, val, idx, data=b"", rx_len=0, timeout=5000):
    if bm & 0x80:
        buf = ctypes.create_string_buffer(rx_len)
        r = lib.libusb_control_transfer(h, bm, req, val, idx, buf, rx_len, timeout)
        return r, buf.raw[:max(r, 0)]
    buf = ctypes.create_string_buffer(data, len(data)) if data else None
    r = lib.libusb_control_transfer(h, bm, req, val, idx, buf, len(data), timeout)
    return r, b""

def get_serial(h):
    desc = ctypes.create_string_buffer(18)
    if lib.libusb_get_device_descriptor(lib.libusb_get_device(h), desc) < 0:
        return ""
    idx = desc.raw[16]
    if not idx:
        return ""
    sbuf = ctypes.create_string_buffer(256)
    r = lib.libusb_get_string_descriptor_ascii(h, idx, sbuf, 256)
    return sbuf.raw[:r].decode("ascii", "replace") if r > 0 else ""

def open_apple(ctx):
    for pid in (PID_DFU,) + PIDS_REC:
        h = lib.libusb_open_device_with_vid_pid(ctx, APPLE_VID, pid)
        if h:
            return h, pid, get_serial(h)
    return None, 0, ""

def wait_for(ctx, want_pids, timeout=15.0):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        h, pid, ser = open_apple(ctx)
        if h:
            if pid in want_pids:
                return h, pid, ser
            lib.libusb_close(h)
        time.sleep(0.25)
    sys.exit(f"Timed out waiting for USB PIDs {[hex(p) for p in want_pids]}")

def send_ibss_pwned(h, data):
    print(f"[stage1] boot_pwned iBSS ({len(data)} bytes)...")
    ctrl(h, 0x21, 1, 0, 0, bytes(16), timeout=2000)
    ctrl(h, 0x21, 1, 0, 0, b"", timeout=500)
    for _ in range(2):
        ctrl(h, 0xA1, 3, 0, 0, rx_len=6, timeout=200)
    for off in range(0, len(data), 0x800):
        chunk = data[off:off+0x800]
        r, _ = ctrl(h, 0x21, 1, 0, 0, chunk, timeout=5000)
        if r != len(chunk):
            sys.exit(f"iBSS DNLOAD failed at {off}: r={r}")
    ctrl(h, 0xA1, 2, 0xFFFF, 0, rx_len=0, timeout=1000)

def send_dfu_ibec(h, data):
    print(f"[stage2] DFU iBEC ({len(data)} bytes)...")
    r, st = ctrl(h, 0xA1, 5, 0, 0, rx_len=1)
    if r == 1 and st[0] == 10:
        ctrl(h, 0x21, 4, 0, 0)
    crc = (~zlib.crc32(data + DFU_SUFFIX) & 0xffffffff)
    full = data + DFU_SUFFIX + struct.pack("<I", crc)
    blk = 0
    for off in range(0, len(full), 0x800):
        chunk = full[off:off+0x800]
        r, _ = ctrl(h, 0x21, 1, blk, 0, chunk, timeout=5000)
        if r != len(chunk):
            sys.exit(f"iBEC DNLOAD failed at blk {blk}: r={r}")
        for _ in range(20):
            r2, s = ctrl(h, 0xA1, 3, 0, 0, rx_len=6, timeout=2000)
            if r2 == 6 and s[4] == 5:
                break
            time.sleep(0.1)
        blk += 1
    ctrl(h, 0x21, 1, blk, 0, b"", timeout=2000)
    for _ in range(2):
        ctrl(h, 0xA1, 3, 0, 0, rx_len=6, timeout=2000)
    lib.libusb_reset_device(h)

def send_recovery_stage1(h, pid, data):
    print(f"[stage3] Recovery p105-stage1.bin ({len(data)} bytes)...")
    if pid > 0x1281:
        lib.libusb_claim_interface(h, 1)
        lib.libusb_set_interface_alt_setting(h, 1, 1)
    r, _ = ctrl(h, 0x41, 0, 0, 0, b"", timeout=5000)
    if r < 0:
        sys.exit(f"Recovery prep 0x41 failed: {r}")
    t0 = time.monotonic()
    actual = ctypes.c_int(0)
    buf = ctypes.create_string_buffer(data, len(data))
    r = lib.libusb_bulk_transfer(h, 0x04, buf, len(data), ctypes.byref(actual), 5000)
    if r < 0 and actual.value < len(data):
        sys.exit(f"Bulk EP04 failed: r={r}, actual={actual.value}")
    if len(data) % 512 == 0:
        lib.libusb_bulk_transfer(h, 0x04, None, 0, ctypes.byref(actual), 1000)
    dt = (time.monotonic() - t0) * 1000.0
    print(f"[stage3] Uploaded {len(data)} bytes in {dt:.1f} ms! iBEC autogo -> p105-stage1 -> Linux #43!")

def main():
    parse_args()
    ctx = ctypes.c_void_p()
    if lib.libusb_init(ctypes.byref(ctx)) != 0:
        sys.exit("libusb_init failed")
    try:
        h, pid, ser = open_apple(ctx)
        if not h:
            sys.exit("No Apple DFU (0x1227) or Recovery (0x1280..0x1283) device found.")
        print(f"[usb] found PID=0x{pid:04x} serial={ser!r}")
        if pid == PID_DFU and "PWND" in ser:
            send_ibss_pwned(h, open(IBSS, "rb").read())
            lib.libusb_close(h)
            time.sleep(1.0)
            h, pid, ser = wait_for(ctx, (PID_DFU,))
            print(f"[usb] re-enumerated iBSS PID=0x{pid:04x} serial={ser!r}")
        if pid == PID_DFU:
            send_dfu_ibec(h, open(IBEC, "rb").read())
            lib.libusb_close(h)
            time.sleep(1.0)
            h, pid, ser = wait_for(ctx, PIDS_REC)
            print(f"[usb] re-enumerated iBEC Recovery PID=0x{pid:04x} serial={ser!r}")
        send_recovery_stage1(h, pid, open(STAGE1, "rb").read())
        lib.libusb_close(h)
    finally:
        lib.libusb_exit(ctx)

if __name__ == "__main__":
    main()
