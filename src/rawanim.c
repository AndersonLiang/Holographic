/**
 * rawanim.c — 裸动画区实现（两段，绕开 0x1FB000 那颗写不进去的扇区）
 *
 * 只做一件事：把一段连续数据按扇区写进固定区域，播放时整块直读。
 * 没有目录树、没有分配器——这块区域只放一个动画，写入即覆盖。
 * 逻辑上是一段连续数据，物理上分成两段，越过分界时地址跳一下。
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
static uint32_t s_er1; /* 段1 已擦到的扇区号（不含） */
static uint32_t s_er2; /* 段2 已擦到的扇区号（不含） */
static uint32_t s_total;
static char s_name[17];

uint32_t rawanim_phys(uint32_t off)
{
    if (off < RAW_CAP1) {
        return RAW_DATA + off;
    }
    return RAW_DATA2 + (off - RAW_CAP1);
}

uint32_t rawanim_run(uint32_t off)
{
    if (off < RAW_CAP1) {
        return RAW_CAP1 - off;
    }
    if (off >= RAW_CAP) {
        return 0;
    }
    return RAW_CAP - off;
}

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
    s_er1 = RAW_DATA / SEC;
    s_er2 = RAW_DATA2 / SEC;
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
    s_er1 = RAW_DATA / SEC;
    s_er2 = RAW_DATA2 / SEC;
    /* 先把这个动画标记成"没写完"，中途断电也不会播到半截数据 */
    meta_read();
    s_meta.used = 0;
    return meta_write();
}

/* 擦到指定物理地址所在的扇区（含）。按地址落在哪一段选对应的游标。 */
static int erase_upto(uint32_t addr)
{
    uint32_t sec = addr / SEC;
    uint32_t *cur;
    uint32_t start, end;

    if (addr >= RAW_DATA2 && addr < RAW_DATA2 + RAW_CAP2) {
        cur = &s_er2;
        start = RAW_DATA2 / SEC;
        end = (RAW_DATA2 + RAW_CAP2) / SEC - 1u;
    } else {
        cur = &s_er1;
        start = RAW_DATA / SEC;
        end = (RAW_DATA + RAW_CAP1) / SEC - 1u;
    }
    if (*cur < start) {
        *cur = start;
    }
    if (sec > end) {
        return -1;
    }
    while (*cur <= sec) {
        if (spi_flash_erase_sector(*cur) != 0) {
            return -1;
        }
        (*cur)++;
        /* 连续擦扇区很费时，定期让出 CPU，免得看门狗复位 */
        if ((*cur & 7u) == 0) {
            vTaskDelay(1);
        }
    }
    return 0;
}

int rawanim_write(uint32_t off, const void *buf, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t left = len;

    if (off + len > s_total || off + len > RAW_CAP) {
        return -1;
    }

    while (left) {
        uint32_t room = rawanim_run(off);
        uint32_t addr;
        uint32_t sec;
        uint32_t n;

        if (room == 0) {
            return -1;
        }
        addr = rawanim_phys(off);
        sec = addr / SEC;
        n = (sec + 1u) * SEC - addr; /* 不跨扇区，擦除游标才好维护 */
        if (n > left) {
            n = left;
        }
        if (n > room) {
            n = room;
        }
        if (erase_upto(addr) != 0) {
            return -1;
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
        off += n;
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
