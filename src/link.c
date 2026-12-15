/**
 * link.c — 串口协议实现
 *
 * 收数据必须走中断：UART0 的硬件 FIFO 只有 128 字节，921600 下 1.4ms 就满。
 * 反手把像素推给屏幕时，任务根本来不及回来读 FIFO，纯轮询一定会丢字节。
 * 所以：中断把 FIFO 搬进 8KB 环形缓冲，任务在缓冲上做协议解析。
 *
 * 另一条关键约束：Flash 擦写期间 SDK 会关掉中断、停掉 cache，
 * 这段时间收到的字节会堆在 FIFO 里丢掉。所以协议做成"停等"——
 * 每块数据等设备回 ACK 之后上位机才发下一块，设备处理块期间上位机是安静的。
 */
#include <stdio.h>
#include <string.h>

#include "esp_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "uart.h"
#include "esp8266/uart_register.h"

#include "link.h"
#include "hla.h"
#include "imgstore.h"
#include "rawanim.h"
#include "st7789.h"

#define LINK_MS(ms) ((portTickType)(((uint32_t)(ms) * configTICK_RATE_HZ) / 1000u))

/* ---------------- 环形缓冲 + UART 中断 ---------------- */

#define RING_SIZE 8192u
#define RING_MASK (RING_SIZE - 1u)

static uint8_t s_ring[RING_SIZE];
static volatile uint16_t s_head;
static volatile uint16_t s_tail;
static volatile uint32_t s_overflow;

/* 见 link.h：推流时让其它任务的日志闭嘴 */
volatile int g_link_stream_active = 0;

static inline void ring_put(uint8_t b)
{
    uint16_t nx = (uint16_t)((s_head + 1u) & RING_MASK);

    if (nx != s_tail) {
        s_ring[s_head] = b;
        s_head = nx;
    } else {
        s_overflow++;
    }
}

static void link_uart_isr(void *arg)
{
    uint32_t guard = 0;

    (void)arg;
    while (READ_PERI_REG(UART_INT_ST(UART0)) && (guard++ < 64u)) {
        uint32_t cnt = (READ_PERI_REG(UART_STATUS(UART0)) >> UART_RXFIFO_CNT_S) & 0xFFu;

        while (cnt--) {
            ring_put((uint8_t)(READ_PERI_REG(UART_FIFO(UART0)) & 0xFFu));
        }
        /* 一次清掉所有中断源：错误帧、溢出、超时、FIFO 满都在这里收口 */
        WRITE_PERI_REG(UART_INT_CLR(UART0), UART_INTR_MASK);
    }
}

/* ---------------- 发送 ---------------- */

static void tx_flush(void)
{
    while (((READ_PERI_REG(UART_STATUS(UART0)) >> UART_TXFIFO_CNT_S) & 0xFFu) != 0u) {
    }
}

static void tx_byte(uint8_t c)
{
    while (((READ_PERI_REG(UART_STATUS(UART0)) >> UART_TXFIFO_CNT_S) & 0xFFu) > 100u) {
    }
    WRITE_PERI_REG(UART_FIFO(UART0), c);
}

static void tx_bytes(const uint8_t *p, uint32_t n)
{
    while (n--) {
        tx_byte(*p++);
    }
}

/* ---------------- 工具 ---------------- */

static uint16_t crc16(const uint8_t *p, uint32_t n)
{
    uint16_t c = 0xFFFFu;
    int i;

    while (n--) {
        c ^= (uint16_t)((uint16_t)(*p++) << 8);
        for (i = 0; i < 8; i++) {
            c = (c & 0x8000u) ? (uint16_t)((c << 1) ^ 0x1021u) : (uint16_t)(c << 1);
        }
    }
    return c;
}

static void drain(void)
{
    s_tail = s_head;
}

/* 出错时先等对方把这一块发完，再清缓冲，避免残留字节污染下一次重发 */
static void settle_drain(void)
{
    vTaskDelay(LINK_MS(80));
    drain();
}

/* ---------------- 接收 ---------------- */

static int rd(uint8_t *dst, uint32_t n, uint32_t timeout_ms)
{
    uint32_t t0 = system_get_time();

    while (n) {
        if (s_head != s_tail) {
            *dst++ = s_ring[s_tail];
            s_tail = (uint16_t)((s_tail + 1u) & RING_MASK);
            n--;
            continue;
        }
        if ((uint32_t)(system_get_time() - t0) > timeout_ms * 1000u) {
            return -1;
        }
        vTaskDelay(1);
    }
    return 0;
}

/* ---------------- 应答 ---------------- */

static void reply(uint8_t cmd, uint8_t status, uint32_t val)
{
    uint8_t f[12];

    f[0] = LINK_MAGIC0;
    f[1] = LINK_MAGIC1;
    f[2] = cmd;
    f[3] = status;
    f[4] = (uint8_t)(val & 0xFF);
    f[5] = (uint8_t)((val >> 8) & 0xFF);
    f[6] = (uint8_t)((val >> 16) & 0xFF);
    f[7] = (uint8_t)((val >> 24) & 0xFF);
    {
        uint16_t c = crc16(&f[2], 6);

        f[8] = (uint8_t)(c & 0xFF);
        f[9] = (uint8_t)(c >> 8);
    }
    f[10] = 0;
    f[11] = 0;
    tx_bytes(f, sizeof(f));
}

/* ---------------- 分块接收 ---------------- */

static uint8_t s_chunk[LINK_CHUNK + 2];

static int rx_stream(uint32_t total, int (*sink)(const void *, uint32_t))
{
    uint32_t left = total;
    uint32_t fails = 0;

    while (left) {
        uint32_t n = (left > LINK_CHUNK) ? LINK_CHUNK : left;
        uint16_t c;

        if (rd(s_chunk, n + 2u, 3000) != 0) {
            settle_drain();
            tx_byte('N');
            if (++fails > 8u) {
                return -1;
            }
            continue;
        }
        c = crc16(s_chunk, n);
        if (c != (uint16_t)(s_chunk[n] | ((uint16_t)s_chunk[n + 1u] << 8))) {
            tx_byte('N');
            if (++fails > 8u) {
                return -1;
            }
            continue;
        }
        if (sink(s_chunk, n) != 0) {
            tx_byte('E');
            return -1;
        }
        left -= n;
        fails = 0;
        tx_byte('A');
    }
    return 0;
}

/* ---------------- 具体命令 ---------------- */

static int sink_display(const void *buf, uint32_t len)
{
    st7789_stream_write(buf, len);
    return 0;
}

static int s_save_fd;
static uint32_t s_raw_off;   /* 裸区：已写入的偏移，顺序累加 */
static int s_raw_slot;       /* 裸区：正在写哪个槽 */

static int sink_store(const void *buf, uint32_t len)
{
    return (imgstore_write(s_save_fd, buf, len) < 0) ? -1 : 0;
}

static int sink_raw(const void *buf, uint32_t len)
{
    if (rawanim_write(s_raw_slot, s_raw_off, buf, len) != 0) {
        return -1;
    }
    s_raw_off += len;
    return 0;
}

/* ---------------- 实时推流：边收边画 ----------------
 *
 * 和 SHOW 的区别：SHOW 是"一帧 1024 字节停等一次 ACK"，28KB 的差分帧要 28 次往返，
 * 实测只有 20KB/s。这里改成"整帧一次停等"：数据一路灌进 8KB 环形缓冲，
 * 解码时该设窗口就设窗口、该填色就填色，只在整帧画完后回一个 'A'。
 *
 * 注意解码是"边读边画"的：不能先收完整帧再画（那要多一块 28KB 的缓冲），
 * 所以 RLE 的字节数在这里不做严格校验，读多少解多少，出错就让整帧作废、等下一次 'A'。
 */
static int rd_u8s(void)
{
    uint8_t b;

    return (rd(&b, 1, 3000) == 0) ? (int)b : -1;
}

static int rd_u16s(void)
{
    uint8_t b[2];

    if (rd(b, 2, 3000) != 0) {
        return -1;
    }
    return (int)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static int rd_u32s(void)
{
    uint8_t b[4];

    if (rd(b, 4, 3000) != 0) {
        return -1;
    }
    return (int)((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
                 ((uint32_t)b[3] << 24));
}

/* 在已经打开的窗口里解 byte_len 字节 RLE，铺满 px_total 个像素 */
static int stream_decode_rle(uint32_t px_total, uint32_t byte_len)
{
    uint32_t done = 0;
    uint32_t used = 0;

    while (done < px_total) {
        int op;

        if (used >= byte_len) {
            return -1;
        }
        op = rd_u8s();
        if (op < 0) {
            return -1;
        }
        used++;
        if (op == 0x00) {
            int cnt = rd_u16s();
            uint8_t c[2];

            if (cnt <= 0 || (uint32_t)cnt > px_total - done || rd(c, 2, 3000) != 0) {
                return -1;
            }
            used += 4u;
            st7789_stream_fill((uint16_t)(((uint16_t)c[0] << 8) | c[1]), (uint32_t)cnt);
            done += (uint32_t)cnt;
        } else if (op == 0x01) {
            int cnt = rd_u16s();
            uint32_t left;

            if (cnt <= 0 || (uint32_t)cnt > px_total - done) {
                return -1;
            }
            used += 2u;
            left = (uint32_t)cnt * 2u;
            while (left) {
                uint32_t k = (left > sizeof(s_chunk)) ? (uint32_t)sizeof(s_chunk) : left;

                if (rd(s_chunk, k, 3000) != 0) {
                    return -1;
                }
                st7789_stream_write(s_chunk, k);
                left -= k;
                used += k;
            }
            done += (uint32_t)cnt;
        } else {
            return -1;
        }
    }
    return 0;
}

/* 画一帧（流里的一帧），成功返回 0 */
static int stream_frame(void)
{
    int mode = rd_u8s();

    if (mode < 0) {
        return -1;
    }
    if (mode == 0) { /* 整帧原始像素 */
        uint32_t left = IMG_BYTES;

        st7789_stream_begin(0, 0, IMG_W - 1, IMG_H - 1);
        while (left) {
            uint32_t n = (left > sizeof(s_chunk)) ? (uint32_t)sizeof(s_chunk) : left;

            if (rd(s_chunk, n, 3000) != 0) {
                st7789_stream_end();
                return -1;
            }
            st7789_stream_write(s_chunk, n);
            left -= n;
        }
        st7789_stream_end();
        return 0;
    }
    if (mode == 1) { /* 行段差分 */
        int n = rd_u16s();
        int i;

        if (n < 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            int y = rd_u16s(), x0 = rd_u16s(), len = rd_u16s();
            int bytes = rd_u32s();

            if (y < 0 || x0 < 0 || len <= 0 || bytes < 0) {
                return -1;
            }
            st7789_stream_begin((uint16_t)x0, (uint16_t)y, (uint16_t)(x0 + len - 1), (uint16_t)y);
            if (stream_decode_rle((uint32_t)len, (uint32_t)bytes) != 0) {
                st7789_stream_end();
                return -1;
            }
            st7789_stream_end();
        }
        return 0;
    }
    if (mode == 2) { /* 矩形差分 */
        int n = rd_u8s();
        int i;

        if (n < 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            int x0 = rd_u16s(), y0 = rd_u16s(), x1 = rd_u16s(), y1 = rd_u16s();
            int bytes = rd_u32s();
            uint32_t px;

            if (x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0 || bytes < 0) {
                return -1;
            }
            px = (uint32_t)(x1 - x0 + 1) * (uint32_t)(y1 - y0 + 1);
            st7789_stream_begin((uint16_t)x0, (uint16_t)y0, (uint16_t)x1, (uint16_t)y1);
            if (stream_decode_rle(px, (uint32_t)bytes) != 0) {
                st7789_stream_end();
                return -1;
            }
            st7789_stream_end();
        }
        return 0;
    }
    return -1;
}

/* ---------------- 动画播放任务 ----------------
 * 播放必须独立成任务：link_task 得一直活着，否则 ANIM_STOP 根本收不到。
 * 代价是 SPI 有两个主人，所以下面所有"要写屏"的命令都先看 s_anim_playing。 */
static volatile int s_anim_stop;
static volatile int s_anim_playing;
static char s_anim_name[IMG_NAME_MAX + 1];
static uint32_t s_anim_loops;

static void anim_task(void *arg)
{
    (void)arg;
    hla_play_file(s_anim_name, s_anim_loops, &s_anim_stop);
    s_anim_playing = 0;
    vTaskDelete(NULL);
}

static void show_from_flash(const char *name)
{
    uint32_t size = 0;
    int fd;
    int rc = 0;

    if (imgstore_size(name, &size) != 0) {
        reply(CMD_PLAY, ST_ERR_FILE, 0);
        return;
    }
    if (size != IMG_BYTES) {
        reply(CMD_PLAY, ST_ERR_SIZE, size);
        return;
    }
    fd = imgstore_open_read(name);
    if (fd < 0) {
        reply(CMD_PLAY, ST_ERR_FILE, 0);
        return;
    }
    reply(CMD_PLAY, ST_OK, size);
    st7789_stream_begin(0, 0, IMG_W - 1, IMG_H - 1);
    {
        uint32_t left = size;

        while (left) {
            uint32_t n = (left > sizeof(s_chunk)) ? sizeof(s_chunk) : left;
            int got = imgstore_read(fd, s_chunk, n);

            if (got <= 0) {
                rc = -1;
                break;
            }
            st7789_stream_write(s_chunk, (uint32_t)got);
            left -= (uint32_t)got;
        }
    }
    st7789_stream_end();
    imgstore_close(fd);
    if (rc != 0) {
        printf("[link] play %s: read error\r\n", name);
    }
}

static void handle(const uint8_t *h)
{
    uint8_t cmd = h[2];
    char name[IMG_NAME_MAX + 1];
    uint32_t arg = (uint32_t)h[20] | ((uint32_t)h[21] << 8) |
                   ((uint32_t)h[22] << 16) | ((uint32_t)h[23] << 24);
    int i;

    for (i = 0; i < 16; i++) {
        name[i] = (char)h[4 + i];
    }
    name[16] = '\0';

    switch (cmd) {
    case CMD_PING:
        reply(cmd, ST_OK, 1);
        break;

    case CMD_INFO:
        {
            uint32_t total = imgstore_total();
            uint32_t freeb = imgstore_free();
            char txt[96];
            int n = snprintf(txt, sizeof(txt), "total=%u used=%u free=%u",
                             (unsigned)total,
                             (unsigned)(total - freeb),
                             (unsigned)freeb);

            if (n < 0) {
                n = 0;
            }
            reply(cmd, ST_OK, (uint32_t)n);
            tx_bytes((const uint8_t *)txt, (uint32_t)n);
        }
        break;

    case CMD_LIST:
        {
            static char txt[512];
            int n = imgstore_list(txt, sizeof(txt));

            reply(cmd, ST_OK, (uint32_t)n);
            tx_bytes((const uint8_t *)txt, (uint32_t)n);
        }
        break;

    case CMD_SHOW:
        if (s_anim_playing) {
            reply(cmd, ST_ERR_BUSY, 0);
            break;
        }
        if (arg != IMG_BYTES) {
            reply(cmd, ST_ERR_ARG, 0);
            break;
        }
        reply(cmd, ST_OK, IMG_BYTES);
        st7789_stream_begin(0, 0, IMG_W - 1, IMG_H - 1);
        {
            int rc = rx_stream(arg, sink_display);

            st7789_stream_end();
            if (rc != 0) {
                printf("[link] show aborted (%u bytes lost)\r\n", (unsigned)s_overflow);
            }
        }
        break;

    case CMD_STREAM:
        if (s_anim_playing) {
            reply(cmd, ST_ERR_BUSY, 0);
            break;
        }
        reply(cmd, ST_OK, 0);
        {
            uint32_t n = 0;
            uint32_t t0 = system_get_time();
            int aborted = 0;

            g_link_stream_active = 1;
            while (arg == 0 || n < arg) {
                if (stream_frame() != 0) {
                    aborted = 1;
                    break;
                }
                n++;
                tx_byte('A');
                /* 注意：这里绝不能插 printf —— 'A' 是上位机唯一的"这帧画完了"信号，
                   任何日志字节都会挤进应答流，被上位机当成异常字节。速率由上位机统计。 */
            }
            /* 收尾日志放在最后一帧 'A' 之后：上位机此时已停止等应答，不会误读 */
            g_link_stream_active = 0;
            printf("[stream] end: %u frames%s, %u ms\r\n", (unsigned)n, aborted ? " (aborted)" : "",
                   (unsigned)((system_get_time() - t0) / 1000u));
            if (aborted) {
                settle_drain(); /* 半帧残留会污染下一条命令的解析，直接丢掉 */
            }
        }
        break;

    case CMD_SAVE:
        if (s_anim_playing) {
            reply(cmd, ST_ERR_BUSY, 0);
            break;
        }
        if (arg != IMG_BYTES) {
            reply(cmd, ST_ERR_ARG, 0);
            break;
        }
        if (!name[0]) {
            reply(cmd, ST_ERR_NAME, 0);
            break;
        }
        s_save_fd = imgstore_open_write(name);
        if (s_save_fd < 0) {
            reply(cmd, ST_ERR_FS, 0);
            break;
        }
        reply(cmd, ST_OK, IMG_BYTES);
        {
            int rc = rx_stream(arg, sink_store);

            imgstore_close(s_save_fd);
            if (rc != 0) {
                imgstore_remove(name);
            } else {
                printf("[link] saved %s (%u bytes)\r\n", name, (unsigned)arg);
            }
        }
        break;

    case CMD_PLAY:
        if (s_anim_playing) {
            reply(cmd, ST_ERR_BUSY, 0);
            break;
        }
        if (!name[0]) {
            reply(cmd, ST_ERR_NAME, 0);
            break;
        }
        show_from_flash(name);
        break;

    case CMD_DEL:
        if (!name[0]) {
            reply(cmd, ST_ERR_NAME, 0);
            break;
        }
        if (imgstore_remove(name) == 0) {
            reply(cmd, ST_OK, 0);
            break;
        }
        /* SPIFFS 里没有，再试裸区（同名就是删掉那个动画，只删它所在的那个槽） */
        {
            int slot = 0;
            int found = (rawanim_find(name, &slot, NULL, NULL, NULL) == 0);

            reply(cmd, (found && rawanim_clear(slot) == 0) ? ST_OK : ST_ERR_FILE, 0);
        }
        break;

    case CMD_FORMAT:
        {
            int rc = imgstore_erase_all();

            reply(cmd, (rc == 0) ? ST_OK : ST_ERR_FS, (uint32_t)imgstore_free());
        }
        break;

    case CMD_ANIM_BEGIN:
        {
            /* 高 8 位是槽号（0/1/2），低 24 位是字节数。
             * 以前 arg 就是长度，槽号恒为 0，老的上位机仍然能用。 */
            int slot = (int)((arg >> 24) & 0xFFu);
            uint32_t total = arg & 0xFFFFFFu;
            uint32_t cap = rawanim_capacity(slot);

            if (s_anim_playing) {
                reply(cmd, ST_ERR_BUSY, 0);
                break;
            }
            if (!name[0]) {
                reply(cmd, ST_ERR_NAME, 0);
                break;
            }
            if (cap == 0 || total < 32u || total > cap) {
                reply(cmd, ST_ERR_ARG, 0);
                break;
            }
            /* 动画一律写裸区：读的时候没有索引查找，30KB 一帧几十毫秒就读完，
             * 不再被 SPIFFS 的 250ms 拖出那道撕裂线。 */
            if (rawanim_begin(slot, name, total) != 0) {
                reply(cmd, ST_ERR_FS, 0);
                break;
            }
            s_raw_slot = slot;
            s_raw_off = 0;
            reply(cmd, ST_OK, total);
            {
                int rc = rx_stream(total, sink_raw);

                if (rc != 0) {
                    rawanim_clear(slot);
                    printf("[link] anim write failed\r\n");
                } else {
                    /* 帧数/帧率就在文件头的第 8~11 字节（HLA1 头 16 字节） */
                    uint8_t hdr[16];
                    uint16_t frames = 0;
                    uint8_t fps = 0;

                    if (spi_flash_read(rawanim_phys(slot, 0), (uint32_t *)hdr, 16u) == 0 &&
                        memcmp(hdr, "HLA1", 4) == 0) {
                        frames = (uint16_t)(hdr[8] | ((uint16_t)hdr[9] << 8));
                        fps = hdr[10];
                    }
                    rawanim_finish(slot, frames, fps);
                }
            }
        }
        break;

    case CMD_ANIM_PLAY:
        {
            hla_info_t info;

            if (!name[0]) {
                reply(cmd, ST_ERR_NAME, 0);
                break;
            }
            if (s_anim_playing) {
                reply(cmd, ST_ERR_BUSY, 0);
                break;
            }
            if (hla_read_info(name, &info) != 0) {
                reply(cmd, ST_ERR_FILE, 0);
                break;
            }
            memcpy(s_anim_name, name, 17);
            s_anim_loops = arg;
            s_anim_stop = 0;
            s_anim_playing = 1;
            reply(cmd, ST_OK, info.frames);
            if (xTaskCreate(anim_task, (const signed char *)"anim", 2048, NULL, 4, NULL) != pdPASS) {
                s_anim_playing = 0;
                printf("[link] anim: task create failed\r\n");
            }
        }
        break;

    case CMD_ANIM_STOP:
        s_anim_stop = 1;
        reply(cmd, ST_OK, (uint32_t)s_anim_playing);
        break;

    case CMD_ANIM_INFO:
        {
            hla_info_t info;
            char txt[128];
            char nm[17];
            const char *q = name;
            int n;

            /* 名字留空 + arg 填槽号：查那个槽里现在是什么 */
            if (!name[0] && arg < (uint32_t)RAW_SLOTS) {
                if (rawanim_slot_info((int)arg, nm, NULL, NULL, NULL) != 0) {
                    reply(cmd, ST_ERR_FILE, 0);
                    break;
                }
                q = nm;
            }
            if (hla_read_info(q, &info) != 0) {
                reply(cmd, ST_ERR_FILE, 0);
                break;
            }
            n = snprintf(txt, sizeof(txt), "frames=%u fps=%u bytes=%u mode=%u name=%s",
                         (unsigned)info.frames, (unsigned)info.fps,
                         (unsigned)info.bytes, (unsigned)info.first_mode, q);
            if (n < 0) {
                n = 0;
            }
            reply(cmd, ST_OK, (uint32_t)n);
            tx_bytes((const uint8_t *)txt, (uint32_t)n);
        }
        break;

    default:
        reply(cmd, ST_ERR_CMD, 0);
        break;
    }
}

/* ---------------- 协议任务 ---------------- */

static void link_task(void *arg)
{
    uint8_t h[LINK_HDR_LEN];

    (void)arg;
    printf("[link] task up, %d baud\r\n", LINK_BAUD);

    /* 文件系统在任务里挂：挂载要读 Flash，放 user_init 里会拖住启动流程。
     * 挂不上不影响"直接上屏"(SHOW)，只影响存图/放图。 */
    if (imgstore_init() != 0) {
        printf("[fs] NOT mounted, SAVE/PLAY/LIST 不可用（先跑一次 format）\r\n");
    }
    rawanim_init();

    for (;;) {
        uint16_t c;

        if (rd(h, LINK_HDR_LEN, 500) != 0) {
            continue;
        }
        if ((h[0] != LINK_MAGIC0) || (h[1] != LINK_MAGIC1)) {
            /* 帧头不对：把头两字节丢掉，等下一个 A5 5A */
            continue;
        }
        c = crc16(&h[2], 22);
        if (c != (uint16_t)(h[24] | ((uint16_t)h[25] << 8))) {
            continue;
        }
        handle(h);
        tx_flush();
    }
}

void link_start(void)
{
    UART_ConfigTypeDef cfg = {
        .baud_rate = (UART_BautRate)LINK_BAUD,
        .data_bits = UART_WordLength_8b,
        .parity = USART_Parity_None,
        .stop_bits = USART_StopBits_1,
        .flow_ctrl = USART_HardwareFlowControl_None,
        .UART_RxFlowThresh = 120,
        .UART_InverseMask = UART_None_Inverse,
    };
    UART_IntrConfTypeDef ic = {
        .UART_IntrEnMask = UART_RXFIFO_FULL_INT_ENA | UART_RXFIFO_TOUT_INT_ENA,
        .UART_RX_TimeOutIntrThresh = 10,
        .UART_TX_FifoEmptyIntrThresh = 1,
        .UART_RX_FifoFullIntrThresh = 64,
    };

    UART_ParamConfig(UART0, &cfg);
    UART_IntrConfig(UART0, &ic);
    UART_intr_handler_register((void *)link_uart_isr, NULL);
    ETS_UART_INTR_ENABLE();

    /* 栈从 4096 words 收到 2560（16KB → 10KB）：这个任务的接收缓冲 s_chunk
     * 是 static 的，栈上只有几百字节的局部量和 printf 的格式化缓冲。
     * 省下来的 6KB 让给 SPIFFS 的页和缓存，换读 Flash 的速度。 */
    xTaskCreate(link_task, (const signed char *)"link", 2560, NULL, 4, NULL);
}
