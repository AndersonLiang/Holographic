#!/usr/bin/env python3
"""cut_grab.py —— 用 OpenCV grabCut 把 GIF 里的人物抠出来，输出带 alpha 的 PNG 序列。

和 bgcut.py（rembg + isnet-anime）的区别：完全不联网、不下载模型，
靠 grabCut 的图割——对"清晰二次元人物 + 模糊照片背景"这种素材正合适。

第一帧用矩形初始化，后续帧拿上一帧的结果继续迭代（人物动作很小，收敛很快）。

用法：
    python tools/cut_grab.py D:\Temp\hl_gif\wave.gif D:\Temp\hl_cut
    python tools/cut_grab.py in.gif out --rect 0.12,0.24,0.92,0.92 --iter 4
"""
import argparse
import os

import cv2
import numpy as np
from PIL import Image, ImageSequence

cv2.setNumThreads(1)   # 单线程足够快，还能避免和别的脚本抢 CPU


def load_frames(path):
    im = Image.open(path)
    frames = []
    for f in ImageSequence.Iterator(im):
        frames.append(np.array(f.convert("RGB")))
    return frames


def largest_blob(mask):
    """只保留最大连通域，砍掉散落在背景里的碎块"""
    n, lab, stats, _ = cv2.connectedComponentsWithStats((mask > 0).astype(np.uint8), 8)
    if n <= 1:
        return mask
    idx = 1 + int(np.argmax(stats[1:, cv2.CC_STAT_AREA]))
    return np.where(lab == idx, 255, 0).astype(np.uint8)


def cut_one(bgr, prev_mask=None, rect=None, iters=4):
    h, w = bgr.shape[:2]
    gc = np.zeros((h, w), np.uint8)
    bgd = np.zeros((1, 65), np.float64)
    fgd = np.zeros((1, 65), np.float64)

    if prev_mask is None:
        cv2.grabCut(bgr, gc, rect, bgd, fgd, iters, cv2.GC_INIT_WITH_RECT)
    else:
        gc[:] = cv2.GC_PR_BGD
        gc[prev_mask > 127] = cv2.GC_PR_FGD
        # 上一帧确认过的前景/背景保留为确定样本，省得镜头抖动时反复横跳
        gc[cv2.erode((prev_mask > 127).astype(np.uint8), np.ones((3, 3), np.uint8)) > 0] = cv2.GC_FGD
        gc[cv2.erode((prev_mask <= 127).astype(np.uint8), np.ones((3, 3), np.uint8)) > 0] = cv2.GC_BGD
        cv2.grabCut(bgr, gc, None, bgd, fgd, iters, cv2.GC_INIT_WITH_MASK)

    fg = np.where((gc == cv2.GC_FGD) | (gc == cv2.GC_PR_FGD), 255, 0).astype(np.uint8)
    fg = cv2.morphologyEx(fg, cv2.MORPH_CLOSE, np.ones((5, 5), np.uint8))
    fg = cv2.morphologyEx(fg, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
    fg = largest_blob(fg)
    # 填掉内部的洞（白围裙、脸这些容易被判成背景）
    ff = fg.copy()
    hh, ww = ff.shape
    m2 = np.zeros((hh + 2, ww + 2), np.uint8)
    cv2.floodFill(ff, m2, (0, 0), 255)
    fg = fg | cv2.bitwise_not(ff)
    return fg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--rect", default="0.12,0.24,0.92,0.92",
                    help="首帧人物矩形 x0,y0,x1,y1，按图宽高比例，默认 0.12,0.24,0.92,0.92")
    ap.add_argument("--iter", type=int, default=4)
    ap.add_argument("--feather", type=float, default=0.8, help="边缘羽化半径，0 表示不羽化")
    ap.add_argument("--step", type=int, default=1, help="抽帧步长，>1 时抽稀（少帧数换流畅度）")
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    frames = load_frames(a.src)[::a.step]
    h, w = frames[0].shape[:2]
    rx = [float(v) for v in a.rect.split(",")]
    rect = (int(rx[0] * w), int(rx[1] * h), int((rx[2] - rx[0]) * w), int((rx[3] - rx[1]) * h))
    print(f"{len(frames)} 帧 {w}x{h}，首帧矩形 {rect}")

    prev = None
    for i, rgb in enumerate(frames):
        bgr = cv2.cvtColor(rgb, cv2.COLOR_RGB2BGR)
        alpha = cut_one(bgr, prev, rect, a.iter)
        if a.feather > 0:
            alpha = cv2.GaussianBlur(alpha, (0, 0), a.feather)
        prev = alpha
        rgba = np.dstack([rgb, alpha])
        Image.fromarray(rgba, "RGBA").save(os.path.join(a.out, f"f{i:04d}.png"))
        if i % 10 == 0 or i == len(frames) - 1:
            print(f"  {i + 1}/{len(frames)} 前景占比 {alpha.mean() / 255:.1%}")
    print(f"完成 -> {a.out}")


if __name__ == "__main__":
    main()
