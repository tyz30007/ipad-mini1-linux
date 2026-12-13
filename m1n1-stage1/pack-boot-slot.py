#!/usr/bin/env python3
"""
Pack /boot/{zImage,p105.dtb,overlay.cpio,cmdline} into a SHA-256-verified
P105SL01 (v2) boot-slot image sized for the 6 unused 0xbff0 reserved SLC NAND
blocks (12.0 MiB total; zero overlap with ubi0:rootfs).

Hardening features:
  - Pre-validates zImage ARM magic, DTB magic, and /chosen initrd/bootargs props.
  - Fails loudly if --overlay is given but missing (use --no-overlay to omit).
  - Reads the kernel's live VFL-derived geometry (--map-file) and skips bad blocks.
  - Authenticates header metadata + physical block list + payload in SHA-256 (v2).
  - Prefers commit-last separate header mode (header written to page 0 of trailing
    good eraseblock after payload blocks pass verification) while remaining 100%
    compliant with sequential NAND page programming.

This script ONLY builds image files (does not write NAND).
"""
import argparse
import hashlib
import os
import struct
import sys

PAGE_SIZE = 16384
PAGES_PER_BLK = 128
BLK_BYTES = PAGES_PER_BLK * PAGE_SIZE  # 2 MiB
MAX_SLOT_BLKS = 6
SLOT_FLAG_INLINE_HDR = 1 << 0

# Default P105AP block-then-bank order matching apple_mtd.c for usage 0xbff0
DEFAULT_SLOT_BLOCKS = [(0, 1054), (1, 1054), (1, 1055), (3, 1055), (1, 1056), (3, 1056)]


def pad_page(b: bytes) -> bytes:
    rem = len(b) % PAGE_SIZE
    return b if rem == 0 else b + b"\x00" * (PAGE_SIZE - rem)


def validate_zimage(zimg: bytes) -> None:
    if len(zimg) < 0x30:
        sys.exit(f"zImage too small ({len(zimg)} bytes)")
    magic = struct.unpack_from("<I", zimg, 0x24)[0]
    if magic != 0x016F2818:
        sys.exit(f"zImage bad ARM zImage magic 0x{magic:08x} (expected 0x016f2818)")


def validate_dtb(dtb: bytes) -> None:
    if len(dtb) < 40:
        sys.exit(f"DTB too small ({len(dtb)} bytes)")
    magic, totalsize, off_struct, off_strings = struct.unpack_from(">4I", dtb, 0)
    size_struct = struct.unpack_from(">I", dtb, 36)[0]
    if magic != 0xD00DFEED:
        sys.exit(f"DTB bad magic 0x{magic:08x} (expected 0xd00dfeed)")
    if totalsize > len(dtb) or off_struct + size_struct > totalsize or off_strings >= totalsize:
        sys.exit("DTB header sizes out of bounds")

    p = off_struct
    end = off_struct + size_struct
    depth = 0
    in_chosen = False
    found = {}
    while p + 4 <= end:
        tok = struct.unpack_from(">I", dtb, p)[0]
        p += 4
        if tok == 1:  # FDT_BEGIN_NODE
            nul = dtb.find(b"\x00", p, end)
            if nul < 0:
                sys.exit("DTB unterminated node name")
            name = dtb[p:nul].decode("ascii", errors="replace")
            if depth == 1 and name == "chosen":
                in_chosen = True
            depth += 1
            p = (nul + 4) & ~3
        elif tok == 2:  # FDT_END_NODE
            if depth == 2 and in_chosen:
                in_chosen = False
            depth -= 1
        elif tok == 3:  # FDT_PROP
            if p + 8 > end:
                sys.exit("DTB truncated property")
            plen, nameoff = struct.unpack_from(">2I", dtb, p)
            p += 8
            s_start = off_strings + nameoff
            s_nul = dtb.find(b"\x00", s_start, totalsize)
            if s_nul < 0:
                sys.exit("DTB unterminated prop name")
            pname = dtb[s_start:s_nul].decode("ascii", errors="replace")
            if in_chosen:
                found[pname] = plen
            p = (p + plen + 3) & ~3
        elif tok == 4:  # FDT_NOP
            continue
        elif tok == 9:  # FDT_END
            break
        else:
            sys.exit(f"DTB invalid token {tok}")

    for req in ("bootargs", "linux,initrd-start", "linux,initrd-end"):
        if req not in found:
            sys.exit(f"DTB missing required /chosen/{req} property")
    for cell_prop in ("linux,initrd-start", "linux,initrd-end"):
        if found[cell_prop] != 4:
            sys.exit(f"DTB /chosen/{cell_prop} must be 4 bytes (got {found[cell_prop]})")


def load_block_map(map_file: str, blocks_arg: str):
    """Return list of (eb_index, bank, block, is_bad)."""
    if map_file:
        entries = []
        with open(map_file, "r", encoding="ascii") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                parts = line.split()
                if len(parts) != 4:
                    sys.exit(f"Malformed mtd_reserved_map line: {line!r}")
                eb, bank, blk, bad = (int(x) for x in parts)
                entries.append((eb, bank, blk, bad != 0))
        if not entries:
            sys.exit(f"Empty mtd_reserved_map: {map_file}")
        return entries

    if blocks_arg:
        entries = []
        for idx, tok in enumerate(blocks_arg.split(",")):
            b, k = tok.strip().split(":")
            entries.append((idx, int(b), int(k), False))
        return entries

    return [(idx, b, k, False) for idx, (b, k) in enumerate(DEFAULT_SLOT_BLOCKS)]


def build_v1_header(
    zimg: bytes,
    dtb: bytes,
    ovl: bytes,
    cmd: bytes,
    payload_blocks,
) -> bytes:
    """Build legacy P105SL01 v1 header (payload-only SHA-256) for pre-v2 stage1."""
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
        len(payload_blocks),
    )
    off = struct.calcsize("<8s6I32sI")
    for _eb, bank, blk in payload_blocks:
        struct.pack_into("<HH", hdr, off, bank, blk)
        off += 4
    hdr[0x100 : 0x100 + len(cmd)] = cmd
    return bytes(hdr)


def build_v2_header(
    zimg: bytes,
    dtb: bytes,
    ovl: bytes,
    cmd: bytes,
    payload_blocks,
    flags: int,
) -> tuple[bytes, bytes]:
    num_blocks = len(payload_blocks)
    if num_blocks == 0 or num_blocks > MAX_SLOT_BLKS:
        sys.exit(f"Invalid payload block count: {num_blocks}")

    hdr_prefix = struct.pack(
        "<8s6I",
        b"P105SL01",
        2,
        flags,
        len(zimg),
        len(dtb),
        len(ovl),
        len(cmd),
    )
    blk_bytes = struct.pack("<I", num_blocks) + b"".join(
        struct.pack("<HH", bank, blk) for _eb, bank, blk in payload_blocks
    )

    h = hashlib.sha256()
    h.update(hdr_prefix)
    h.update(blk_bytes)
    h.update(zimg)
    h.update(dtb)
    h.update(ovl)
    h.update(cmd)
    digest = h.digest()

    hdr = bytearray(PAGE_SIZE)
    hdr[0 : len(hdr_prefix)] = hdr_prefix
    off = len(hdr_prefix)
    hdr[off : off + 32] = digest
    off += 32
    hdr[off : off + len(blk_bytes)] = blk_bytes
    hdr[0x100 : 0x100 + len(cmd)] = cmd
    return bytes(hdr), digest


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--zimage", required=True)
    ap.add_argument("--dtb", required=True)
    ap.add_argument("--overlay", default="")
    ap.add_argument("--no-overlay", action="store_true", help="Explicitly omit initramfs overlay")
    ap.add_argument("--cmdline", required=True)
    ap.add_argument("--map-file", default="", help="Kernel /sys/module/apple_ftl/parameters/mtd_reserved_map")
    ap.add_argument("--blocks", default="", help="Comma-separated bank:block list")
    ap.add_argument("--skip-validate", action="store_true", help="Skip zImage/DTB format checks (test only)")
    ap.add_argument("-o", "--output", default="", help="Combined single-file image output (inline mode)")
    ap.add_argument("--payload-out", default="", help="Payload-only image output")
    ap.add_argument("--hdr-out", default="", help="Header-page-only (16 KiB) output")
    ap.add_argument("--meta-out", default="", help="Shell-sourcable layout metadata output")
    args = ap.parse_args()

    if not args.output and not (args.payload_out and args.hdr_out):
        sys.exit("Specify -o/--output or both --payload-out and --hdr-out")

    zimg = open(args.zimage, "rb").read()
    dtb = open(args.dtb, "rb").read()
    if args.no_overlay:
        ovl = b""
    elif args.overlay:
        if not os.path.isfile(args.overlay):
            sys.exit(f"overlay not found: {args.overlay} (pass --no-overlay to omit explicitly)")
        ovl = open(args.overlay, "rb").read()
        if len(ovl) == 0:
            sys.exit(f"overlay file is empty: {args.overlay}")
    else:
        sys.exit("missing --overlay (or pass --no-overlay explicitly)")

    cmd = open(args.cmdline, "rb").read().strip()
    if len(cmd) == 0 or len(cmd) >= 2048:
        sys.exit(f"invalid cmdline length ({len(cmd)} bytes; must be 1..2047)")

    if not args.skip_validate:
        validate_zimage(zimg)
        validate_dtb(dtb)

    all_blocks = load_block_map(args.map_file, args.blocks)
    good_blocks = [(eb, bank, blk) for eb, bank, blk, is_bad in all_blocks if not is_bad]
    if not good_blocks:
        sys.exit("No good 0xbff0 reserved eraseblocks available")

    payload = pad_page(zimg) + pad_page(dtb) + (pad_page(ovl) if ovl else b"")
    payload_pages = len(payload) // PAGE_SIZE
    payload_blks_needed = (payload_pages + PAGES_PER_BLK - 1) // PAGES_PER_BLK

    # Prefer separate commit-last header block when we have at least 1 spare good block
    # and the caller asked for split outputs (--payload-out / --hdr-out).
    # When eb0 is the first good block and 1+payload_pages fits in the payload blocks,
    # also place a legacy v1 header at eb0 page 0 while committing the authenticated v2
    # header (SLOT_FLAG_INLINE_HDR) LAST on the trailing block. That keeps the slot
    # bootable by BOTH an un-reflashed v1 Pico and the new v2 Pico!
    want_split = bool(args.payload_out and args.hdr_out)
    inline_pages = 1 + payload_pages
    inline_blks_needed = (inline_pages + PAGES_PER_BLK - 1) // PAGES_PER_BLK
    if want_split and len(good_blocks) >= payload_blks_needed + 1:
        mode = "separate"
        if good_blocks[0][0] == 0 and len(good_blocks) >= inline_blks_needed + 1:
            flags = SLOT_FLAG_INLINE_HDR
            payload_blocks = good_blocks[:inline_blks_needed]
            hdr_eb, hdr_bank, hdr_blk = good_blocks[-1]
            v1_hdr = build_v1_header(zimg, dtb, ovl, cmd, payload_blocks)
            payload_out_bytes = v1_hdr + payload
        else:
            flags = 0
            payload_blocks = good_blocks[:payload_blks_needed]
            hdr_eb, hdr_bank, hdr_blk = good_blocks[-1]
            payload_out_bytes = payload
        hdr_bytes, digest = build_v2_header(zimg, dtb, ovl, cmd, payload_blocks, flags)
        open(args.payload_out, "wb").write(payload_out_bytes)
        open(args.hdr_out, "wb").write(hdr_bytes)
        payload_sha = hashlib.sha256(payload_out_bytes).hexdigest()
        hdr_sha = hashlib.sha256(hdr_bytes).hexdigest()
    else:
        mode = "inline"
        flags = SLOT_FLAG_INLINE_HDR
        if len(good_blocks) < inline_blks_needed:
            sys.exit(
                f"slot image needs {inline_blks_needed} good SLC blocks "
                f"({inline_pages} pages), only {len(good_blocks)} available"
            )
        payload_blocks = good_blocks[:inline_blks_needed]
        hdr_eb, hdr_bank, hdr_blk = payload_blocks[0]
        hdr_bytes, digest = build_v2_header(zimg, dtb, ovl, cmd, payload_blocks, flags)
        payload_out_bytes = hdr_bytes + payload
        if args.output:
            open(args.output, "wb").write(payload_out_bytes)
        if args.payload_out:
            open(args.payload_out, "wb").write(payload_out_bytes)
        if args.hdr_out:
            open(args.hdr_out, "wb").write(hdr_bytes)
        payload_sha = hashlib.sha256(payload_out_bytes).hexdigest()
        hdr_sha = hashlib.sha256(hdr_bytes).hexdigest()

    if args.meta_out:
        eb_list = " ".join(str(eb) for eb, _b, _k in payload_blocks)
        with open(args.meta_out, "w", encoding="ascii") as mf:
            mf.write(f"MODE={mode}\n")
            mf.write(f"HDR_EB={hdr_eb}\n")
            mf.write(f"HDR_BANK={hdr_bank}\n")
            mf.write(f"HDR_BLOCK={hdr_blk}\n")
            mf.write(f"PAYLOAD_EBS='{eb_list}'\n")
            mf.write(f"PAYLOAD_BYTES={len(payload_out_bytes)}\n")
            mf.write(f"PAYLOAD_SHA={payload_sha}\n")
            mf.write(f"HDR_SHA={hdr_sha}\n")
            mf.write(f"SLOT_DIGEST={digest.hex()}\n")
            mf.write(f"GOOD_BLOCKS={len(good_blocks)}\n")

    total_bytes = len(payload_out_bytes) + (len(hdr_bytes) if mode == "separate" else 0)
    print(
        f"Packed P105SL01 v2 ({mode}, hdr=eb{hdr_eb}[{hdr_bank},{hdr_blk}], "
        f"payload={len(payload_blocks)} blk(s), {total_bytes/1048576:.2f} MiB, "
        f"good={len(good_blocks)}/{len(all_blocks)}): sha256={digest.hex()[:16]}..."
    )


if __name__ == "__main__":
    main()
