/**
 * rawanim.h — 裸动画区：把动画文件按扇区顺序存在 Flash 上，绕开 SPIFFS
 *
 * 为什么要单开一块：
 *   播放一帧 30KB，走 SPIFFS 读要 250ms（约 120KB/s），因为 SPIFFS 每读一段
 *   都要翻页索引，索引一被挤出缓存就得重读 Flash。写一帧只要 46ms，
 *   读比写慢五倍，整帧被拖到 300ms，屏幕上一道撕裂线就停在那儿慢慢往下挪。
 *   改成把动画放在一段连续扇区上，播放时 spi_flash_read 直接整块读，
 *   没有索引、没有查找，30KB 几十毫秒就能进内存。
 *
 * 代价：这一块只放一个动画（换素材就覆盖），元信息一个扇区，数据从下一个扇区起。
 */
#ifndef RAWANIM_H
#define RAWANIM_H

#include <stdint.h>

/* 布局：两段裸区，中间跨过一颗坏扇区。
 *
 * 0x1FB000 这颗扇区在这块板子上擦不掉也写不进（写完读回全 0x00），把
 * 65 帧 12fps 的站立动画（2.2MB）整段放进去，播到第 12 帧就解不动。
 * 所以数据分两段，绕开它：
 *   段1  0x200000 元信息 + 0x201000~0x3FB000 数据（2.0MB）
 *   段2  0x100000 起 0x101000~0x1FA000 数据（约 1.0MB），停在坏扇区前面
 * 逻辑上仍是一段连续数据，越过分界时物理地址跳一下，读的人不用管。
 *
 * 前面 0x80000~0x100000 是 SPIFFS（512KB，放单图）。 */
#define RAW_ADDR 0x200000u          /* 段1 起点（元信息扇区） */
#define RAW_DATA 0x201000u          /* 段1 数据起点 */
#define RAW_CAP1 0x1FA000u          /* 段1 容量：0x201000~0x3FB000 */
#define RAW_ADDR2 0x100000u         /* 段2 起点 */
#define RAW_DATA2 0x101000u         /* 段2 数据起点 */
#define RAW_CAP2 0xF9000u           /* 段2 容量：0x101000~0x1FA000 */
#define RAW_CAP (RAW_CAP1 + RAW_CAP2)

/* 逻辑偏移 -> 物理地址；从该偏移起还能连续读多少字节（不跨段） */
uint32_t rawanim_phys(uint32_t off);
uint32_t rawanim_run(uint32_t off);

int rawanim_init(void);

/* 开始接收一个动画：记下名字和总长度，擦除游标回到数据区开头。
 * 返回 0 成功；-1 表示长度超容量。 */
int rawanim_begin(const char *name, uint32_t total);

/* 顺序追加数据，off 是相对数据区开头的偏移（调用方自己累加）。
 * 边写边擦扇区，不用先把 1.3MB 全擦一遍。 */
int rawanim_write(uint32_t off, const void *buf, uint32_t len);

/* 全部写完后落元信息，从这一刻起才可播放 */
int rawanim_finish(uint16_t frames, uint8_t fps);

/* 查询：名字匹配且已写完才返回 0，同时给出数据区物理地址与长度 */
int rawanim_find(const char *name, uint32_t *addr, uint32_t *len,
                 uint16_t *frames, uint8_t *fps);

/* 清掉元信息（等于删除） */
int rawanim_clear(void);

#endif
