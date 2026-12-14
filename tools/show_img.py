#!/usr/bin/env python3
"""show_img.py —— 把一张图片直接显示到屏上（CMD_SHOW），不写 Flash。

用法：

    python tools/show_img.py --port COM11 --baud 2000000 图片路径
    python tools/show_img.py --port COM11 --baud 2000000 图片路径 --no-reset --fit stretch

为什么单独写一个：hla_tool.py 只管动画容器（上传/播放），没有"显示单图"的命令；
而 SHOW 走的是另一条路径——设备收满 115200 字节直接推进屏，不落盘、没有文件系统开销。

注意：设备在播放动画时 SHOW 会返回"设备正忙"，先跑 hla_tool.py stop。
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from PIL import Image

import hla_tool as T


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image", help="图片路径（jpg/png/gif 都行，GIF 只取第一帧）")
    ap.add_argument("--port", default="COM11")
    ap.add_argument("--baud", type=int, default=2000000, help="固件 LINK_BAUD 是 2000000")
    ap.add_argument("--no-reset", action="store_true", help="不重启设备（省 2 秒）")
    ap.add_argument("--fit", default="cover", choices=["cover", "stretch"],
                    help="cover=等比裁切填满，stretch=拉伸填满")
    a = ap.parse_args()

    im = Image.open(a.image)
    im = T.fit240(im, a.fit)
    _, data = T.to565(im)
    print(f"{os.path.basename(a.image)} -> 240x240，{len(data)} 字节")

    link = T.Link(a.port, a.baud, reset=not a.no_reset)
    try:
        link.ping()
        link.send_header(T.CMD_SHOW, arg=T.FRAME_BYTES)
        st, _val = link.read_reply(T.CMD_SHOW, timeout=5.0)
        if st != T.ST_OK:
            raise SystemExit(f"设备拒绝：{T.ST_NAMES.get(st, st)}（动画在播就先跑 stop）")
        link.stream(data)
        print("已上屏")
    finally:
        link.close()


if __name__ == "__main__":
    main()
