#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Print the p105_uploader black-box log (flash 0x100C0000-0x10100000) from a Pico.

  blackbox-read.py [--save FILE.bin]     Pico in BOOTSEL (hold BOOTSEL, plug into the PC)
  blackbox-read.py DUMP.bin              a region dump saved earlier with --save

Reads over PICOBOOT (USB vendor interface of the RP2040 bootrom; libusb-1.0 via ctypes,
no picotool needed). Read-only: it never erases or writes, and it releases exclusive
access at the end (while that is held, the bootrom silently ignores UF2 copies).
Without root, the logged-in user needs access to 2e8a:0003, e.g. a udev rule:
  SUBSYSTEM=="usb", ATTRS{idVendor}=="2e8a", ATTRS{idProduct}=="0003", TAG+="uaccess"
"""
import ctypes
import struct
import sys

LOG_ADDR, LOG_SIZE = 0x100C0000, 0x40000
PAGE_MAGIC = 0x31584242  # "BBX1"
PICOBOOT_MAGIC = 0x431FD10B
EP_OUT, EP_IN, IFACE = 0x03, 0x84, 1


def picoboot_read(addr, size):
    lib = ctypes.CDLL("libusb-1.0.so.0")
    lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p
    lib.libusb_open_device_with_vid_pid.argtypes = [ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16]
    for f in (lib.libusb_claim_interface, lib.libusb_release_interface):
        f.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_close.argtypes = [ctypes.c_void_p]
    lib.libusb_bulk_transfer.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_void_p, ctypes.c_int,
                                         ctypes.POINTER(ctypes.c_int), ctypes.c_uint]
    lib.libusb_control_transfer.argtypes = [ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint16,
                                            ctypes.c_uint16, ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint]
    lib.libusb_strerror.restype = ctypes.c_char_p
    token = [1]

    def chk(rc, what):
        if rc < 0:
            raise OSError(f"{what}: {lib.libusb_strerror(rc).decode()}")
        return rc

    def bulk(h, ep, data_or_len):
        n = ctypes.c_int(0)
        if ep & 0x80:
            buf = ctypes.create_string_buffer(data_or_len)
            chk(lib.libusb_bulk_transfer(h, ep, buf, data_or_len, ctypes.byref(n), 3000), "bulk in")
            return buf.raw[:n.value]
        buf = ctypes.create_string_buffer(bytes(data_or_len), len(data_or_len))
        chk(lib.libusb_bulk_transfer(h, ep, buf, len(data_or_len), ctypes.byref(n), 3000), "bulk out")
        return b""

    def cmd(h, cmd_id, args=b"", transfer_len=0):
        pkt = struct.pack("<IIBBHI", PICOBOOT_MAGIC, token[0], cmd_id, len(args), 0, transfer_len)
        token[0] += 1
        bulk(h, EP_OUT, pkt + args.ljust(16, b"\0"))
        data = b""
        if cmd_id & 0x80:
            while len(data) < transfer_len:
                data += bulk(h, EP_IN, min(transfer_len - len(data), 16384))
            bulk(h, EP_OUT, b"")
        else:
            bulk(h, EP_IN, 64)
        return data

    ctx = ctypes.c_void_p()
    chk(lib.libusb_init(ctypes.byref(ctx)), "libusb_init")
    h = lib.libusb_open_device_with_vid_pid(ctx, 0x2E8A, 0x0003)
    if not h:
        sys.exit("no RP2040 in BOOTSEL (2e8a:0003), or no permission to open it")
    chk(lib.libusb_claim_interface(h, IFACE), "claim interface 1")
    try:
        chk(lib.libusb_control_transfer(h, 0x41, 0x41, 0, IFACE, None, 0, 1000), "interface reset")
        cmd(h, 0x01, bytes([1]))   # EXCLUSIVE_ACCESS: flash reads return zeros without it
        cmd(h, 0x06)               # EXIT_XIP
        cmd(h, 0x07)               # ENTER_CMD_XIP
        data = b""
        while len(data) < size:
            n = min(size - len(data), 4096)
            data += cmd(h, 0x84, struct.pack("<II", addr + len(data), n), n)   # READ
        return data
    finally:
        try:
            cmd(h, 0x01, bytes([0]))   # give the flash back to the BOOTSEL drive
        except OSError:
            pass
        lib.libusb_release_interface(h, IFACE)
        lib.libusb_close(h)


def main():
    args = sys.argv[1:]
    save = None
    if args[:1] == ["--save"]:
        save, args = args[1], args[2:]
    raw = open(args[0], "rb").read() if args else picoboot_read(LOG_ADDR, LOG_SIZE)
    if save:
        open(save, "wb").write(raw)
    pages = []
    for off in range(0, len(raw) - 255, 256):
        magic, seq, ln, boot = struct.unpack_from("<IIHH", raw, off)
        if magic == PAGE_MAGIC and ln <= 244:
            pages.append((seq, boot, raw[off + 12:off + 12 + ln].decode("ascii", "replace")))
    if not pages:
        sys.exit("no black-box pages found")
    last = None
    for seq, boot, text in sorted(pages):
        if boot != last:
            print(f"\n----- Slot 1 run #{boot} -----")
            last = boot
        sys.stdout.write(text)
    print()


if __name__ == "__main__":
    main()
