#!/usr/bin/env python3
"""fit240.py —— 把一组带 alpha 的 PNG 等比缩放、居中贴到 240x240 黑底上。

用法：

    python tools/fit240.py 输入目录 输出目录
    python tools/fit240.py 输入目录 输出目录 --fill 0.72 --anchor center
    python tools/fit240.py 输入目录 输出目录 --fill 0.72 --anchor bottom

为什么用"所有帧的联合包围盒"：挥手时手臂抬高、站立时裙摆摆动，
逐帧各自定比例会让人物在屏上忽大忽小；用并集定一个统一比例最稳。

--fill 是人物占画布高度的比例：0.72 大约 173px，0.52 大约 125px。
"""
import argparse
import os

from PIL import Image

W = H = 240


def union_bbox(frames):
    x0 = y0 = 10 ** 9
    x1 = y1 = -1
    for im in frames:
        if im.getchannel("A").getextrema()[0] < 250:
            bb = im.getchannel("A").point(lambda v: 255 if v > 16 else 0).getbbox()
        else:
            bb = im.convert("L").point(lambda v: 255 if v > 20 else 0).getbbox()
        if bb is None:
            continue
        x0, y0 = min(x0, bb[0]), min(y0, bb[1])
        x1, y1 = max(x1, bb[2]), max(y1, bb[3])
    if x1 < 0:
        return (0, 0, frames[0].width, frames[0].height)
    return (x0, y0, x1, y1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", help="输入目录（PNG 序列，带 alpha）")
    ap.add_argument("out", help="输出目录")
    ap.add_argument("--bg", default="000000", help="底色，默认纯黑")
    ap.add_argument("--fill", type=float, default=0.72, help="人物占画布高度比例，默认 0.72")
    ap.add_argument("--anchor", choices=["center", "bottom", "top"], default="center")
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    bg = tuple(int(a.bg[i:i + 2], 16) for i in (0, 2, 4)) + (255,)

    files = sorted(f for f in os.listdir(a.src) if f.lower().endswith(".png"))
    if not files:
        raise SystemExit(f"{a.src} 里没有 PNG")
    frames = [Image.open(os.path.join(a.src, f)).convert("RGBA") for f in files]

    x0, y0, x1, y1 = union_bbox(frames)
    bw, bh = x1 - x0, y1 - y0
    scale = (a.fill * H) / bh
    print(f"包围盒 {bw}x{bh} -> 缩放 {scale:.3f}x（人物高约 {round(bh * scale)} px）")

    for name, im in zip(files, frames):
        nw, nh = max(1, round(im.width * scale)), max(1, round(im.height * scale))
        small = im.resize((nw, nh), Image.LANCZOS)
        canvas = Image.new("RGBA", (W, H), bg)
        # 缩放后包围盒的偏移也跟着缩放，保证人物在画布里居中/贴底
        ox = round(-x0 * scale)
        oy = round(-y0 * scale)
        # 水平/垂直都要居中：只补垂直的话人物会贴在左边缘，
        # 左半边有画面、右半边全黑，看起来就像"只有一半在动"。
        ox += (W - round(bw * scale)) // 2
        if a.anchor == "center":
            oy += (H - round(bh * scale)) // 2
        elif a.anchor == "bottom":
            oy += H - round(bh * scale)
        canvas.alpha_composite(small, (ox, oy))
        canvas.convert("RGB").save(os.path.join(a.out, name))
    print(f"{len(files)} 帧 -> {a.out}（{W}x{H}，黑底）")


if __name__ == "__main__":
    main()
