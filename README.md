# Holographic — 电脑发图 → ESP8266 → 240×240 屏

一块焊死的成品小板（ESP8266 + 四线 SPI 的 ST7789 240×240）。固件用 **ESP8266 RTOS SDK**（不是 Arduino），
电脑上跑一个 Python 小工具，把任意图片按 RGB565 压好、通过串口（921600）推给板子，直接上屏或者存进
板载 3.48MB 文件系统里，以后随时调出来显示。

---

## 1. 硬件

| 信号 | 引脚 | 说明 |
|---|---|---|
| MOSI | GPIO13 | HSPID，功能 2 |
| SCLK | GPIO14 | HSPICLK，功能 2 |
| CS | GPIO15 | 普通 GPIO 输出 |
| DC | GPIO0 | 普通 GPIO 输出 |
| RST | GPIO2 | 普通 GPIO 输出 |
| BL | GPIO5 | 背光，**低电平点亮** |

串口走 UART0（GPIO1/GPIO3）→ CH340 → 电脑 **COM6**，921600 波特。
接线在 `include/board_pins.h` 里是唯一真相，改引脚只改这一个文件（写错会编译报错，不会亮不了屏）。

## 2. 目录

```
platformio.ini
include/board_pins.h     引脚
include/st7789.h         屏驱动接口 + 颜色宏 + 流式写像素
include/imgstore.h       SPIFFS 图库接口
include/link.h           串口协议（PC 端必须与它一致）
include/hla.h            HLA1 动画容器格式 + 播放接口（格式权威定义在注释里）
src/main.c               开机：点屏 → 画就绪画面 → 起协议任务
src/st7789.c             HSPI 寄存器级驱动
src/imgstore.c           自持 spiffs 实例 + Flash HAL
src/hla.c                HLA1 播放器：解码 RLE/RECTS + 闭环补丁 + seek 循环 + 计时打印
src/link.c               中断收字节 + 环形缓冲 + 命令解析 + 动画上传/播放任务
tools/hla_tool.py        Python 参考编码器 + 上传/播放（--watch 抓设备日志）
tools/host.py            电脑端发送工具（图片时代的老脚本，仍可用）
tools/test-pattern.png   240×240 测试图
```

## 3. 编译烧录

```powershell
$env:PLATFORMIO_CORE_DIR='D:\platformio\core'
D:\platformio\core\penv\Scripts\platformio.exe run -d D:\development\Holographic -e nodemcuv2 -t upload
```

当前占用：Flash 81.4%（306,600 / 376,832），RAM 55.7%（45,650 / 81,920）。
读 Flash 时 `HLA_RD_BUF`（`src/hla.c`）是 2048 字节：SPIFFS 每次读调用的固定开销很大，512 字节缓冲只能跑到 134KB/s，2048 字节能到 414KB/s（再上 4096 会让堆不够、播放任务起不来）。

RAM 里最紧的是播放时（`anim_play` 任务栈 2048B + RLE 输出缓冲），所以 `FS_CACHE` 只能给 16 页。
PlatformIO 偶发 `TypeError: 'int' object does not support item assignment` 之类的上传报错，
**直接重试即可**，不是代码问题。

## 4. 用起来

```powershell
$env:UV_DEFAULT_INDEX='https://pypi.tuna.tsinghua.edu.cn/simple'
cd D:\development\Holographic

# 一张图直接上屏（不占空间）
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 show D:\pic\a.jpg

# 存进板子，以后随时放
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 save D:\pic\a.jpg cover
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 play cover

# 看容量 / 看有什么 / 删除 / 全清
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 info
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 list
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 del cover
uv run --with pyserial --with pillow --python 3.12 tools\host.py --port COM6 format
```

| 命令 | 作用 |
|---|---|
| `ping` | 探测设备与协议版本 |
| `info` | 文件系统总量/已用/剩余，并换算还能存几张全屏图 |
| `show <图>` | 图直接上屏，不写 Flash |
| `save <图> <名字>` | 存进 Flash（名字 ≤ 24 字符） |
| `play <名字>` | 从 Flash 读出来上屏 |
| `list` / `del <名字>` | 列目录 / 删除 |
| `format` | 擦掉整个图库区，约 18 秒 |

`--fit cover`（默认，等比铺满后裁掉多余）或 `--fit stretch`（拉伸变形）。
宽高比不是 1:1 的图片建议 cover。

## 5. 为什么文件系统只能到 0x3FB000（踩过的坑）

PlatformIO 烧录 ESP8266 时，除了固件还会写两块额外数据（见平台构建脚本 `FLASH_EXTRA_IMAGES`）：

```
0x3FC000  esp_init_data_default.bin   ← RF 初始化数据，首字节必须是 0x05
0x3FE000  blank.bin
```

一开始图库区划成 `0x80000 + 0x380000`（一直到 4MB 末尾），`format` 一执行就把这两块擦成了 0xFF，
之后芯片每次启动都卡在 phy 初始化，日志只剩反复的：

```
rst cause:2, boot mode:(3,6)
OS SDK ver: 1.5.0-dev(caff253) ...
rf_cal[0] !=0x05,is 0xFF
```

表现为：串口狂刷 `0x00`（921600 下看不清 74880 的启动文字）、屏幕没反应、但 esptool 还能正常
`chip_id` —— 芯片没坏，只是起不来。**重新烧一次固件就能恢复**（烧录会重写 0x3FC000）。

现在布局固定为：

```
0x00000 - 0x7FFFF   固件 + irom0 + 系统区
0x80000 - 0x3FAFFF  图库（SPIFFS，3.48MB，891 个扇区）
0x3FB000 - 0x3FFFFF  留给 SDK（RF 数据 / blank / system param）
```

`src/imgstore.c` 顶部有编译期护栏，谁把 `FS_SIZE` 改过界就直接 `#error`，不会再出现这种"看起来死了"的故障。

## 6. 串口协议（`include/link.h`）

请求 28 字节定长：

```
A5 5A | cmd | pad | name[16] | arg(u32 LE) | crc16([2..23]) | 00 00
```

应答 12 字节定长：

```
A5 5A | cmd | status | val(u32 LE) | crc16([2..7]) | 00 00
```

命令：`01 ping / 02 info / 10 show / 11 save / 12 play / 13 list / 14 del / 15 format`。
带数据的命令（show/save）在 OK 应答后进入分块，每块 = 最多 1024 字节 + 2 字节 CRC16，
设备回一字节 `A`/`N`/`E`，**整块校验通过才落屏/落 Flash**，所以重发不会错位。
状态码：`0 OK / 1 未知命令 / 2 参数 / 3 文件名 / 4 文件系统 / 5 文件 / 6 尺寸 / 7 传输`。

## 7. 能存多少、能不能做动画

一帧全屏 240×240 RGB565 = **115,200 字节（112.5KB）**。**不要**按"每帧整屏"的思路做动画：
3.48MB 只够 29 帧，等于没有。板子支持 HLA1 动画容器（`include/hla.h`），靠差分 + RLE
把同尺寸的图形动画压到原来的 1% 量级。

实测同一段 24 帧 @13fps 的演示 GIF：**24,605 字节**，板上 `avg 15.6ms/帧`、补丁帧 126ms，
四圈循环无残影。容量换算：

| 内容 | 每帧 | 3.3 MB 大约能放 |
|---|---|---|
| 纯色/线条动画 | 0.5~2 KB | 几分钟 |
| 图表、UI 演示 | 5~20 KB | 3~10 分钟 |
| 相机拍的视频/照片（矩形差分） | 90~120 KB | 3~4 秒 |
| 相机拍的视频/照片（行段差分 RUNS） | 30~45 KB | 15 秒左右 |

最后一档压不动是内容属性决定的（整屏每帧都在变），不是编码器偷懒。

### 帧模式 3（RUNS）与画质换帧率

这批"Q 版角色 + 照片背景"的素材实测相邻帧只有约 **20% 像素真变**，但矩形差分要发
约 **87%**（矩形把框内没变的像素一起重写）。`RUNS` 只发每行里真正连成片的像素段，
配合"变化容差 + 3x3 微尘过滤"，挥手那段 16 帧从 1,674,844 B 降到 **680,196 B**：

| 版本 | 体积 | avg 单帧 | max 单帧 | 实测观感 |
|---|---|---|---|---|
| 矩形差分 + 512 B 读缓冲 | 1,674,844 B | 782,919 µs | 1,848,849 µs | ≈0.5 fps |
| 矩形差分 + 2048 B 读缓冲 | 1,674,844 B | 304,340 µs | 604,994 µs | ≈3.3 fps |
| 行段差分 RUNS + 合并空隙 | 680,196 B | **123,233 µs** | 492,349 µs | ≈5 fps 稳定 |

几条实测结论（都是量出来的，不是估的）：

- **`--posterize`（色阶压平）几乎没用**：修好通道展开的 bug 后，100KB 只降到 86KB。
- **`--scale-up`（降分辨率再放大）也没用**：块平均后 2 倍 → 99KB、3 倍 → 79KB，
  因为 RLE 的 literal 仍是每像素 2 字节，马赛克换不来字节数。
- **`--quant` 是悬崖不是斜坡**：q≤5 只省 10~17%，q=6 直接掉到 108KB 但颜色毁掉。
- 真正有效的是「别发没变的像素」：行段 + 容差 + 微尘过滤，体积和耗时同时降到 1/2.4。
- `--merge-gap` 很有用：同一行两段之间空隙 ≤N 像素就并成一段，多写几个像素只要几微秒，
  少发一次设窗口（CASET/RASET/RAMWR，实测每段约 0.4ms）才是大头。
- 段数不是越多越好：闭环补丁那帧段数最多，走 RUNS 要 490ms，退回 RECTS 只要 230ms
  （编码器已改为补丁帧不用 RUNS）。
- **去掉背景是最大的杠杆**（实测最有效的一条）：同一段挥手素材，抠掉照片背景、只留人物放黑底后
  41 帧 @10fps 只要 **310~374 KB**，单帧 avg **26.3ms**（原来 16 帧要 1.67 MB、单帧 304ms）。
  原因有两层：背景照片的逐帧抖动噪点彻底消失，且画面里 2/3 的面积恒为黑色（RLE 一段就写完）。
  抠图用 `rembg` 的 `isnet-anime` 模型（专给二次元图训练），流程见 Studio 的 README。

动画命令：`16 anim_begin（名字 + 长度，随后分块传容器）/ 17 anim_play / 18 anim_stop / 19 anim_info`。
`anim_play` 收到后立刻回 OK，播放在独立任务里跑（2048 字节栈），期间 `show/save/anim_begin`
一律回 **BUSY(8)**，用 `anim_stop` 打断。

SPI 实测一帧全屏约 68ms（26.67MHz，理论 34.6ms），所以整屏重画的动画天花板在 15~25fps；
读取速度受 SPIFFS 碎片化影响很大（同一文件 226ms~1.78s 都出现过），**写满删满之后跑一次 format**
能明显变快。`FS_CACHE` 固定 16 页（2560B）：调到 32 页会让 RAM 到 58.8%，播放任务建不出来。

## 8. 排错对照

| 现象 | 原因 / 处理 |
|---|---|
| 屏幕只有底光、没画面 | 先 `ping` 看设备活不活；活了就 `show tools\test-pattern.png` 确认链路 |
| 串口收到成片 `0x00` | 芯片在重启循环：看是不是擦到了 0x3FC000（见第 5 节）。重烧固件恢复 |
| `[fs] NOT mounted` | 图库区没初始化，跑一次 `format` |
| `list` 里是乱码名字、`save` 失败 | 图库区残留别的固件的数据（厂家出厂固件就占了 1.7MB），先 `format` |
| `PermissionError(13)` / 打不开 COM6 | 别的程序（串口监视器）占着串口，关掉再试 |
| 上传时报 `TypeError: ...` | PlatformIO 的偶发问题，重试 |

## 9. 实时推流（CMD_STREAM 0x20）：不写 Flash，电脑直接把画面推到屏上

Flash 循环版有天花板：实测存盘只有 23~29KB/s，一帧 28KB 的动画存下来要等近 1 秒。
实时模式绕开存储，边收边画，链路能跑多快就是多快。

**串口波特率已从 921600 提到 2 Mbps**（`include/link.h` 的 `LINK_BAUD`）。
同一套 173px 素材，带宽从 80KB/s 提到 141KB/s，帧率从 2.8fps 提到 5.0fps。

帧格式（`reply` OK 之后逐帧）：

```
u8 mode
  mode 0：后面跟 115200 字节，整帧原始 RGB565 大端
  mode 1：u16 段数 + 每段 {u16 y, u16 x0, u16 len, u32 bytes, RLE 数据}
  mode 2：u8 矩形数 + 每矩形 {u16 x0,y0,x1,y1, u32 bytes, RLE 数据}
```

每画完一帧回一个 `'A'`（帧级停等），解码失败回 `'E'`。整条流不带 CRC。

两个坑，都踩过：

1. **流里绝对不能插 printf**。`'A'` 是上位机唯一的时间基准，任何日志字节都会被当成异常应答，
   现象是"推到第 9 帧突然报 设备回了意外字节 0x5B"——0x5B 就是 `[stream]` 那个方括号。
   现在 `g_link_stream_active` 置位期间，`monitor_task` 不再打印堆信息。
2. **上位机必须能跳过日志行**。设备偶尔还会打别的东西（串口是唯一通道），
   所以 `stream_send` 按行吞掉非 `A`/`E` 字节，而不是一见异常就报错。

推流时 `s_anim_playing` 会被拦（返回 BUSY），想推流先 `anim-stop`。
`arg=0` 表示一直等到空闲超时（3 秒没有新帧自动收尾），不会把设备永久卡在循环里。

## 10. 实测数据（173px / 125px 居中素材，41 帧）

| 链路 | 素材 | 差分参数 | 平均字节/帧 | 稳态帧率 |
|---|---|---|---|---|
| 921600 | 173px | tol 20 | 28.3KB | 2.8 fps |
| 2 Mbps | 173px | tol 20 | 28.3KB | 5.0 fps |
| 2 Mbps | 173px | tol 40 / runs 8 / gap 24 | 21.9KB | 5.7 fps |
| 2 Mbps | 125px | tol 20 | 16.1KB | 8.1 fps |
| 2 Mbps | 125px | tol 20（连推 5 圈 205 帧） | 14.2KB | 7.1 fps，0 失败 |

链路本身：2 Mbps 8N1 理论 200KB/s，实测有效 141KB/s（差额被 UART 中断和画屏占用吃掉）。
所以"能不能实时"的答案取决于每帧字节数：`fps ≈ 141000 / 每帧字节`。
要让 173px 到 8fps，每帧必须压到 17KB 以下——那是编码问题，不是带宽问题。
