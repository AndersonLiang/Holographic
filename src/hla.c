/**
 * hla.c — HLA1 动画容器播放（见 include/hla.h 的格式说明）
 *
 * 只做三件事：读文件、解 RLE、把 RGB565 字节流打进屏的窗口。
 * 全程只有 2 个几百字节的静态缓冲，不申请堆，也不需要整帧 RAM。
 */
#include <stdio.h>
#include <string.h>

#include "esp_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "hla.h"
#include "imgstore.h"
#include "rawanim.h"
#include "st7789.h"

#define HLA_RD_BUF 4096u  /* 从 Flash 一次读多少（SPIFFS 每次调用的固定开销很大，
                            * 512 字节时实测只有 134KB/s；一次多要点能摊薄这个开销）。
                            * 2048 → 4096：一帧 17K 只要 5 次调用，
                            * "读一段停下来等下一段"的空隙少了，写屏就能连起来。 */
#define HLA_OUT_BUF 512u  /* 攒多少像素再推 SPI */
#define HLA_MS(ms) ((portTickType)(((uint32_t)(ms) * configTICK_RATE_HZ) / 1000u))

/* ---------------- 带缓冲的读取器 ---------------- */

typedef struct {
    int fd;              /* >=0：SPIFFS 文件；<0：裸动画区直读 */
    int raw_slot;        /* 裸区：这个动画在哪个槽（0/1） */
    uint32_t raw_off;    /* 裸区：下一个要读的字节在动画里的逻辑偏移 */
    uint32_t raw_left;   /* 裸区：还剩多少字节 */
    uint8_t buf[HLA_RD_BUF + 4]; /* +4 是给"向上取整到 4 字节"留的余量 */
    int len;
    int pos;
    uint32_t consumed; /* 逻辑上已经消耗的字节数（用于 RLE 段长度校验） */
} rdr_t;

static uint8_t s_out[HLA_OUT_BUF];
/* 统计用：读 Flash 花了多久、读了多少字节（排查卡顿用，不影响功能） */
static uint32_t s_read_us;
static uint32_t s_read_bytes;
static uint32_t s_read_calls;

static int rd_fill(rdr_t *r)
{
    uint32_t t0 = system_get_time();
    int got;

    if (r->fd < 0) {
        /* 裸动画区：一次 4KB，spi_flash_read 直接搬，没有索引查找。
         * 数据逻辑上连续、物理上分两段，越过分界时不能一次读穿。 */
        uint32_t n = (r->raw_left > HLA_RD_BUF) ? HLA_RD_BUF : r->raw_left;
        uint32_t addr;
        uint32_t room;

        if (n == 0) {
            return -1;
        }
        room = rawanim_run(r->raw_slot, r->raw_off);
        if (n > room) {
            n = room;
        }
        if (n == 0) {
            return -1;
        }
        addr = rawanim_phys(r->raw_slot, r->raw_off);
        if (spi_flash_read(addr, (uint32_t *)r->buf, (n + 3u) & ~3u) != 0) {
            printf("[hla] raw read fail @%08x n=%u left=%u\r\n",
                   (unsigned)addr, (unsigned)((n + 3u) & ~3u), (unsigned)r->raw_left);
            return -1;
        }
        s_read_us += system_get_time() - t0;
        s_read_bytes += n;
        s_read_calls++;
        r->raw_off += n;
        r->raw_left -= n;
        r->len = (int)n;
        r->pos = 0;
        return 0;
    }

    got = imgstore_read(r->fd, r->buf, HLA_RD_BUF);
    s_read_us += system_get_time() - t0;
    if (got > 0) {
        s_read_bytes += (uint32_t)got;
        s_read_calls++;
    }
    if (got <= 0) {
        return -1;
    }
    r->len = got;
    r->pos = 0;
    return 0;
}

/* 打开一个动画：优先裸区（大动画都在那儿），没有再退回 SPIFFS */
static int rdr_open(rdr_t *r, const char *name)
{
    uint32_t len = 0;
    int slot = 0;

    memset(r, 0, sizeof(*r));
    r->fd = -1;
    r->raw_slot = 0;
    if (rawanim_find(name, &slot, &len, NULL, NULL) == 0) {
        r->raw_slot = slot;
        r->raw_off = 0;
        r->raw_left = len;
        return 0;
    }
    r->fd = imgstore_open_read(name);
    return (r->fd < 0) ? -1 : 0;
}

static void rdr_close(rdr_t *r)
{
    if (r->fd >= 0) {
        imgstore_close(r->fd);
        r->fd = -1;
    }
}

static int rd_u8(rdr_t *r)
{
    if (r->pos >= r->len) {
        if (rd_fill(r) != 0) {
            return -1;
        }
    }
    r->consumed++;
    return (int)r->buf[r->pos++];
}

static int rd_buf(rdr_t *r, void *dst, uint32_t n)
{
    uint8_t *p = (uint8_t *)dst;

    while (n) {
        uint32_t avail;
        uint32_t k;

        if (r->pos >= r->len) {
            if (rd_fill(r) != 0) {
                return -1;
            }
        }
        avail = (uint32_t)(r->len - r->pos);
        k = (n < avail) ? n : avail;
        memcpy(p, r->buf + r->pos, k);
        r->pos += (int)k;
        r->consumed += k;
        p += k;
        n -= k;
    }
    return 0;
}

static int rd_u16(rdr_t *r, uint16_t *v)
{
    uint8_t b[2];

    if (rd_buf(r, b, 2) != 0) {
        return -1;
    }
    *v = (uint16_t)(b[0] | ((uint16_t)b[1] << 8)); /* 小端：容器里的数字字段 */
    return 0;
}

static int rd_u32(rdr_t *r, uint32_t *v)
{
    uint8_t b[4];

    if (rd_buf(r, b, 4) != 0) {
        return -1;
    }
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 0;
}

/* ---------------- 输出缓冲 ---------------- */

/* ---------------- RLE 解码 ---------------- */

/* 解出 px_total 个像素，最多允许消耗 byte_len 字节（矩形边界用它对齐）。
 *
 * 这里刻意不做"逐像素展开"：
 *   repeat  -> 直接走 st7789_stream_fill（FIFO 一次摆满 32 个像素）
 *   literal -> 字节流本来就是屏要的顺序（hi,lo），整段读进缓冲直接怼 SPI
 * 逐像素走函数调用在大片上会把 34ms 的纯 SPI 时间拖成 150ms。 */
/* 诊断计数器：一帧里 RLE op 数与"设窗口"次数。用来定位"字节很少却很慢"的帧。 */
static uint32_t g_ops;
static uint32_t g_wins;

static int decode_rle(rdr_t *r, uint32_t px_total, uint32_t byte_len)
{
    uint32_t start = r->consumed;
    uint32_t done = 0;

    while (done < px_total) {
        int op;
        uint16_t cnt;

        if ((r->consumed - start) >= byte_len) {
            return -1; /* 该段数据用完了还没解够像素 */
        }
        op = rd_u8(r);
        if (op < 0) {
            return -1;
        }
        if (op == 0x00) { /* repeat: count(u16 LE) + 2 字节颜色(hi,lo) */
            uint8_t c[2];

            if (rd_u16(r, &cnt) != 0 || rd_buf(r, c, 2) != 0) {
                return -1;
            }
            if (cnt == 0 || (uint32_t)cnt > px_total - done) {
                return -1;
            }
            st7789_stream_fill((uint16_t)(((uint16_t)c[0] << 8) | c[1]), (uint32_t)cnt);
            done += (uint32_t)cnt;
        } else if (op == 0x01) { /* literal: count(u16 LE) + count 个像素 */
            uint32_t left;

            if (rd_u16(r, &cnt) != 0) {
                return -1;
            }
            if (cnt == 0 || (uint32_t)cnt > px_total - done) {
                return -1;
            }
            left = (uint32_t)cnt * 2u;
            while (left) {
        g_ops++;
                uint32_t k = (left > sizeof(s_out)) ? (uint32_t)sizeof(s_out) : left;

                if (rd_buf(r, s_out, k) != 0) {
                    return -1;
                }
                st7789_stream_write(s_out, k);
                left -= k;
            }
            done += (uint32_t)cnt;
        } else {
            return -1; /* 不认识的 op */
        }
    }
    return 0;
}

/* ---------------- 单帧 ---------------- */

static int play_frame_inner(rdr_t *r, const hla_info_t *info, int *out_mode)
{
    int mode = rd_u8(r);

    if (out_mode) *out_mode = mode;

    if (mode < 0) {
        return -1;
    }

    if (mode == 0) { /* KEY：整帧原始像素 */
        uint32_t n;
        uint32_t left;

        if (rd_u32(r, &n) != 0) {
            return -1;
        }
        if (n != (uint32_t)info->w * info->h * 2u) {
            return -1;
        }
        st7789_stream_begin(0, 0, (uint16_t)(info->w - 1), (uint16_t)(info->h - 1));
        left = n;
        while (left) {
        g_ops++;
            uint32_t k = (left > sizeof(s_out)) ? sizeof(s_out) : left;

            if (rd_buf(r, s_out, k) != 0) {
                st7789_stream_end();
                return -1;
            }
            st7789_stream_write(s_out, (uint32_t)k);
            left -= k;
        }
        st7789_stream_end();
        return 0;
    }

    if (mode == 1) { /* RLE：整屏 */
        uint32_t bytes;
        int rc;

        if (rd_u32(r, &bytes) != 0) {
            return -1;
        }
        st7789_stream_begin(0, 0, (uint16_t)(info->w - 1), (uint16_t)(info->h - 1));
        rc = decode_rle(r, (uint32_t)info->w * info->h, bytes);
        st7789_stream_end();
        return rc;
    }

    if (mode == 2) { /* RECTS：只重写变化的矩形 */
        int n = rd_u8(r);
        int i;

        if (n <= 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            uint16_t x0, y0, x1, y1;
            uint32_t bytes;
            uint32_t px;
            int rc;

            if (rd_u16(r, &x0) || rd_u16(r, &y0) || rd_u16(r, &x1) || rd_u16(r, &y1)) {
                return -1;
            }
            if (rd_u32(r, &bytes) != 0) {
                return -1;
            }
            if (x1 < x0 || y1 < y0 || x1 >= info->w || y1 >= info->h) {
                return -1;
            }
            px = (uint32_t)(x1 - x0 + 1) * (uint32_t)(y1 - y0 + 1);
            st7789_stream_begin(x0, y0, x1, y1);
            rc = decode_rle(r, px, bytes);
            st7789_stream_end();
            if (rc != 0) {
                return -1;
            }
        }
        return 0;
    }

    if (mode == 3) { /* RUNS：只重写每行里真实变化的连续段，段间空隙不动 */
        uint16_t n = 0;
        int i;

        if (rd_u16(r, &n) != 0 || n == 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            uint16_t y, x0, len;
            uint32_t bytes;
            int rc;

            if (rd_u16(r, &y) || rd_u16(r, &x0) || rd_u16(r, &len) || rd_u32(r, &bytes)) {
                return -1;
            }
            if (len == 0 || (uint32_t)x0 + len > info->w || y >= info->h) {
                return -1;
            }
            st7789_stream_begin(x0, y, (uint16_t)(x0 + len - 1), y);
            rc = decode_rle(r, len, bytes);
            st7789_stream_end();
            if (rc != 0) {
                return -1;
            }
        }
        return 0;
    }

    return -1; /* 不认识的帧模式 */
}

/* 包一层：顺便把这一帧到底吃了多少字节报出去（排错用） */
extern uint32_t g_tft_windows;

static int play_frame(rdr_t *r, const hla_info_t *info, int *out_mode, uint32_t *out_bytes)
{
    uint32_t start = r->consumed;

    g_ops = 0;
    g_tft_windows = 0;
    int rc = play_frame_inner(r, info, out_mode);

    if (out_bytes) *out_bytes = r->consumed - start;
    return rc;
}

/* ---------------- 头 / 信息 ---------------- */

static int read_header(rdr_t *r, hla_info_t *out)
{
    uint8_t magic[4];
    uint16_t w = 0, h = 0, frames = 0, fps = 0;
    uint32_t total = 0;

    if (rd_buf(r, magic, 4) != 0) {
        return -1;
    }
    if (magic[0] != 'H' || magic[1] != 'L' || magic[2] != 'A' || magic[3] != '1') {
        return -2;
    }
    if (rd_u16(r, &w) || rd_u16(r, &h) ||
        rd_u16(r, &frames) || rd_u16(r, &fps) || rd_u32(r, &total)) {
        return -1;
    }
    if (w != IMG_W || h != IMG_H || frames == 0 || fps == 0 || fps > 60) {
        return -3;
    }
    if (out) {
        out->w = w;
        out->h = h;
        out->frames = frames;
        out->fps = fps;
        out->total = total;
        out->bytes = 0;
        out->first_mode = 0;
    }
    return 0;
}

int hla_read_info(const char *name, hla_info_t *out)
{
    static rdr_t rd;
    int rc;
    uint32_t size = 0;

    if (rdr_open(&rd, name) != 0) {
        return -1;
    }
    memset(rd.buf, 0, sizeof(rd.buf));
    rc = read_header(&rd, out);
    if (rc == 0) {
        int mode = rd_u8(&rd);

        /* 裸区的话 imgstore_size 查不到，长度直接从头里算：16 + body */
        if (rd.fd < 0) {
            size = (uint32_t)rd.raw_left + 16u;
        } else if (imgstore_size(name, &size) != 0) {
            size = 0;
        }
        out->bytes = size;
        out->first_mode = (mode < 0) ? 0xFF : (uint8_t)mode;
    }
    rdr_close(&rd);
    return rc;
}

/* ---------------- 播放 ---------------- */

/* 放一帧 + 按 fps 补足节拍。返回 0 正常，1 被停止，-1 解码/读失败 */
static int show_step(rdr_t *r, const hla_info_t *info, uint32_t slot_us,
                     volatile int *stop, uint32_t *p_us, uint32_t *p_n,
                     uint32_t *p_max)
{
    uint32_t t0;
    uint32_t used;
    uint32_t rd0 = s_read_us;
    uint32_t calls0 = s_read_calls;
    int mode = -1;
    uint32_t bytes = 0;

    if (stop && *stop) {
        return 1;
    }
    t0 = system_get_time();
    if (play_frame(r, info, &mode, &bytes) != 0) {
        return -1;
    }
    used = system_get_time() - t0;
    *p_us += used;
    (*p_n)++;
    if (used > *p_max) {
        *p_max = used;
    }
    /* 比一帧的节拍还慢的帧会肉眼可见地卡一下，把它的模式和数据量打出来好定位。
     * 一并打出这一帧里"读 Flash"占了多少——卡顿到底是读盘慢还是写屏慢，
     * 看这两个数的比例就知道，不用猜。 */
    if (used > slot_us) {
        uint32_t rd = s_read_us - rd0;

        printf("[hla] slow step: %u us, mode=%d, %u bytes, ops=%u, wins=%u, read=%u us/%u calls\r\n",
               (unsigned)used, mode, (unsigned)bytes, (unsigned)g_ops,
               (unsigned)g_tft_windows, (unsigned)rd, (unsigned)(s_read_calls - calls0));
    }
    if (used < slot_us) {
        uint32_t wait = slot_us - used;

        while (wait >= 1000u) {
            uint32_t step = wait / 1000u;

            if (step > 20u) {
                step = 20u; /* 分片睡，停止请求最多等 20ms */
            }
            vTaskDelay(HLA_MS(step));
            wait -= step * 1000u;
            if (stop && *stop) {
                return 1;
            }
        }
    }
    return 0;
}

int hla_play_file(const char *name, uint32_t loops, volatile int *stop)
{
    static rdr_t rd;
    hla_info_t info;
    uint32_t loop = 0;
    uint32_t slot_us;
    uint32_t perf_us = 0;
    uint32_t perf_n = 0;
    uint32_t perf_max = 0;
    int rc = 0;
    int first_pass = 1;
    int have_patch = 0;
    uint32_t frame1_off = 0;
    uint32_t raw_len = 0;

    if (rdr_open(&rd, name) != 0) {
        printf("[hla] open %s fail\r\n", name);
        return -1;
    }
    raw_len = rd.raw_left;   /* 裸区：记下总长度，闭环跳回时要用 */

    if (read_header(&rd, &info) != 0) {
        printf("[hla] %s: bad header\r\n", name);
        rdr_close(&rd);
        return -2;
    }
    slot_us = 1000000u / info.fps;
    printf("[hla] play %s: %u frames @ %u fps, loops=%u\r\n",
           name, (unsigned)info.frames, (unsigned)info.fps, (unsigned)loops);

    for (;;) {
        uint32_t f;

        if (first_pass) {
            /* 第一轮：从第 0 帧（整帧）开始，一直放到最后一帧 */
            for (f = 0; f < info.frames; f++) {
                rc = show_step(&rd, &info, slot_us, stop, &perf_us, &perf_n, &perf_max);
                if (rc != 0) {
                    if (rc < 0) {
                        printf("[hla] frame %u decode fail\r\n", (unsigned)f);
                        rc = -1;
                    }
                    goto done;
                }
                if (f == 0) {
                    frame1_off = rd.consumed;   /* 第 1 帧的文件内偏移 */
                }
            }
            /* 文件尾巴上还有内容 => 编码器追加了“闭环补丁”（末帧回到首帧的差分） */
            have_patch = (rd.consumed < info.total && info.frames > 1);
            first_pass = 0;
        } else {
            /* 后续轮：补丁画出第 0 帧，再从第 1 帧放到最后一帧 */
            rc = show_step(&rd, &info, slot_us, stop, &perf_us, &perf_n, &perf_max);
            if (rc != 0) {
                if (rc < 0) {
                    printf("[hla] loop patch fail\r\n");
                    rc = -1;
                }
                goto done;
            }
            for (f = 1; f < info.frames; f++) {
                rc = show_step(&rd, &info, slot_us, stop, &perf_us, &perf_n, &perf_max);
                if (rc != 0) {
                    if (rc < 0) {
                        printf("[hla] frame %u decode fail\r\n", (unsigned)f);
                        rc = -1;
                    }
                    goto done;
                }
            }
        }

        loop++;
        if (loops && loop >= loops) {
            break;
        }
        if (have_patch) {
            /* 屏上现在已经是第 0 帧，直接跳回第 1 帧接着放，不用重画整帧 */
            if (rd.fd < 0) {
                /* 裸区：把读指针拨回第 1 帧的偏移，纯算术，拷贝都不需要 */
                rd.raw_off = frame1_off;
                rd.raw_left = raw_len - frame1_off;
            } else if (imgstore_seek(rd.fd, frame1_off) != 0) {
                printf("[hla] seek %u fail\r\n", (unsigned)frame1_off);
                rc = -1;
                goto out;
            }
            rd.len = 0;
            rd.pos = 0;
            rd.consumed = frame1_off;
        } else {
            /* 没有补丁：老老实实重开文件、重画第 0 帧 */
            rdr_close(&rd);
            if (rdr_open(&rd, name) != 0) {
                rc = -1;
                goto out;
            }
            if (read_header(&rd, NULL) != 0) {
                rc = -2;
                goto out;
            }
            first_pass = 1;
        }
    }

done:
out:
    if (rd.fd >= 0) {
        imgstore_close(rd.fd);
    }
    printf("[hla] stop %s (loops done=%u, rc=%d)\r\n", name, (unsigned)loop, rc);
    if (perf_n) {
        printf("[hla] perf: %u frames, avg %u us/frame, max %u us, slot %u us\r\n",
               (unsigned)perf_n, (unsigned)(perf_us / perf_n),
               (unsigned)perf_max, (unsigned)slot_us);
        printf("[hla] read: %u bytes in %u us (%u calls) => %u KB/s\r\n",
               (unsigned)s_read_bytes, (unsigned)s_read_us, (unsigned)s_read_calls,
               (unsigned)(s_read_bytes / 1024 * 1000000u / (s_read_us ? s_read_us : 1)));
    }
    return rc;
}
