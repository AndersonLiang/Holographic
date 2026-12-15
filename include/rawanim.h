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
 * 三个槽：板上可以同时常驻三个动画（"工作中"/"空闲"/"打字中"），切换时不用重传。
 *   槽0  0x200000 元信息 + 0x201000 起 996KB 数据
 *   槽1  0x2FA000 元信息 + 0x2FB000 起 996KB 数据
 *   槽2  0x100000 元信息 + 0x101000 起 996KB 数据
 *   0x1FB000 这颗扇区在这块板子上擦不掉也写不进（写完读回全 0x00），
 *   所以槽2 的数据停在它前面，槽0/槽1 也在它上面方结束。
 *   前面 0x80000~0x100000 是 SPIFFS（512KB，放单图）。
 *
 * 每槽只放一个动画，写入即覆盖该槽，不影响其他槽。
 */
#ifndef RAWANIM_H
#define RAWANIM_H

#include <stdint.h>

#define RAW_ADDR_S0 0x200000u /* 槽0 元信息扇区 */
#define RAW_DATA_S0 0x201000u /* 槽0 数据起点 */
#define RAW_CAP_S0 0xF9000u   /* 槽0 容量：0x201000~0x2FA000 */

#define RAW_ADDR_S1 0x2FA000u /* 槽1 元信息扇区 */
#define RAW_DATA_S1 0x2FB000u /* 槽1 数据起点 */
#define RAW_CAP_S1 0xF9000u   /* 槽1 容量：0x2FB000~0x3F4000 */

#define RAW_ADDR_S2 0x100000u /* 槽2 元信息扇区 */
#define RAW_DATA_S2 0x101000u /* 槽2 数据起点 */
#define RAW_CAP_S2 0xF9000u   /* 槽2 容量：0x101000~0x1FA000 */

#define RAW_SLOTS 3
#define RAW_CAP_MAX RAW_CAP_S0 /* 单槽最大容量（写协议头时用来校验） */

/* 槽号 -> 元信息地址 / 数据起点 / 容量；槽号非法返回 0 */
uint32_t rawanim_meta_addr(int slot);
uint32_t rawanim_data_addr(int slot);
uint32_t rawanim_capacity(int slot);

/* 槽内逻辑偏移 -> 物理地址；从该偏移起还能连续读多少字节 */
uint32_t rawanim_phys(int slot, uint32_t off);
uint32_t rawanim_run(int slot, uint32_t off);

int rawanim_init(void);

/* 开始接收一个动画：记下名字和总长度，擦除游标回到数据区开头。
 * 返回 0 成功；-1 表示槽号不对或长度超该槽容量。 */
int rawanim_begin(int slot, const char *name, uint32_t total);

/* 顺序追加数据，off 是相对数据区开头的偏移（调用方自己累加）。
 * 边写边擦扇区，不用先把整槽全擦一遍。 */
int rawanim_write(int slot, uint32_t off, const void *buf, uint32_t len);

/* 全部写完后落元信息，从这一刻起才可播放 */
int rawanim_finish(int slot, uint16_t frames, uint8_t fps);

/* 按名字找动画：命中返回 0，同时给出槽号、长度、帧数、帧率。
 * 两个槽都找，槽0 优先。 */
int rawanim_find(const char *name, int *slot, uint32_t *len, uint16_t *frames, uint8_t *fps);

/* 查指定槽里是什么（不看名字），没内容返回 -1 */
int rawanim_slot_info(int slot, char *name, uint32_t *len, uint16_t *frames, uint8_t *fps);

/* 清掉该槽的元信息（等于删除） */
int rawanim_clear(int slot);

#endif
