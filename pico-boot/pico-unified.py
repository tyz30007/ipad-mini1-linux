#!/usr/bin/env python3
"""Build a unified single-Pico UF2 for iPad mini 1 (P105AP) PC-less boot:

  0x10000000 (slot 0, ~40 KiB): 8942.uf2 (picom8) patched at 0x10001078 to chainload slot 1
                                as soon as "checkm8" is detected in the DFU serial string
  0x10040000 (slot 1, ~40 KiB): p105_uploader_slot1 (RP2040 USB Host + fast EPX bulk OUT)
  0x10100000 (store,  ~5.1 MiB): P105BOOT store (iBSS, iBEC, slim kexec bundle, loader)

Produces:
  out/p105_unified_fw.uf2   -- slot 0 + slot 1 only (~164 KiB, fast reflash when store is already at +1 MiB)
  out/p105_unified_all.uf2  -- slot 0 + slot 1 + store (~11 MiB, full one-shot flash)
"""
from __future__ import annotations

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
HOME = Path.home() / "ipad-mini1"
UF2_8942 = HOME / "transition/vendor/checkm8-pico/8942.uf2"
PINNED_8942_SHA256 = "d410deb88e28c5397a7ab5cfb4f39d68fa2b49fccf30acc812478c8afeda6650"

FLASH_BASE = 0x10000000
SLOT1_ADDR = 0x10040000
SLOT1_VTOR = SLOT1_ADDR + 0x100
STORE_ADDR = 0x10100000
FAMILY_RP2040 = 0xE48BFF56

HOOK_VA = 0x10001078
HOOK_ORIG = bytes.fromhex("114b144a1a60f6e7")  # ldr r3; ldr r2; str r2,[r3]; b.n 0x1000106e
STUB_VA = 0x10009C00


def uf2_to_bin(path: Path) -> tuple[int, bytearray]:
    raw = path.read_bytes()
    blocks = []
    for off in range(0, len(raw), 512):
        m0, m1, _flags, addr, n, _bno, _nb, _fam = struct.unpack_from("<8I", raw, off)
        assert m0 == 0x0A324655 and m1 == 0x9E5D5157, f"bad UF2 magic at {off}"
        blocks.append((addr, raw[off + 32 : off + 32 + n]))
    base = min(a for a, _ in blocks)
    end = max(a + len(d) for a, d in blocks)
    img = bytearray(end - base)
    for a, d in blocks:
        img[a - base : a - base + len(d)] = d
    return base, img


def assemble_m0plus(va: int, asm: str) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        p = Path(td)
        (p / "s.S").write_text(asm, encoding="ascii")
        (p / "s.ld").write_text(f"SECTIONS {{ . = {va:#x}; .text : {{ *(.text*) }} }}\n", encoding="ascii")
        elf = p / "s.elf"
        subprocess.run(
            [
                "arm-none-eabi-gcc",
                "-mcpu=cortex-m0plus",
                "-mthumb",
                "-nostdlib",
                "-Wl,--build-id=none",
                "-T",
                str(p / "s.ld"),
                "-o",
                str(elf),
                str(p / "s.S"),
            ],
            check=True,
        )
        return subprocess.run(
            ["arm-none-eabi-objcopy", "-O", "binary", "-j", ".text", str(elf), "/dev/stdout"],
            check=True,
            capture_output=True,
        ).stdout


def build_chained_8942() -> bytes:
    got_sha = hashlib.sha256(UF2_8942.read_bytes()).hexdigest()
    assert got_sha == PINNED_8942_SHA256, f"8942.uf2 sha256 mismatch: {got_sha}"

    base, img = uf2_to_bin(UF2_8942)
    assert base == FLASH_BASE, f"unexpected base {base:#x}"
    assert len(img) == STUB_VA - FLASH_BASE, f"unexpected 8942.bin length {len(img):#x}"

    hook_off = HOOK_VA - FLASH_BASE
    actual = bytes(img[hook_off : hook_off + len(HOOK_ORIG)])
    assert actual == HOOK_ORIG, f"unexpected bytes at {HOOK_VA:#x}: {actual.hex()}"

    # Encode ARMv6-M Thumb 32-bit BL from HOOK_VA to STUB_VA (+ 2 NOPs to fill 8 bytes).
    delta = STUB_VA - (HOOK_VA + 4)
    assert -(1 << 24) <= delta < (1 << 24) and (delta & 1) == 0
    s = (delta >> 24) & 1
    j1 = 1 ^ ((delta >> 23) & 1) ^ s
    j2 = 1 ^ ((delta >> 22) & 1) ^ s
    imm10 = (delta >> 12) & 0x3FF
    imm11 = (delta >> 1) & 0x7FF
    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = 0xD000 | (j1 << 13) | (j2 << 11) | imm11
    hook_bytes = struct.pack("<HHHH", hw1, hw2, 0x46C0, 0x46C0)
    assert len(hook_bytes) == 8, f"unexpected hook length {len(hook_bytes)}"

    # Pure ARMv6-M handoff stub at 0x10009C00:
    #   1. Disable IRQs
    #   2. Force Core 1 off (PSM->FRCE_OFF bit 16), brief delay, release reset (Core 1 parks in bootrom)
    #   3. Reset USBCTRL (RESETS->RESET SET alias 0x4000E000, bit 24)
    #   4. Stop SysTick, disable & clear all NVIC IRQs
    #   5. Point SCB->VTOR to slot 1 vector table (0x10040100), load MSP, enable IRQs, branch to reset_handler
    stub_bytes = assemble_m0plus(
        STUB_VA,
        f"""\
.syntax unified
.thumb
handoff_stub:
    cpsid i

    /* 0. Disable RP2040 hardware watchdog left armed by 8942 (WATCHDOG->CTRL CLR = 0x4005B000) */
    ldr r0, =0x4005B000
    ldr r1, =0x40000000
    str r1, [r0]

    /* 1. Force Core 1 off via PSM->FRCE_OFF (0x40010004 |= 1<<16), then clear */
    ldr r0, =0x40010004
    ldr r1, =0x00010000
    str r1, [r0]
    movs r2, #64
1:  subs r2, #1
    bne 1b
    movs r1, #0
    str r1, [r0]

    /* 2. Put USBCTRL into reset via RESETS->RESET SET alias (0x4000E000 |= 1<<24) */
    ldr r0, =0x4000E000
    ldr r1, =0x01000000
    str r1, [r0]

    /* 3. Disable SysTick (0xE000E010 = 0) */
    ldr r0, =0xE000E010
    movs r1, #0
    str r1, [r0]

    /* 4. Disable & clear all NVIC IRQs (ICER=0xE000E180, ICPR=0xE000E280) */
    ldr r1, =0xFFFFFFFF
    ldr r0, =0xE000E180
    str r1, [r0]
    ldr r0, =0xE000E280
    str r1, [r0]

    /* 5. Set SCB->VTOR = 0x10040100, load MSP and reset_handler, re-enable IRQs, jump */
    ldr r0, ={SLOT1_VTOR:#x}
    ldr r2, =0xE000ED08
    str r0, [r2]
    dsb
    isb
    ldr r1, [r0, #0]
    msr msp, r1
    ldr r1, [r0, #4]
    cpsie i
    bx r1
.ltorg
""",
    )

    img[hook_off : hook_off + len(hook_bytes)] = hook_bytes
    img.extend(stub_bytes)
    assert len(img) < (SLOT1_ADDR - FLASH_BASE), "slot 0 overflows into slot 1"
    print(f"8942_chained.bin: {len(img)} bytes (hook @ {HOOK_VA:#x}, stub @ {STUB_VA:#x}, {len(stub_bytes)} bytes)")
    return bytes(img)


def combine_uf2(parts: list[tuple[bytes, int]], out_path: Path) -> None:
    pages = []
    for data, addr in parts:
        assert addr % 4096 == 0, f"addr {addr:#x} not 4 KiB aligned"
        padded = data + b"\xff" * (-len(data) % 4096)
        assert len(pages) % 16 == 0
        for i in range(len(padded) // 256):
            pages.append((addr + 256 * i, padded[256 * i : 256 * (i + 1)]))
    total = len(pages)
    with out_path.open("wb") as f:
        for i, (addr, chunk) in enumerate(pages):
            assert (addr // 256) % 16 == i % 16, "RP2040 bootrom sector-number alignment violated"
            hdr = struct.pack("<8I", 0x0A324655, 0x9E5D5157, 0x2000, addr, 256, i, total, FAMILY_RP2040)
            f.write(hdr + chunk + b"\0" * 220 + struct.pack("<I", 0x0AB16F30))
    print(f"{out_path.name}: {total} blocks ({len(parts)} parts, sector-aligned)")


def simulate_uf2(uf2_path: Path, expected: list[tuple[int, bytes, str]]) -> None:
    """Simulate RP2040 bootrom virtual_disk.c sector-erase semantics across all parts."""
    raw = uf2_path.read_bytes()
    flash = bytearray(b"\xff" * (16 << 20))
    erased_groups: set[int] = set()
    for off in range(0, len(raw), 512):
        m0, m1, _flags, addr, n, bno, _nb, fam = struct.unpack_from("<8I", raw, off)
        assert m0 == 0x0A324655 and m1 == 0x9E5D5157 and fam == FAMILY_RP2040
        grp = bno // 16
        if grp not in erased_groups:
            sec_base = (addr - FLASH_BASE) & ~0xFFF
            flash[sec_base : sec_base + 4096] = b"\xff" * 4096
            erased_groups.add(grp)
        rel = addr - FLASH_BASE
        flash[rel : rel + n] = raw[off + 32 : off + 32 + n]

    for addr, data, label in expected:
        rel = addr - FLASH_BASE
        assert flash[rel : rel + len(data)] == data, f"SIM FAIL: {label} at {addr:#x}"
    print(f"  sim PASS ({uf2_path.name}): " + ", ".join(lbl for _, _, lbl in expected))


def main() -> None:
    out = ROOT / "out"
    out.mkdir(exist_ok=True)
    slot1_bin = out / "p105_uploader_slot1.bin"
    store_bin = out / "store.bin"
    assert slot1_bin.is_file(), f"missing {slot1_bin}"
    assert store_bin.is_file(), f"missing {store_bin}"

    slot0 = build_chained_8942()
    slot1 = slot1_bin.read_bytes()
    store = store_bin.read_bytes()

    # Verify slot 1 vector table looks sane (MSP in SRAM, reset_handler in slot 1 Thumb).
    msp, reset_pc = struct.unpack_from("<2I", slot1, 0x100)
    assert 0x20000000 <= msp <= 0x20042000, f"bad slot1 MSP {msp:#x}"
    assert SLOT1_ADDR <= reset_pc < STORE_ADDR and (reset_pc & 1) == 1, f"bad slot1 reset {reset_pc:#x}"
    print(f"p105_uploader_slot1.bin: {len(slot1)} bytes (MSP={msp:#x}, reset={reset_pc:#x})")

    (out / "8942_chained.bin").write_bytes(slot0)

    fw_uf2 = out / "p105_unified_fw.uf2"
    combine_uf2([(slot0, FLASH_BASE), (slot1, SLOT1_ADDR)], fw_uf2)
    simulate_uf2(fw_uf2, [(FLASH_BASE, slot0, "slot0:8942_chained"), (SLOT1_ADDR, slot1, "slot1:p105_uploader")])

    all_uf2 = out / "p105_unified_all.uf2"
    combine_uf2([(slot0, FLASH_BASE), (slot1, SLOT1_ADDR), (store, STORE_ADDR)], all_uf2)
    simulate_uf2(
        all_uf2,
        [
            (FLASH_BASE, slot0, "slot0:8942_chained"),
            (SLOT1_ADDR, slot1, "slot1:p105_uploader"),
            (STORE_ADDR, store, "store:P105BOOT"),
        ],
    )


if __name__ == "__main__":
    main()
