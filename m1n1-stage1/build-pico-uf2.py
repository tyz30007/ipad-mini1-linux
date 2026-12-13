#!/usr/bin/env python3
"""
Build p105_unified_m1n1.uf2 (Slot 0 checkm8 + Slot 1 p105_uploader + P105BOOT store
with 8.5 KiB bare-metal p105-stage1.bin instead of 4.95 MiB slim-Linux kexec bundle).
Leaves existing p105_unified_all.uf2 untouched as rollback.
"""
import hashlib, os, struct, zlib
from pathlib import Path

HOME = Path.home() / "ipad-mini1"
OUT  = HOME / "pico-boot/out"
FW   = HOME / "Project-Cascadia/build/firmware"
STAGE1 = HOME / "stage4/m1n1-stage1/p105-stage1.bin"
SLIM_BUNDLE = HOME / "stage4/loader-boot-slim/staging-bundle.bin"
SLIM_LOADER = HOME / "stage4/loader-boot-slim/staging-loader.bin"

FLASH_BASE = 0x10000000
SLOT1_ADDR = 0x10040000
STORE_ADDR = 0x10100000
FAMILY_RP2040 = 0xE48BFF56
HDR_SIZE = 4096

def align4k(n):
    return (n + 4095) // 4096 * 4096

def build_store(with_fallback=False):
    items = [
        ("ibss",   FW / "iBSS.patched"),
        ("ibec",   FW / "iBEC.patched.autogo.dfu"),
        ("bundle", STAGE1),
        ("loader", STAGE1),
    ]
    if with_fallback:
        items.extend([
            ("fb_bundle", SLIM_BUNDLE),
            ("fb_loader", SLIM_LOADER),
        ])
    body, table, off = bytearray(), [], HDR_SIZE
    for name, path in items:
        data = path.read_bytes()
        sha = hashlib.sha256(data).digest()
        table.append((name, off, len(data), sha))
        pad = align4k(len(data)) - len(data)
        body.extend(data)
        body.extend(b"\xff" * pad)
        off += len(data) + pad
        print(f"  {name:9s} {len(data):7d} bytes @+0x{table[-1][1]:06x}  sha256={sha.hex()[:16]}")
    total = off
    label_str = b"m1n1-stage1 + slim-kexec fallback" if with_fallback else b"m1n1-stage1 bare-metal RO"
    label = label_str.ljust(40, b"\0")

    def make_hdr(crc):
        h = b"P105BOOT" + struct.pack("<IIII", 1, len(table), total, crc) + label
        for name, o, n, sha in table:
            h += name.encode().ljust(24, b"\0") + struct.pack("<II", o, n) + sha
        h += b"\0" * 64 * (8 - len(table))
        assert len(h) == 576
        return h

    crc = zlib.crc32(make_hdr(0)) & 0xFFFFFFFF
    hdr = make_hdr(crc).ljust(HDR_SIZE, b"\xff")
    store = hdr + bytes(body)
    assert len(store) == total
    if with_fallback:
        print(f"store_m1n1_fallback.bin: {len(store)} bytes ({len(store)/1048576:.2f} MiB) — fits 16 MiB Pico!")
    else:
        print(f"store_m1n1.bin: {len(store)} bytes ({len(store)/1024:.1f} KiB) — fits even on a 2 MiB Pico!")
    return store

def combine_uf2(parts, out_path: Path):
    pages = []
    for data, addr in parts:
        assert addr % 4096 == 0
        padded = data + b"\xff" * (-len(data) % 4096)
        assert len(pages) % 16 == 0
        for i in range(len(padded) // 256):
            pages.append((addr + 256 * i, padded[256 * i : 256 * (i + 1)]))
    total = len(pages)
    with out_path.open("wb") as f:
        for i, (addr, chunk) in enumerate(pages):
            assert (addr // 256) % 16 == i % 16
            hdr = struct.pack("<8I", 0x0A324655, 0x9E5D5157, 0x2000, addr, 256, i, total, FAMILY_RP2040)
            f.write(hdr + chunk + b"\0" * 220 + struct.pack("<I", 0x0AB16F30))
    print(f"Wrote {out_path} ({out_path.stat().st_size/1024:.1f} KiB, {total} UF2 blocks)")

def simulate_uf2(uf2_path: Path, expected, flash_mib=2):
    raw = uf2_path.read_bytes()
    flash = bytearray(b"\xff" * (flash_mib << 20))
    erased = set()
    for off in range(0, len(raw), 512):
        m0, m1, _fl, addr, n, bno, _nb, fam = struct.unpack_from("<8I", raw, off)
        assert m0 == 0x0A324655 and m1 == 0x9E5D5157 and fam == FAMILY_RP2040
        grp = bno // 16
        if grp not in erased:
            sec = (addr - FLASH_BASE) & ~0xFFF
            flash[sec : sec + 4096] = b"\xff" * 4096
            erased.add(grp)
        rel = addr - FLASH_BASE
        flash[rel : rel + n] = raw[off + 32 : off + 32 + n]
    for addr, data, label in expected:
        rel = addr - FLASH_BASE
        assert flash[rel : rel + len(data)] == data, f"SIM FAIL: {label}"
    print("RP2040 bootrom sector-erase simulation PASS:", ", ".join(l for _, _, l in expected))

def main():
    slot0 = (OUT / "8942_chained.bin").read_bytes()
    slot1 = (OUT / "p105_uploader_slot1.bin").read_bytes()
    store = build_store(with_fallback=False)
    (OUT / "store_m1n1.bin").write_bytes(store)
    out_uf2 = OUT / "p105_unified_m1n1.uf2"
    combine_uf2([(slot0, FLASH_BASE), (slot1, SLOT1_ADDR), (store, STORE_ADDR)], out_uf2)
    simulate_uf2(out_uf2, [
        (FLASH_BASE, slot0, "slot0:8942_chained"),
        (SLOT1_ADDR, slot1, "slot1:p105_uploader"),
        (STORE_ADDR, store, "store:P105BOOT(m1n1)"),
    ], flash_mib=2)

    if SLIM_BUNDLE.is_file() and SLIM_LOADER.is_file():
        fb_store = build_store(with_fallback=True)
        (OUT / "store_m1n1_fallback.bin").write_bytes(fb_store)
        fb_uf2 = OUT / "p105_unified_m1n1_fallback.uf2"
        combine_uf2([(slot0, FLASH_BASE), (slot1, SLOT1_ADDR), (fb_store, STORE_ADDR)], fb_uf2)
        simulate_uf2(fb_uf2, [
            (FLASH_BASE, slot0, "slot0:8942_chained"),
            (SLOT1_ADDR, slot1, "slot1:p105_uploader"),
            (STORE_ADDR, fb_store, "store:P105BOOT(m1n1+fallback)"),
        ], flash_mib=16)

if __name__ == "__main__":
    main()
