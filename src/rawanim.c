/**
 * rawanim.c — 裸动画区实现（三个槽，各一段连续扇区）
 *
 * 每个槽只做一件事：把一段连续数据按扇区写进固定区域，播放时整块直读。
 * 没有目录树、没有分配器——一个槽一个动画，写入即覆盖该槽。
 * 三个槽互不干扰，所以板上能常驻三个动画，"工作中""空闲""打字中"可以秒切。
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

typedef struct {
    uint32_t meta;
    uint32_t data;
    uint32_t cap;
} slot_t;

static const slot_t s_slots[RAW_SLOTS] = {
    {RAW_ADDR_S0, RAW_DATA_S0, RAW_CAP_S0},
    {RAW_ADDR_S1, RAW_DATA_S1, RAW_CAP_S1},
    {RAW_ADDR_S2, RAW_DATA_S2, RAW_CAP_S2},
};

static raw_meta_t s_meta[RAW_SLOTS] __attribute__((aligned(4)));
static uint8_t s_align[1088] __attribute__((aligned(4)));
static uint32_t s_er[RAW_SLOTS]; /* 各槽已擦到的扇区号（不含） */
static uint32_t s_total;         /* 当前正在写的那个动画的长度 */
static int s_wslot;              /* 当前正在写的槽 */
static char s_name[17];

static int slot_ok(int slot)
{
    return slot >= 0 && slot < RAW_SLOTS;
}

uint32_t rawanim_meta_addr(int slot)
{
    return slot_ok(slot) ? s_slots[slot].meta : 0;
}

uint32_t rawanim_data_addr(int slot)
{
    return slot_ok(slot) ? s_slots[slot].data : 0;
}

uint32_t rawanim_capacity(int slot)
{
    return slot_ok(slot) ? s_slots[slot].cap : 0;
}

uint32_t rawanim_phys(int slot, uint32_t off)
{
    if (!slot_ok(slot) || off >= s_slots[slot].cap) {
        return 0;
    }
    return s_slots[slot].data + off;
}

uint32_t rawanim_run(int slot, uint32_t off)
{
    if (!slot_ok(slot) || off >= s_slots[slot].cap) {
        return 0;
    }
    return s_slots[slot].cap - off;
}

static int meta_read(int slot)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    if (spi_flash_read(s_slots[slot].meta, (uint32_t *)&s_meta[slot], sizeof(raw_meta_t)) != 0) {
        return -1;
    }
    if (s_meta[slot].magic != RAW_MAGIC) {
        memset(&s_meta[slot], 0, sizeof(raw_meta_t));
    }
    return 0;
}

static int meta_write(int slot)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    if (spi_flash_erase_sector(s_slots[slot].meta / SEC) != 0) {
        return -1;
    }
    vTaskDelay(1);
    s_meta[slot].magic = RAW_MAGIC;
    if (spi_flash_write(s_slots[slot].meta, (uint32_t *)&s_meta[slot], sizeof(raw_meta_t)) != 0) {
        return -1;
    }
    return 0;
}

int rawanim_init(void)
{
    int i;

    for (i = 0; i < RAW_SLOTS; i++) {
        s_er[i] = s_slots[i].data / SEC;
        if (meta_read(i) != 0) {
            return -1;
        }
        if (s_meta[i].used) {
            printf("[raw] slot%d '%s' %u bytes, %u frames @ %u fps\r\n", i, s_meta[i].name,
                   (unsigned)s_meta[i].len, (unsigned)s_meta[i].frames, (unsigned)s_meta[i].fps);
        }
    }
    s_total = 0;
    s_wslot = 0;
    s_name[0] = 0;
    return 0;
}

int rawanim_begin(int slot, const char *name, uint32_t total)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    if (total == 0 || total > s_slots[slot].cap) {
        return -1;
    }
    strncpy(s_name, name, 16);
    s_name[16] = 0;
    s_total = total;
    s_wslot = slot;
    s_er[slot] = s_slots[slot].data / SEC;
    /* 先把这槽标记成"没写完"，中途断电也不会播到半截数据 */
    meta_read(slot);
    s_meta[slot].used = 0;
    return meta_write(slot);
}

/* 把该槽擦到指定物理地址所在的扇区（含） */
static int erase_upto(int slot, uint32_t addr)
{
    uint32_t sec = addr / SEC;
    uint32_t start = s_slots[slot].data / SEC;
    uint32_t end = (s_slots[slot].data + s_slots[slot].cap) / SEC - 1u;

    if (s_er[slot] < start) {
        s_er[slot] = start;
    }
    if (sec > end) {
        return -1;
    }
    while (s_er[slot] <= sec) {
        if (spi_flash_erase_sector(s_er[slot]) != 0) {
            return -1;
        }
        (s_er[slot])++;
        /* 连续擦扇区很费时，定期让出 CPU，免得看门狗复位 */
        if ((s_er[slot] & 7u) == 0) {
            vTaskDelay(1);
        }
    }
    return 0;
}

int rawanim_write(int slot, uint32_t off, const void *buf, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t left = len;

    if (!slot_ok(slot) || slot != s_wslot) {
        return -1;
    }
    if (off + len > s_total || off + len > s_slots[slot].cap) {
        return -1;
    }

    while (left) {
        uint32_t room = rawanim_run(slot, off);
        uint32_t addr;
        uint32_t sec;
        uint32_t n;

        if (room == 0) {
            return -1;
        }
        addr = rawanim_phys(slot, off);
        sec = addr / SEC;
        n = (sec + 1u) * SEC - addr; /* 不跨扇区，擦除游标才好维护 */
        if (n > left) {
            n = left;
        }
        if (n > room) {
            n = room;
        }
        if (erase_upto(slot, addr) != 0) {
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

int rawanim_finish(int slot, uint16_t frames, uint8_t fps)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    meta_read(slot);
    s_meta[slot].len = s_total;
    s_meta[slot].frames = frames;
    s_meta[slot].fps = fps;
    s_meta[slot].used = 1;
    s_meta[slot].total = s_total;
    memcpy(s_meta[slot].name, s_name, 16);
    if (meta_write(slot) != 0) {
        return -1;
    }
    printf("[raw] slot%d saved '%s' %u bytes\r\n", slot, s_meta[slot].name,
           (unsigned)s_meta[slot].len);
    return 0;
}

int rawanim_slot_info(int slot, char *name, uint32_t *len, uint16_t *frames, uint8_t *fps)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    if (meta_read(slot) != 0 || !s_meta[slot].used || s_meta[slot].len == 0 ||
        s_meta[slot].len > s_slots[slot].cap) {
        return -1;
    }
    if (name) {
        memcpy(name, s_meta[slot].name, 16);
        name[16] = 0;
    }
    if (len) {
        *len = s_meta[slot].len;
    }
    if (frames) {
        *frames = s_meta[slot].frames;
    }
    if (fps) {
        *fps = s_meta[slot].fps;
    }
    return 0;
}

int rawanim_find(const char *name, int *slot, uint32_t *len, uint16_t *frames, uint8_t *fps)
{
    int i;

    for (i = 0; i < RAW_SLOTS; i++) {
        if (meta_read(i) != 0 || !s_meta[i].used || s_meta[i].len == 0 ||
            s_meta[i].len > s_slots[i].cap) {
            continue;
        }
        if (name && name[0] && strncmp(s_meta[i].name, name, 16) != 0) {
            continue;
        }
        if (slot) {
            *slot = i;
        }
        if (len) {
            *len = s_meta[i].len;
        }
        if (frames) {
            *frames = s_meta[i].frames;
        }
        if (fps) {
            *fps = s_meta[i].fps;
        }
        return 0;
    }
    return -1;
}

int rawanim_clear(int slot)
{
    if (!slot_ok(slot)) {
        return -1;
    }
    meta_read(slot);
    s_meta[slot].used = 0;
    s_meta[slot].len = 0;
    s_meta[slot].frames = 0;
    return meta_write(slot);
}
