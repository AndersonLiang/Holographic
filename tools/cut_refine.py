"""逐帧独立 grabCut + 背景残块剔除。

相比 cut_grab.py（首帧矩形、后续帧沿用上一帧 mask），这里每帧都从矩形重新
初始化，避免错误 mask 逐帧累积漂移；再用「冷/暖色 + 边界连通」把贴着人物
轮廓、颜色偏暖的背景残块剔掉（只删与画面边缘连通的暖色块，人物内部的肤色
被冷色主体包住，不会被误删）。

用法：
  python tools/cut_refine.py D:\Temp\hl_gif\stand2.gif D:\Temp\hl_s2_new \
      --rect 0.14,0.24,0.90,0.94 --iter 7
"""
import argparse
import os

import cv2
import numpy as np
from PIL import Image, ImageSequence


def build_bg_median(frames):
    """用全部帧的中位色找出「始终是背景」的像素。

    背景静止、人物在动，某个像素若在大多数帧里都是暖棕色（R 明显大于 B、
    亮度中等），那它就是背景。人物内部的肤色亮度高（>205）、头发的冷色
    R 小于 B，都不会被判进来。
    """
    stack = np.stack([np.array(f, dtype=np.uint8) for f in frames])
    med = np.median(stack, axis=0).astype(np.uint8)
    R, Gc, B = [med[:, :, i].astype(int) for i in range(3)]
    y = 0.299 * R + 0.587 * Gc + 0.114 * B
    return ((R > B + 6) & (y < 205) & (y > 25))


def refine_mask(rgb, alpha, bgmed):
    """剔掉背景残块，返回新的 alpha。"""
    k3 = np.ones((3, 3), np.uint8)
    out = alpha.copy()
    nk = 0

    R, Gc, B = [rgb[:, :, i].astype(int) for i in range(3)]
    y = 0.299 * R + 0.587 * Gc + 0.114 * B
    # 当帧这个像素本身是不是暖色背景。只靠 bgmed（65 帧中位色）不够：
    # 呆毛只有几像素宽，中位色被背景盖住，bgmed 会把它整个标成背景，
    # 于是"轮廓内圈"和"低频"两条规则会把呆毛、发梢整根剃掉。
    warm_now = (R > B + 12) & (y < 210)

    # 规则 B：中位色判定为背景、当帧颜色也确实是暖色、且离轮廓不超过 5 像素
    # —— 正是 grabCut 沿人物外缘多吃进去的那一圈，人物内部的红点（肤色、金饰）
    # 离边界远，会被距离变换保护住。
    solid = (alpha > 127).astype(np.uint8)
    dist_in = cv2.distanceTransform(solid, cv2.DIST_L2, 5)
    ring = bgmed & warm_now & (solid > 0) & (dist_in < 5.0)
    out[ring] = 0
    nk += int(ring.sum())

    # 规则 A：与画面边界连通的暖色块（大块残块）
    warm = ((R > B + 16) & (y < 205)).astype(np.uint8) * 255
    bg_like = ((out <= 127) | (warm > 0)).astype(np.uint8)
    _, lab = cv2.connectedComponents(bg_like, connectivity=4)
    border = set(lab[0, :]) | set(lab[-1, :]) | set(lab[:, 0]) | set(lab[:, -1])
    border.discard(0)
    kill = np.isin(lab, list(border)) & (out > 127) & (warm > 0)
    out[kill] = 0
    nk += int(kill.sum())

    # 规则 C：被冷色包住的暗暖色小碎块（卡在头发与耳朵的凹陷处）
    warm_dark = ((R > B + 14) & (y < 178)).astype(np.uint8)
    n2, lab2, st2, _ = cv2.connectedComponentsWithStats(warm_dark, connectivity=8)
    for i in range(1, n2):
        if st2[i, cv2.CC_STAT_AREA] < 800:
            patch = (lab2 == i) & (out > 0)
            out[patch] = 0
            nk += int(patch.sum())

    out = cv2.morphologyEx(out, cv2.MORPH_CLOSE, np.ones((5, 5), np.uint8))
    out = cv2.medianBlur(out, 3)
    return out, nk


def polish(alpha):
    """收尾：去孤立碎屑 + 轻羽化。"""
    out = cv2.morphologyEx(alpha, cv2.MORPH_CLOSE, np.ones((5, 5), np.uint8))
    out = cv2.medianBlur(out, 3)
    n3, lab3, st3, _ = cv2.connectedComponentsWithStats((out > 127).astype(np.uint8), 8)
    for i in range(1, n3):
        if st3[i, cv2.CC_STAT_AREA] < 60:
            out[lab3 == i] = 0
    return cv2.GaussianBlur(out, (0, 0), 0.6)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--rect", default="0.12,0.22,0.92,0.94",
                    help="每帧人物矩形 x0,y0,x1,y1，按图宽高比例")
    ap.add_argument("--iter", type=int, default=6)
    args = ap.parse_args()

    im = Image.open(args.src)
    w, h = im.size
    x0, y0, x1, y1 = [float(v) for v in args.rect.split(",")]
    rect = (int(x0 * w), int(y0 * h), int((x1 - x0) * w), int((y1 - y0) * h))
    os.makedirs(args.out, exist_ok=True)

    frames = [fr.convert("RGB").copy() for fr in ImageSequence.Iterator(im)]
    bgmed = build_bg_median(frames)
    alphas = []
    for i, rgb_im in enumerate(frames):
        rgb = np.array(rgb_im)
        bgr = cv2.cvtColor(rgb, cv2.COLOR_RGB2BGR)
        # 每帧独立矩形初始化：不传 prev mask
        mask = np.zeros(bgr.shape[:2], np.uint8)
        bgd = np.zeros((1, 65), np.float64)
        fgd = np.zeros((1, 65), np.float64)
        cv2.grabCut(bgr, mask, rect, bgd, fgd, args.iter,
                    cv2.GC_INIT_WITH_RECT)
        alpha = np.where((mask == cv2.GC_FGD) | (mask == cv2.GC_PR_FGD),
                         255, 0).astype(np.uint8)
        alpha = cv2.morphologyEx(alpha, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
        # 只留主体 + 紧贴主体的连通块。早期版本只留面积最大的一个连通域，
        # 呆毛、发梢这类在 mask 里单独成块（面积二三百像素）的细节会被整根砍掉。
        n, lab, stats, _ = cv2.connectedComponentsWithStats(alpha, connectivity=8)
        if n > 1:
            big = 1 + int(np.argmax(stats[1:, cv2.CC_STAT_AREA]))
            main = (lab == big)
            near = cv2.dilate(main.astype(np.uint8), np.ones((11, 11), np.uint8)) > 0
            keep = main.copy()
            for i in range(1, n):
                if i == big or stats[i, cv2.CC_STAT_AREA] < 40:
                    continue
                blob = (lab == i)
                if (blob & near).any():
                    keep |= blob
            alpha = np.where(keep, 255, 0).astype(np.uint8)
        alphas.append(alpha)

    # 第二遍：算「每像素是前景的概率」。人物在动但站位固定，真的身体在几乎
    # 所有帧里都是前景（≈1.0）；偶发被 grabCut 吃进来的背景块只在少数帧
    # 出现。取 freq>0.25 作为硬约束，把这类抖动量剔掉。
    freq = np.mean([(a > 127) for a in alphas], axis=0)
    for i, rgb_im in enumerate(frames):
        rgb = np.array(rgb_im)
        alpha = alphas[i]
        alpha, nkill = refine_mask(rgb, alpha, bgmed)
        R, Gc, B = [rgb[:, :, i].astype(int) for i in range(3)]
        yb = 0.299 * R + 0.587 * Gc + 0.114 * B
        warm_now = (R > B + 12) & (yb < 210)
        # 低频剔除只作用在「当帧确实是暖色背景」的像素上：呆毛、发丝随动作
        # 在帧间位移，单独看频率一定低于阈值，但它们不是背景色，一刀切会把
        # 整根呆毛和摆动中的发缘剃掉。
        alpha = np.where((freq > 0.15) | (~warm_now), alpha, 0).astype(np.uint8)
        # 内部洞补齐
        ff = alpha.copy()
        m = np.zeros((h + 2, w + 2), np.uint8)
        cv2.floodFill(ff, m, (0, 0), 255)
        holes = cv2.bitwise_not(ff)
        alpha = cv2.bitwise_or(alpha, holes)
        alpha = polish(alpha)

        rgba = np.dstack([rgb, alpha])
        Image.fromarray(rgba, "RGBA").save(
            os.path.join(args.out, "f%04d.png" % i))
        if i % 10 == 0 or i == len(frames) - 1:
            print("  %d/%d 前景 %.1f%% 剔除 %d px"
                  % (i + 1, len(frames), alpha.mean() / 255 * 100, nkill))
    print("完成 ->", args.out)


if __name__ == "__main__":
    main()
