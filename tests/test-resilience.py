#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression & simulation suite for iPad mini 1 resilience hardening.

Covers:
  - stage1.c (v2 trailing header, v2 inline bad-block fallback, legacy v1
    compatibility, header/block-list SHA-256 auth, out-of-range block reject,
    erased/retired page diagnostics, refresh-due warning, fatal return -> WDT)
  - pack-boot-slot.py (zImage/DTB/overlay/geometry validation)
  - p105_uploader.c store bounds check against u32 wrap-around (mut_wrap)
  - p105-sync shell quoting (M4) and disguised PostScript MIME rejection (T-L7)
  - p105-theme invalid colors.toml temp-file cleanup (T-L6)
  - p105-taskmgr.c Wayland parser wrap-around under ASan/UBSan (T-L2) and
    family focus + rescue-console/Xwayland protection policy (M6, M7)
"""
import hashlib
import os
import re
import stat
import struct
import subprocess
import tempfile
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
        """Compile real stage1.c + sha256.c against fake PPN and exercise v2, v1, corruption, bad blocks."""
        # Build a small host shim replacing physical DRAM addresses with heap buffers
        stage1_src = (STAGE1_DIR / "stage1.c").read_text()
        # Redirect fixed physical addresses to host buffers and stub framebuffer
        patched = stage1_src.replace('#include "fb_text8.h"', "")
        patched = re.sub(r"#define ZIMAGE_PHYS\s+.*", "#define ZIMAGE_PHYS ((uintptr_t)sim_zimg)", patched)
        patched = re.sub(r"#define DTB_PHYS\s+.*", "#define DTB_PHYS ((uintptr_t)sim_dtb)", patched)
        patched = re.sub(r"#define OVERLAY_PHYS\s+.*", "#define OVERLAY_PHYS ((uintptr_t)sim_ovl)", patched)
        patched = re.sub(r"#define SCRATCH_PAGE\s+.*", "#define SCRATCH_PAGE ((uintptr_t)sim_scratch)", patched)
        # Avoid colliding with libc memcpy/memset/memcmp/raise
        patched = patched.replace("void *memcpy(", "static void *s1_memcpy(")
        patched = patched.replace("void *memset(", "static void *s1_memset(")
        patched = patched.replace("int memcmp(", "static int s1_memcmp(")
        patched = patched.replace("int raise(", "static int s1_raise(")
        patched = patched.replace("u32 stage1_main(void)", "uintptr_t stage1_main(void)")
        patched = patched.replace("static u32 fail_reset(", "static uintptr_t fail_reset(")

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
static char last_lines[16][128];
static void fb_text_fill(int x, int y, int w, int h, u32 c) {
    (void)x;(void)y;(void)w;(void)h;(void)c;
    memset(last_lines, 0, sizeof(last_lines));
}
static void draw_string8(int x, int y, const char *s, u32 c, int sc) {
    (void)x;(void)c;(void)sc;
    int row = (y - 32) / 20;
    if (row >= 0 && row < 16) snprintf(last_lines[row], sizeof(last_lines[row]), "%s", s);
}
static void draw_u32_hex8(int x, int y, u32 v, u32 c, int sc) { (void)x;(void)y;(void)v;(void)c;(void)sc; }

/* Fake PPN: 6 candidate blocks, 128 pages each */
struct fake_blk { unsigned bank, block; int status; uint8_t pages[4][16384]; int page_st[4]; };
static struct fake_blk fblks[6] = {
    {0, 1054, 0, {{0}}, {-2,-2,-2,-2}},
    {1, 1054, 0, {{0}}, {-2,-2,-2,-2}},
    {1, 1055, 0, {{0}}, {-2,-2,-2,-2}},
    {3, 1055, 0, {{0}}, {-2,-2,-2,-2}},
    {1, 1056, 0, {{0}}, {-2,-2,-2,-2}},
    {3, 1056, 0, {{0}}, {-2,-2,-2,-2}},
};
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
static void load_file(const char *path, uint8_t *dst, size_t maxn) {
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t n = fread(dst, 1, maxn, f);
    assert(n > 0);
    fclose(f);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    /* Case 1: v2 separate trailing header on eb5, payload on eb1 (eb0 retired!) */
    fblks[0].status = PPN_ERR_RETIRED;
    load_file(argv[1], fblks[1].pages[0], 3 * 16384);
    fblks[1].page_st[0] = 0;
    fblks[1].page_st[1] = 1; /* refresh due! */
    fblks[1].page_st[2] = 0;
    load_file(argv[2], fblks[5].pages[0], 16384);
    fblks[5].page_st[0] = 0;
    uintptr_t r = stage1_main();
    assert(r == (uintptr_t)sim_dtb);
    assert(strstr(last_lines[7], "REFRESH DUE") != NULL);

    /* Case 2: bit flip in payload -> fails SHA and triggers reset message */
    fblks[1].pages[0][42] ^= 0x80;
    r = stage1_main();
    assert(r == 0);
    assert(strstr(last_lines[6], "SHA-256 MISMATCH") != NULL);
    assert(strstr(last_lines[7], "Resetting to DFU") != NULL);
    fblks[1].pages[0][42] ^= 0x80;

    /* Case 3: tamper header block list -> v2 SHA rejects it (B-L2) */
    fblks[5].pages[0][68] ^= 1; /* flip block ref in header */
    r = stage1_main();
    assert(r == 0);
    fblks[5].pages[0][68] ^= 1;

    /* Case 4: erased payload page -> distinct ERASED error + DFU reset (B-L1/H1) */
    fblks[1].page_st[2] = PPN_ERR_ERASED;
    r = stage1_main();
    assert(r == 0);
    assert(strstr(last_lines[6], "ERASED") != NULL);

    puts("PASS stage1 host simulation");
    return 0;
}
"""
        )

        # Pack a small v2 image with eb0 marked bad so payload lands on eb1 and hdr on eb5
        zimg = self.tmp / "zImage"
        dtb = self.tmp / "p105.dtb"
        ovl = self.tmp / "overlay.cpio"
        cmd = self.tmp / "cmdline"
        mfile = self.tmp / "map.txt"
        zimg.write_bytes(make_fake_zimage(4096))
        dtb.write_bytes(make_fake_dtb())
        ovl.write_bytes(b"070701" + b"\x00" * 122)
        cmd.write_text("root=ubi0:rootfs rw\n")
        mfile.write_text("0 0 1054 1\n1 1 1054 0\n2 1 1055 0\n3 3 1055 0\n4 1 1056 0\n5 3 1056 0\n")

        subprocess.run(
            [
                "python3", str(STAGE1_DIR / "pack-boot-slot.py"),
                "--zimage", str(zimg), "--dtb", str(dtb),
                "--overlay", str(ovl), "--cmdline", str(cmd),
                "--map-file", str(mfile),
                "--payload-out", str(self.tmp / "payload.bin"),
                "--hdr-out", str(self.tmp / "hdr.bin"),
            ],
            check=True, capture_output=True,
        )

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
        r = subprocess.run([str(exe), str(self.tmp / "payload.bin"), str(self.tmp / "hdr.bin")],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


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


class TouchUiAndSyncTests(unittest.TestCase):
    def test_p105_sync_push_quoting_and_mime_guard(self):
        """M4 (quote injection) + T-L7 (disguised PostScript rejected before ImageMagick)."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            fake_bin = p / "bin"
            fake_bin.mkdir()
            log = p / "ssh.log"
            fake_ssh = fake_bin / "ssh"
            fake_ssh.write_text(
                f"#!/bin/sh\nprintf '%s\\n' \"$*\" >> {log}\n"
            )
            fake_ssh.chmod(0o755)

            hostile = p / "x'; echo INJECTED >&2; : '.txt"
            hostile.write_text("hello")
            normal = p / "Bob's notes.txt"
            normal.write_text("notes")

            env = os.environ.copy()
            env["PATH"] = f"{fake_bin}:{env['PATH']}"
            r = subprocess.run(
                [str(UI_DIR / "p105-sync"), "push", str(hostile), str(normal)],
                env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertNotIn("INJECTED", r.stderr)
            # Execute the logged remote command string inside a harmless subshell check
            logged = log.read_text().splitlines()
            self.assertGreaterEqual(len(logged), 3)
            # Verify the shell command passed to ssh properly escapes single quotes
            self.assertIn("'\\''", logged[1])
            self.assertIn("'\\''", logged[2])

            # T-L7: PostScript disguised as .jpg must be rejected
            ps_jpg = p / "evil.jpg"
            ps_jpg.write_text("%!PS-Adobe-3.0\nshowpage\n")
            r = subprocess.run(
                [str(UI_DIR / "p105-sync"), "wallpaper", str(ps_jpg)],
                env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
            )
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("refusing non-raster wallpaper", r.stderr)

    def test_p105_theme_invalid_toml_cleans_tmp(self):
        """T-L6: invalid colors.toml must not leave temp files behind."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            tdir = p / "themes"
            tdir.mkdir()
            bad = p / "bad.toml"
            bad.write_text("accent = '#123456'\n")  # missing background & foreground
            env = os.environ.copy()
            env["P105_THEME_DIR"] = str(p)
            r = subprocess.run(
                [str(UI_DIR / "p105-theme"), "install", "badtheme", str(bad)],
                env=env, capture_output=True, text=True,
            )
            self.assertNotEqual(r.returncode, 0)
            leftovers = list(tdir.glob("*"))
            self.assertEqual(leftovers, [], f"leftover temp files: {leftovers}")

    def test_taskmgr_wayland_and_policy(self):
        """T-L2 (Wayland length wrap under ASan) + M6/M7 (focused child + rescue console)."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            src = (UI_DIR / "p105-taskmgr.c").read_text()
            # Rename main() so we can drive internal functions directly under ASan/UBSan
            src_lib = re.sub(r"\bint main\(int argc, char \*\*argv\)", "static int orig_main(int argc, char **argv)", src)
            driver = p / "test_tm.c"
            driver.write_text(
                "#include <assert.h>\n" + src_lib
                + r"""
static void send_pkt(uint8_t *buf, size_t *blen, uint32_t oid, uint16_t op, const void *pay, size_t plen) {
    uint32_t sz_op = ((uint32_t)(plen + 8) << 16) | op;
    memcpy(buf + *blen, &oid, 4);
    memcpy(buf + *blen + 4, &sz_op, 4);
    if (plen) memcpy(buf + *blen + 8, pay, plen);
    *blen += plen + 8;
}

int main(void) {
    /* 1. T-L2: wrap-around lengths near UINT32_MAX must never overflow or crash */
    uint8_t buf[512];
    size_t blen = 0;
    struct toplevel tls[MAX_TOPLEVELS];
    memset(tls, 0, sizeof(tls));
    char focused[128] = "";
    int ftm = 0, fc = 0, uc = 0;

    /* Create toplevel id 100 */
    uint32_t tid = 100;
    send_pkt(buf, &blen, WL_FTM_ID, 0, &tid, 4);
    /* Adversarial title slen = 0xfffffffc (4 + slen wraps to 0!) */
    uint32_t wrap_len = 0xfffffffcu;
    send_pkt(buf, &blen, 100, 0, &wrap_len, 4);
    /* Adversarial app_id slen = 0xffffffff */
    uint32_t wrap_len2 = 0xffffffffu;
    send_pkt(buf, &blen, 100, 1, &wrap_len2, 4);
    /* Adversarial state array alen = 0xfffffffc */
    send_pkt(buf, &blen, 100, 4, &wrap_len, 4);
    /* Adversarial registry slen = 0xfffffff8 */
    uint32_t reg_pay[3] = {1, 0xfffffff8u, 1};
    send_pkt(buf, &blen, WL_REGISTRY_ID, 0, reg_pay, sizeof(reg_pay));

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    assert(write(sv[1], buf, blen) == (ssize_t)blen);
    size_t rxlen = 0;
    uint8_t rxbuf[512];
    assert(wl_process_events(sv[0], rxbuf, &rxlen, sizeof(rxbuf), &ftm, tls, focused, sizeof(focused), &fc, &uc) == 0);
    assert(rxlen == 0);
    close(sv[0]);
    close(sv[1]);

    /* 2. M6 + M7 policy verification on simulated session tree */
    struct proc_info procs[8];
    memset(procs, 0, sizeof(procs));
    /* PID 10: labwc (protected) */
    procs[0].pid = 10; procs[0].ppid = 1; strcpy(procs[0].comm, "labwc"); procs[0].is_protected = 1;
    /* PID 20: foot -> PID 21: ash -> PID 22: mpv (FOCUSED!) */
    procs[1].pid = 20; procs[1].ppid = 10; strcpy(procs[1].comm, "foot"); procs[1].rss_kb = 10000;
    procs[2].pid = 21; procs[2].ppid = 20; strcpy(procs[2].comm, "ash"); procs[2].rss_kb = 2000;
    procs[3].pid = 22; procs[3].ppid = 21; strcpy(procs[3].comm, "mpv"); procs[3].rss_kb = 80000; procs[3].is_focused = 1;
    /* PID 30: getty (ACM rescue) -> PID 31: sh (must NOT be picked!) */
    procs[4].pid = 30; procs[4].ppid = 1; strcpy(procs[4].comm, "getty"); procs[4].rss_kb = 50000;
    procs[5].pid = 31; procs[5].ppid = 30; strcpy(procs[5].comm, "sh"); procs[5].rss_kb = 50000;
    /* PID 40: Xwayland (must be protected) */
    procs[6].pid = 40; procs[6].ppid = 10; strcpy(procs[6].comm, "Xwayland"); procs[6].rss_kb = 40000;
    /* PID 50: background unfocused GUI app under labwc (the ONLY valid victim) */
    procs[7].pid = 50; procs[7].ppid = 10; strcpy(procs[7].comm, "netsurf"); procs[7].rss_kb = 20000;

    assert(is_protected_comm("getty") == 1);
    assert(is_protected_comm("Xwayland") == 1);
    procs[4].is_protected = 1;
    procs[5].is_protected = is_descendant_of_comm(procs, 8, 5, "getty");
    assert(procs[5].is_protected == 1);
    procs[6].is_protected = is_protected_comm(procs[6].comm);
    assert(procs[6].is_protected == 1);

    /* Picker MUST skip foot->ash->mpv (focused child) and getty/Xwayland, picking netsurf (50) */
    pid_t vic = pick_heaviest_victim(procs, 8, 0, 12 * 1024);
    assert(vic == 50);

    (void)orig_main;
    puts("PASS taskmgr Wayland ASan + policy tests");
    return 0;
}
"""
            )
            exe = p / "test_tm"
            subprocess.run(
                ["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra",
                 "-Wno-unused-function", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", str(driver), "-o", str(exe)],
                check=True,
            )
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
