# -*- coding: utf-8 -*-
"""顺时针旋转 90° 并重新构图：把被源图裁断的小腿断口推出画面，同时保持像素接近原生。

源素材只画到小腿中部，脚本来就不存在，断口在纯黑底上会显得"糊 / 断掉"。
这里不再放大造脚，而是把断口方向（顺时针转完位于左侧）推出画面外，
头部保留留白，人物长度约 220px，缩放接近 1:1，不再二次损失。
"""
import argparse
import os

import numpy as np
from PIL import Image, ImageFilter

W = H = 240


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--len", type=int, default=220, help="旋转后人物长度（像素）")
    ap.add_argument("--bleed", type=int, default=14, help="脚侧最少溢出画面的像素")
    ap.add_argument("--center", action="store_true", help="人物整体居中（不做脚侧出血）")
    ap.add_argument("--fill", type=float, default=0.0, help="0 表示按 --len，>0 时按画布尺寸比例")
    a = ap.parse_args()

    files = sorted(f for f in os.listdir(a.src) if f.lower().endswith(".png"))
    frames = [Image.open(os.path.join(a.src, f)).convert("RGBA") for f in files]
    # 顺时针 90°
    rot = [im.transpose(Image.ROTATE_270) for im in frames]

    x0, y0, x1, y1 = 10 ** 9, 10 ** 9, -1, -1
    for im in rot:
        bb = im.getchannel("A").point(lambda v: 255 if v > 16 else 0).getbbox()
        if bb is None:
            continue
        x0, y0 = min(x0, bb[0]), min(y0, bb[1])
        x1, y1 = max(x1, bb[2]), max(y1, bb[3])
    blen = x1 - x0          # 旋转后人物沿水平方向（头->脚）的长度
    bthick = y1 - y0
    scale = (a.fill * W) / blen if a.fill > 0 else a.len / blen
    print("旋转后 bbox %dx%d 厚 %d -> 缩放 %.3f（长度 %d）"
          % (blen, bthick, bthick, scale, round(blen * scale)))

    os.makedirs(a.out, exist_ok=True)
    cx = (x0 + x1) / 2.0
    cy = (y0 + y1) / 2.0
    if a.center:
        ox = round(W / 2.0 - cx * scale)      # 沿长度方向也居中
    else:
        ox = round(-a.bleed - x0 * scale)      # 脚端推到画面外
    oy = round(H / 2.0 - cy * scale)           # 垂直居中
    print("偏移 ox=%d oy=%d 长边内宽 %d" % (ox, oy, round((x1 - x0) * scale)))

    bg = (0, 0, 0, 255)
    for name, im in zip(files, rot):
        nw, nh = max(1, round(im.width * scale)), max(1, round(im.height * scale))
        s = im.resize((nw, nh), Image.LANCZOS)
        # 轻微锐化抵消重采样软化（扁平色块不会产生光晕）
        rgb = s.convert("RGB").filter(ImageFilter.UnsharpMask(radius=1.0, percent=60, threshold=2))
        s = Image.merge("RGBA", (*rgb.split(), s.getchannel("A")))
        canvas = Image.new("RGBA", (W, H), bg)
        canvas.alpha_composite(s, (ox, oy))
        canvas.convert("RGB").save(os.path.join(a.out, name))
    print("完成 ->", a.out)


if __name__ == "__main__":
    main()
