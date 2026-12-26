#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Regression test for m1n1-stage1/update-boot-slot.sh (+ pack-boot-slot.py, stage1.c).

The REAL update-boot-slot.sh runs unmodified in a bubblewrap sandbox:
  - shell and tools = BusyBox (ash, dd, sha256sum, awk, flock, mktemp ...), as on the iPad;
  - nandwrite = mock that accepts exactly BusyBox 1.37's options ("nandwrite [-np] [-s ADDR]
    MTD_DEVICE [FILE]"; anything else = usage error, exit 1), skips bad blocks and programs
    NAND the way NAND does (new = old AND data);
  - flash_erase = mock of mtd-utils flash_erase ([-jNqu] MTD_DEVICE START COUNT; anything
    else = error, exit 1);
  - fake /sys/module/apple_ftl/parameters and /sys/class/mtd, /dev/mtd1 = 12 MiB file;
  - faults injected per NAND operation (global op number, 1-based): fail, partial-fail,
    short, bitflip, cut (power cut mid-op), cutbefore (power cut before the op), term
    (SIGTERM to the shell).
Then the resulting /dev/mtd1 is booted by the REAL stage1_main() built for the host
(tests/boot-slot-sim/: fake PPN reader with the current ppn_ro.c status semantics).
If git history is available, the v1-only stage1 of 4c5715d (= Pico firmware older than
2026-12-13) is also run, for information ("old" column).

Operation order in a normal run (6 good blocks, "separate" layout):
  op1 erase eb5 (header block) | op2-6 erase eb0-4 | op7-11 write eb0-4 (eb0 page 0 = v1
  header) | op12 write the v2 header to eb5.  The retry repeats this as op13-24.
"previous" slot = kernel B written by a clean run first; every scenario updates it to A.

Expected results (next boot = what the NEW stage1 does with the resulting NAND):
  scenario                     exit  report printed by the updater           next boot
  ok                           0     OK ... verified bit-exact                 A
  prepare-prevB (setup)        0     OK                                        B
  mock-rejects-q (f2ab201 sh)  1     "Usage: nandwrite" (the 13 Dec 17:02      PARK
                                     failure on the iPad, reproduced)
  sigterm-mid-write (op9)      143   CRITICAL banner exactly once              PARK
  cut-before-op1, -op2         kill  (power cut: nothing printed)              B
  cut-before-op3 .. -op11      kill                                            PARK (message)
  cut-before-op12              kill                                            A (v1 header)
  cut-mid-op1                  kill                                            B (v1 header)
  cut-mid-op2/7/9/11           kill                                            PARK (message)
  cut-mid-op12                 kill                                            A
  erase-fail-hdr-persistent    1     "will still boot the PREVIOUS kernel"     B
  erase-fail-eb2-persistent    1     CRITICAL                                  PARK
  write-fail-all               1     CRITICAL                                  PARK
  write-partial-fail-eb2       1     CRITICAL                                  PARK
  hdrwrite-fail-persistent     1     "will boot the NEW kernel" (v1 header)    A
  hdr-bitflip-persistent       1     "will boot the NEW kernel"                A (v2 fails SHA -> v1)
  erase-fail-hdr-once          0     retry, OK                                 A
  bitflip-once, short-write    0     retry, OK                                 A
  lock-held                    1     "already running" (nothing touched)       B
  map-other-unit               1     "REFUSING ... not in the list" (0 ops)    B
  bad-eb5-v1-refused           1     "refusing ... no legacy v1 header" (0 ops) B
  bad-eb2-v1-refused           1     same                                      B
  bad-eb5-stale-readable       0     (P105_ALLOW_NO_V1=1) OK                   A (stale eb5 v2 fails SHA)
  bad-eb5-retired-page0        0     (P105_ALLOW_NO_V1=1) OK                   A
  wrong-erasesize              1     refused before erase                      B
  nomap-ok                     0     OK                                        A
  nomap-1bad                   1     refused before erase                      B
  split-same                   0     OK                                        A
  split-old-set, -none-in-set,
  split-too-big                1     "refusing ... mtd_raw" (0 ops)            B
  split-allowed                0     (P105_ALLOW_OTHER_SPLIT=1) OK             A
Every run that is not a power cut must also leave mtd_reserved=0 and an empty /tmp, and a
power cut at ANY op must leave NAND that the new stage1 either boots or refuses with the
"BOOT SLOT UNUSABLE" + DFU instructions screen (never a crash, never a foreign kernel).

Needs: python3 under /usr, bwrap (user namespaces), a C compiler, and a BusyBox:
  $P105_BUSYBOX (host or armhf; for armhf, qemu-arm binfmt and the musl loader in
  $P105_BUSYBOX_LIB or <busybox dir>/../lib), else ../../stage4/realslim-rootfs/bin/busybox
  (the iPad rootfs, if present next to this repo), else `busybox` on PATH.
Without them the NAND scenarios are SKIPPED (exit 0, with a message); the static checks
(stage1/pack block lists, nandwrite options) always run.

Usage: test-update-boot-slot.py [-v] [--script PATH] [--keep] [NAME_SUBSTRING ...]
  --script PATH  run the scenarios against another update-boot-slot.sh (e.g.
                 `git show f2ab201:m1n1-stage1/update-boot-slot.sh > /tmp/old.sh`)
"""
import argparse
import ast
import concurrent.futures
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
STAGE1_DIR = REPO / "m1n1-stage1"
SIM_DIR = REPO / "tests" / "boot-slot-sim"
SCRIPT = STAGE1_DIR / "update-boot-slot.sh"
PACK = STAGE1_DIR / "pack-boot-slot.py"
OLD_STAGE1_REV = "4c5715d"   # v1-only stage1 (Pico firmware before 2026-12-13)
Q_BUG_REV = "f2ab201"        # updater that passed -q to BusyBox nandwrite

EB = 2 * 1024 * 1024
PG = 16384
MAP_OK = "0 0 1054 0\n1 1 1054 0\n2 1 1055 0\n3 3 1055 0\n4 1 1056 0\n5 3 1056 0\n"
MAP_OTHER = "0 0 1052 0\n1 1 1052 0\n2 1 1053 0\n3 3 1053 0\n4 2 1052 0\n5 2 1053 0\n"

# ----------------------------------------------------------------------------- mocks
MOCK = r'''#!@PYTHON@
"""BusyBox-1.37-strict nandwrite / mtd-utils-strict flash_erase mock on a file 'MTD'."""
import getopt, os, signal, sys

EB = 2 * 1024 * 1024
PG = 16384
ST = "/run/mock"
NW_USAGE = ("BusyBox v1.37.0 multi-call binary.\n\nUsage: nandwrite [-np] [-s ADDR] MTD_DEVICE [FILE]\n\n"
            "Write to MTD_DEVICE\n\n\t-n\tWrite without ecc\n\t-p\tPad to page size\n\t-s ADDR\tStart address\n")


def nxt():
    p = f"{ST}/opcount"
    n = (int(open(p).read() or 0) if os.path.exists(p) else 0) + 1
    open(p, "w").write(str(n))
    return n


def fault_for(n):
    p = f"{ST}/faults"
    for item in (open(p).read().split(",") if os.path.exists(p) else []):
        item = item.strip()
        if item and int(item.split(":")[0]) == n:
            return item.split(":")[1]
    return None


def bad():
    p = f"{ST}/bad"
    return {int(x) for x in open(p).read().split()} if os.path.exists(p) else set()


def log(n, msg):
    open(f"{ST}/oplog", "a").write(f"op{n}: {msg}\n")


def powercut(n):
    log(n, "POWER CUT")
    os.kill(os.getppid(), signal.SIGKILL)
    os._exit(137)


def parse_num(s):
    return int(s, 0)


def nandwrite(argv):
    try:
        opts, args = getopt.getopt(argv, "nps:")   # BusyBox getopt32 "pns:"
    except getopt.GetoptError as e:
        sys.stderr.write(f"nandwrite: {e.msg}\n" + NW_USAGE)
        return 1
    if not 1 <= len(args) <= 2:
        sys.stderr.write(NW_USAGE)
        return 1
    pad = any(o == "-p" for o, _ in opts)
    start = 0
    for o, v in opts:
        if o == "-s":
            try:
                start = parse_num(v)
            except ValueError:
                sys.stderr.write(f"nandwrite: invalid number '{v}'\n")
                return 1
    dev = args[0]
    data = open(args[1], "rb").read() if len(args) == 2 else sys.stdin.buffer.read()
    n = nxt()
    f = fault_for(n)
    if f == "cutbefore":
        powercut(n)
    if f == "term":
        os.kill(os.getppid(), signal.SIGTERM)
    if start % PG:
        sys.stderr.write("nandwrite: start address is not page aligned\n")
        return 1
    if len(data) % PG:
        if not pad:
            sys.stderr.write("nandwrite: input size is not aligned\n")
            return 1
        data += b"\xff" * (PG - len(data) % PG)
    pages = [data[i:i + PG] for i in range(0, len(data), PG)]
    log(n, f"write @eb{start // EB} {len(pages)} pages fault={f}")
    if f == "fail":
        sys.stderr.write("nandwrite: write error: Input/output error\n")
        return 1
    limit = len(pages) // 2 if f in ("partial-fail", "short", "cut") else len(pages)
    if f == "bitflip":
        i = min(3, len(pages) - 1)
        b = bytearray(pages[i])
        b[0x30 if len(pages) == 1 else 100] ^= 0x04
        pages[i] = bytes(b)
    pos = start
    size = os.path.getsize(dev)
    with open(dev, "r+b") as d:
        for pg in pages[:limit]:
            while pos % EB == 0 and pos // EB in bad():
                print(f"Bad block at 0x{pos:x}, will be skipped")
                pos += EB
            if pos + PG > size:
                sys.stderr.write("nandwrite: end of device\n")
                return 1
            d.seek(pos)
            old = d.read(PG)
            d.seek(pos)
            d.write((int.from_bytes(old, "big") & int.from_bytes(pg, "big")).to_bytes(PG, "big"))
            pos += PG
    if f == "cut":
        powercut(n)
    if f == "partial-fail":
        sys.stderr.write("nandwrite: write error: Input/output error\n")
        return 1
    return 0


def flash_erase(argv):
    try:
        opts, args = getopt.gnu_getopt(argv, "jNquhV", ["jffs2", "noskipbad", "quiet", "silent", "unlock",
                                                        "help", "version"])
    except getopt.GetoptError as e:
        sys.stderr.write(f"flash_erase: {e.msg}\nTry `--help' for more information\n")
        return 1
    if len(args) != 3:
        sys.stderr.write("flash_erase: error!: no MTD device / start / count specified\n")
        return 1
    dev = args[0]
    try:
        start, count = parse_num(args[1]), parse_num(args[2])
    except ValueError:
        sys.stderr.write("flash_erase: error!: bad number\n")
        return 1
    n = nxt()
    f = fault_for(n)
    if f == "cutbefore":
        powercut(n)
    if f == "term":
        os.kill(os.getppid(), signal.SIGTERM)
    if start % EB:
        sys.stderr.write(f"flash_erase: error!: {start:#x} is not an eraseblock boundary\n")
        return 1
    size = os.path.getsize(dev)
    first = start // EB
    ebs = list(range(first, size // EB)) if count == 0 else list(range(first, first + count))
    log(n, f"erase eb{ebs} fault={f}")
    if f == "fail":
        sys.stderr.write(f"flash_erase: error!: {dev}: MTD Erase failure: Input/output error\n")
        return 1
    with open(dev, "r+b") as d:
        for eb in ebs:
            if eb in bad():
                sys.stderr.write(f"Skipping bad block at {eb * EB:08x}\n")
                continue
            d.seek(eb * EB)
            d.write(b"\xff" * (EB // 2 if f == "cut" else EB))
            if f == "cut":
                d.flush()
                powercut(n)
    return 0


if __name__ == "__main__":
    tool = os.path.basename(sys.argv[0])
    sys.exit(nandwrite(sys.argv[1:]) if tool == "nandwrite" else flash_erase(sys.argv[1:]))
'''

# ----------------------------------------------------------------------------- scenarios
S_ALLOW = {"P105_ALLOW_NO_V1": "1"}
SCENARIOS = [
    dict(name="ok", boot="A", exit=0, msg=[r"OK: /dev/mtd1 verified"], old="A"),
    dict(name="mock-rejects-q", script=Q_BUG_REV, exit=1, boot="PARK", msg=[r"Usage: nandwrite \[-np\]"]),
    dict(name="sigterm-mid-write", faults="9:term", exit=143, boot="PARK", msg=[r"CRITICAL"], critical=1),
]
for _k in range(1, 13):
    SCENARIOS.append(dict(name=f"cut-before-op{_k}", faults=f"{_k}:cutbefore", exit="killed",
                          boot="B" if _k <= 2 else ("A" if _k == 12 else "PARK")))
for _k, _b in ((1, "B"), (2, "PARK"), (7, "PARK"), (9, "PARK"), (11, "PARK"), (12, "A")):
    SCENARIOS.append(dict(name=f"cut-mid-op{_k}", faults=f"{_k}:cut", exit="killed", boot=_b))
SCENARIOS += [
    dict(name="erase-fail-hdr-once", faults="1:fail", exit=0, boot="A", msg=[r"retrying once", r"OK: "]),
    dict(name="erase-fail-hdr-persistent", faults="1:fail,2:fail", exit=1, boot="B",
         msg=[r"will still boot the PREVIOUS kernel"], critical=0),
    dict(name="erase-fail-eb2-persistent", faults="4:fail,8:fail", exit=1, boot="PARK", msg=[r"CRITICAL"], critical=1),
    dict(name="write-fail-all", faults="7:fail,14:fail", exit=1, boot="PARK", msg=[r"CRITICAL"], critical=1),
    dict(name="write-partial-fail-eb2", faults="9:partial-fail,20:partial-fail", exit=1, boot="PARK",
         msg=[r"CRITICAL"], critical=1),
    dict(name="short-write-once", faults="9:short", exit=0, boot="A", msg=[r"retrying once"]),
    dict(name="bitflip-once", faults="9:bitflip", exit=0, boot="A", msg=[r"retrying once"]),
    dict(name="hdrwrite-fail-persistent", faults="12:fail,24:fail", exit=1, boot="A",
         msg=[r"will boot the NEW kernel from the eb0 v1 header"], critical=0, old="A"),
    dict(name="hdr-bitflip-persistent", faults="12:bitflip,24:bitflip", exit=1, boot="A",
         msg=[r"will boot the NEW kernel from the eb0 v1 header"], critical=0, old="A"),
    dict(name="lock-held", hold_lock=True, exit=1, boot="B", msg=[r"already running"], ops=0),
    dict(name="map-other-unit", mapt=MAP_OTHER, exit=1, boot="B", ops=0,
         msg=[r"REFUSING: block\(s\) .* not in the list compiled into stage1", r"no NAND block was erased"]),
    dict(name="bad-eb5-v1-refused", bad=(5,), mapt=MAP_OK.replace("5 3 1056 0", "5 3 1056 1"), exit=1,
         boot="B", ops=0, msg=[r"refusing to write: this layout .* no", r"P105_ALLOW_NO_V1=1"], old="B"),
    dict(name="bad-eb2-v1-refused", bad=(2,), mapt=MAP_OK.replace("2 1 1055 0", "2 1 1055 1"), exit=1,
         boot="B", ops=0, msg=[r"refusing to write"]),
    dict(name="bad-eb5-stale-readable", bad=(5,), mapt=MAP_OK.replace("5 3 1056 0", "5 3 1056 1"),
         env=S_ALLOW, exit=0, boot="A", msg=[r"OK: "]),
    dict(name="bad-eb5-retired-page0", bad=(5,), mapt=MAP_OK.replace("5 3 1056 0", "5 3 1056 1"),
         env=S_ALLOW, retired="5", exit=0, boot="A"),
    dict(name="wrong-erasesize", esz=131072, exit=1, boot="B", ops=0, msg=[r"unexpected erasesize"]),
    dict(name="nomap-ok", mapt=None, exit=0, boot="A"),
    dict(name="nomap-1bad", mapt=None, bad=(3,), exit=1, boot="B", ops=0, msg=[r"mtd_reserved_map unavailable"]),
    dict(name="split-same", raw=3584, args="apple_ftl.mtd_raw=3584 quiet *", exit=0, boot="A", msg=[r"OK: "]),
    dict(name="split-old-set", raw=3584, args="apple_ftl.mtd_raw=128", exit=1, boot="B", ops=0,
         msg=[r"refusing to write: this set leaves the last 128 blocks", r"the running kernel 3584", r"no NAND block was erased"]),
    dict(name="split-none-in-set", raw=128, exit=1, boot="B", ops=0, msg=[r"leaves the last 0 blocks"]),
    dict(name="split-too-big", raw=128, args="apple_ftl.mtd_raw=1284", exit=1, boot="B", ops=0, msg=[r"last 1284 blocks"]),
    dict(name="split-allowed", raw=128, args="apple_ftl.mtd_raw=3584", env={"P105_ALLOW_OTHER_SPLIT": "1"}, exit=0, boot="A"),
]


# ----------------------------------------------------------------------------- helpers
def log(msg):
    print(msg, flush=True)


def git_show(rev, path):
    r = subprocess.run(["git", "-C", str(REPO), "show", f"{rev}:{path}"], capture_output=True)
    return r.stdout if r.returncode == 0 else None


def make_dtb(bootargs: bytes) -> bytes:
    strings = b"bootargs\x00linux,initrd-start\x00linux,initrd-end\x00"

    def pad4(b):
        return b + b"\x00" * (-len(b) % 4)

    def prop(nameoff, val):
        return struct.pack(">3I", 3, len(val), nameoff) + pad4(val)

    st = struct.pack(">I", 1) + pad4(b"\x00") + struct.pack(">I", 1) + pad4(b"chosen\x00")
    st += prop(0, bootargs + b"\x00")
    st += prop(strings.index(b"linux,initrd-start"), struct.pack(">I", 0x88000000))
    st += prop(strings.index(b"linux,initrd-end"), struct.pack(">I", 0x88000000))
    st += struct.pack(">3I", 2, 2, 9)
    off_struct = 40 + 16
    off_strings = off_struct + len(st)
    total = off_strings + len(strings)
    hdr = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, 40, 17, 16, 0, len(strings), len(st))
    return hdr + b"\x00" * 16 + st + strings


def make_boot(d: Path, seed: int):
    """Synthetic /boot with the real sizes: 5 payload blocks + header block, like the iPad."""
    d.mkdir(parents=True)
    rnd = random.Random(seed)
    z = bytearray(rnd.randbytes(9101824))
    struct.pack_into("<I", z, 0x24, 0x016F2818)
    (d / "zImage").write_bytes(bytes(z))
    (d / "p105.dtb").write_bytes(make_dtb(b"console=tty0"))
    (d / "overlay.cpio").write_bytes(b"070701" + rnd.randbytes(709120 - 6))
    (d / "cmdline").write_text(f"console=tty0 root=ubi0:rootfs rootfstype=ubifs rw build={seed}\n")


def find_busybox():
    cands = []
    if os.environ.get("P105_BUSYBOX"):
        cands.append(Path(os.environ["P105_BUSYBOX"]))
    cands.append(REPO.parent / "stage4/realslim-rootfs/bin/busybox")
    w = shutil.which("busybox")
    if w:
        cands.append(Path(w))
    for c in cands:
        if c.is_file():
            return c.resolve()
    return None


def is_arm(path: Path) -> bool:
    head = path.read_bytes()[:20]
    return head[:4] == b"\x7fELF" and struct.unpack_from("<H", head, 18)[0] == 40


def cc():
    return shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


def build_sim(work: Path, name: str, files: dict, newsem: int) -> Path:
    src = work / f"src-{name}"
    src.mkdir()
    for fn, data in files.items():
        (src / fn).write_bytes(data)
    exe = work / f"sim-{name}"
    base = [cc(), "-std=gnu11", "-O1", "-g", "-fno-builtin", f"-DNEWSEM={newsem}",
            f"-I{SIM_DIR / 'stub'}", f"-I{src}", str(src / "stage1.c"), str(src / "sha256.c"),
            str(SIM_DIR / "fake_ppn.c"), str(SIM_DIR / "sim_main.c"), "-o", str(exe)]
    r = subprocess.run(base[:2] + ["-fsanitize=undefined", "-fno-sanitize-recover=all"] + base[2:],
                       capture_output=True, text=True)
    if r.returncode != 0:  # no UBSan runtime: plain build
        r = subprocess.run(base, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"building {name} stage1 sim failed:\n{r.stderr}")
    return exe


def boot(sim: Path, img: Path, boot_a: Path, boot_b: Path, retired="", want_instructions=True):
    r = subprocess.run([str(sim), str(img), str(boot_a / "zImage"), str(boot_b / "zImage")],
                       capture_output=True, text=True, env=dict(os.environ, RETIRED_EBS=retired), timeout=120)
    res = [ln.split()[1] for ln in r.stdout.splitlines() if ln.startswith("RESULT ")]
    if r.returncode != 0 or not res:
        return f"CRASH(rc={r.returncode})", r.stdout + r.stderr
    v = res[0].replace("BOOT:", "")
    if v == "PARK" and want_instructions and "Hold Power+Home" not in r.stdout:
        v = "PARK-WITHOUT-INSTRUCTIONS"
    return v, r.stdout


# ----------------------------------------------------------------------------- one run
class Env:
    pass


def run_updater(E, name, init_img, boot_dir, script, faults="", bad=(), mapt=MAP_OK, size=12582912,
                esz=EB, hold_lock=False, env=None, raw=None, args=None):
    R = E.work / "runs" / name
    shutil.rmtree(R, ignore_errors=True)
    for d in ("sys/module/apple_ftl/parameters", "sys/class/mtd/mtd0", "sys/class/mtd/mtd1", "tmp",
              "run/mock", "mockbin", "dev"):
        (R / d).mkdir(parents=True, exist_ok=True)
    P = R / "sys/module/apple_ftl/parameters"
    (P / "mtd_reserved").write_text("0\n")
    if raw is not None:     # how the running kernel splits the flash; older kernels don't
        (P / "mtd_raw").write_text(f"{raw}\n")
    if args is not None:
        (R / "boot").mkdir()
        for f in boot_dir.iterdir():
            shutil.copy(f, R / "boot" / f.name)
        (R / "boot/cmdline").write_text((boot_dir / "cmdline").read_text().strip() + f" {args}\n")
        boot_dir = R / "boot"
    if mapt is not None:
        (P / "mtd_reserved_map").write_text(mapt)
    (R / "sys/class/mtd/mtd0/name").write_text("apple-nand\n")
    m1 = R / "sys/class/mtd/mtd1"
    (m1 / "name").write_text("apple-nand-reserved\n")
    (m1 / "size").write_text(f"{size}\n")
    (m1 / "erasesize").write_text(f"{esz}\n")
    (m1 / "bad_blocks").write_text(f"{len(bad)}\n")
    shutil.copy(init_img, R / "dev/mtd1")
    (R / "run/mock/faults").write_text(faults)
    (R / "run/mock/bad").write_text(" ".join(map(str, bad)))
    for tool in ("nandwrite", "flash_erase"):
        os.symlink("/mock/mtdmock", R / "mockbin" / tool)
    lockf = None
    if hold_lock:
        import fcntl
        lockf = open(R / "run/update-boot-slot.lock", "w")
        fcntl.flock(lockf, fcntl.LOCK_EX)
    cmd = ["bwrap", "--die-with-parent", "--unshare-all", "--new-session",
           "--ro-bind", "/usr", "/usr", "--symlink", "usr/lib", "/lib64"]
    cmd += ["--ro-bind", str(E.bblib), "/lib"] if E.bblib else ["--symlink", "usr/lib", "/lib"]
    cmd += ["--ro-bind", str(E.bbbin), "/bin", "--ro-bind", str(E.hostbin), "/hostbin",
            "--ro-bind", "/etc", "/etc", "--proc", "/proc", "--dev", "/dev",
            "--bind", str(R / "dev/mtd1"), "/dev/mtd1", "--bind", str(R / "sys"), "/sys",
            "--bind", str(R / "tmp"), "/tmp", "--bind", str(R / "run"), "/run",
            "--ro-bind", str(boot_dir), "/boot", "--ro-bind", str(E.packdir), "/usr/local/bin",
            "--ro-bind", str(R / "mockbin"), "/mockbin", "--ro-bind", str(E.mockdir), "/mock",
            "--ro-bind", str(script), "/update-boot-slot.sh",
            "--setenv", "PATH", "/mockbin:/bin:/usr/local/bin:/hostbin"]
    for k, v in (env or {}).items():
        cmd += ["--setenv", k, v]
    cmd += ["/bin/sh", "/update-boot-slot.sh"]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    if lockf:
        lockf.close()
    oplog = (R / "run/mock/oplog").read_text() if (R / "run/mock/oplog").exists() else ""
    out = p.stdout + p.stderr
    (R / "log.txt").write_text(out + "\n--- oplog\n" + oplog)
    return dict(exit=p.returncode, out=out, ops=oplog.count("\n"), oplog=oplog,
                killed="POWER CUT" in oplog,
                mtd_reserved=(P / "mtd_reserved").read_text().strip(),
                tmp_left=os.listdir(R / "tmp"), img=R / "dev/mtd1")


def check(E, s, script):
    name = s["name"]
    scr = script
    if s.get("script"):
        if E.custom_script:
            return name, None, ["(skipped: --script given)"]
        data = git_show(s["script"], "m1n1-stage1/update-boot-slot.sh")
        if data is None:
            return name, None, [f"(skipped: git history for {s['script']} not available)"]
        scr = E.work / f"update-boot-slot.{s['script']}.sh"
        scr.write_bytes(data)
    kw = {k: s[k] for k in ("faults", "bad", "mapt", "esz", "hold_lock", "env", "raw", "args") if k in s}
    r = run_updater(E, name, E.prev_img, E.boot_a, scr, **kw)
    errs = []
    exp = s["exit"]
    if exp == "killed":
        if not r["killed"]:
            errs.append("expected a power cut, none happened")
    elif r["exit"] != exp:
        errs.append(f"exit {r['exit']} != {exp}")
    for pat in s.get("msg", []):
        if not re.search(pat, r["out"]):
            errs.append(f"missing message /{pat}/")
    if "critical" in s and r["out"].count("CRITICAL:") != s["critical"]:
        errs.append(f"CRITICAL banner printed {r['out'].count('CRITICAL:')}x, want {s['critical']}")
    if "ops" in s and r["ops"] != s["ops"]:
        errs.append(f"{r['ops']} NAND ops, want {s['ops']}")
    if exp != "killed":
        if r["mtd_reserved"] != "0":
            errs.append(f"mtd_reserved left at {r['mtd_reserved']}")
        if r["tmp_left"]:
            errs.append(f"/tmp left behind: {r['tmp_left']}")
    nb, nb_out = boot(E.sim_new, r["img"], E.boot_a, E.boot_b, s.get("retired", ""))
    if nb != s["boot"]:
        errs.append(f"next boot {nb} != {s['boot']}")
    if nb.startswith(("CRASH", "PARK-WITHOUT", "OTHER")):
        errs.append(f"stage1 must boot or park with instructions, got {nb}")
    ob = ""
    if E.sim_old:
        ob, _ = boot(E.sim_old, r["img"], E.boot_a, E.boot_b, s.get("retired", ""), want_instructions=False)
        if "old" in s and ob != s["old"]:
            errs.append(f"old (v1-only) stage1 boot {ob} != {s['old']}")
    if errs:
        (E.work / "runs" / name / "stage1.txt").write_text(nb_out)
    ex = "kill" if r["killed"] else str(r["exit"])
    return name, dict(exit=ex, ops=r["ops"], boot=nb, old=ob, out=r["out"]), errs


# ----------------------------------------------------------------------------- static checks
def static_checks(script=SCRIPT):
    errs = []
    # 1. block list in stage1.c == pack-boot-slot.py STAGE1_SLOT_BLOCKS
    c = (STAGE1_DIR / "stage1.c").read_text()
    m = re.search(r"default_slot_blocks\[MAX_SLOT_BLKS\]\s*=\s*\{(.*?)\};", c, re.S)
    c_list = [(int(a), int(b)) for a, b in re.findall(r"\{\s*(\d+)\s*,\s*(\d+)\s*\}", m.group(1))] if m else []
    py = PACK.read_text()
    pm = re.search(r"^STAGE1_SLOT_BLOCKS\s*=\s*(\[.*?\])\s*$", py, re.M)
    p_list = [tuple(x) for x in ast.literal_eval(pm.group(1))] if pm else []
    if not c_list or c_list != p_list:
        errs.append(f"stage1.c default_slot_blocks {c_list} != pack STAGE1_SLOT_BLOCKS {p_list}")
    if len(c_list) != 6:
        errs.append(f"expected 6 slot blocks, got {len(c_list)}")
    # 2. nandwrite in the updater only with BusyBox options (-n -p -s ADDR)
    for ln in Path(script).read_text().splitlines():
        if re.match(r"\s*(#|echo)", ln) or "nandwrite" not in ln or "command -v" in ln or "for bin" in ln:
            continue
        mm = re.search(r"\bnandwrite\s+(.*)", ln)
        args = mm.group(1).split() if mm else []
        i = 0
        while i < len(args) and args[i].startswith("-"):
            if args[i] == "-s":
                i += 2
                continue
            if not re.fullmatch(r"-[np]+", args[i]):
                errs.append(f"nandwrite option {args[i]!r} is not BusyBox 1.37 [-np] [-s ADDR]: {ln.strip()}")
            i += 1
    return errs


# ----------------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--script", help="update-boot-slot.sh to test instead of the repo's")
    ap.add_argument("--keep", action="store_true", help="keep the work directory")
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("only", nargs="*")
    a = ap.parse_args()

    errs = static_checks(a.script or SCRIPT)
    for e in errs:
        log(f"FAIL static: {e}")
    log(f"static checks: {'FAIL' if errs else 'PASS'} (stage1/pack block lists, nandwrite options)")

    py = shutil.which("python3", path="/usr/bin:/bin")
    bb = find_busybox()
    missing = [n for n, ok in (("bwrap", shutil.which("bwrap")), ("C compiler", cc()), ("busybox", bb),
                               ("python3 under /usr", py and str(Path(py).resolve()).startswith("/usr/")))
               if not ok]
    bblib = None
    if bb and is_arm(bb):
        lib = Path(os.environ.get("P105_BUSYBOX_LIB", bb.parent.parent / "lib"))
        if not list(lib.glob("ld-musl-arm*.so.1")) and not list(lib.glob("ld-linux-armhf.so.3")):
            missing.append(f"ARM loader in {lib} (set P105_BUSYBOX_LIB)")
        elif not (shutil.which("qemu-arm") or shutil.which("qemu-arm-static")):
            missing.append("qemu-arm (binfmt) for the armhf busybox")
        bblib = lib
    if missing:
        log("SKIPPED NAND scenarios: missing " + ", ".join(missing) +
            " (set P105_BUSYBOX to a BusyBox binary to run them)")
        return 1 if errs else 0

    E = Env()
    E.work = Path(tempfile.mkdtemp(prefix="p105-ubs-test-"))
    E.custom_script = a.script
    script = Path(a.script).resolve() if a.script else SCRIPT
    keep = True  # until the scenarios have run cleanly
    try:
        E.bblib = bblib
        E.bbbin = E.work / "bbbin"
        E.bbbin.mkdir()
        shutil.copy(bb, E.bbbin / "busybox")
        for ap_ in ("sh ash awk basename cat chmod cp dd dirname echo false flock head kill ls mkdir "
                    "mktemp rm sed sha256sum sleep test tr true [").split():
            os.symlink("busybox", E.bbbin / ap_)
        E.hostbin = E.work / "hostbin"
        E.hostbin.mkdir()
        os.symlink(str(Path(py).resolve()), E.hostbin / "python3")
        E.mockdir = E.work / "mock"
        E.mockdir.mkdir()
        (E.mockdir / "mtdmock").write_text(MOCK.replace("@PYTHON@", str(Path(py).resolve())))
        os.chmod(E.mockdir / "mtdmock", 0o755)
        E.packdir = E.work / "pack"
        E.packdir.mkdir()
        shutil.copy(PACK, E.packdir / "pack-boot-slot.py")
        os.chmod(E.packdir / "pack-boot-slot.py", 0o755)
        E.boot_a, E.boot_b = E.work / "bootA", E.work / "bootB"
        make_boot(E.boot_a, 0xA)
        make_boot(E.boot_b, 0xB)

        new_files = {fn: (STAGE1_DIR / fn).read_bytes() for fn in ("stage1.c", "sha256.c", "sha256.h", "ppn_ro.h")}
        E.sim_new = build_sim(E.work, "new", new_files, 1)
        old_files = {fn: git_show(OLD_STAGE1_REV, f"m1n1-stage1/{fn}")
                     for fn in ("stage1.c", "sha256.c", "sha256.h", "ppn_ro.h")}
        E.sim_old = build_sim(E.work, "old", old_files, 0) if all(old_files.values()) else None
        log(f"busybox: {bb}{' (armhf via qemu)' if bblib else ''}; old v1-only stage1: "
            f"{'built from ' + OLD_STAGE1_REV if E.sim_old else 'n/a (no git history)'}")

        blank = E.work / "blank.img"
        blank.write_bytes(b"\xff" * (6 * EB))
        r = run_updater(E, "prepare-prevB", blank, E.boot_b, SCRIPT)
        nb, _ = boot(E.sim_new, r["img"], E.boot_a, E.boot_b)
        if r["exit"] != 0 or nb != "B":
            log(f"FAIL prepare-prevB: exit {r['exit']} boot {nb}\n{r['out']}")
            return 1
        E.prev_img = E.work / "prevB.img"
        shutil.copy(r["img"], E.prev_img)
        shutil.rmtree(E.work / "runs" / "prepare-prevB")

        todo = [s for s in SCENARIOS if not a.only or any(o in s["name"] for o in a.only)]
        log(f"{'scenario':28s} {'exit':>5s} {'ops':>4s}  {'new stage1':10s} {'old':6s} result")
        fails = skipped = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as ex:
            for name, res, e in ex.map(lambda s: check(E, s, script), todo):
                if res is None:
                    log(f"{name:28s} {e[0]}")
                    skipped += 1
                    continue
                fails += bool(e)
                log(f"{name:28s} {res['exit']:>5s} {res['ops']:4d}  {res['boot']:10s} {res['old'] or '-':6s} "
                    f"{'PASS' if not e else 'FAIL: ' + '; '.join(e)}")
                if a.verbose or e:
                    tail = [ln for ln in res["out"].splitlines() if ln.strip()][-8:]
                    for ln in tail:
                        log(f"      | {ln}")
        total = len(todo) - skipped
        log(f"\n{total - fails}/{total} scenarios PASS" + (f", {fails} FAIL" if fails else "")
            + (f" ({skipped} skipped)" if skipped else ""))
        keep = bool(fails or a.keep)
        return 1 if (fails or errs) else 0
    finally:
        if keep:
            log(f"work dir kept: {E.work}")
        else:
            shutil.rmtree(E.work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
