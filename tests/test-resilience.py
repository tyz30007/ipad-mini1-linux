#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression & simulation suite for iPad mini 1 resilience hardening.

Covers:
  - stage1.c built for the host against a fake PPN: v2 trailing header with eb0
    retired, dual layout (legacy v1 header on eb0 + v2 header committed last),
    header/block-list SHA-256 auth, erased/retired page diagnostics, refresh-due
    warning, fallback to the next header candidate (v2 corrupt/erased -> boots
    via v1), and the fatal path (all candidates fail -> parks with the reason and
    Power+Home DFU instructions, no watchdog reset)
  - pack-boot-slot.py (zImage/DTB/overlay/geometry validation)
  - p105_uploader.c store bounds check against u32 wrap-around (mut_wrap)
  - p105-sync shell quoting (M4), disguised PostScript MIME rejection (T-L7)
    and option-like file names such as "-rf", "--" and a trailing newline
    (TU-L4); ssh is replaced by a logger
  - p105-theme temp-file handling (T-L6) through the real install path under
    P105_THEME_ROOT (the temp file must appear, then be removed)
  - p105-taskmgr.c built with -DP105_TASKMGR_TEST and run on a fake /proc:
    Wayland parser wrap-around under ASan/UBSan (T-L2), the session-app
    allow-list with setsid-orphaned apps (TU-M1), pause-bg, blank, the
    CRITICAL victim, paused-list pruning (TU-L1), pressure-only auto-resume
    (TU-L5) and the single-instance daemon lock + startup thaw. Every signal
    goes to a test hook that only edits the fake tree.

P105_TEST_SYNC_SCRIPT, P105_TEST_THEME_SCRIPT and P105_TEST_TASKMGR_SRC point
the touch-UI tests at another copy (used for mutation runs against old commits).
"""
import hashlib
import os
import re
import stat
import struct
import subprocess
import tempfile
import time
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
STAGE1_DIR = REPO / "m1n1-stage1"
PICO_DIR = REPO / "pico-boot"
UI_DIR = REPO / "labwc-touch-ui"
REALSLIM45 = REPO.parent / "stage4/realslim-45"


def make_fake_zimage(size=4096) -> bytes:
    buf = bytearray(size)
    struct.pack_into("<I", buf, 0x24, 0x016F2818)
    for i in range(0x30, size):
        buf[i] = (i * 37) & 0xFF
    return bytes(buf)


def make_fake_dtb() -> bytes:
    """Minimal valid FDT with /chosen/{bootargs,linux,initrd-start,linux,initrd-end}."""
    strings = b"bootargs\x00linux,initrd-start\x00linux,initrd-end\x00"
    off_ba = 0
    off_is = strings.index(b"linux,initrd-start\x00")
    off_ie = strings.index(b"linux,initrd-end\x00")

    def pad4(b: bytes) -> bytes:
        return b + b"\x00" * ((-len(b)) % 4)

    def prop(nameoff: int, val: bytes) -> bytes:
        return struct.pack(">3I", 3, len(val), nameoff) + pad4(val)

    st = bytearray()
    st += struct.pack(">I", 1) + pad4(b"\x00")  # /
    st += struct.pack(">I", 1) + pad4(b"chosen\x00")
    st += prop(off_ba, b"console=tty0\x00")
    st += prop(off_is, struct.pack(">I", 0x88000000))
    st += prop(off_ie, struct.pack(">I", 0x88000000))
    st += struct.pack(">I", 2)  # end chosen
    st += struct.pack(">I", 2)  # end /
    st += struct.pack(">I", 9)  # FDT_END

    off_memrsv = 40
    memrsv = b"\x00" * 16
    off_struct = off_memrsv + len(memrsv)
    off_strings = off_struct + len(st)
    totalsize = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        0xD00DFEED, totalsize, off_struct, off_strings, off_memrsv,
        17, 16, 0, len(strings), len(st),
    )
    return hdr + memrsv + bytes(st) + strings


class Stage1AndPackTests(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.tmp = Path(self.td.name)

    def tearDown(self):
        self.td.cleanup()

    def test_pack_validation_guards(self):
        zimg = self.tmp / "zImage"
        dtb = self.tmp / "p105.dtb"
        ovl = self.tmp / "overlay.cpio"
        cmd = self.tmp / "cmdline"
        zimg.write_bytes(make_fake_zimage())
        dtb.write_bytes(make_fake_dtb())
        ovl.write_bytes(b"070701" + b"\x00" * 122)
        cmd.write_text("root=ubi0:rootfs rw\n")

        # Valid split pack succeeds in separate mode (hdr on eb5)
        r = subprocess.run(
            [
                "python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                "--zimage", str(zimg), "--dtb", str(dtb),
                "--overlay", str(ovl), "--cmdline", str(cmd),
                "--payload-out", str(self.tmp / "p.bin"),
                "--hdr-out", str(self.tmp / "h.bin"),
                "--meta-out", str(self.tmp / "m.sh"),
            ],
            capture_output=True, text=True,
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        meta = (self.tmp / "m.sh").read_text()
        self.assertIn("MODE=separate", meta)
        self.assertIn("HDR_EB=5", meta)
        # Verify dual v1+v2 compatibility: eb0 page 0 holds valid v1 header and eb5 holds v2 header
        pbytes = (self.tmp / "p.bin").read_bytes()
        hbytes = (self.tmp / "h.bin").read_bytes()
        self.assertEqual(pbytes[:8], b"P105SL01")
        self.assertEqual(struct.unpack_from("<I", pbytes, 8)[0], 1)  # v1 on eb0 page 0
        self.assertEqual(hbytes[:8], b"P105SL01")
        self.assertEqual(struct.unpack_from("<II", hbytes, 8), (2, 1))  # v2 + SLOT_FLAG_INLINE_HDR on eb5
        # Verify legacy v1 SHA-256 matches zImage || dtb || overlay || cmdline
        v1_want = hashlib.sha256(zimg.read_bytes() + dtb.read_bytes() + ovl.read_bytes() + cmd.read_bytes().strip()).digest()
        self.assertEqual(pbytes[32:64], v1_want)

        # Missing overlay must fail loudly (B-L4)
        r = subprocess.run(
            [
                "python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                "--zimage", str(zimg), "--dtb", str(dtb),
                "--overlay", str(self.tmp / "does-not-exist.cpio"),
                "--cmdline", str(cmd),
                "-o", str(self.tmp / "out.bin"),
            ],
            capture_output=True, text=True,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("overlay not found", r.stderr)

        # Bad zImage magic must fail (B-L4)
        bad_z = self.tmp / "badz"
        bad_z.write_bytes(b"\x00" * 256)
        r = subprocess.run(
            [
                "python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                "--zimage", str(bad_z), "--dtb", str(dtb),
                "--overlay", str(ovl), "--cmdline", str(cmd),
                "-o", str(self.tmp / "out.bin"),
            ],
            capture_output=True, text=True,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("zImage", r.stderr)

        # Bad-block map skips bad eb0 and still packs cleanly (M1)
        mfile = self.tmp / "map.txt"
        mfile.write_text("0 0 1054 1\n1 1 1054 0\n2 1 1055 0\n3 3 1055 0\n4 1 1056 0\n5 3 1056 0\n")
        r = subprocess.run(
            [
                "python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                "--zimage", str(zimg), "--dtb", str(dtb),
                "--overlay", str(ovl), "--cmdline", str(cmd),
                "--map-file", str(mfile),
                "--payload-out", str(self.tmp / "p2.bin"),
                "--hdr-out", str(self.tmp / "h2.bin"),
                "--meta-out", str(self.tmp / "m2.sh"),
            ],
            capture_output=True, text=True,
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        meta2 = (self.tmp / "m2.sh").read_text()
        self.assertIn("PAYLOAD_EBS='1'", meta2)
        self.assertIn("GOOD_BLOCKS=5", meta2)

    def test_stage1_host_simulation(self):
        """Compile real stage1.c + sha256.c against a fake PPN: v2, v1, dual v1+v2, corruption,
        bad/erased blocks, fallback to the next header candidate, and the park-with-DFU-help path."""
        # Build a small host shim replacing physical DRAM addresses with heap buffers
        stage1_src = (STAGE1_DIR / "stage1.c").read_text()
        # Redirect fixed physical addresses to host buffers and stub framebuffer
        patched = stage1_src.replace('#include "fb_text8.h"', "")
        for name, buf in (("ZIMAGE_PHYS", "sim_zimg"), ("DTB_PHYS", "sim_dtb"),
                          ("OVERLAY_PHYS", "sim_ovl"), ("SCRATCH_PAGE", "sim_scratch")):
            patched, n = re.subn(rf"#define {name}\s+.*", f"#define {name} ((uintptr_t){buf})", patched)
            self.assertEqual(n, 1, f"{name} not found in stage1.c")
        # Avoid colliding with libc memcpy/memset/memcmp/raise
        patched = patched.replace("void *memcpy(", "static void *s1_memcpy(")
        patched = patched.replace("void *memset(", "static void *s1_memset(")
        patched = patched.replace("int memcmp(", "static int s1_memcmp(")
        patched = patched.replace("int raise(", "static int s1_raise(")
        self.assertIn("u32 stage1_main(void)", patched)
        patched = patched.replace("u32 stage1_main(void)", "uintptr_t stage1_main(void)")

        sim_c = self.tmp / "sim_stage1.c"
        sim_c.write_text(
            r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned int u32;
#define FB_TEXT_W 768
#define FB_TEXT_H 1024
static uint8_t sim_zimg[1024 * 1024];
static uint8_t sim_dtb[128 * 1024];
static uint8_t sim_ovl[128 * 1024];
static uint8_t sim_scratch[16384];
/* One string per screen row; text drawn further right on the same row
 * (the per-candidate log: "ebN vV " + reason) is appended. */
static char last_lines[24][160];
static void fb_text_fill(int x, int y, int w, int h, u32 c) {
    (void)x;(void)y;(void)w;(void)h;(void)c;
    memset(last_lines, 0, sizeof(last_lines));
}
static void draw_string8(int x, int y, const char *s, u32 c, int sc) {
    (void)c;(void)sc;
    int row = (y - 32) / 20;
    if (row < 0 || row >= 24) return;
    if (x <= 8)
        snprintf(last_lines[row], sizeof(last_lines[row]), "%s", s);
    else
        strncat(last_lines[row], s, sizeof(last_lines[row]) - strlen(last_lines[row]) - 1);
}
static void draw_u32_hex8(int x, int y, u32 v, u32 c, int sc) { (void)x;(void)y;(void)v;(void)c;(void)sc; }

/* Fake PPN: the 6 slot blocks stage1 scans, 4 readable pages each */
struct fake_blk { unsigned bank, block; int status; uint8_t pages[4][16384]; int page_st[4]; };
static struct fake_blk fblks[6];
static const unsigned fb_addr[6][2] = {{0,1054},{1,1054},{1,1055},{3,1055},{1,1056},{3,1056}};
static void reset_nand(void) {
    memset(fblks, 0, sizeof(fblks));
    for (int i = 0; i < 6; i++) {
        fblks[i].bank = fb_addr[i][0];
        fblks[i].block = fb_addr[i][1];
        for (int p = 0; p < 4; p++) fblks[i].page_st[p] = -2; /* PPN_ERR_ERASED */
    }
}
#include "ppn_ro.h"
int ppn_ro_init(struct ppn_ro_geo *geo) {
    geo->blocks = 1064; geo->slc_pages = 128; geo->cau_bits = 1; geo->block_bits = 11; geo->page_bits = 8;
    return 0;
}
int ppn_ro_read_slc_page(const struct ppn_ro_geo *geo, unsigned int bank,
                         unsigned int block, unsigned int page, void *dst) {
    if (bank >= 4 || block >= geo->blocks || page >= geo->slc_pages) return PPN_ERR_RANGE;
    for (int i = 0; i < 6; i++) {
        if (fblks[i].bank == bank && fblks[i].block == block) {
            if (fblks[i].status < 0) return fblks[i].status;
            if (page >= 4) return PPN_ERR_ERASED;
            if (fblks[i].page_st[page] < 0) return fblks[i].page_st[page];
            memcpy(dst, fblks[i].pages[page], 16384);
            return fblks[i].page_st[page];
        }
    }
    return PPN_ERR_ERASED;
}
"""
            + patched
            + r"""
static size_t load_file(const char *path, uint8_t *dst, size_t maxn) {
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t n = fread(dst, 1, maxn, f);
    assert(n > 0 && n % 16384 == 0);
    fclose(f);
    return n / 16384;
}
static void put_pages(int eb, const char *path) {
    size_t np = load_file(path, fblks[eb].pages[0], sizeof(fblks[eb].pages));
    for (size_t p = 0; p < np; p++) fblks[eb].page_st[p] = 0;
}
static void dump(const char *what, uintptr_t r) {
    printf("-- %s: r=%s\n", what, r == 0 ? "0 (parked)" : (r == (uintptr_t)sim_dtb ? "DTB (boot)" : "?"));
    for (int i = 0; i < 24; i++) if (last_lines[i][0]) printf("   %2d %s\n", i, last_lines[i]);
}
#define HAS(row, txt) (strstr(last_lines[row], (txt)) != NULL)
static void assert_parked(const char *reason) {
    assert(HAS(5, "BOOT SLOT UNUSABLE"));
    assert(HAS(6, reason));
    assert(HAS(7, "Hold Power+Home"));
    assert(HAS(8, "DFU"));
    for (int i = 0; i < 24; i++) assert(!HAS(i, "Jumping"));
}
static void assert_booted(void) {
    assert(HAS(5, "SHA-256 OK"));
    assert(HAS(6, "Jumping straight to Linux"));
    for (int i = 0; i < 24; i++) assert(!HAS(i, "UNUSABLE") && !HAS(i, "Hold Power"));
}

int main(int argc, char **argv) {
    uintptr_t r;
    assert(argc == 5);
    /* argv: v2-only payload, v2-only header (eb0 bad), dual payload (v1 hdr at eb0), dual v2 header */

    /* ---- Layout A: eb0 retired, payload on eb1 from page 0, v2 header on eb5 ---- */
    reset_nand();
    fblks[0].status = PPN_ERR_RETIRED;
    put_pages(1, argv[1]);
    put_pages(5, argv[2]);
    fblks[1].page_st[1] = 1; /* refresh due */

    /* A1: boots, refresh warning shown */
    r = stage1_main(); dump("A1 v2 boot", r);
    assert(r == (uintptr_t)sim_dtb);
    assert_booted();
    assert(HAS(7, "REFRESH DUE"));
    assert(HAS(12, "eb5 v2 OK"));
    assert(memcmp(sim_zimg, fblks[1].pages[0], 4096) == 0);

    /* A2: bit flip in the payload -> SHA mismatch, park with DFU instructions */
    fblks[1].pages[0][42] ^= 0x80;
    r = stage1_main(); dump("A2 payload flip", r);
    assert(r == 0);
    assert_parked("SHA-256 MISMATCH");
    assert(HAS(12, "eb5 v2 SHA-256 MISMATCH"));
    fblks[1].pages[0][42] ^= 0x80;

    /* A3: header block list redirected to an identical copy of the payload on eb2:
     * every page reads fine, only the v2 header SHA (covers the block list) catches it */
    memcpy(fblks[2].pages, fblks[1].pages, sizeof(fblks[2].pages));
    memcpy(fblks[2].page_st, fblks[1].page_st, sizeof(fblks[2].page_st));
    assert(fblks[5].pages[0][68] == 1 && fblks[5].pages[0][70] == 0x1e); /* blocks[0] = 1:1054 */
    fblks[5].pages[0][70] ^= 1;                                           /* -> 1:1055 (eb2) */
    r = stage1_main(); dump("A3 block list tamper", r);
    assert(r == 0);
    assert_parked("SHA-256 MISMATCH");
    fblks[5].pages[0][70] ^= 1;
    memset(&fblks[2], 0, sizeof(fblks[2])); fblks[2].bank = 1; fblks[2].block = 1055;
    for (int p = 0; p < 4; p++) fblks[2].page_st[p] = PPN_ERR_ERASED;

    /* A4: erased payload page (interrupted write) -> distinct ERASED reason */
    fblks[1].page_st[2] = PPN_ERR_ERASED;
    r = stage1_main(); dump("A4 erased payload page", r);
    assert(r == 0);
    assert_parked("ERASED");
    fblks[1].page_st[2] = 0;

    /* A5: header page erased too -> no candidate at all */
    fblks[5].page_st[0] = PPN_ERR_ERASED;
    r = stage1_main(); dump("A5 no header", r);
    assert(r == 0);
    assert_parked("NO VALID P105SL01 SLOT HEADER");

    /* ---- Layout B (dual): v1 header on eb0 page 0, payload eb0 pages 1.., v2 header on eb5 ---- */
    reset_nand();
    put_pages(0, argv[3]);
    put_pages(5, argv[4]);
    assert(memcmp(fblks[0].pages[0], "P105SL01\x01\0\0\0", 12) == 0);
    assert(memcmp(fblks[5].pages[0], "P105SL01\x02\0\0\0", 12) == 0);

    /* B1: both headers good -> v2 is tried first and boots */
    r = stage1_main(); dump("B1 dual, v2 first", r);
    assert(r == (uintptr_t)sim_dtb);
    assert_booted();
    assert(HAS(12, "eb5 v2 OK"));
    assert(!last_lines[13][0]);

    /* B2: v2 header corrupt (payload digest) -> v2 fails, boots via the v1 header on eb0 */
    fblks[5].pages[0][40] ^= 0x01;
    memset(sim_zimg, 0, 4096);
    r = stage1_main(); dump("B2 v2 digest corrupt", r);
    assert(r == (uintptr_t)sim_dtb);
    assert_booted();
    assert(HAS(12, "eb5 v2 SHA-256 MISMATCH"));
    assert(HAS(13, "eb0 v1 OK"));
    assert(memcmp(sim_zimg, fblks[0].pages[1], 4096) == 0);
    fblks[5].pages[0][40] ^= 0x01;

    /* B3: v2 header garbled (bad magic, not even a candidate) -> boots via v1 */
    fblks[5].pages[0][0] ^= 0xff;
    r = stage1_main(); dump("B3 v2 magic garbled", r);
    assert(r == (uintptr_t)sim_dtb);
    assert_booted();
    assert(HAS(12, "eb0 v1 OK"));
    fblks[5].pages[0][0] ^= 0xff;

    /* B4: v2 header page erased (power lost before the commit-last header) -> v1 */
    fblks[5].page_st[0] = PPN_ERR_ERASED;
    r = stage1_main(); dump("B4 v2 header erased", r);
    assert(r == (uintptr_t)sim_dtb);
    assert(HAS(12, "eb0 v1 OK"));
    fblks[5].page_st[0] = 0;

    /* B5: v1 header corrupt, v2 fine -> v2 boots, v1 never tried */
    fblks[0].pages[0][40] ^= 0x01;
    r = stage1_main(); dump("B5 v1 corrupt", r);
    assert(r == (uintptr_t)sim_dtb);
    assert(HAS(12, "eb5 v2 OK"));
    fblks[0].pages[0][40] ^= 0x01;

    /* B6: shared payload corrupt -> both candidates fail -> park, first reason shown */
    fblks[0].pages[1][100] ^= 0x10;
    r = stage1_main(); dump("B6 payload corrupt", r);
    assert(r == 0);
    assert_parked("SHA-256 MISMATCH");
    assert(HAS(12, "eb5 v2 SHA-256 MISMATCH"));
    assert(HAS(13, "eb0 v1 SHA-256 MISMATCH"));
    fblks[0].pages[1][100] ^= 0x10;

    /* B7: payload page erased under both -> park with ERASED */
    fblks[0].page_st[3] = PPN_ERR_ERASED;
    r = stage1_main(); dump("B7 payload page erased", r);
    assert(r == 0);
    assert_parked("ERASED");
    assert(HAS(13, "eb0 v1 NAND PAGE ERASED"));
    fblks[0].page_st[3] = 0;

    /* B8: back to clean -> boots again (no state left over from failures) */
    r = stage1_main(); dump("B8 clean again", r);
    assert(r == (uintptr_t)sim_dtb);
    assert(HAS(12, "eb5 v2 OK"));

    puts("PASS stage1 host simulation");
    return 0;
}
"""
        )

        def pack(tag, map_text):
            zimg = self.tmp / "zImage"
            dtb = self.tmp / "p105.dtb"
            ovl = self.tmp / "overlay.cpio"
            cmd = self.tmp / "cmdline"
            zimg.write_bytes(make_fake_zimage(4096))
            dtb.write_bytes(make_fake_dtb())
            ovl.write_bytes(b"070701" + b"\x00" * 122)
            cmd.write_text("root=ubi0:rootfs rw\n")
            mfile = self.tmp / f"map-{tag}.txt"
            mfile.write_text(map_text)
            out = (self.tmp / f"payload-{tag}.bin", self.tmp / f"hdr-{tag}.bin")
            subprocess.run(
                ["python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                 "--zimage", str(zimg), "--dtb", str(dtb),
                 "--overlay", str(ovl), "--cmdline", str(cmd),
                 "--map-file", str(mfile),
                 "--payload-out", str(out[0]), "--hdr-out", str(out[1])],
                check=True, capture_output=True,
            )
            return out

        # A: eb0 marked bad -> v2-only, payload on eb1, header on eb5
        a_pay, a_hdr = pack("a", "0 0 1054 1\n1 1 1054 0\n2 1 1055 0\n3 3 1055 0\n4 1 1056 0\n5 3 1056 0\n")
        # B: all good -> legacy v1 header on eb0 page 0 + v2 header committed on eb5
        b_pay, b_hdr = pack("b", "0 0 1054 0\n1 1 1054 0\n2 1 1055 0\n3 3 1055 0\n4 1 1056 0\n5 3 1056 0\n")

        exe = self.tmp / "sim_stage1"
        subprocess.run(
            [
                "gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                f"-I{STAGE1_DIR}",
                str(sim_c), str(STAGE1_DIR / "sha256.c"),
                "-o", str(exe),
            ],
            check=True,
        )
        r = subprocess.run([str(exe), str(a_pay), str(a_hdr), str(b_pay), str(b_hdr)],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("PASS stage1 host simulation", r.stdout)


class PicoStoreBoundsTests(unittest.TestCase):
    def test_mut_wrap_rejected_cleanly(self):
        """Crafted u32 wrap-around store header (B-L3) must be rejected without segfault."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            c = p / "store_bounds.c"
            c.write_text(
                r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "store.h"

static bool check_item(uint32_t total, uint32_t offset, uint32_t size) {
    if (total < 4096u || total > STORE_MAX_TOTAL) return false;
    if (offset < 4096u || size > total || offset > total - size) return false;
    return true;
}

int main(void) {
    /* Adversarial mut_wrap case: offset + size wraps in u32 */
    assert(!check_item(0x00100000u, 0x00060000u, 0xFFFA5A10u));
    assert(!check_item(0x00100000u, 0xFFFFFFFFu, 1u));
    assert(!check_item(0x00100000u, 4096u, 0x00100000u));
    assert(!check_item(0x00000100u, 4096u, 0u));
    assert(!check_item(STORE_MAX_TOTAL + 4096u, 4096u, 4096u));
    /* Valid boundary */
    assert(check_item(0x00100000u, 4096u, 0x000FF000u));
    puts("PASS store bounds check");
    return 0;
}
"""
            )
            exe = p / "store_bounds"
            subprocess.run(
                ["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", f"-I{PICO_DIR}", str(c), "-o", str(exe)],
                check=True,
            )
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            # Also verify both real firmware files use the non-wrapping check
            for fn in ("p105_uploader.c", "store_test.c"):
                txt = (PICO_DIR / fn).read_text()
                self.assertNotIn("it->offset + it->size > h->total", txt, fn)
                self.assertIn("it->offset > h->total - it->size", txt, fn)


# Test-only overrides so a mutation run can point the same tests at another
# copy of a script/source (e.g. an older commit). Default: this checkout.
SYNC_SCRIPT = Path(os.environ.get("P105_TEST_SYNC_SCRIPT", UI_DIR / "p105-sync"))
THEME_SCRIPT = Path(os.environ.get("P105_TEST_THEME_SCRIPT", UI_DIR / "p105-theme"))
TASKMGR_SRC = Path(os.environ.get("P105_TEST_TASKMGR_SRC", UI_DIR / "p105-taskmgr.c"))


class SyncTests(unittest.TestCase):
    """p105-sync runs on the PC; ssh is replaced by a logger (nothing connects)."""

    def _run_push(self, p, names):
        fake_bin = p / "bin"
        fake_bin.mkdir(exist_ok=True)
        log = p / "ssh.log"
        fake_ssh = fake_bin / "ssh"
        # NUL-separated log so names with newlines survive
        fake_ssh.write_text(f"#!/bin/sh\nprintf '%s\\0' \"$*\" >> '{log}'\ncat >/dev/null\n")
        fake_ssh.chmod(0o755)
        files = p / "files"
        files.mkdir(exist_ok=True)
        paths = []
        for n in names:
            f = files / n
            f.write_text("x")
            paths.append(str(f))
        env = os.environ.copy()
        env["PATH"] = f"{fake_bin}:{env['PATH']}"
        r = subprocess.run([str(SYNC_SCRIPT), "push", *paths], env=env,
                           stdin=subprocess.DEVNULL, capture_output=True, text=True)
        logged = log.read_text().split("\0")[:-1] if log.exists() else []
        return r, env, logged

    def test_push_quoting_and_mime_guard(self):
        """M4 (quote injection) + T-L7 (disguised PostScript rejected before ImageMagick)."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            r, env, logged = self._run_push(p, ["x'; echo INJECTED >&2; : '.txt", "Bob's notes.txt"])
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn("INJECTED", r.stderr)
            self.assertGreaterEqual(len(logged), 3)
            # The remote command must carry the names single-quoted with '\'' escapes
            self.assertIn("cat > '/root/Downloads/x'\\''; echo INJECTED >&2; : '\\''.txt'", logged[1])
            self.assertIn("cat > '/root/Downloads/Bob'\\''s notes.txt'", logged[2])

            # T-L7: PostScript disguised as .jpg must be rejected
            ps_jpg = p / "evil.jpg"
            ps_jpg.write_text("%!PS-Adobe-3.0\nshowpage\n")
            r = subprocess.run([str(SYNC_SCRIPT), "wallpaper", str(ps_jpg)], env=env,
                               stdin=subprocess.DEVNULL, capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("refusing non-raster wallpaper", r.stderr)

    def test_push_names_that_look_like_options(self):
        """TU-L4: names starting with '-', a bare '--' and a trailing newline arrive intact."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            names = ["-rf", "--", "trail\n"]
            r, _, logged = self._run_push(p, names)
            self.assertEqual(r.returncode, 0, r.stderr)
            remote = [c.split("; ", 1)[1] for c in logged if "cat > " in c]
            self.assertEqual(remote, [f"cat > '/root/Downloads/{n}'" for n in names])


class ThemeTests(unittest.TestCase):
    """p105-theme under P105_THEME_ROOT: the real temp-file path, nothing written outside."""

    def _install(self, root, slug, content, wait_s=10.0):
        """Run `p105-theme install SLUG -`, check the temp file exists while stdin is
        still open, then feed CONTENT. Returns (rc, stderr, temp_path)."""
        env = os.environ.copy()
        env["P105_THEME_ROOT"] = str(root)
        proc = subprocess.Popen([str(THEME_SCRIPT), "install", slug, "-"], env=env,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
        tmp = None
        deadline = time.monotonic() + wait_s
        try:
            while time.monotonic() < deadline and proc.poll() is None:
                hits = list(root.glob(f"etc/cascadia/*/themes/.{slug}.tmp.*"))
                if hits:
                    tmp = hits[0]
                    break
                time.sleep(0.02)
            out, err = proc.communicate(content.encode(), timeout=30)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        return proc.returncode, err.decode(errors="replace"), tmp

    @staticmethod
    def _leftovers(root):
        return [q for q in root.rglob("*") if ".tmp." in q.name]

    def test_invalid_toml_removes_temp_file(self):
        """T-L6: the temp file is created, then removed when colors.toml is invalid."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "root"
            rc, err, tmp = self._install(root, "badtheme", "accent = '#123456'\n")
            self.assertIsNotNone(tmp, f"temp file never appeared under {root} (rc={rc}): {err}")
            self.assertEqual(rc, 2, err)
            self.assertIn("invalid colors.toml", err)
            self.assertFalse(tmp.exists(), f"temp file left behind: {tmp}")
            self.assertEqual(self._leftovers(root), [])
            self.assertEqual(list(root.glob("etc/cascadia/*/themes/badtheme")), [])

    def test_valid_toml_installs_and_removes_temp_file(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "root"
            good = "background = '#112233'\nforeground = '#ddeeff'\naccent = '#336699'\n"
            rc, err, tmp = self._install(root, "goodtheme", good)
            self.assertIsNotNone(tmp, f"temp file never appeared under {root} (rc={rc}): {err}")
            self.assertEqual(rc, 0, err)
            self.assertFalse(tmp.exists())
            self.assertEqual(self._leftovers(root), [])
            final = list(root.glob("etc/cascadia/*/themes/goodtheme/colors.toml"))
            self.assertEqual(len(final), 1, final)
            self.assertEqual(final[0].read_text(), good)
            # every directory the script creates lands under the root prefix
            self.assertTrue((root / "root/.config/foot").is_dir())
            self.assertTrue((root / "etc/xdg/fuzzel").is_dir())


# ---- p105-taskmgr: real scan_procs/policy code on a fake /proc ---------------

TM_DRIVER = r"""
#include <assert.h>

/* Every signal the code sends lands here (P105_TASKMGR_TEST): log it and move
 * the fake process to 'T' on SIGSTOP / back to 'S' on SIGCONT. */
static void fake_set_state(pid_t pid, char st)
{
	char path[512], buf[1024];
	FILE *f;
	size_t n;
	char *rp;

	snprintf(path, sizeof(path), PROC_ROOT "/%d/stat", (int)pid);
	f = fopen(path, "r+");
	if (!f)
		return;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = 0;
	rp = strrchr(buf, ')');
	if (rp && rp[1] == ' ') {
		fseek(f, (long)((rp + 2) - buf), SEEK_SET);
		fputc(st, f);
	}
	fclose(f);
}

int taskmgr_test_signal(pid_t pid, int sig)
{
	char st = 0;
	FILE *log = fopen("signals.log", "a");

	if (log) {
		fprintf(log, "%d %d\n", (int)pid, sig);
		fclose(log);
	}
	read_proc_stat(pid, NULL, &st, NULL, NULL, NULL, 0);
	if (sig == SIGSTOP)
		fake_set_state(pid, 'T');
	else if (sig == SIGCONT && (st == 'T' || st == 't'))
		fake_set_state(pid, 'S');
	return 0;
}

static void send_pkt(uint8_t *buf, size_t *blen, uint32_t oid, uint16_t op, const void *pay, size_t plen)
{
	uint32_t sz_op = ((uint32_t)(plen + 8) << 16) | op;
	memcpy(buf + *blen, &oid, 4);
	memcpy(buf + *blen + 4, &sz_op, 4);
	if (plen)
		memcpy(buf + *blen + 8, pay, plen);
	*blen += plen + 8;
}

static int wayland_wrap_test(void)
{
	/* T-L2: wrap-around lengths near UINT32_MAX must never overflow or crash */
	uint8_t buf[512], rxbuf[512];
	size_t blen = 0, rxlen = 0;
	static struct toplevel tls[MAX_TOPLEVELS];
	char focused[128] = "";
	int ftm = 0, fc = 0, uc = 0, sv[2];
	uint32_t tid = 100, wrap_len = 0xfffffffcu, wrap_len2 = 0xffffffffu;
	uint32_t reg_pay[3] = {1, 0xfffffff8u, 1};

	send_pkt(buf, &blen, WL_FTM_ID, 0, &tid, 4);
	send_pkt(buf, &blen, 100, 0, &wrap_len, 4);
	send_pkt(buf, &blen, 100, 1, &wrap_len2, 4);
	send_pkt(buf, &blen, 100, 4, &wrap_len, 4);
	send_pkt(buf, &blen, WL_REGISTRY_ID, 0, reg_pay, sizeof(reg_pay));
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
	assert(write(sv[1], buf, blen) == (ssize_t)blen);
	assert(wl_process_events(sv[0], rxbuf, &rxlen, sizeof(rxbuf), &ftm, tls,
				 focused, sizeof(focused), &fc, &uc) == 0);
	assert(rxlen == 0);
	close(sv[0]);
	close(sv[1]);
	puts("wayland ok");
	return 0;
}

int main(int argc, char **argv)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	char focused[128];
	int np, n;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "cli"))
		return orig_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "wayland"))
		return wayland_wrap_test();
	ensure_run_dir();
	read_focused_file(focused, sizeof(focused));
	if (!strcmp(argv[1], "flags")) {
		np = load_paused(paused, MAX_PAUSED);
		n = scan_procs(procs, MAX_PROCS, focused, paused, np);
		for (int i = 0; i < n; i++)
			printf("%d %d %d %d %d\n", (int)procs[i].pid, procs[i].is_protected,
			       is_gui_session_app(procs, n, i), procs[i].is_focused,
			       procs[i].is_paused);
	} else if (!strcmp(argv[1], "blank")) {
		printf("froze %d\n", freeze_all_for_blank(focused));
	} else if (!strcmp(argv[1], "victim") && argc == 3) {
		np = load_paused(paused, MAX_PAUSED);
		n = scan_procs(procs, MAX_PROCS, focused, paused, np);
		printf("victim %d\n", (int)pick_heaviest_victim(procs, n, atoi(argv[2]),
								 MIN_FREEZE_RSS_KB));
	} else if (!strcmp(argv[1], "freeze") && argc == 4) {
		printf("froze %d\n", freeze_family((pid_t)atoi(argv[2]), atoi(argv[3])));
	} else if (!strcmp(argv[1], "load")) {
		printf("paused %d\n", load_paused(paused, MAX_PAUSED));
	} else if (!strcmp(argv[1], "resume-pressure")) {
		printf("handled %d\n", resume_one_pressure_family(focused, 0));
	} else {
		return 2;
	}
	return 0;
}
"""

FOCUSED = "mpv"
WL_ENV = [b"HOME=/root", b"WAYLAND_DISPLAY=wayland-0", b"XDG_RUNTIME_DIR=/tmp/xdg-0"]
NO_WL_ENV = [b"HOME=/root", b"PATH=/usr/bin:/bin"]
LABWC_START = 1000
# pid, ppid, comm, cmdline, rss_kb, starttime, environ (None = unreadable)
FAKE_TREE = [
    (1, 0, "p105-stage2", ["/bin/sh", "/sbin/p105-stage2"], 600, 1, NO_WL_ENV),
    (2, 0, "kthreadd", [], 0, 1, None),
    (3, 2, "kworker/0:0", [], 0, 2, None),
    # USB-ACM rescue shell (busybox from /run/rescue) and a WAYLAND app under it
    (100, 1, "busybox", ["/run/rescue/busybox", "sh", "/run/rescue/acm"], 300, 50, NO_WL_ENV),
    (101, 100, "sh", ["/run/rescue/bin/sh"], 400, 3000, WL_ENV),
    (102, 101, "vi", ["vi", "/etc/fstab"], 40000, 3010, WL_ENV),
    # dropbear SSH session shell running a big WAYLAND client
    (110, 1, "dropbear", ["/usr/sbin/dropbear", "-R"], 600, 60, NO_WL_ENV),
    (111, 110, "dropbear", ["/usr/sbin/dropbear", "-R"], 700, 3000, NO_WL_ENV),
    (112, 111, "sh", ["-sh"], 500, 3001, WL_ENV),
    (113, 112, "python3", ["python3", "big.py"], 150000, 3002, WL_ENV),
    (120, 1, "udevd", ["udevd", "--daemon"], 1200, 40, NO_WL_ENV),
    # glass-console getty and a login session: never auto-frozen
    (130, 1, "getty", ["/sbin/getty", "-n", "-l", "/run/p105-glass-shell", "38400", "tty0"], 300, 70, NO_WL_ENV),
    (131, 130, "sh", ["/run/p105-glass-shell"], 400, 3000, WL_ENV),
    (132, 131, "htop", ["htop"], 30000, 3001, WL_ENV),
    (135, 1, "login", ["login", "-f", "root"], 500, 80, NO_WL_ENV),
    (136, 135, "nano", ["nano"], 50000, 3000, WL_ENV),
    # PPID-1 processes that must not count as session apps
    (140, 1, "rsyncd", ["rsync", "--daemon"], 60000, 3000, NO_WL_ENV),     # no WAYLAND_DISPLAY
    (141, 1, "oldapp", ["oldapp"], 70000, 500, WL_ENV),                    # started before labwc
    (142, 1, "secretapp", ["secretapp"], 80000, 3000, None),               # environ unreadable
    # the labwc session
    (150, 1, "sh", ["sh", "-c", "dbus-run-session labwc >/tmp/labwc.log 2>&1"], 400, 990, NO_WL_ENV),
    (151, 150, "dbus-run-sessio", ["dbus-run-session", "labwc"], 800, 995, NO_WL_ENV),
    (152, 151, "dbus-daemon", ["dbus-daemon", "--session"], 1500, 996, NO_WL_ENV),
    (153, 151, "labwc", ["labwc"], 30000, LABWC_START, NO_WL_ENV),
    (176, 153, "Xwayland", ["Xwayland", ":0", "-rootless"], 22000, 1100, WL_ENV),
    (160, 1, "seatd", ["seatd", "-g", "seat"], 700, 30, NO_WL_ENV),
    (161, 1, "task-killer", ["task-killer"], 900, 35, NO_WL_ENV),
    (170, 1, "swaybg", ["swaybg", "-m", "fill"], 9000, 1200, WL_ENV),
    (171, 1, "waybar", ["waybar"], 25000, 1201, WL_ENV),
    (172, 1, "wvkbd-mobintl", ["wvkbd-mobintl", "--hidden"], 6000, 1202, WL_ENV),
    (174, 1, "p105-taskmgr", ["p105-taskmgr", "daemon"], 300, 1203, WL_ENV),
    (175, 1, "p105-osk-auto", ["p105-osk-auto"], 300, 1204, WL_ENV),
    # apps labwc/p105-menu started with setsid: reparented to PID 1
    (180, 1, "foot", ["foot"], 14000, 2000, WL_ENV),
    (181, 180, "ash", ["/bin/ash"], 800, 2001, WL_ENV),
    (182, 181, "mpv", ["mpv", "clip.mp4"], 90000, 2002, WL_ENV),            # focused
    (190, 1, "firefox", ["/usr/lib/firefox/firefox"], 110000, 2100, WL_ENV),
    (191, 190, "Isolated Web Co", ["firefox", "-contentproc", "1"], 60000, 2101, WL_ENV),
    (192, 190, "Isolated Web Co", ["firefox", "-contentproc", "2"], 45000, 2102, WL_ENV),
    (193, 190, "Socket Process", ["firefox", "-contentproc", "socket"], 8000, 2103, WL_ENV),
    (200, 1, "pcmanfm", ["pcmanfm"], 13000, 2200, WL_ENV),
    # still under p105-menu (not yet orphaned): left alone
    (210, 1, "p105-menu", ["/bin/sh", "/usr/local/bin/p105-menu"], 500, 2300, WL_ENV),
    (211, 210, "foot", ["foot"], 14000, 2301, WL_ENV),
    # a direct labwc child (labwc-descendant rule, no environ needed)
    (220, 153, "imv", ["imv", "pic.png"], 20000, 2400, None),
]
SESSION_APPS = {180, 181, 182, 190, 191, 192, 193, 200, 220}
FIREFOX = [190, 191, 192, 193]


def build_fake_proc(root: Path, avail_kb=80000):
    proc = root / "proc"
    proc.mkdir(parents=True)
    for pid, ppid, comm, cmd, rss_kb, start, environ in FAKE_TREE:
        d = proc / str(pid)
        d.mkdir()
        fields = ["S", str(ppid)] + ["0"] * 17 + [str(start), "1000000", str(rss_kb // 4)] + ["0"] * 28
        (d / "stat").write_text("%d (%s) %s\n" % (pid, comm, " ".join(fields)))
        (d / "cmdline").write_bytes(b"".join(a.encode() + b"\0" for a in cmd))
        sigcgt = "0000fffe00014a07" if comm == "waybar" else "0000000000000000"
        (d / "status").write_text("Name:\t%s\nPPid:\t%d\nSigCgt:\t%s\n" % (comm, ppid, sigcgt))
        if environ is not None:
            (d / "environ").write_bytes(b"\0".join(environ) + b"\0")
    (proc / "meminfo").write_text(
        "MemTotal:         488448 kB\nMemFree:           20000 kB\n"
        f"MemAvailable:      {avail_kb} kB\nSwapTotal:        262140 kB\nSwapFree:          100000 kB\n")
    run = root / "run"
    run.mkdir()
    (run / "focused").write_text(FOCUSED)
    return proc


def fake_state(root: Path, pid: int) -> str:
    txt = (root / "proc" / str(pid) / "stat").read_text()
    return txt[txt.rindex(")") + 2]


def set_fake_state(root: Path, pid: int, st: str):
    f = root / "proc" / str(pid) / "stat"
    txt = f.read_text()
    i = txt.rindex(")") + 2
    f.write_text(txt[:i] + st + txt[i + 1:])


def signals(root: Path, sig: int):
    log = root / "signals.log"
    if not log.exists():
        return []
    out = []
    for line in log.read_text().split("\n"):
        if line:
            pid, s = map(int, line.split())
            if s == sig:
                out.append(pid)
    return out


class TaskmgrTests(unittest.TestCase):
    """Drives the real scan_procs/policy code of p105-taskmgr.c on a fake /proc.

    Built with -DP105_TASKMGR_TEST: every signal goes to a logging hook that only
    edits the fake tree, so nothing on the host is ever signalled."""

    @classmethod
    def setUpClass(cls):
        cls.td = tempfile.TemporaryDirectory()
        build = Path(cls.td.name)
        src = TASKMGR_SRC.read_text()
        src_lib = re.sub(r"\bint main\(int argc, char \*\*argv\)",
                         "static int orig_main(int argc, char **argv)", src)
        driver = build / "tm_driver.c"
        driver.write_text(src_lib + TM_DRIVER)
        cls.exe = build / "tm_driver"
        subprocess.run(
            ["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Wshadow", "-Wformat=2",
             "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-DP105_TASKMGR_TEST", '-DPROC_ROOT="proc"', '-DRUN_DIR="run"',
             '-DBL_POWER_PATH="run/bl_power"',
             str(driver), "-o", str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls.td.cleanup()

    def setUp(self):
        self._td = tempfile.TemporaryDirectory()
        self.root = Path(self._td.name)
        build_fake_proc(self.root)

    def tearDown(self):
        self._td.cleanup()

    def tm(self, *args, check=True, timeout=60):
        env = os.environ.copy()
        env.update({"WAYLAND_DISPLAY": "p105-test-no-such-socket",
                    "XDG_RUNTIME_DIR": str(self.root / "run")})
        r = subprocess.run([str(self.exe), *args], cwd=self.root, env=env,
                           capture_output=True, text=True, timeout=timeout)
        if check:
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r

    def paused_file(self):
        f = self.root / "run" / "paused"
        rows = {}
        if f.exists():
            for line in f.read_text().splitlines():
                pid, _st, reason = line.split()[:3]
                rows[int(pid)] = int(reason)
        return rows

    def test_wayland_parser_wraparound(self):
        """T-L2: hostile length fields under ASan/UBSan."""
        self.assertIn("wayland ok", self.tm("wayland").stdout)

    def test_session_allow_list(self):
        """TU-M1: setsid-orphaned apps (PPID 1 + WAYLAND_DISPLAY) are session apps;
        rescue/getty/login/dropbear trees, pre-labwc and env-less processes are not."""
        flags = {}
        for line in self.tm("flags").stdout.splitlines():
            pid, prot, sess, foc, _paused = map(int, line.split())
            flags[pid] = (prot, sess, foc)
        got = {pid for pid, (_p, sess, _f) in flags.items() if sess}
        self.assertEqual(got, SESSION_APPS)
        self.assertEqual(flags[182][2], 1, "mpv should be the focused app")

    def test_pause_bg_skips_focused_family_and_non_session(self):
        r = self.tm("cli", "pause-bg")
        self.assertIn("paused 3 background app(s)", r.stdout)
        self.assertEqual(sorted(signals(self.root, 19)), sorted(FIREFOX + [200, 220]))
        for pid in (180, 181, 182, 102, 113, 132, 136, 140, 141, 142, 211):
            self.assertEqual(fake_state(self.root, pid), "S", pid)
        self.assertEqual(set(self.paused_file().values()), {0})

    def test_blank_freezes_session_apps_only(self):
        r = self.tm("blank")
        self.assertIn("froze 4", r.stdout)
        self.assertEqual(set(signals(self.root, 19)), SESSION_APPS)
        self.assertEqual(set(self.paused_file()), SESSION_APPS)
        self.assertEqual(set(self.paused_file().values()), {3})

    def test_critical_victim_and_freeze(self):
        r = self.tm("victim", "0")
        self.assertIn("victim 190", r.stdout)          # firefox family, not focused mpv
        self.tm("freeze", "190", "1")
        self.assertEqual(self.paused_file(), {pid: 1 for pid in FIREFOX})
        # next CRITICAL tick: firefox is paused, foot/mpv hold focus -> the 20 MiB imv
        self.assertIn("victim 220", self.tm("victim", "0").stdout)

    def test_paused_list_drops_running_processes(self):
        """TU-L1: entries survive only while the process is stopped (T/t, or D)."""
        self.tm("freeze", "190", "1")
        self.assertIn("paused 4", self.tm("load").stdout)
        for pid in FIREFOX:                 # someone else sent SIGCONT
            set_fake_state(self.root, pid, "S")
        set_fake_state(self.root, 191, "D")  # one still in uninterruptible I/O
        self.assertIn("paused 1", self.tm("load").stdout)
        # the running firefox can be picked again by the CRITICAL picker
        self.assertIn("victim 190", self.tm("victim", "0").stdout)

    def test_pressure_resume_keeps_manual_pauses(self):
        """TU-L5: auto-resume thaws only what was frozen for pressure."""
        self.tm("cli", "pause", "192")        # the user pauses one firefox process
        self.assertEqual(self.paused_file(), {192: 0})
        self.tm("freeze", "190", "1")         # then memory pressure freezes the family
        self.assertEqual(self.paused_file(), {190: 1, 191: 1, 192: 0, 193: 1})
        self.assertIn("handled 1", self.tm("resume-pressure").stdout)
        self.assertEqual(sorted(signals(self.root, 18)), [190, 191, 193])
        self.assertEqual(fake_state(self.root, 192), "T")
        self.assertEqual(self.paused_file(), {192: 0})
        self.assertIn("handled 0", self.tm("resume-pressure").stdout)

    def test_daemon_single_instance_and_startup_thaw(self):
        """A second daemon exits before touching anything; the first one thaws
        stale non-manual entries at startup and on exit."""
        run = self.root / "run"
        set_fake_state(self.root, 200, "T")
        set_fake_state(self.root, 190, "T")
        (run / "paused").write_text("200 2200 1 pcmanfm\n190 2100 0 firefox\n")
        env = os.environ.copy()
        env.update({"WAYLAND_DISPLAY": "p105-test-no-such-socket", "XDG_RUNTIME_DIR": str(run)})
        a = subprocess.Popen([str(self.exe), "cli", "daemon"], cwd=self.root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                pidf = run / "daemon.pid"
                if pidf.exists() and pidf.read_text().strip() == str(a.pid) and signals(self.root, 18):
                    break
                time.sleep(0.05)
            self.assertEqual(signals(self.root, 18), [200], "startup thaw of the pressure entry")
            self.assertEqual(fake_state(self.root, 190), "T", "manual pause must stay")
            # a stale pressure entry again, then a second daemon
            set_fake_state(self.root, 200, "T")
            (run / "paused").write_text("200 2200 1 pcmanfm\n190 2100 0 firefox\n")
            try:
                b = self.tm("cli", "daemon", check=False, timeout=15)
            except subprocess.TimeoutExpired:
                self.fail("a second daemon kept running next to the first one")
            self.assertEqual(b.returncode, 1, b.stdout + b.stderr)
            self.assertIn("another daemon is already running (pid %d)" % a.pid, b.stderr)
            self.assertEqual(signals(self.root, 18), [200], "second daemon must not thaw")
            self.assertEqual(fake_state(self.root, 200), "T")
        finally:
            a.terminate()
            out, err = a.communicate(timeout=30)
        self.assertEqual(a.returncode, 0, err)
        self.assertEqual(signals(self.root, 18), [200, 200], "exit thaw of the pressure entry")
        self.assertEqual(fake_state(self.root, 190), "T")
        self.assertEqual((run / "daemon.pid").read_text(), "")


if __name__ == "__main__":
    unittest.main()
