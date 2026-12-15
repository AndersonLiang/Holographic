# -*- coding: utf-8 -*-
"""合成后的收尾：轻锐化 + 亮度/对比/饱和微调，让 565 屏上的画面更通透。"""
import argparse
import os

from PIL import Image, ImageEnhance, ImageFilter


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--bright", type=float, default=1.05)
    ap.add_argument("--contrast", type=float, default=1.06)
    ap.add_argument("--color", type=float, default=1.10)
    ap.add_argument("--pct", type=int, default=70)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    files = sorted(f for f in os.listdir(a.src) if f.lower().endswith(".png"))
    for f in files:
        im = Image.open(os.path.join(a.src, f)).convert("RGB")
        im = im.filter(ImageFilter.UnsharpMask(radius=0.8, percent=a.pct, threshold=2))
        im = ImageEnhance.Brightness(im).enhance(a.bright)
        im = ImageEnhance.Contrast(im).enhance(a.contrast)
        im = ImageEnhance.Color(im).enhance(a.color)
        im.save(os.path.join(a.out, f))
    print("%d 帧 -> %s" % (len(files), a.out))


if __name__ == "__main__":
    main()
