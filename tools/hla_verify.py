#!/usr/bin/env python3
"""hla_verify.py —— 把编码出来的 HLA1 数据在本地解回图像，和源帧逐帧比对。

板子上"只动一半、另一半不动"这类现象，可能是编码的差分矩形算错，
也可能是固件显示层的事。先在本地把编码器解一遍：解回来的帧如果和源帧
一模一样，问题就不在编码器，别在 Python 里瞎改。

用法：
    python tools/hla_verify.py D:\Temp\hl_fit
"""
import os
import struct
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hla_tool import W, H, encode  # noqa: E402


class R:
    def __init__(self, b):
        self.b = b
        self.p = 0

    def u8(self):
        v = self.b[self.p]
        self.p += 1
        return v

    def u16(self):
        v = struct.unpack_from("<H", self.b, self.p)[0]
        self.p += 2
        return v

    def u32(self):
        v = struct.unpack_from("<I", self.b, self.p)[0]
        self.p += 4
        return v

    def raw(self, n):
        v = self.b[self.p:self.p + n]
        self.p += n
        return v


def decode_rle(r, px_total, byte_len, put, ox, oy, x1_lim):
    """把一段 RLE 解成像素，通过 put(x,y,hi,lo) 放到画布上"""
    start = r.p
    done = 0
    while done < px_total:
        assert r.p - start <= byte_len, "RLE 段溢出"
        op = r.u8()
        if op == 0x00:
            cnt = r.u16()
            hi, lo = r.raw(2)
            for _ in range(cnt):
                put(ox + done % (x1_lim - ox + 1), oy + done // (x1_lim - ox + 1), hi, lo)
                done += 1
        elif op == 0x01:
            cnt = r.u16()
            data = r.raw(cnt * 2)
            for i in range(cnt):
                put(ox + done % (x1_lim - ox + 1), oy + done // (x1_lim - ox + 1),
                    data[2 * i], data[2 * i + 1])
                done += 1
        else:
            raise SystemExit(f"未知 op {op:#x} @ {r.p}")
    assert done == px_total, f"像素数不匹配 {done} != {px_total}"


def main():
    src = sys.argv[1]
    fps = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    tol = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    files = sorted(f for f in os.listdir(src) if f.lower().endswith(".png"))
    frames = [Image.open(os.path.join(src, f)).convert("RGB") for f in files]
    payload, modes, patch_len = encode(frames, fps, tol=tol)
    assert payload[:4] == b"HLA1"
    w, h, nframes, fps, total = struct.unpack_from("<HHHHI", payload, 4)
    print(f"头: {w}x{h} frames={nframes} fps={fps} total={total} 实际长度={len(payload)}")
    print(f"模式统计: KEY={modes[0]} RLE={modes[1]} RECTS={modes[2]}，闭环补丁 {patch_len} 字节")

    r = R(payload[16:])
    canvas = [[(0, 0)] * w for _ in range(h)]   # (hi, lo)

    def put(x, y, hi, lo):
        if 0 <= x < w and 0 <= y < h:
            canvas[y][x] = (hi, lo)

    bad = 0
    for fi in range(nframes):
        mode = r.u8()
        if mode == 0:
            n = r.u32()
            data = r.raw(n)
            for i in range(w * h):
                canvas[i // w][i % w] = (data[2 * i], data[2 * i + 1])
        elif mode == 1:
            decode_rle(r, w * h, r.u32(), put, 0, 0, w - 1)
        elif mode == 2:
            nrect = r.u8()
            for _ in range(nrect):
                x0, y0, x1, y1 = r.u16(), r.u16(), r.u16(), r.u16()
                nbytes = r.u32()
                decode_rle(r, (x1 - x0 + 1) * (y1 - y0 + 1), nbytes, put, x0, y0, x1)
        elif mode == 3:
            nruns = r.u16()
            for _ in range(nruns):
                y, x0, ln, nbytes = r.u16(), r.u16(), r.u16(), r.u32()
                decode_rle(r, ln, nbytes, put, x0, y, x0 + ln - 1)
        else:
            raise SystemExit(f"帧 {fi} 未知模式 {mode}")

        # 直接比 565（源帧也先量化成 565），这样只看编码器有没有错，
        # 不含 RGB565 量化本身的误差
        ref565 = frames[fi].copy()
        Image565 = __import__("hla_tool").to565(ref565)[1]
        diff = 0
        first_bad = None
        k = 0
        for y in range(h):
            row = canvas[y]
            for x in range(w):
                hi, lo = row[x]
                if hi != Image565[k] or lo != Image565[k + 1]:
                    diff += 1
                    if first_bad is None:
                        first_bad = (x, y)
                k += 2
        if diff > w * h * 0.01:
            bad += 1
            print(f"  帧 {fi:3d} 差异 {diff:5d} 像素（{diff / (w * h):.1%}）首个 {first_bad}")

    print(f"结论：{nframes} 帧里 {bad} 帧和源图对不上（阈值 1%）")


if __name__ == "__main__":
    main()
