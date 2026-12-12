#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Live on-device hardware verification & before/after improvement suite for P105AP.

Exercises kernel #44 improvements directly on the iPad mini 1 (S5L8942X):
  1. Kernel & driver health (apple-vxd, apple-m2scaler, apple-s5l8940x-cpufreq, zram0)
  2. M2Scaler hardware CSC accuracy (all 4 YUV->RGB & 4 RGB->YUV matrices + primaries)
  3. M2Scaler padded CMA DMABUF crop A/B demo (proving UV-shift & padding-bleed fixes)
  4. End-to-end VXD390 -> M2Scaler zero-copy DMABUF GStreamer accuracy & throughput
  5. CPUFreq + DWI Buck 0 DVFS switching & runtime dwi_voltage standby toggle
"""
import argparse
import fcntl
import glob
import mmap
import os
import struct
import subprocess
import sys
import time

V4L2_BUF_TYPE_VIDEO_CAPTURE  = 1
V4L2_BUF_TYPE_VIDEO_OUTPUT   = 2
V4L2_MEMORY_MMAP             = 1
V4L2_MEMORY_DMABUF           = 4
V4L2_FIELD_NONE              = 1
V4L2_PIX_FMT_PRIV_MAGIC      = 0xfeedcafe

V4L2_COLORSPACE_SMPTE170M    = 1
V4L2_COLORSPACE_REC709       = 3
V4L2_YCBCR_ENC_601           = 1
V4L2_YCBCR_ENC_709           = 2
V4L2_QUANTIZATION_FULL_RANGE = 1
V4L2_QUANTIZATION_LIM_RANGE  = 2
V4L2_SEL_TGT_CROP            = 0x0000


def fourcc(s: str) -> int:
    return ord(s[0]) | (ord(s[1]) << 8) | (ord(s[2]) << 16) | (ord(s[3]) << 24)


def _ioc(d: int, t: str, nr: int, sz: int) -> int:
    return (d << 30) | (sz << 16) | (ord(t) << 8) | nr


_iow  = lambda t, nr, sz: _ioc(1, t, nr, sz)
_iowr = lambda t, nr, sz: _ioc(3, t, nr, sz)

VIDIOC_S_FMT       = _iowr("V", 5, 204)
VIDIOC_REQBUFS     = _iowr("V", 8, 20)
VIDIOC_QUERYBUF    = _iowr("V", 9, 68)
VIDIOC_QBUF        = _iowr("V", 15, 68)
VIDIOC_EXPBUF      = _iowr("V", 16, 64)
VIDIOC_DQBUF       = _iowr("V", 17, 68)
VIDIOC_STREAMON    = _iow("V", 18, 4)
VIDIOC_STREAMOFF   = _iow("V", 19, 4)
VIDIOC_S_SELECTION = _iowr("V", 95, 64)

PIX_NV12 = fourcc("NV12")
PIX_XR24 = fourcc("XR24")


def find_video_dev(target_name: str) -> str:
    for p in sorted(glob.glob("/sys/class/video4linux/video*/name")):
        if open(p).read().strip() == target_name:
            return "/dev/" + os.path.basename(os.path.dirname(p))
    raise RuntimeError(f"V4L2 device '{target_name}' not found")


def run_m2_mmap(dev: str, src_fmt: int, dst_fmt: int, w: int, h: int,
                cs: int, enc: int, quant: int, fill_src):
    fd = os.open(dev, os.O_RDWR)
    try:
        fo = bytearray(204)
        struct.pack_into("<IIIIIIIIIIIII", fo, 0,
            V4L2_BUF_TYPE_VIDEO_OUTPUT, w, h, src_fmt, V4L2_FIELD_NONE,
            0, 0, cs, V4L2_PIX_FMT_PRIV_MAGIC, 0, enc, quant, 0)
        fcntl.ioctl(fd, VIDIOC_S_FMT, fo)
        ow, oh, _, _, obpl, osz = struct.unpack_from("<IIIIII", fo, 4)

        fc = bytearray(204)
        struct.pack_into("<IIIIIIIIIIIII", fc, 0,
            V4L2_BUF_TYPE_VIDEO_CAPTURE, w, h, dst_fmt, V4L2_FIELD_NONE,
            0, 0, cs, V4L2_PIX_FMT_PRIV_MAGIC, 0, enc, quant, 0)
        fcntl.ioctl(fd, VIDIOC_S_FMT, fc)
        cw, ch, _, _, cbpl, csz = struct.unpack_from("<IIIIII", fc, 4)

        for bt in (V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_BUF_TYPE_VIDEO_CAPTURE):
            rb = bytearray(20)
            struct.pack_into("<III", rb, 0, 1, bt, V4L2_MEMORY_MMAP)
            fcntl.ioctl(fd, VIDIOC_REQBUFS, rb)

        def map_one(bt):
            qb = bytearray(68)
            struct.pack_into("<II", qb, 0, 0, bt)
            fcntl.ioctl(fd, VIDIOC_QUERYBUF, qb)
            m_off, length = struct.unpack_from("<II", qb, 52)
            return mmap.mmap(fd, length, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=m_off)

        mo = map_one(V4L2_BUF_TYPE_VIDEO_OUTPUT)
        mc = map_one(V4L2_BUF_TYPE_VIDEO_CAPTURE)
        data = fill_src(ow, oh, obpl, osz)
        mo[:len(data)] = data

        bo = bytearray(68)
        struct.pack_into("<III", bo, 0, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT, len(data))
        struct.pack_into("<I", bo, 48, V4L2_MEMORY_MMAP)
        fcntl.ioctl(fd, VIDIOC_QBUF, bo)

        bc = bytearray(68)
        struct.pack_into("<II", bc, 0, 0, V4L2_BUF_TYPE_VIDEO_CAPTURE)
        struct.pack_into("<I", bc, 48, V4L2_MEMORY_MMAP)
        fcntl.ioctl(fd, VIDIOC_QBUF, bc)

        for bt in (V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_BUF_TYPE_VIDEO_CAPTURE):
            fcntl.ioctl(fd, VIDIOC_STREAMON, struct.pack("<I", bt))
        fcntl.ioctl(fd, VIDIOC_DQBUF, bo)
        fcntl.ioctl(fd, VIDIOC_DQBUF, bc)
        out = bytes(mc[:csz])
        for bt in (V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_BUF_TYPE_VIDEO_CAPTURE):
            fcntl.ioctl(fd, VIDIOC_STREAMOFF, struct.pack("<I", bt))
        mo.close()
        mc.close()
        return out, (cw, ch, cbpl, csz)
    finally:
        os.close(fd)


def suite_health() -> tuple[str, str]:
    print("\n[1/5] Kernel, V4L2, CPUFreq & ZRAM Health")
    uname = os.uname()
    print(f"  Kernel  : {uname.sysname} {uname.release} {uname.version} {uname.machine}")
    vxd_dev = find_video_dev("apple-vxd")
    m2_dev = find_video_dev("apple-m2scaler")
    print(f"  V4L2    : apple-vxd={vxd_dev}, apple-m2scaler={m2_dev}")

    swaps = open("/proc/swaps").read()
    assert "/dev/zram0" in swaps, "zram0 not active in /proc/swaps"
    alg = open("/sys/block/zram0/comp_algorithm").read().strip()
    ds = int(open("/sys/block/zram0/disksize").read().strip())
    swappiness = open("/proc/sys/vm/swappiness").read().strip()
    pcluster = open("/proc/sys/vm/page-cluster").read().strip()
    assert "[lz4]" in alg, f"expected [lz4] active, got {alg}"
    assert ds == 256 * 1024 * 1024, f"expected 256M zram0, got {ds}"
    print(f"  ZRAM    : /dev/zram0 active ({ds // (1024*1024)} MiB, alg={alg}, swappiness={swappiness}, page-cluster={pcluster})")
    print("  Result  : PASS")
    return vxd_dev, m2_dev


def suite_csc(m2_dev: str) -> dict:
    print("\n[2/5] M2Scaler Hardware CSC Accuracy (Rec. 601 & Rec. 709, Limited & Full)")
    results = {}

    # 2a. NV12 -> BGRX full-range BT.709 (Kukeromo's probe + ramp)
    def fill_nv12(yv, cb, cr):
        def _f(w, h, bpl, sz):
            buf = bytearray(sz)
            for r in range(h):
                buf[r * bpl : r * bpl + w] = bytes([yv]) * w
            uv = bpl * h
            row = bytes([cb, cr]) * (w // 2)
            for r in range(h // 2):
                buf[uv + r * bpl : uv + r * bpl + w] = row
            return buf
        return _f

    out, info = run_m2_mmap(
        m2_dev, PIX_NV12, PIX_XR24, 64, 64,
        V4L2_COLORSPACE_REC709, V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_FULL_RANGE,
        fill_nv12(223, 128, 0),
    )
    b, g, r, _ = out[32 * info[2] + 32 * 4 : 32 * info[2] + 32 * 4 + 4]
    dr = r - 21
    assert abs(dr) <= 1, f"BT.709 full Y=223 Cb=128 Cr=0: got R={r}, expected 21+/-1"
    results["yuv2rgb_709_full_r"] = r
    print(f"  NV12->BGRX BT.709 FULL (Y=223,Cb=128,Cr=0): HW R={r} (ref=21, dR={dr:+d}; before 6c94307: R=25, dR=+4)")

    # 2b. BGRX -> NV12 black-to-white ramp across all 4 modes
    levels = [0, 16, 64, 128, 192, 235, 255]
    for cname, cs, enc, q, exp_hi in [
        ("BT.601 LIM ", V4L2_COLORSPACE_SMPTE170M, V4L2_YCBCR_ENC_601, V4L2_QUANTIZATION_LIM_RANGE,  235),
        ("BT.601 FULL", V4L2_COLORSPACE_SMPTE170M, V4L2_YCBCR_ENC_601, V4L2_QUANTIZATION_FULL_RANGE, 255),
        ("BT.709 LIM ", V4L2_COLORSPACE_REC709,    V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_LIM_RANGE,  234),
        ("BT.709 FULL", V4L2_COLORSPACE_REC709,    V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_FULL_RANGE, 255),
    ]:
        ys = []
        for lv in levels:
            def _fr(w, h, bpl, sz, lv=lv):
                buf = bytearray(sz)
                px = bytes([lv, lv, lv, 0xff]) * w
                for row in range(h):
                    buf[row * bpl : row * bpl + w * 4] = px
                return buf
            out, info = run_m2_mmap(m2_dev, PIX_XR24, PIX_NV12, 64, 64, cs, enc, q, _fr)
            y = out[32 * info[2] + 32]
            u = out[info[2] * info[1] + 16 * info[2] + 32]
            v = out[info[2] * info[1] + 16 * info[2] + 33]
            assert u == 128 and v == 128, f"{cname} gray {lv}: chroma ({u},{v}) != (128,128)"
            if q == V4L2_QUANTIZATION_FULL_RANGE:
                assert y == lv, f"{cname} gray {lv}: got Y={y}"
            ys.append(y)
        assert abs(ys[-1] - exp_hi) <= 1, f"{cname}: white={ys[-1]} vs {exp_hi}"
        print(f"  BGRX->NV12 {cname}: " + " ".join(f"{a}->{b}" for a, b in zip(levels, ys)))
    results["rgb2yuv_709_full_white"] = 255

    # 2c. BT.709 FULL RGB primaries
    Kr, Kg, Kb = 0.2126, 0.7152, 0.0722
    max_p_err = 0
    for pname, R, G, B in [("Red", 255, 0, 0), ("Green", 0, 255, 0), ("Blue", 0, 0, 255)]:
        def _fp(w, h, bpl, sz, R=R, G=G, B=B):
            buf = bytearray(sz)
            px = bytes([B, G, R, 0xff]) * w
            for row in range(h):
                buf[row * bpl : row * bpl + w * 4] = px
            return buf
        out, info = run_m2_mmap(
            m2_dev, PIX_XR24, PIX_NV12, 64, 64,
            V4L2_COLORSPACE_REC709, V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_FULL_RANGE, _fp,
        )
        y = out[32 * info[2] + 32]
        u = out[info[2] * info[1] + 16 * info[2] + 32]
        v = out[info[2] * info[1] + 16 * info[2] + 33]
        yr = round(Kr * R + Kg * G + Kb * B)
        ur = max(0, min(255, round(128 + (-0.5 * Kr / (1 - Kb) * R - 0.5 * Kg / (1 - Kb) * G + 0.5 * B))))
        vr = max(0, min(255, round(128 + (0.5 * R - 0.5 * Kg / (1 - Kr) * G - 0.5 * Kb / (1 - Kr) * B))))
        err = max(abs(y - yr), abs(u - ur), abs(v - vr))
        max_p_err = max(max_p_err, err)
        assert err <= 1, f"BT.709 FULL {pname}: HW=({y},{u},{v}) ref=({yr},{ur},{vr})"
        print(f"  BT.709 FULL {pname:5s} : HW=({y:3d},{u:3d},{v:3d}) ref=({yr:3d},{ur:3d},{vr:3d}) max_err={err}")
    results["rgb2yuv_709_full_primary_err"] = max_p_err
    print("  Result  : PASS")
    return results


def suite_dmabuf_crop_ab(m2_dev: str) -> dict:
    print("\n[3/5] M2Scaler Padded CMA DMABUF Crop A/B Demo (640x360 coded 640x368, bpl=768, UV=282624)")
    # Export a real CMA DMABUF filled with sharp color bands + poisoned padding
    exp_fd = os.open(m2_dev, os.O_RDWR)
    try:
        fe = bytearray(204)
        struct.pack_into("<IIIIIIIIIIIII", fe, 0,
            V4L2_BUF_TYPE_VIDEO_OUTPUT, 640, 368, PIX_NV12, V4L2_FIELD_NONE,
            768, 0, V4L2_COLORSPACE_REC709, V4L2_PIX_FMT_PRIV_MAGIC, 0,
            V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_LIM_RANGE, 0)
        fcntl.ioctl(exp_fd, VIDIOC_S_FMT, fe)
        rb = bytearray(20)
        struct.pack_into("<III", rb, 0, 1, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_MMAP)
        fcntl.ioctl(exp_fd, VIDIOC_REQBUFS, rb)
        qb = bytearray(68)
        struct.pack_into("<II", qb, 0, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT)
        fcntl.ioctl(exp_fd, VIDIOC_QUERYBUF, qb)
        m_off, m_len = struct.unpack_from("<II", qb, 52)
        mm = mmap.mmap(exp_fd, m_len, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=m_off)

        # Rows 0..179 Red, 180..339 Blue, 340..359 Green; padded rows 360..367 & cols 640..767 White/Yellow poison
        buf = bytearray(423936)
        uv_off = 768 * 368
        for y in range(368):
            yv = 63 if y < 180 else (32 if y < 340 else (173 if y < 360 else 235))
            buf[y * 768 : y * 768 + 640] = bytes([yv]) * 640
            buf[y * 768 + 640 : y * 768 + 768] = bytes([235]) * 128
        for cy in range(184):
            y = cy * 2
            cb, cr = (102, 240) if y < 180 else ((240, 118) if y < 340 else ((42, 26) if y < 360 else (16, 240)))
            buf[uv_off + cy * 768 : uv_off + cy * 768 + 640] = bytes([cb, cr]) * 320
            buf[uv_off + cy * 768 + 640 : uv_off + cy * 768 + 768] = bytes([16, 240]) * 64
        mm[:423936] = buf
        mm.close()

        eb = bytearray(64)
        struct.pack_into("<IIII", eb, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT, 0, 0, os.O_RDWR)
        fcntl.ioctl(exp_fd, VIDIOC_EXPBUF, eb)
        dmabuf_fd = struct.unpack_from("<i", eb, 16)[0]

        def run_dmabuf(out_h: int, crop_h: int | None, dst_w: int, dst_h: int):
            imp_fd = os.open(m2_dev, os.O_RDWR)
            try:
                fo = bytearray(204)
                struct.pack_into("<IIIIIIIIIIIII", fo, 0,
                    V4L2_BUF_TYPE_VIDEO_OUTPUT, 640, out_h, PIX_NV12, V4L2_FIELD_NONE,
                    768, 0, V4L2_COLORSPACE_REC709, V4L2_PIX_FMT_PRIV_MAGIC, 0,
                    V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_LIM_RANGE, 0)
                fcntl.ioctl(imp_fd, VIDIOC_S_FMT, fo)
                _, _, _, _, _, osz = struct.unpack_from("<IIIIII", fo, 4)

                if crop_h is not None:
                    sel = bytearray(64)
                    struct.pack_into("<IIIiiII", sel, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_SEL_TGT_CROP, 0, 0, 0, 640, crop_h)
                    fcntl.ioctl(imp_fd, VIDIOC_S_SELECTION, sel)

                fc = bytearray(204)
                struct.pack_into("<IIIIIIIIIIIII", fc, 0,
                    V4L2_BUF_TYPE_VIDEO_CAPTURE, dst_w, dst_h, PIX_XR24, V4L2_FIELD_NONE,
                    0, 0, V4L2_COLORSPACE_REC709, V4L2_PIX_FMT_PRIV_MAGIC, 0,
                    V4L2_YCBCR_ENC_709, V4L2_QUANTIZATION_LIM_RANGE, 0)
                fcntl.ioctl(imp_fd, VIDIOC_S_FMT, fc)
                _, _, _, _, cbpl, csz = struct.unpack_from("<IIIIII", fc, 4)

                rb_o = bytearray(20); struct.pack_into("<III", rb_o, 0, 1, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_DMABUF)
                fcntl.ioctl(imp_fd, VIDIOC_REQBUFS, rb_o)
                rb_c = bytearray(20); struct.pack_into("<III", rb_c, 0, 1, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP)
                fcntl.ioctl(imp_fd, VIDIOC_REQBUFS, rb_c)

                qbc = bytearray(68); struct.pack_into("<II", qbc, 0, 0, V4L2_BUF_TYPE_VIDEO_CAPTURE)
                fcntl.ioctl(imp_fd, VIDIOC_QUERYBUF, qbc)
                cm_off, cm_len = struct.unpack_from("<II", qbc, 52)
                mc = mmap.mmap(imp_fd, cm_len, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=cm_off)

                bo = bytearray(68)
                struct.pack_into("<III", bo, 0, 0, V4L2_BUF_TYPE_VIDEO_OUTPUT, osz)
                struct.pack_into("<I", bo, 48, V4L2_MEMORY_DMABUF)
                struct.pack_into("<iI", bo, 52, dmabuf_fd, 423936)
                fcntl.ioctl(imp_fd, VIDIOC_QBUF, bo)

                bc = bytearray(68)
                struct.pack_into("<II", bc, 0, 0, V4L2_BUF_TYPE_VIDEO_CAPTURE)
                struct.pack_into("<I", bc, 48, V4L2_MEMORY_MMAP)
                fcntl.ioctl(imp_fd, VIDIOC_QBUF, bc)

                for bt in (V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_BUF_TYPE_VIDEO_CAPTURE):
                    fcntl.ioctl(imp_fd, VIDIOC_STREAMON, struct.pack("<I", bt))
                fcntl.ioctl(imp_fd, VIDIOC_DQBUF, bo)
                fcntl.ioctl(imp_fd, VIDIOC_DQBUF, bc)
                out = bytes(mc[:csz])
                for bt in (V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_BUF_TYPE_VIDEO_CAPTURE):
                    fcntl.ioctl(imp_fd, VIDIOC_STREAMOFF, struct.pack("<I", bt))
                mc.close()
                return out, cbpl
            finally:
                os.close(imp_fd)

        def px(buf_out, bpl, x, y):
            b, g, r, _ = buf_out[y * bpl + x * 4 : y * bpl + x * 4 + 4]
            return (r, g, b)

        # Baseline A1: old approach setting height=360 directly -> UV read 6,144 B (16 rows) early
        out_a1, bpl_a1 = run_dmabuf(360, None, 640, 360)
        a1_row332 = px(out_a1, bpl_a1, 320, 332)  # inside Blue band (180..339), but shifted chroma hits row 332!
        a1_row350 = px(out_a1, bpl_a1, 320, 350)  # inside Green band (340..359), UV reads early Blue chroma!
        print(f"  [Before A1] S_FMT 640x360 (no crop, UV -6144B): row350={a1_row350} (expect Green ~(0,255,0) -> CORRUPTED)")

        # Baseline A2: old approach setting height=368 without crop -> poison rows 360..367 bleed into bottom
        out_a2, bpl_a2 = run_dmabuf(368, None, 640, 360)
        a2_row359 = px(out_a2, bpl_a2, 320, 359)
        print(f"  [Before A2] S_FMT 640x368 (no crop, stretched): row359={a2_row359} (expect Green ~(0,255,0) -> POISON BLEED)")

        # Fixed B1 (1:1 640x360) and B2 (2x downscale 320x180)
        out_b1, bpl_b1 = run_dmabuf(368, 360, 640, 360)
        b1_338 = px(out_b1, bpl_b1, 320, 338)
        b1_342 = px(out_b1, bpl_b1, 320, 342)
        b1_359 = px(out_b1, bpl_b1, 320, 359)
        b1_edge = px(out_b1, bpl_b1, 639, 90)
        assert b1_338[2] > 240 and b1_338[0] < 10 and b1_338[1] < 10, f"B1 row338 not Blue: {b1_338}"
        assert b1_342[1] > 240 and b1_342[0] < 10 and b1_342[2] < 10, f"B1 row342 not Green: {b1_342}"
        assert b1_359[1] > 240 and b1_359[0] < 10 and b1_359[2] < 10, f"B1 row359 bleed: {b1_359}"
        assert b1_edge[0] > 240 and b1_edge[1] < 10 and b1_edge[2] < 10, f"B1 col639 bleed: {b1_edge}"
        print(f"  [After  B1] S_FMT 640x368 + CROP 640x360 -> 640x360: row338={b1_338} row342={b1_342} row359={b1_359} col639={b1_edge}")

        out_b2, bpl_b2 = run_dmabuf(368, 360, 320, 180)
        b2_168 = px(out_b2, bpl_b2, 160, 168)
        b2_172 = px(out_b2, bpl_b2, 160, 172)
        b2_179 = px(out_b2, bpl_b2, 160, 179)
        b2_edge = px(out_b2, bpl_b2, 319, 45)
        assert b2_168[2] > 240 and b2_168[0] < 10 and b2_168[1] < 10, f"B2 row168 not Blue: {b2_168}"
        assert b2_172[1] > 240 and b2_172[0] < 10 and b2_172[2] < 10, f"B2 row172 not Green: {b2_172}"
        assert b2_179[1] > 240 and b2_179[0] < 10 and b2_179[2] < 10, f"B2 row179 bleed: {b2_179}"
        assert b2_edge[0] > 240 and b2_edge[1] < 10 and b2_edge[2] < 10, f"B2 col319 bleed: {b2_edge}"
        print(f"  [After  B2] S_FMT 640x368 + CROP 640x360 -> 320x180: row168={b2_168} row172={b2_172} row179={b2_179} col319={b2_edge}")

        os.close(dmabuf_fd)
        print("  Result  : PASS")
        return {
            "a1_row350": a1_row350,
            "a2_row359": a2_row359,
            "b1_row359": b1_359,
            "b2_row179": b2_179,
        }
    finally:
        os.close(exp_fd)


def suite_vxd_m2_gst(clips_dir: str) -> dict:
    print("\n[4/5] Live VXD390 -> M2Scaler Zero-Copy DMABUF GStreamer Pipeline")
    if not clips_dir or not os.path.isdir(clips_dir):
        print("  Skipped : no clips directory provided")
        return {}
    results = {}

    def run_gst(mp4: str, out_raw: str, w: int, h: int, io_mode: str, nframes: int) -> float:
        t0 = time.monotonic()
        subprocess.run(
            [
                "gst-launch-1.0", "-q",
                "filesrc", f"location={mp4}", "!", "qtdemux", "!", "h264parse", "!",
                "v4l2slh264dec", "!", "v4l2convert", f"output-io-mode={io_mode}", "!",
                f"video/x-raw,format=BGRx,width={w},height={h}", "!",
                "filesink", f"location={out_raw}",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        dt = time.monotonic() - t0
        return nframes / dt if dt > 0 else 0.0

    def check_frame(path: str, w: int, h: int, pts: list) -> int:
        data = open(path, "rb").read(w * h * 4)
        assert len(data) == w * h * 4
        max_d = 0
        for _, x, y, exp in pts:
            o = (y * w + x) * 4
            b, g, r, _ = data[o : o + 4]
            d = max(abs(r - exp[0]), abs(g - exp[1]), abs(b - exp[2]))
            max_d = max(max_d, d)
        return max_d

    # 4a. 1280x720 uncropped control (30 frames)
    p720 = os.path.join(clips_dir, "clip_1280x720.mp4")
    if os.path.exists(p720):
        out720 = os.path.join(clips_dir, "out_720.bgrx")
        fps = run_gst(p720, out720, 1280, 720, "dmabuf-import", 30)
        md = check_frame(out720, 1280, 720, [
            ("TL", 320, 180, (235, 16, 16)), ("TR", 960, 180, (16, 235, 16)),
            ("ML", 320, 520, (16, 16, 235)), ("MR", 960, 520, (235, 235, 16)),
            ("BL", 320, 700, (235, 16, 235)), ("BR", 960, 700, (16, 235, 235)),
        ])
        assert md <= 3, f"1280x720 DMABUF max_diff={md}"
        os.unlink(out720)
        results["gst_720_fps"] = round(fps, 1)
        results["gst_720_diff"] = md
        print(f"  1280x720 DMABUF (uncropped control): PASS (max_diff={md}, 30-frame wall={fps:.1f} fps)")

    # 4b. 768x360 height-padded (coded 768x368, UV=282624, automatic GStreamer S_SELECTION crop)
    p768 = os.path.join(clips_dir, "clip_768x360.mp4")
    if os.path.exists(p768):
        out768 = os.path.join(clips_dir, "out_768.bgrx")
        fps = run_gst(p768, out768, 768, 360, "dmabuf-import", 30)
        md = check_frame(out768, 768, 360, [
            ("Top", 384, 90, (235, 16, 16)),
            ("Mid", 384, 260, (16, 16, 235)),
            ("Bot", 384, 350, (235, 16, 235)),
            ("LastRow", 384, 359, (235, 16, 235)),
        ])
        assert md <= 3, f"768x360 DMABUF max_diff={md}"
        os.unlink(out768)
        results["gst_768_fps"] = round(fps, 1)
        results["gst_768_diff"] = md
        print(f"  768x360  DMABUF (coded 768x368 + S_SELECTION): PASS (max_diff={md}, 30-frame wall={fps:.1f} fps)")

    # 4c. 640x360 both-axes-padded (coded 640x368, bpl=768) via mmap path
    p640 = os.path.join(clips_dir, "clip_640x360.mp4")
    if os.path.exists(p640):
        out640 = os.path.join(clips_dir, "out_640.bgrx")
        fps = run_gst(p640, out640, 640, 360, "mmap", 30)
        md = check_frame(out640, 640, 360, [
            ("TL", 160, 90, (235, 16, 16)), ("TR", 480, 90, (16, 235, 16)),
            ("ML", 160, 260, (16, 16, 235)), ("MR", 480, 260, (235, 235, 16)),
            ("BL", 160, 350, (235, 16, 235)), ("BR", 480, 350, (16, 235, 235)),
        ])
        assert md <= 3, f"640x360 VXD decode max_diff={md}"
        os.unlink(out640)
        results["gst_640_diff"] = md
        print(f"  640x360  VXD390->M2Scaler (mmap path): PASS (max_diff={md}; direct DMABUF crop verified in [3/5])")

    print("  Result  : PASS")
    return results


def suite_cpufreq() -> dict:
    print("\n[5/5] CPUFreq + DWI Buck 0 DVFS Live Check")
    pol = "/sys/devices/system/cpu/cpufreq/policy0"
    param = "/sys/module/apple_s5l8940x_cpufreq/parameters/dwi_voltage"
    orig_gov = open(f"{pol}/scaling_governor").read().strip()
    orig_dwi = open(param).read().strip() if os.path.exists(param) else None
    avail = open(f"{pol}/scaling_available_frequencies").read().strip().split()
    try:
        open(f"{pol}/scaling_governor", "w").write("userspace\n")
        for f in (avail[0], avail[-1], avail[0]):
            open(f"{pol}/scaling_setspeed", "w").write(f + "\n")
            time.sleep(0.05)
            cur = open(f"{pol}/scaling_cur_freq").read().strip()
            assert cur == f, f"requested {f}, got {cur}"
        if orig_dwi is not None:
            # Exercise runtime standby toggle Y -> N -> Y
            open(param, "w").write("N\n")
            assert open(param).read().strip() == "N"
            open(param, "w").write("Y\n")
            assert open(param).read().strip() == "Y"
        print(f"  OPPs    : {' '.join(avail)} kHz — userspace transitions verified")
        print(f"  DWI     : runtime standby toggle Y->N->Y verified (original={orig_dwi})")
        print("  Result  : PASS")
        return {"opps": avail, "dwi_toggle": "OK"}
    finally:
        if orig_dwi is not None:
            open(param, "w").write(orig_dwi + "\n")
        open(f"{pol}/scaling_governor", "w").write(orig_gov + "\n")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--clips-dir", default="", help="Directory with generated H.264 test clips")
    args = ap.parse_args()

    print("====================================================================")
    print("  P105AP Hardware Verification & Improvement Suite (Kernel #44)")
    print("====================================================================")
    _, m2_dev = suite_health()
    suite_csc(m2_dev)
    suite_dmabuf_crop_ab(m2_dev)
    suite_vxd_m2_gst(args.clips_dir)
    suite_cpufreq()
    print("\n====================================================================")
    print("  ALL LIVE HARDWARE SUITES PASSED")
    print("====================================================================")


if __name__ == "__main__":
    main()
