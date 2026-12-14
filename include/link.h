/**
 * link.h — 上位机 <-> 屏幕 的串口协议（UART0，默认 921600 8N1）
 *
 * 帧格式（全部小端）：
 *   请求头 28 字节
 *     [0]      0xA5
 *     [1]      0x5A
 *     [2]      cmd
 *     [3]      0x00（保留）
 *     [4..19]  name[16]，ASCII，不足补 0
 *     [20..23] arg，u32
 *     [24..25] CRC16(CCITT-FALSE)，覆盖 [2..23]
 *     [26..27] 0x00 0x00（保留）
 *
 *   应答 12 字节
 *     [0] 0xA5  [1] 0x5A  [2] cmd  [3] status  [4..7] val(u32)  [8..9] CRC16(覆盖[2..7])  [10..11] 0
 *
 * 带数据的命令（SHOW / SAVE）在应答 OK 之后进入分块传输：
 *   每块 = 最多 LINK_CHUNK 字节数据 + 2 字节 CRC16(该块数据)
 *   设备回 1 字节：'A' 成功、'N' 校验失败/超时请重发、'E' 设备侧写入失败
 *   只有整块校验通过才会写进屏幕/Flash，所以重发一块不会造成错位。
 */
#ifndef LINK_H
#define LINK_H

#include <stdint.h>

/* 2 Mbps：推流时带宽就是天花板（921600 实测只能跑 80KB/s），
   提到 2M 后理论 200KB/s，实测见 README。USB 转串口芯片必须支持这个速率。 */
#define LINK_BAUD 2000000

/* 推流进行中时置 1：其它任务（如堆监控）必须闭嘴，
   否则日志字节会插进每帧那个 'A' 应答里，把上位机的时序搞乱。 */
extern volatile int g_link_stream_active;
#define LINK_HDR_LEN 28
#define LINK_CHUNK 1024

#define LINK_MAGIC0 0xA5
#define LINK_MAGIC1 0x5A

#define CMD_PING 0x01   /* 探测：回 status + 协议版本 */
#define CMD_INFO 0x02   /* 容量/文件数，回文本 */
#define CMD_SHOW 0x10   /* 收一帧直接上屏，arg = 字节数 */
#define CMD_SAVE 0x11   /* 收一帧存成文件，arg = 字节数，名字在头里 */
#define CMD_PLAY 0x12   /* 把文件内容显示到屏幕 */
#define CMD_LIST 0x13   /* 列目录，回文本 "名:字节数\n" */
#define CMD_DEL 0x14    /* 删文件 */
#define CMD_FORMAT 0x15 /* 擦掉整个 3.5MB 区（约 20 秒） */

/* ---- 动画（HLA1 容器，见 hla.h）---- */
#define CMD_ANIM_BEGIN 0x16 /* 收一个 .hla 文件存进 Flash，arg = 文件字节数，name = 名字 */
#define CMD_ANIM_PLAY 0x17  /* 播放，arg = 循环次数（0 = 无限） */
#define CMD_ANIM_STOP 0x18  /* 停止播放 */
#define CMD_ANIM_INFO 0x19  /* 只读头，回文本 "frames=.. fps=.. bytes=.." */

/* ---- 实时推流（不写 Flash，收到就上屏）----
 *
 * 为什么单独开一条命令：存 Flash 那条路上限只有 ~23KB/s（SPIFFS 擦写），
 * 而"实时播"根本不需要存——数据到了直接怼 ST7789，省掉擦写就只剩串口和面板的账。
 *
 * 流程：发 CMD_STREAM（arg = 帧数，0 = 一直收到超时）-> 设备回 OK
 *       之后一帧一帧地发：u8 mode + 负载（小端，无 CRC，帧级流控）
 *         mode 0 KEY  : 115200 字节 RGB565（大端，和现有约定一致）
 *         mode 1 RUNS : u16 段数 + 每段 [u16 y, u16 x0, u16 len, u32 bytes, RLE 数据]
 *         mode 2 RECTS: u8 矩形数 + 每矩形 [u16 x0,y0,x1,y1, u32 bytes, RLE 数据]
 *       每帧画完设备回 1 字节 'A'；上位机等到 'A' 再发下一帧（帧级停等，
 *       不是"每 1024 字节停等"，所以 28KB 的一帧只有 1 次往返）。 */
#define CMD_STREAM 0x20

#define ST_OK 0
#define ST_ERR_CMD 1    /* 不认识的命令 */
#define ST_ERR_ARG 2    /* 长度不对 */
#define ST_ERR_NAME 3   /* 名字为空 / 太长 */
#define ST_ERR_FS 4     /* 文件系统没挂上 */
#define ST_ERR_FILE 5   /* 打开/读失败 */
#define ST_ERR_SIZE 6   /* 文件尺寸不是一帧 */
#define ST_ERR_XFER 7   /* 传输中断 */
#define ST_ERR_BUSY 8   /* 正在放动画 / 屏被占用 */

/* 启动串口接收 + 协议任务 */
void link_start(void);

#endif /* LINK_H */
