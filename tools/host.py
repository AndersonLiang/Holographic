#!/usr/bin/env python3
"""
host.py — 把电脑上的图片发到 ESP8266 那块 240x240 屏上，或者存进它的 SPIFFS。

用法（依赖 pyserial + pillow，用 uv 跑，不用装到系统里）：

    uv run --with pyserial --with pillow tools/host.py --port COM6 info
    uv run --with pyserial --with pillow tools/host.py --port COM6 show  a.png
    uv run --with pyserial --with pillow tools/host.py --port COM6 save  a.png  cat1
    uv run --with pyserial --with pillow tools/host.py --port COM6 play  cat1
    uv run --with pyserial --with pillow tools/host.py --port COM6 list
    uv run --with pyserial --with pillow tools/host.py --port COM6 del   cat1
    uv run --with pyserial --with pillow tools/host.py --port COM6 format

协议见固件里的 include/link.h，两边必须一致。
"""

import argparse
import os
import struct
import sys
import time

import serial
from PIL import Image

MAGIC = b"\xA5\x5A"
HDR_LEN = 28
CHUNK = 1024
IMG_W, IMG_H = 240, 240
IMG_BYTES = IMG_W * IMG_H * 2

CMD_PING = 0x01
CMD_INFO = 0x02
CMD_SHOW = 0x10
CMD_SAVE = 0x11
CMD_PLAY = 0x12
CMD_LIST = 0x13
CMD_DEL = 0x14
CMD_FORMAT = 0x15

ST_OK = 0
ST_NAMES = {
    1: "不认识的命令",
    2: "长度不对",
    3: "名字为空/太长",
    4: "文件系统没挂上",
    5: "打开/读文件失败",
    6: "文件尺寸不是一帧",
    7: "传输中断",
}


def crc16(data: bytes) -> int:
    """CCITT-FALSE，和固件里那份逐位实现等价。"""
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def image_to_rgb565(path: str, fit: str = "cover") -> bytes:
    """读图 -> 240x240 -> RGB565 大端字节流（每个像素先高字节）。"""
    im = Image.open(path).convert("RGB")
    if fit == "cover":
        # 等比铺满，多出来的裁掉，不拉伸变形
        scale = max(IMG_W / im.width, IMG_H / im.height)
        nw, nh = max(1, round(im.width * scale)), max(1, round(im.height * scale))
        im = im.resize((nw, nh), Image.LANCZOS)
        left = (nw - IMG_W) // 2
        top = (nh - IMG_H) // 2
        im = im.crop((left, top, left + IMG_W, top + IMG_H))
    else:
        im = im.resize((IMG_W, IMG_H), Image.LANCZOS)

    out = bytearray(IMG_BYTES)
    raw = im.tobytes()  # RGB 三元组流
    i = 0
    for j in range(0, len(raw), 3):
        r = raw[j]
        g = raw[j + 1]
        b = raw[j + 2]
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        out[i] = v >> 8
        out[i + 1] = v & 0xFF
        i += 2
    return bytes(out)


class Link:
    def __init__(self, port: str, baud: int, reset: bool = True):
        # dsrdtr/独占打开：不要一动就自动复位
        self.ser = serial.Serial(port, baud, timeout=0.05, write_timeout=5,
                                 dsrdtr=False, rtscts=False, xonxoff=False)
        self.ser.dtr = False
        self.ser.rts = False
        if reset:
            # 标准自动复位时序：拉 RTS 复位，再放开
            self.ser.rts = True
            time.sleep(0.15)
            self.ser.rts = False
            time.sleep(2.0)
        self.ser.reset_input_buffer()

    def close(self):
        self.ser.close()

    # ---------- 底层 ----------

    def send_header(self, cmd: int, name: str = "", arg: int = 0):
        nm = name.encode("ascii", "replace")[:16].ljust(16, b"\x00")
        body = bytes([cmd, 0]) + nm + struct.pack("<I", arg)
        frame = MAGIC + body + struct.pack("<H", crc16(body)) + b"\x00\x00"
        assert len(frame) == HDR_LEN, len(frame)
        self.ser.write(frame)
        self.ser.flush()

    def read_exact(self, n: int, timeout: float) -> bytes:
        end = time.time() + timeout
        buf = b""
        while len(buf) < n and time.time() < end:
            chunk = self.ser.read(n - len(buf))
            if chunk:
                buf += chunk
        if len(buf) < n:
            raise TimeoutError(f"超时：只收到 {len(buf)}/{n} 字节")
        return buf

    def read_reply(self, cmd: int, timeout: float = 3.0):
        """跳过设备打印的文本，找到属于本次命令的应答帧。"""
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
                body = f[2:8]
                if crc16(body) != struct.unpack("<H", f[8:10])[0]:
                    continue
                status = f[3]
                val = struct.unpack("<I", f[4:8])[0]
                return status, val
        raise TimeoutError("没有收到应答")

    def send_chunk(self, data: bytes, retries: int = 10):
        n = len(data)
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
                # 其他字节是设备打印的日志，跳过
            else:
                raise TimeoutError("等 ACK 超时")
        raise IOError(f"这一块重试 {retries} 次都没过（数据 {n} 字节）")

    def stream(self, data: bytes, progress: bool = True):
        total = len(data)
        sent = 0
        t0 = time.time()
        while sent < total:
            part = data[sent:sent + CHUNK]
            self.send_chunk(part)
            sent += len(part)
            if progress and sys.stdout.isatty():
                pct = sent * 100 // total
                sys.stdout.write(f"\r  {sent}/{total} 字节  {pct}%")
                sys.stdout.flush()
        if progress and sys.stdout.isatty():
            dt = time.time() - t0
            sys.stdout.write(f"\r  完成 {total} 字节，用时 {dt:.1f}s ({total/dt/1024:.1f} KB/s)\n")
            sys.stdout.flush()

    # ---------- 命令 ----------

    def ping(self):
        for _ in range(10):
            self.send_header(CMD_PING)
            try:
                return self.read_reply(CMD_PING, timeout=1.0)
            except TimeoutError:
                continue
        raise TimeoutError("设备没响应：检查串口号、波特率，以及固件是否带 link 协议")

    def info(self):
        self.send_header(CMD_INFO)
        st, n = self.read_reply(CMD_INFO)
        txt = self.read_exact(n, 2.0).decode("utf-8", "replace") if n else ""
        return st, txt

    def list(self):
        self.send_header(CMD_LIST)
        st, n = self.read_reply(CMD_LIST)
        txt = self.read_exact(n, 2.0).decode("utf-8", "replace") if n else ""
        return st, txt

    def show(self, payload: bytes):
        self.send_header(CMD_SHOW, arg=len(payload))
        st, val = self.read_reply(CMD_SHOW)
        if st != ST_OK:
            raise IOError(f"设备拒绝：{ST_NAMES.get(st, st)}")
        self.stream(payload)
        return True

    def save(self, payload: bytes, name: str):
        self.send_header(CMD_SAVE, name=name, arg=len(payload))
        st, val = self.read_reply(CMD_SAVE)
        if st != ST_OK:
            raise IOError(f"设备拒绝：{ST_NAMES.get(st, st)}")
        self.stream(payload)
        return True

    def play(self, name: str):
        self.send_header(CMD_PLAY, name=name)
        return self.read_reply(CMD_PLAY, timeout=10.0)

    def delete(self, name: str):
        self.send_header(CMD_DEL, name=name)
        return self.read_reply(CMD_DEL)

    def format(self):
        self.send_header(CMD_FORMAT)
        return self.read_reply(CMD_FORMAT, timeout=120.0)


def main():
    ap = argparse.ArgumentParser(description="把图片发到 ESP8266 + ST7789 屏")
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--baud", type=int, default=921600)
    ap.add_argument("--no-reset", action="store_true", help="打开串口后不要复位设备")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("ping", help="探测设备")
    p = sub.add_parser("info", help="看文件系统容量")
    p = sub.add_parser("list", help="列出已存的图")
    p = sub.add_parser("show", help="一张图直接上屏（不存）")
    p.add_argument("image")
    p.add_argument("--fit", choices=["cover", "stretch"], default="cover")
    p = sub.add_parser("save", help="把图存进 SPIFFS")
    p.add_argument("image")
    p.add_argument("name")
    p.add_argument("--fit", choices=["cover", "stretch"], default="cover")
    p = sub.add_parser("play", help="显示已存的图")
    p.add_argument("name")
    p = sub.add_parser("del", help="删除已存的图")
    p.add_argument("name")
    p = sub.add_parser("format", help="擦掉整个 3.5MB 区（约 20 秒）")

    args = ap.parse_args()

    if args.cmd in ("show", "save"):
        if not os.path.isfile(args.image):
            sys.exit(f"找不到图片：{args.image}")
        payload = image_to_rgb565(args.image, args.fit)
    else:
        payload = b""

    k = Link(args.port, args.baud, reset=not args.no_reset)
    try:
        if args.cmd == "ping":
            st, val = k.ping()
            print(f"OK  status={st} 协议版本={val}")
        elif args.cmd == "info":
            k.ping()
            st, txt = k.info()
            print(f"status={st} {txt}")
            for part in txt.split():
                if part.startswith("free="):
                    frames = int(part[5:]) // (240 * 240 * 2)
                    print(f"还能存约 {frames} 张全屏图（每张 115200 字节）")
        elif args.cmd == "list":
            k.ping()
            st, txt = k.list()
            if not txt:
                print("(空)")
            else:
                for line in txt.strip().splitlines():
                    nm, _, size = line.rpartition(":")
                    print(f"{nm:<24} {int(size):>8} 字节")
        elif args.cmd == "show":
            k.ping()
            k.show(payload)
            print("已上屏")
        elif args.cmd == "save":
            k.ping()
            k.save(payload, args.name)
            print(f"已保存为 {args.name}")
        elif args.cmd == "play":
            k.ping()
            st, val = k.play(args.name)
            print(f"已上屏: {args.name}" if st == ST_OK else f"失败：{ST_NAMES.get(st, st)}")
        elif args.cmd == "del":
            k.ping()
            st, val = k.delete(args.name)
            print("已删除" if st == ST_OK else f"失败：{ST_NAMES.get(st, st)}")
        elif args.cmd == "format":
            k.ping()
            print("擦除中，约 20 秒 …")
            st, freeb = k.format()
            print(f"完成，剩余 {freeb} 字节" if st == ST_OK else f"失败：{ST_NAMES.get(st, st)}")
    except (IOError, TimeoutError) as e:
        sys.exit(f"出错：{e}")
    finally:
        k.close()


if __name__ == "__main__":
    main()
