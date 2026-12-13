#!/usr/bin/env python3
"""Pack the P105 boot chain into a Pico flash store (layout: store.h) and make UF2s.

  pico-store.py pack   OUTDIR      -> OUTDIR/store.bin, store.uf2 (at flash +1 MiB), manifest.json
  pico-store.py uf2    BIN ADDR OUT -> any raw binary to a UF2 (RP2040 family)

Inputs (defaults = this machine's working boot chain):
  ibss   cascadia-main/devices/a5/build/firmware/iBSS.patched
  ibec   cascadia-main/devices/a5/build/firmware/iBEC.patched.autogo.dfu
  bundle stage4/loader-boot/staging-bundle.bin   (the kexec loader)
  loader stage4/loader-boot/staging-loader.bin
"""
import hashlib, json, os, struct, sys, time, zlib

HOME = os.path.expanduser("~/ipad-mini1")
FW = HOME + "/cascadia-main/devices/a5/build/firmware"
ITEMS = [
    ("ibss", FW + "/iBSS.patched"),
    ("ibec", FW + "/iBEC.patched.autogo.dfu"),
    ("bundle", HOME + "/stage4/loader-boot-slim/staging-bundle.bin"),
    ("loader", HOME + "/stage4/loader-boot-slim/staging-loader.bin"),
]
FLASH = 0x10000000
STORE_OFF = 0x100000
FLASH_SIZE = 16 << 20
FAMILY_RP2040 = 0xE48BFF56
HDR_SIZE = 4096


def align(n, a=4096):
    return (n + a - 1) // a * a


def pack(outdir):
    os.makedirs(outdir, exist_ok=True)
    body, table, off = b"", [], HDR_SIZE
    for name, path in ITEMS:
        data = open(path, "rb").read()
        table.append((name, off, len(data), hashlib.sha256(data).digest(), path))
        pad = align(len(data)) - len(data)
        body += data + b"\xff" * pad
        off += len(data) + pad
    total = off
    if STORE_OFF + total > FLASH_SIZE:
        sys.exit("store %d bytes does not fit in 16 MiB above 1 MiB" % total)
    label = time.strftime("built %Y-%m-%d %H:%M").encode()[:40]

    def header(crc):
        h = b"P105BOOT" + struct.pack("<IIII", 1, len(table), total, crc) + label.ljust(40, b"\0")
        for name, o, n, md, _ in table:
            h += name.encode().ljust(24, b"\0") + struct.pack("<II", o, n) + md
        h += b"\0" * 64 * (8 - len(table))
        assert len(h) == 576
        return h

    crc = zlib.crc32(header(0)) & 0xFFFFFFFF
    hdr = header(crc).ljust(HDR_SIZE, b"\xff")
    store = hdr + body
    open(outdir + "/store.bin", "wb").write(store)
    to_uf2(store, FLASH + STORE_OFF, outdir + "/store.uf2")
    man = {"flash_offset": STORE_OFF, "total": total, "header_crc32": "%08x" % crc, "label": label.decode(),
           "items": [{"name": n, "offset": o, "size": s, "sha256": md.hex(), "source": p}
                     for n, o, s, md, p in table]}
    json.dump(man, open(outdir + "/manifest.json", "w"), indent=1)
    for it in man["items"]:
        print("%-7s %9d bytes @+0x%07x  %s" % (it["name"], it["size"], it["offset"], it["sha256"][:16]))
    print("store: %d bytes (%.1f MiB) at flash +1 MiB, ends at %.1f MiB of 16" %
          (total, total / 2**20, (STORE_OFF + total) / 2**20))


def to_uf2(data, addr, out):
    data = data + b"\0" * (-len(data) % 256)
    n = len(data) // 256
    with open(out, "wb") as f:
        for i in range(n):
            blk = struct.pack("<IIIIIIII", 0x0A324655, 0x9E5D5157, 0x2000, addr + 256 * i, 256, i, n,
                              FAMILY_RP2040)
            blk += data[256 * i:256 * (i + 1)] + b"\0" * 220 + struct.pack("<I", 0x0AB16F30)
            assert len(blk) == 512
            f.write(blk)
    print("%s: %d blocks at 0x%08x" % (out, n, addr))


def combine(parts, out):
    """One UF2 from several (BIN, ADDR) parts.  The RP2040 bootrom erases a 4 KiB sector when
    it first sees a block whose NUMBER (block_no * 256 / 4096) is in a new group of 16 -- not
    by address (virtual_disk.c).  So every part must start 4 KiB aligned AND at a block number
    that is a multiple of 16: pad each part with 0xff to whole sectors."""
    pages = []
    for data, addr in parts:
        assert addr % 4096 == 0, "part not 4 KiB aligned"
        data = data + b"\xff" * (-len(data) % 4096)
        assert len(pages) % 16 == 0
        pages += [(addr + 256 * i, data[256 * i:256 * (i + 1)]) for i in range(len(data) // 256)]
    n = len(pages)
    with open(out, "wb") as f:
        for i, (a, d) in enumerate(pages):
            assert (a // 256) % 16 == i % 16, "block number / sector mismatch"
            f.write(struct.pack("<IIIIIIII", 0x0A324655, 0x9E5D5157, 0x2000, a, 256, i, n, FAMILY_RP2040)
                    + d + b"\0" * 220 + struct.pack("<I", 0x0AB16F30))
    print("%s: %d blocks, %d parts, sector-aligned" % (out, n, len(parts)))


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "pack":
        pack(sys.argv[2])
    elif len(sys.argv) == 5 and sys.argv[1] == "uf2":
        to_uf2(open(sys.argv[2], "rb").read(), int(sys.argv[3], 0), sys.argv[4])
    elif len(sys.argv) == 5 and sys.argv[1] == "combine":
        # combine FIRMWARE.bin STORE.bin OUT.uf2: firmware at flash 0, store at +1 MiB
        combine([(open(sys.argv[2], "rb").read(), FLASH),
                 (open(sys.argv[3], "rb").read(), FLASH + STORE_OFF)], sys.argv[4])
    else:
        sys.exit(__doc__)
