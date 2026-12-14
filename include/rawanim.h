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

/* 布局：0x200000 起 2MB。前面 1.5MB 仍是 SPIFFS（放单图）。 */
#define RAW_ADDR 0x200000u
#define RAW_SIZE 0x1FB000u /* 停到 0x3FB000，后面留给 RF 初始化数据 */
#define RAW_DATA (RAW_ADDR + 0x1000u)
#define RAW_CAP  (RAW_SIZE - 0x1000u)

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
