#!/usr/bin/env python3
"""
Pack /boot/{zImage,p105.dtb,overlay.cpio,cmdline} into a SHA-256-verified
P105SL01 boot-slot image sized for the 6 unused 0xbff0 reserved SLC NAND
blocks (12.0 MiB total; zero overlap with ubi0:rootfs).

This script ONLY builds the image file (does not write NAND).
"""
import argparse, hashlib, os, struct, sys

PAGE_SIZE = 16384
MAX_SLOT_BYTES = 6 * 128 * PAGE_SIZE  # 12 MiB (6 SLC blocks)
# Block-then-bank order matching apple_mtd.c amtd_build_map() for usage 0xbff0
SLOT_BLOCKS = [(0, 1054), (1, 1054), (1, 1055), (3, 1055), (1, 1056), (3, 1056)]


def pad_page(b: bytes) -> bytes:
    rem = len(b) % PAGE_SIZE
    return b if rem == 0 else b + b"\x00" * (PAGE_SIZE - rem)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--zimage", required=True)
    ap.add_argument("--dtb", required=True)
    ap.add_argument("--overlay", default="")
    ap.add_argument("--cmdline", required=True)
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args()

    zimg = open(args.zimage, "rb").read()
    dtb = open(args.dtb, "rb").read()
    ovl = open(args.overlay, "rb").read() if args.overlay and os.path.exists(args.overlay) else b""
    cmd = open(args.cmdline, "rb").read().strip()

    if len(cmd) >= 2048:
        sys.exit("cmdline too long")

    h = hashlib.sha256()
    h.update(zimg)
    h.update(dtb)
    h.update(ovl)
    h.update(cmd)
    digest = h.digest()

    hdr = bytearray(PAGE_SIZE)
    struct.pack_into(
        "<8s6I32sI",
        hdr,
        0,
        b"P105SL01",
        1,
        0,
        len(zimg),
        len(dtb),
        len(ovl),
        len(cmd),
        digest,
        len(SLOT_BLOCKS),
    )
    off = struct.calcsize("<8s6I32sI")
    for bank, blk in SLOT_BLOCKS:
        struct.pack_into("<HH", hdr, off, bank, blk)
        off += 4
    hdr[0x100 : 0x100 + len(cmd)] = cmd

    out = bytes(hdr) + pad_page(zimg) + pad_page(dtb) + pad_page(ovl)
    if len(out) > MAX_SLOT_BYTES:
        sys.exit(f"slot image {len(out)} bytes exceeds 12 MiB 0xbff0 budget")

    open(args.output, "wb").write(out)
    print(f"Wrote {args.output}: {len(out)/1048576:.2f} MiB ({len(out)//PAGE_SIZE} SLC pages), sha256={digest.hex()[:16]}...")


if __name__ == "__main__":
    main()
