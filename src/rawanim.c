/**
 * rawanim.c — 裸动画区实现
 *
 * 只做一件事：把一段连续数据按扇区写进固定区域，播放时整块直读。
 * 没有目录树、没有分配器——这块区域只放一个动画，写入即覆盖。
 */
#include <stdio.h>
#include <string.h>

#include "esp_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rawanim.h"

#define SEC 4096u

#define RAW_MAGIC 0x31574152u /* "RAW1"（小端） */

typedef struct {
    uint32_t magic;
    uint32_t len;
    uint16_t frames;
    uint8_t fps;
    uint8_t used;
    char name[16];
    uint32_t total; /* 保留 */
} raw_meta_t; /* 32 字节 */

static raw_meta_t s_meta __attribute__((aligned(4)));
static uint8_t s_align[1088] __attribute__((aligned(4)));
static uint32_t s_erased_upto; /* 已经擦到的扇区号（不含） */
static uint32_t s_total;
static char s_name[17];

static int meta_read(void)
{
    if (spi_flash_read(RAW_ADDR, (uint32_t *)&s_meta, sizeof(s_meta)) != 0) {
        return -1;
    }
    if (s_meta.magic != RAW_MAGIC) {
        memset(&s_meta, 0, sizeof(s_meta));
    }
    return 0;
}

static int meta_write(void)
{
    if (spi_flash_erase_sector(RAW_ADDR / SEC) != 0) {
        return -1;
    }
    vTaskDelay(1);
    s_meta.magic = RAW_MAGIC;
    if (spi_flash_write(RAW_ADDR, (uint32_t *)&s_meta, sizeof(s_meta)) != 0) {
        return -1;
    }
    return 0;
}

int rawanim_init(void)
{
    s_erased_upto = RAW_DATA / SEC;
    s_total = 0;
    s_name[0] = 0;
    if (meta_read() != 0) {
        return -1;
    }
    if (s_meta.used) {
        printf("[raw] anim '%s' %u bytes, %u frames @ %u fps\r\n",
               s_meta.name, (unsigned)s_meta.len, (unsigned)s_meta.frames,
               (unsigned)s_meta.fps);
    }
    return 0;
}

int rawanim_begin(const char *name, uint32_t total)
{
    if (total == 0 || total > RAW_CAP) {
        return -1;
    }
    strncpy(s_name, name, 16);
    s_name[16] = 0;
    s_total = total;
    s_erased_upto = RAW_DATA / SEC;
    /* 先把这个动画标记成"没写完"，中途断电也不会播到半截数据 */
    meta_read();
    s_meta.used = 0;
    return meta_write();
}

static int erase_upto(uint32_t sec)
{
    while (s_erased_upto <= sec) {
        if (spi_flash_erase_sector(s_erased_upto) != 0) {
            return -1;
        }
        s_erased_upto++;
        /* 连续擦扇区很费时，定期让出 CPU，免得看门狗复位 */
        if ((s_erased_upto & 7u) == 0) {
            vTaskDelay(1);
        }
    }
    return 0;
}

int rawanim_write(uint32_t off, const void *buf, uint32_t len)
{
    uint32_t addr;
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t left = len;

    if (off + len > s_total || off + len > RAW_CAP) {
        return -1;
    }
    addr = RAW_DATA + off;

    while (left) {
        uint32_t sec = addr / SEC;
        uint32_t n;

        if (erase_upto(sec) != 0) {
            return -1;
        }
        n = (sec + 1u) * SEC - addr;
        if (n > left) {
            n = left;
        }
        if ((addr & 3u) || (n & 3u)) {
            /* spi_flash_write 要求地址和长度都 4 字节对齐：
             * 头和尾不齐时补 0xFF 拷贝到对齐缓冲里写 */
            uint32_t a = addr & ~3u;
            uint32_t end = (addr + n + 3u) & ~3u;
            uint32_t clen = end - a;

            if (clen > sizeof(s_align)) {
                return -1;
            }
            memset(s_align, 0xFF, clen);
            memcpy(s_align + (addr - a), p, n);
            if (spi_flash_write(a, (uint32_t *)s_align, clen) != 0) {
                return -1;
            }
        } else {
            if (spi_flash_write(addr, (uint32_t *)p, n) != 0) {
                return -1;
            }
        }
        addr += n;
        p += n;
        left -= n;
        if ((addr & 0xFFFu) == 0) {
            vTaskDelay(1);
        }
    }
    return 0;
}

int rawanim_finish(uint16_t frames, uint8_t fps)
{
    meta_read();
    s_meta.len = s_total;
    s_meta.frames = frames;
    s_meta.fps = fps;
    s_meta.used = 1;
    s_meta.total = s_total;
    memcpy(s_meta.name, s_name, 16);
    if (meta_write() != 0) {
        return -1;
    }
    printf("[raw] saved '%s' %u bytes\r\n", s_meta.name, (unsigned)s_meta.len);
    return 0;
}

int rawanim_find(const char *name, uint32_t *addr, uint32_t *len,
                 uint16_t *frames, uint8_t *fps)
{
    if (meta_read() != 0 || !s_meta.used || s_meta.len == 0 || s_meta.len > RAW_CAP) {
        return -1;
    }
    if (name && name[0] && strncmp(s_meta.name, name, 16) != 0) {
        return -1;
    }
    if (addr) {
        *addr = RAW_DATA;
    }
    if (len) {
        *len = s_meta.len;
    }
    if (frames) {
        *frames = s_meta.frames;
    }
    if (fps) {
        *fps = s_meta.fps;
    }
    return 0;
}

int rawanim_clear(void)
{
    meta_read();
    s_meta.used = 0;
    s_meta.len = 0;
    s_meta.frames = 0;
    return meta_write();
}
