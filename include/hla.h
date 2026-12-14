/**
 * hla.h — HLA1 动画容器（存在 SPIFFS 里，边读边解边推屏）
 *
 * 为什么不是"一堆整帧文件"：一帧 240x240x2 = 115200 字节，3MB 只够 26 帧。
 * 这里用三种帧模式自适应，压缩后同样空间能放几百到上千帧：
 *
 *   文件头 16 字节（小端）
 *     [0..3]   'H','L','A','1'
 *     [4..5]   u16 w          （240）
 *     [6..7]   u16 h          （240）
 *     [8..9]   u16 frames
 *     [10..11] u16 fps
 *     [12..15] u32 total      （整个文件字节数，用来校验）
 *
 *   之后每帧：u8 mode + 负载
 *     0 KEY   : u32 frame_bytes + w*h*2 原始 RGB565（大端，与 SHOW 一致）
 *     1 RLE   : u32 frame_bytes + 整屏 RLE 流
 *     2 RECTS : u8 n + n*(u16 x0,y0,x1,y1 + u32 bytes + 该矩形 RLE 流)
 *     3 RUNS  : u16 n + n*(u16 y,x0,len + u32 bytes + 该行段的 RLE 流)
 *
 *   为什么有 RUNS：矩形会把框内"没变"的像素一起重发。实测这批素材相邻帧只有
 *   约 20% 像素真变，但矩形方式每帧要发约 87%（约 100KB）。RUNS 只写每行里
 *   真正连成片的像素段，空隙一个字节都不发，配合同步的变化容差与 3x3 微尘过滤，
 *   同样 16 帧从 1,674,844 B 降到 680,196 B，单帧耗时从 304ms 降到 123ms。
 *   注意每段都要发一次设窗口序列（CASET/RASET/RAMWR），实测每段约 0.4ms，
 *   所以段数不能失控：编码器会在段数过多时自动退回 RECTS。
 *
 *   RLE 流 = 若干 op，op 覆盖的像素数正好等于目标像素数：
 *     0x00 repeat : u16 count, u16 color
 *     0x01 literal: u16 count, count*2 字节像素
 *
 *   文件尾巴（可选，不算在 frames 里）：一个 RECTS 帧，
 *   内容是"最后一帧 -> 第 0 帧"的差分。播放器发现读完 frames 帧后
 *   还有数据，就把它当闭环补丁打上去，然后 seek 回第 1 帧接着循环，
 *   这样循环播放时不会每圈都整帧重刷（整帧重刷在 26.67MHz 下要 200ms+）。
 *
 * 播放时不需要整帧缓冲（ESP8266 只有 ~80KB RAM，一帧 115200 字节放不下）：
 * 屏的 GRAM 本身就是"上一帧"，差分帧只把变化的矩形重写一遍。
 */
#ifndef HLA_H
#define HLA_H

#include <stdint.h>

typedef struct {
    uint16_t w;
    uint16_t h;
    uint16_t frames;
    uint16_t fps;
    uint32_t total;
    uint32_t bytes;
    uint8_t first_mode;
} hla_info_t;

/* 只读文件头，不播放 */
int hla_read_info(const char *name, hla_info_t *out);

/* 播放。loops=0 表示无限循环，*stop 置 1 时尽快退出。
 * 返回 0 正常结束，<0 出错（文件不存在/头不对/读失败）。 */
int hla_play_file(const char *name, uint32_t loops, volatile int *stop);

#endif /* HLA_H */
