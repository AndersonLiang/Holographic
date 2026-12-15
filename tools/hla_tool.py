#!/usr/bin/env python3
"""
hla_tool.py —— HLA1 动画容器的编码 + 上传 + 播放（参考实现，C++ 端照这个写）

用法（uv 跑，不装到系统里）：

    uv run --with pyserial --with pillow tools/hla_tool.py --port COM6 stats demo.gif 12
    uv run --with pyserial --with pillow tools/hla_tool.py --port COM6 upload demo.gif a1 --fps 12
    uv run --with pyserial --with pillow tools/hla_tool.py --port COM6 play a1 --loops 0
    uv run --with pyserial --with pillow tools/hla_tool.py --port COM6 stop
    uv run --with pyserial --with pillow tools/hla_tool.py --port COM6 info a1

容器格式见固件 include/hla.h，编码器与 include/hla.h 的注释必须严格一致。
"""

import argparse
import os
import struct
import sys
import time

import serial
import numpy as np
from PIL import Image, ImageDraw

MAGIC = b"\xA5\x5A"
HDR_LEN = 28
CHUNK = 1024
W, H = 240, 240
FRAME_BYTES = W * H * 2

CMD_PING = 0x01
CMD_INFO = 0x02
CMD_SHOW = 0x10
CMD_SAVE = 0x11
CMD_PLAY = 0x12
CMD_LIST = 0x13
CMD_DEL = 0x14
CMD_FORMAT = 0x15
CMD_ANIM_BEGIN = 0x16
CMD_ANIM_PLAY = 0x17
CMD_ANIM_STOP = 0x18
CMD_ANIM_INFO = 0x19

ST_OK = 0
ST_NAMES = {
    1: "不认识的命令", 2: "长度不对", 3: "名字为空/太长", 4: "文件系统没挂上",
    5: "打开/读文件失败", 6: "文件尺寸不是一帧", 7: "传输中断", 8: "设备正忙（在放动画）",
}


# ---------------- 图像 ----------------

def fit240(im, fit="cover"):
    im = im.convert("RGB")
    if fit == "cover":
        s = max(W / im.width, H / im.height)
        nw, nh = max(1, round(im.width * s)), max(1, round(im.height * s))
        im = im.resize((nw, nh), Image.LANCZOS)
        left, top = (nw - W) // 2, (nh - H) // 2
        return im.crop((left, top, left + W, top + H))
    return im.resize((W, H), Image.LANCZOS)


def to565(im):
    """PIL -> (像素列表[565 值], 原始字节流(高字节在前))"""
    raw = fit240(im).tobytes()
    px = [0] * (W * H)
    out = bytearray(FRAME_BYTES)
    j = 0
    for i in range(0, len(raw), 3):
        r, g, b = raw[i], raw[i + 1], raw[i + 2]
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        px[j] = v
        out[j * 2] = v >> 8
        out[j * 2 + 1] = v & 0xFF
        j += 1
    return px, bytes(out)


def frames_from_gif(path):
    im = Image.open(path)
    frames, delays = [], []
    for i in range(getattr(im, "n_frames", 1)):
        im.seek(i)
        frames.append(im.convert("RGB").copy())
        delays.append(im.info.get("duration", 100))
    return frames, delays


def frames_from_dir(path, fps):
    exts = (".png", ".jpg", ".jpeg", ".bmp")
    files = sorted(f for f in os.listdir(path) if f.lower().endswith(exts))
    return [Image.open(os.path.join(path, f)).convert("RGB") for f in files], [1000 // fps] * len(files)


# ---------------- 编码 ----------------

def rle(px, x0, y0, x1, y1):
    """矩形内的 RLE 流：0x00 repeat(count u16 LE, hi, lo) / 0x01 literal(count u16 LE, 像素)"""
    out = bytearray()
    w = x1 - x0 + 1
    total = w * (y1 - y0 + 1)
    i = 0

    def push_lit(vals):
        n = len(vals)
        out.append(0x01)
        out.extend(struct.pack("<H", n))
        for v in vals:
            out.append(v >> 8)
            out.append(v & 0xFF)

    def push_rep(v, n):
        out.append(0x00)
        out.extend(struct.pack("<H", n))
        out.append(v >> 8)
        out.append(v & 0xFF)

    lit = []
    while i < total:
        row, col = divmod(i, w)
        y = y0 + row
        v = px[y * W + x0 + col]
        run = 1
        while i + run < total:
            r2, c2 = divmod(i + run, w)
            if px[(y0 + r2) * W + x0 + c2] != v:
                break
            run += 1
        if run >= 3:
            if lit:
                push_lit(lit)
                lit = []
            while run > 65535:
                push_rep(v, 65535)
                run -= 65535
            push_rep(v, run)
        else:
            for k in range(run):
                lit.append(v)
            if len(lit) >= 65535:
                push_lit(lit[:65535])
                lit = lit[65535:]
        i += run
    if lit:
        push_lit(lit)
    return bytes(out)


def _mask(prev, cur, tol):
    """两帧之间的差异掩码（numpy int32，565 位段逐通道比较）。

    tol>0 时，每通道相差不超过 tol 的像素不算变化：抠图边缘的亚像素抖动、
    解码后 565 量化的最后一两级，都会被忽略，差分矩形能小很多。矩形内的
    像素仍然整块重写为当前帧，所以不会糊。"""
    if tol <= 0:
        return prev != cur
    dr = np.abs(((cur >> 11) & 31) - ((prev >> 11) & 31))
    dg = np.abs(((cur >> 5) & 63) - ((prev >> 5) & 63))
    db = np.abs((cur & 31) - (prev & 31))
    return (dr > tol) | (dg > tol) | (db > tol)


def changed_bbox(prev, cur, tol=0):
    m = _mask(prev, cur, tol)
    if not m.any():
        return None
    ys, xs = np.where(m)
    return (int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max()))


# 差分矩形统一外扩的像素数（1 = 四周各补一圈）。
# 为什么要扩：每个矩形/条带都是单独开窗（CASET/RASET + RAMWR）写进去的，
# 相邻两次开窗只要差一个像素，边上就会残留上一帧的颜色——人物贴黑底的边缘
# 上就是一条细线。多编码一圈像素（每帧多 1~2KB），保证边界一定被重写。
PAD = 1

# 差分容差：每通道允许多少级偏差不重写（0 = 严格逐像素）。
TOL = 0


def _pad_rect(b):
    x0, y0, x1, y1 = b
    return (max(0, x0 - PAD), max(0, y0 - PAD), min(W - 1, x1 + PAD), min(H - 1, y1 + PAD))


def changed_bands(prev, cur, tol=0):
    """把有变化的行合并成若干条带，每条带取自己的 x 范围"""
    m = _mask(prev, cur, tol)
    bands = []
    y = 0
    while y < H:
        if not m[y].any():
            y += 1
            continue
        y2 = y
        while y2 + 1 < H and m[y2 + 1].any():
            y2 += 1
        xs = np.where(m[y:y2 + 1].any(axis=0))[0]
        bands.append((int(xs.min()), y, int(xs.max()), y2))
        y = y2 + 1
    return bands


def bbox_in(prev, cur, xa, xb, tol=0):
    """只在 [xa, xb] 这段列里找变化包围盒；没变化返回 None"""
    m = _mask(prev, cur, tol)[:, xa:xb + 1]
    if not m.any():
        return None
    ys, xs = np.where(m)
    return (int(xs.min()) + xa, int(ys.min()), int(xs.max()) + xa, int(ys.max()))


def rects_payload(rects, cur):
    """把若干矩形编码成一条 RECTS 帧"""
    out = bytearray(b"\x02" + bytes([len(rects)]))
    for b in rects:
        s = rle(cur, *b)
        out += struct.pack("<HHHH", *b) + struct.pack("<I", len(s)) + s
    return bytes(out)


def rects_body(prev, cur, cur_px, tol=0):
    """相对上一帧的 RECTS 帧：整幅包围盒 vs 竖直分带，取小的。

    返回 (payload, rects)。rects 用于更新编码器里维护的「屏幕上此刻显示
    的是什么」，避免容差把误差一轮轮累积下去。

    为什么用"竖直分带各自的包围盒"而不是行条带：行条带是按行合并、
    再取该段行里变化像素的 x 范围，一旦这几行只在左边变、那几行只在右边变，
    条带就会把中间漏掉，屏幕上就是"半边在动、半边停住"。
    分带是每一竖条各自求完整包围盒，条内每一个变化像素都一定被覆盖。"""
    bb = changed_bbox(prev, cur, tol)
    if not bb:
        s = rle(cur_px, 0, 0, 0, 0)   # 一点没变：塞一个 1x1 像素
        return (b"\x02\x01" + struct.pack("<HHHH", 0, 0, 0, 0)
                + struct.pack("<I", len(s)) + s, [(0, 0, 0, 0)])

    cands = [(_pad_rect(bb),)]
    for nseg in (2, 3, 4, 6):
        seg = (W + nseg - 1) // nseg
        rects = []
        for i in range(nseg):
            xa = i * seg
            xb = min(W, (i + 1) * seg) - 1
            if xa > xb:
                continue
            sub = bbox_in(prev, cur, xa, xb, tol)
            if sub:
                rects.append(_pad_rect(sub))
        if 1 < len(rects) <= 8:
            cands.append(tuple(rects))
    best = min(cands, key=lambda rs: len(rects_payload(rs, cur_px)))
    return rects_payload(best, cur_px), list(best)


def encode(frames, fps, key_every=0, loop_patch=True, tol=None):
    """key_every=0 表示只有第 0 帧是整帧，其余全靠前一帧差分；
    末尾再追加一个从最后一帧回到第 0 帧的“闭环补丁”，让循环播放时
    不需要重新整帧刷屏（否则每圈都会卡一下）。

    tol 是差分容差（每通道级数，None 用全局 TOL）。encode 内部维护一个
    shown 帧，代表「屏幕上此刻真正显示的像素」，差分都相对它算，这样容差
    漏掉的像素不会一轮轮漂移。"""
    tol = TOL if tol is None else tol
    px_frames, raw_frames = [], []
    for f in frames:
        px, raw = to565(f)
        px_frames.append(px)
        raw_frames.append(raw)
    px_np = [np.asarray(p, np.int32).reshape(H, W) for p in px_frames]
    shown = px_np[0].copy()

    body = bytearray()
    modes = {0: 0, 1: 0, 2: 0}
    for i, px in enumerate(px_frames):
        if i == 0 or (key_every and i % key_every == 0):
            payload = b"\x00" + struct.pack("<I", FRAME_BYTES) + raw_frames[i]
            shown = px_np[i].copy()
        else:
            s = rle(px, 0, 0, W - 1, H - 1)
            rb, rects = rects_body(shown, px_np[i], px, tol)
            cands = [b"\x01" + struct.pack("<I", len(s)) + s, rb]
            payload = min(cands, key=len)
            if payload is rb:
                for (x0, y0, x1, y1) in rects:
                    shown[y0:y1 + 1, x0:x1 + 1] = px_np[i][y0:y1 + 1, x0:x1 + 1]
            else:
                shown = px_np[i].copy()
        modes[payload[0]] += 1
        body += payload

    patch_len = 0
    if loop_patch and len(px_frames) > 1:
        # 闭环补丁：从最后一帧（屏幕上此刻的状态）回到第 0 帧
        patch, _ = rects_body(shown, px_np[0], px_frames[0], tol)
        patch_len = len(patch)
        body += patch          # 不计入 header 的 frames，播放器按尾巴识别

    total = 16 + len(body)
    head = b"HLA1" + struct.pack("<HHHHI", W, H, len(px_frames), fps, total)
    return head + bytes(body), modes, patch_len


# ---------------- 串口 ----------------

def crc16(data):
    data = bytes(data)
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


class Link:
    def __init__(self, port, baud=921600, reset=True):
        self.ser = serial.Serial(port, baud, timeout=0.05, write_timeout=5,
                                 dsrdtr=False, rtscts=False, xonxoff=False)
        self.ser.dtr = False
        self.ser.rts = False
        if reset:
            self.ser.rts = True
            time.sleep(0.15)
            self.ser.rts = False
            time.sleep(2.0)
        self.ser.reset_input_buffer()

    def close(self):
        self.ser.close()

    def send_header(self, cmd, name="", arg=0):
        nm = name.encode("ascii", "replace")[:16].ljust(16, b"\x00")
        body = bytes([cmd, 0]) + nm + struct.pack("<I", arg)
        self.ser.write(MAGIC + body + struct.pack("<H", crc16(body)) + b"\x00\x00")
        self.ser.flush()

    def read_exact(self, n, timeout):
        end = time.time() + timeout
        buf = b""
        while len(buf) < n and time.time() < end:
            chunk = self.ser.read(n - len(buf))
            if chunk:
                buf += chunk
        if len(buf) < n:
            raise TimeoutError(f"超时：只收到 {len(buf)}/{n} 字节")
        return buf

    def read_reply(self, cmd, timeout=3.0):
        end = time.time() + timeout
        win = b""
        while time.time() < end:
            b = self.ser.read(1)
            if not b:
                continue
            win = (win + b)[-12:]
            if len(win) >= 12 and win[-12:-10] == MAGIC:
                f = win[-12:]
                if f[2] != cmd:
                    continue
                if crc16(f[2:8]) != struct.unpack("<H", f[8:10])[0]:
                    continue
                return f[3], struct.unpack("<I", f[4:8])[0]
        raise TimeoutError("没有收到应答")

    def send_chunk(self, data, retries=10):
        data = bytes(data)
        for _ in range(retries):
            self.ser.write(data + struct.pack("<H", crc16(data)))
            self.ser.flush()
            end = time.time() + 5.0
            while time.time() < end:
                b = self.ser.read(1)
                if not b:
                    continue
                ch = b.decode("latin-1")
                if ch == "A":
                    return
                if ch == "N":
                    break
                if ch == "E":
                    raise IOError("设备侧写入失败")
            else:
                raise TimeoutError("等 ACK 超时")
        raise IOError("这一块重试都没过")

    def stream(self, data):
        sent = 0
        t0 = time.time()
        while sent < len(data):
            part = data[sent:sent + CHUNK]
            self.send_chunk(part)
            sent += len(part)
        dt = time.time() - t0
        print(f"  传输 {len(data)} 字节，用时 {dt:.1f}s（{len(data)/dt/1024:.1f} KB/s）")

    def ping(self):
        for _ in range(10):
            self.send_header(CMD_PING)
            try:
                return self.read_reply(CMD_PING, timeout=1.0)
            except TimeoutError:
                continue
        raise TimeoutError("设备没响应")

    def anim_upload(self, payload, name, slot=0):
        self.send_header(CMD_ANIM_BEGIN, name=name, arg=((slot & 0xFF) << 24) | len(payload))
        st, val = self.read_reply(CMD_ANIM_BEGIN)
        if st != ST_OK:
            raise IOError(f"设备拒绝：{ST_NAMES.get(st, st)}")
        self.stream(payload)

    def anim_play(self, name, loops=0):
        self.send_header(CMD_ANIM_PLAY, name=name, arg=loops)
        return self.read_reply(CMD_ANIM_PLAY, timeout=10.0)

    def anim_stop(self):
        self.send_header(CMD_ANIM_STOP)
        return self.read_reply(CMD_ANIM_STOP, timeout=5.0)

    def anim_info(self, name):
        self.send_header(CMD_ANIM_INFO, name=name)
        st, n = self.read_reply(CMD_ANIM_INFO)
        txt = self.read_exact(n, 2.0).decode("utf-8", "replace") if n else ""
        return st, txt

    def drain_log(self, seconds):
        end = time.time() + seconds
        out = b""
        while time.time() < end:
            chunk = self.ser.read(4096)
            if chunk:
                out += chunk
        return out.decode("utf-8", "replace")


# ---------------- 演示素材 ----------------

def demo_frames(n=24, fps=12):
    frames = []
    for i in range(n):
        im = Image.new("RGB", (W, H), (10, 12, 24))
        d = ImageDraw.Draw(im)
        d.rectangle([0, 0, W - 1, 40], fill=(40, 60, 120))
        d.text((12, 14), "HLA1 ANIMATION", fill=(255, 255, 255))
        x = (i * 8) % (W - 40)
        d.ellipse([x, 90, x + 40, 130], fill=(255, 200, 0))
        d.rectangle([20, 170, 20 + (i + 1) * 8, 200], fill=(0, 220, 120))
        frames.append(im)
    return frames


def main():
    ap = argparse.ArgumentParser(description="HLA1 动画工具")
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--baud", type=int, default=921600)
    ap.add_argument("--no-reset", action="store_true")
    ap.add_argument("--tol", type=int, default=0,
                    help="差分容差，每通道允许多少级偏差不重写（0=严格）")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("stats", help="只编码看空间占用，不上传")
    p.add_argument("src", nargs="?", default="", help="gif 或图片目录，空为内置演示")
    p.add_argument("fps", nargs="?", type=int, default=12)

    p = sub.add_parser("upload", help="编码并上传")
    p.add_argument("src", help="gif 文件、图片目录，或 - 用内置演示动画")
    p.add_argument("name")
    p.add_argument("--fps", type=int, default=12)
    p.add_argument("--slot", type=int, default=0, help="写到哪个裸区槽（0/1/2）")

    p = sub.add_parser("play")
    p.add_argument("name")
    p.add_argument("--loops", type=int, default=0)
    p.add_argument("--watch", type=float, default=3.0, help="播放后抓多少秒设备日志")

    sub.add_parser("stop")
    p = sub.add_parser("info")
    p.add_argument("name")

    args = ap.parse_args()

    if args.cmd == "stats":
        if not args.src:
            frames = demo_frames()
        elif os.path.isdir(args.src):
            frames, _ = frames_from_dir(args.src, args.fps)
        else:
            frames, _ = frames_from_gif(args.src)
        data, modes, patch = encode(frames, args.fps, tol=args.tol)
        per = len(data) / len(frames)
        print(f"帧数 {len(frames)}  每帧平均 {per:.0f} 字节  总 {len(data)} 字节"
              f"（{len(data)/1024:.0f} KB）")
        print(f"整帧未压缩要 {len(frames)*FRAME_BYTES/1024:.0f} KB，省了 "
              f"{100 - len(data)*100/(len(frames)*FRAME_BYTES):.0f}%")
        print(f"帧模式 KEY/RLE/RECTS = {modes[0]}/{modes[1]}/{modes[2]}")
        print(f"按 {args.fps} fps 可播 {len(frames)/args.fps:.1f} 秒")
        return 0

    k = Link(args.port, args.baud, reset=not args.no_reset)
    try:
        k.ping()
        if args.cmd == "upload":
            if args.src == "-":
                frames = demo_frames()
            elif os.path.isdir(args.src):
                frames, _ = frames_from_dir(args.src, args.fps)
            else:
                frames, delays = frames_from_gif(args.src)
            data, modes, patch = encode(frames, args.fps, tol=args.tol)
            print(f"编码完成：{len(frames)} 帧，{len(data)} 字节，"
                  f"KEY/RLE/RECTS={modes[0]}/{modes[1]}/{modes[2]}")
            k.anim_upload(data, args.name, slot=args.slot)
            st, txt = k.anim_info(args.name)
            print(f"板上确认：status={st} {txt}")
        elif args.cmd == "play":
            st, val = k.anim_play(args.name, args.loops)
            print(f"开始播放：status={st} 帧数={val}" if st == ST_OK else f"失败：{ST_NAMES.get(st, st)}")
            log = k.drain_log(args.watch)
            for line in log.splitlines():
                if line.strip():
                    print("  dev>", line.strip())
        elif args.cmd == "stop":
            st, val = k.anim_stop()
            print(f"已发送停止：status={st} 播放中={val}")
            time.sleep(0.5)
            log = k.drain_log(1.5)
            for line in log.splitlines():
                if line.strip():
                    print("  dev>", line.strip())
        elif args.cmd == "info":
            st, txt = k.anim_info(args.name)
            print(f"status={st} {txt}")
    except (IOError, TimeoutError) as e:
        sys.exit(f"出错：{e}")
    finally:
        k.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
