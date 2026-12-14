#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
tests/mutate.py - prove the tests have teeth.

Equivalent mutations found and dropped: removing the first-child key fix in
ws_close() or the range extension after absorbing a sibling only costs extra
work (routing clamps to child 0 and re-descends), so neither changes results.

Each mutation re-introduces one bug that the design rules exist to prevent
(ordering, CRC, accounting, crash-closing, ...). The suite is rebuilt on a
scratch copy of the sources with the mutation applied and must FAIL. A
mutation the suite does not catch is a hole in the tests.

usage: tests/mutate.py [name ...]     (default: all)
"""
import os, shutil, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRCS = ["ftl_delta.c", "ftl_btree.c", "ftl_meta.c", "ftl_io.c", "ftl_sim.c",
        "user/kcompat.c", "tests/ftl_test.c"]
TESTS = ["basic", "splits", "random_small", "torn_tail", "reuse_before_sync",
         "stale_log_page", "torn_contents", "bad_blocks", "wedged_erase", "gc_fill", "crash_sweep_small", "crash_long_spp1"]

# name: (file, old, new, what it breaks)
MUTATIONS = {
    "gc-erase-before-log-sync": ("ftl_meta.c",
        "\t/* the remaps must be durable before the block can be erased */\n\tret = ftl_log_sync(ftl);",
        "\tret = 0;",
        "GC frees a block before the remap entries are durable"),
    "release-empty-without-sync": ("ftl_meta.c",
        "\t\tif (ftl->bi[victim].kind == FTL_BK_DATA) {\n\t\t\tret = ftl_log_sync(ftl);",
        "\t\tif (0) {\n\t\t\tret = ftl_log_sync(ftl);",
        "an emptied data block is freed before its trims/overwrites are durable"),
    "replay-ignores-crc": ("ftl_meta.c",
        "\treturn get_unaligned_le32(pg + FTL_H_CRC) == page_crc(ftl, pg);",
        "\treturn true;",
        "torn pages are trusted"),
    "replay-ignores-seq": ("ftl_delta.c",
        "\t\tif (get_unaligned_le64(p + FTL_H_SEQ) != seq ||\n\t\t    get_unaligned_le32(p + FTL_H_W0) != prev)\n\t\t\tbreak;",
        "",
        "stale log pages from an earlier life of a block are replayed"),
    "map-before-program": ("ftl_io.c",
        "\t\tret = ftl_nand_prog(ftl, page, s->buf);\n\t\tif (ret >= 0)\n\t\t\tbreak;",
        "\t\tret = 0;\n\t\tbreak;",
        "mappings are logged for data that never reached flash"),
    "flush-skips-log-sync": ("ftl_io.c",
        "\treturn ftl_log_sync(ftl);\n}\n\n/*\n * Background work",
        "\treturn 0;\n}\n\n/*\n * Background work",
        "REQ_PREFLUSH does not make the log durable"),
    "superblock-before-ec": ("ftl_meta.c",
        "\tret = write_ec_pages(ftl, seq);\n\tif (ret)\n\t\tgoto fail;\n\tret = write_super(ftl, seq);",
        "\tret = write_super(ftl, seq);\n\tif (ret)\n\t\tgoto fail;\n\tret = write_ec_pages(ftl, seq);",
        "superblock names EC pages that are not written yet"),
    "no-anchor-switch-after-mount": ("ftl_meta.c",
        "\tftl->sb_next_page = g->ppb;\t/* next commit erases and uses the other */",
        "\tftl->sb_next_page = ftl_ppa_page(ftl, ftl->sb_ppa) % g->ppb + 1;",
        "superblocks are appended behind a possibly torn page"),
    "reuse-log-tail-after-mount": ("ftl_meta.c",
        "\t/* new log after the replayed one; tail block may hold a torn page */\n\tret = ftl_log_open_fresh(ftl);\n\tif (ret)\n\t\treturn ret;",
        "\tftl->log.cur_blk = ftl_ppa_page(ftl, tail) / g->ppb;\n\tftl->log.next_page = ftl_ppa_page(ftl, tail) % g->ppb + (ftl->stats.replayed ? 1 : 0);\n\tftl->log.next_blk = next_blk;",
        "log appended behind a possibly torn page"),
    "no-valid-dec": ("ftl_delta.c",
        "\tif (old != FTL_PPA_NONE)\n\t\tftl_valid_dec(ftl, old);",
        "",
        "live-sector counts drift (GC would trust wrong numbers)"),
    # GC checks liveness twice (when it reads a sector and again when the copy
    # is programmed); each check alone masks the other, so mutate both.
    "gc-no-liveness-checks": ("ftl_meta.c",
        "\t\t\tif (cur != ppa)\n\t\t\t\tcontinue;\t/* overwritten or trimmed since */",
        "",
        "GC resurrects overwritten or trimmed data",
        ("ftl_io.c", "\t\t\tif (cur != s->slot[i].old_ppa)\n\t\t\t\tcontinue;", "")),
    "erase-fail-marks-at-once": ("ftl_meta.c",
        "\t\t\tsuspect[failures++] = best;\n",
        "\t\t\tsuspect[failures++] = best;\n\t\t\tblk_mark_bad(ftl, best);\n",
        "a wedged controller turns good blocks bad for good"),
    "erase-fail-never-marked": ("ftl_meta.c",
        "\t\tfor (i = 0; i < failures; i++)\n\t\t\tblk_mark_bad(ftl, suspect[i]);\n",
        "",
        "a block whose erase failed stays in use"),
    "summary-ignored-lba-check": ("ftl_io.c",
        "\t\ts->p2l[idx] = lba;",
        "\t\ts->p2l[idx] = (lba + 1) % ftl->user_sectors;",
        "wrong reverse map: GC must still not move the wrong data"),
}


def run(cmd, cwd, timeout):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=timeout, text=True)
    return p.returncode, p.stdout


def main():
    names = sys.argv[1:] or list(MUTATIONS)
    results = []
    base = tempfile.mkdtemp(prefix="cowftl-mut-", dir=os.environ.get("TMPDIR"))
    try:
        for name in names:
            f, old, new, what, *more = MUTATIONS[name]
            d = os.path.join(base, name)
            shutil.copytree(ROOT, d, ignore=shutil.ignore_patterns(
                ".git", "build", "*.o", "*.ko", "*.mod*", ".*.cmd"))
            path = os.path.join(d, f)
            src = open(path).read()
            if src.count(old) != 1:
                results.append((name, "STALE", "mutation anchor not found once"))
                continue
            open(path, "w").write(src.replace(old, new))
            for f2, old2, new2 in more:
                p2 = os.path.join(d, f2)
                src2 = open(p2).read()
                assert src2.count(old2) == 1, name
                open(p2, "w").write(src2.replace(old2, new2))
            rc, out = run(["cc", "-std=gnu11", "-O2", "-g", "-I.", "-o", "t"] + SRCS, d, 300)
            if rc:
                results.append((name, "NOBUILD", out[-300:]))
                continue
            t0 = time.time()
            try:
                rc, out = run(["./t"] + TESTS, d, 900)
            except subprocess.TimeoutExpired:
                rc, out = 124, "timeout"
            failed = [l.split()[3] for l in out.splitlines() if l.startswith("[ FAIL ]")]
            status = "CAUGHT" if rc != 0 else "MISSED"
            results.append((name, status, ",".join(failed) or out[-200:].replace("\n", " ")))
            print(f"{name:32} {status:7} {time.time() - t0:6.1f}s  {what}", flush=True)
            if failed:
                print(f"{'':32} failed: {', '.join(failed)}", flush=True)
    finally:
        shutil.rmtree(base, ignore_errors=True)
    missed = [r for r in results if r[1] != "CAUGHT"]
    print(f"\n{len(results) - len(missed)}/{len(results)} mutations caught")
    for r in missed:
        print("NOT CAUGHT:", r)
    return 1 if missed else 0


if __name__ == "__main__":
    sys.exit(main())
