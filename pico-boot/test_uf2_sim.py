#!/usr/bin/env python3
"""Regression test for pico-store.py's UF2s against the RP2040 bootrom's erase rule.

The bootrom (pico-bootrom-rp2040 virtual_disk.c) erases the 4 KiB sector of a block's
address when it first sees a block whose NUMBER falls in a new group of 16
(block_no * 256 / 4096) -- not by address.  Simulate that, NOR-program semantics
(1 -> 0 only) and random old flash contents, and check the result is byte-exact.
  test_uf2_sim.py UF2 FIRMWARE.bin STORE.bin
"""
import os, struct, sys


def simulate(path):
    d = open(path, "rb").read()
    flash, cleared = {}, set()

    def sector(a):
        s = a & ~4095
        if s not in flash:
            flash[s] = bytearray(os.urandom(4096))
        return flash[s]
    for i in range(0, len(d), 512):
        addr, size, bno = struct.unpack_from("<III", d, i + 12)
        page = bno * 256 // 4096
        if page not in cleared:
            cleared.add(page)
            sector(addr)[:] = b"\xff" * 4096
        s, o = sector(addr), addr & 4095
        for k in range(256):
            s[o + k] &= d[i + 32 + k]
    return lambda a, n: b"".join(bytes(flash.get(x, b"?" * 4096)) for x in range(a, a + n, 4096))[:n]


if __name__ == "__main__":
    uf2, fw, st = sys.argv[1:4]
    fw, st = open(fw, "rb").read(), open(st, "rb").read()
    r = simulate(uf2)
    ok_fw, ok_st = r(0x10000000, len(fw)) == fw, r(0x10100000, len(st)) == st
    print("firmware %s, store %s" % ("ok" if ok_fw else "CORRUPT", "ok" if ok_st else "CORRUPT"))
    sys.exit(0 if ok_fw and ok_st else 1)
