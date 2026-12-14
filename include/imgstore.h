/**
 * imgstore.h — 把 4MB Flash 尾部当成文件系统用（SPIFFS）
 *
 * 布局（这块板 4MB）：
 *   0x000000 ~ 0x07B000  固件（app 用掉的不到 0x5D000）
 *   0x07B000 ~ 0x080000  RF 校准 / 系统参数（user_rf_cal_sector_set 定的，别碰）
 *   0x080000 ~ 0x400000  ← 就是这里，3.5MB 给 SPIFFS
 *
 * 一个文件 = 一整帧 240x240 的 RGB565 原始像素，115200 字节。
 * 3.5MB 大约能放 31 帧。
 */
#ifndef IMGSTORE_H
#define IMGSTORE_H

#include <stdint.h>

#define IMG_W 240
#define IMG_H 240
#define IMG_BYTES (IMG_W * IMG_H * 2) /* 115200 */

/* SPIFFS 名字最长 31 字符（含开头的 '/'），这里留点余量 */
#define IMG_NAME_MAX 24

/* 挂载。成功 0，失败 -1（失败一般意味着这块区域还没被格式化成 SPIFFS） */
int imgstore_init(void);

/* 逐扇区擦除整个 3.5MB 区并重新挂载。很慢（十几秒），会边擦边让出 CPU */
int imgstore_erase_all(void);

/* 文件操作：返回 fd，<0 表示失败 */
int imgstore_open_write(const char *name);
int imgstore_open_read(const char *name);
int imgstore_write(int fd, const void *buf, uint32_t len);
int imgstore_read(int fd, void *buf, uint32_t len);
/* 绝对定位到文件第 off 字节（播放循环时跳回第 1 帧，省掉整帧重画） */
int imgstore_seek(int fd, uint32_t off);
int imgstore_close(int fd);
int imgstore_remove(const char *name);
int imgstore_size(const char *name, uint32_t *size);

/* 目录列表，写成 "名:字节数\n" 的文本，返回写进去的字节数 */
int imgstore_list(char *out, int outlen);

/* 容量（字节） */
uint32_t imgstore_free(void);
uint32_t imgstore_total(void);

/* 最后一次失败的错误码（SPPIFFS 的负值），调试用 */
int imgstore_last_error(void);

#endif /* IMGSTORE_H */
