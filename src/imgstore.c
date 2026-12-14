/**
 * imgstore.c — SPIFFS 文件系统（裸 spiffs 接口，不用 SDK 那层 esp_spiffs）
 *
 * 为什么不用 esp_spiffs_init()：
 *   它把文件系统句柄藏在库里（static spiffs fs），初始化失败时也没法自己
 *   SPIFFS_format —— 而"第一次上电、这块区域还是空白"恰恰是必须能格式化的场景。
 *   这里自己持有一个 spiffs 实例，挂载/格式化/读写全都自己控制。
 */
#include <stdio.h>
#include <string.h>

#include "esp_common.h"  /* u8_t/u32_t/s32_t、spi_flash_* 都从这里来 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "spiffs.h"
#include "imgstore.h"

/* ---------------- 布局与参数 ---------------- */

#define FS_ADDR (0x80000u)  /* 512KB 处开始，避开 app + irom0 */
/*
 * 结尾必须停在 0x3FB000，不能到 4MB 末尾！
 * PlatformIO 烧录时会额外写两坨东西（见 platformio 的 esp8266-rtos-sdk 构建脚本
 * FLASH_EXTRA_IMAGES）：
 *   0x3FC000  esp_init_data_default.bin  ← RF 初始化数据，首字节 0x05
 *   0x3FE000  blank.bin
 * 擦掉 0x3FC000 后，phy 初始化读不到 rf_cal[0]==0x05，芯片会一直重启，
 * 串口只剩反复的 "rst cause:2 / rf_cal[0] !=0x05,is 0xFF"，看起来就像"死机"。
 * 所以文件系统只能到 0x3FB000 为止，尾巴上 5 个扇区留给 SDK。
 */
/* 只留前面 512KB：0x100000 起是裸动画区的第二段（见 rawanim.h）。
 * 0x180000~0x200000 这段空着不用——0x1FB000 那颗扇区擦不掉也写不进，
 * 与其绕着它设计，不如把整个 512KB 让出来。
 * SPIFFS 只负责单图（一张 115KB，512KB 还能放 4 张）。 */
#define FS_SIZE (0x80000u) /* 0x80000 ~ 0x100000，512KB */

/* 编译期护栏：以后谁改大 FS_SIZE 而越过 0x3FC000，直接编译报错，
 * 免得又变成"上电没日志、只有 0x00"的诡异故障。 */
#if (FS_ADDR + FS_SIZE) > 0x3FB000
#error "FS_ADDR + FS_SIZE must not exceed 0x3FB000 (RF init data / blank sectors live at 0x3FC000+)"
#endif
#if (FS_ADDR % 0x1000) || (FS_SIZE % 0x1000)
#error "FS_ADDR and FS_SIZE must be 4KB-aligned"
#endif

#define FS_SECTOR 4096u /* Flash 物理擦除单位 */
#define FS_LBLOCK 4096u /* 逻辑块 = 物理扇区（跟 SDK 自带 spiffs_test 一致） */
#define FS_LPAGE 128u   /* 逻辑页。试过改成 512 想少翻索引页，结果这个 SDK 里的
                         * SPIFFS 并不买运行期 log_page_size 的账：改完还能挂上，
                         * 但一旦 format 重建就会把芯片带复位，只能退回 128。
                         * 想真正提速只能绕开 SPIFFS 直接读 Flash 映射区。 */
#define FS_FD_BUF 128u  /* 4 个文件描述符 */
/* 动画已经搬去裸区（rawanim.c），SPIFFS 只剩单图，用不着大缓存了。
 * 16 页（2.5KB）够单图顺序读写，省下来的 1.3KB 让给播放的读缓冲。 */
#define FS_CACHE ((FS_LPAGE + 32u) * 16u)

static spiffs s_fs;
static u8_t s_work[2 * FS_LPAGE];
static u8_t s_fds[FS_FD_BUF];
static u8_t s_cache[FS_CACHE];
static u8_t s_io[FS_LPAGE + 8];
static int s_mounted;
static int s_last_err;

/* ---------------- HAL：把 spiffs 的读写擦接到 spi_flash_* ----------------
 * Flash 只能按 4 字节对齐读写，也不能"覆盖写"（只能把 1 变成 0），
 * 所以写的时候先读出对齐的一小段、改掉其中几个字节、再整段写回。
 * 未改动的字节原本是 0xFF，写回去等于没变，这是安全的。 */
static s32_t hal_rw(u32_t addr, u32_t size, u8_t *p, int write)
{
    u32_t base;
    u32_t off;
    u32_t n;

    if (size > FS_LPAGE) {
        return -1;
    }
    base = addr & ~3u;
    off = addr - base;
    n = ((off + size + 3u) & ~3u) + 4u; /* 多带一个字，和 SDK 的写法保持一致 */
    if (n > sizeof(s_io)) {
        return -1;
    }
    if (spi_flash_read(base, (u32_t *)s_io, n) != 0) {
        return -1;
    }
    if (!write) {
        memcpy(p, s_io + off, size);
        return SPIFFS_OK;
    }
    memcpy(s_io + off, p, size);
    if (spi_flash_write(base, (u32_t *)s_io, n) != 0) {
        return -1;
    }
    return SPIFFS_OK;
}

static s32_t hal_read(u32_t addr, u32_t size, u8_t *dst)
{
    /* 读路径单独写：不经过 s_io 中转（省一次 memcpy），也不多读那一个对齐字。
     * Flash 只能按 4 字节对齐读，地址不对齐时才退回 hal_rw。 */
    if (size > FS_LPAGE) {
        return -1;
    }
    if ((addr & 3u) == 0) {
        if (spi_flash_read(addr, (u32_t *)dst, (size + 3u) & ~3u) != 0) {
            return -1;
        }
        return SPIFFS_OK;
    }
    return hal_rw(addr, size, dst, 0);
}

static s32_t hal_write(u32_t addr, u32_t size, u8_t *src)
{
    return hal_rw(addr, size, src, 1);
}

static s32_t hal_erase(u32_t addr, u32_t size)
{
    u32_t i;

    if ((addr % FS_SECTOR) || (size % FS_SECTOR)) {
        return -1;
    }
    for (i = 0; i < size; i += FS_SECTOR) {
        if (spi_flash_erase_sector((addr + i) / FS_SECTOR) != 0) {
            return -1;
        }
    }
    return SPIFFS_OK;
}

/* ---------------- 挂载 / 格式化 ---------------- */

static void fs_cfg(spiffs_config *c)
{
    c->hal_read_f = hal_read;
    c->hal_write_f = hal_write;
    c->hal_erase_f = hal_erase;
    c->phys_addr = FS_ADDR;
    c->phys_size = FS_SIZE;
    c->phys_erase_block = FS_SECTOR;
    c->log_block_size = FS_LBLOCK;
    c->log_page_size = FS_LPAGE;
}

int imgstore_init(void)
{
    spiffs_config c;
    s32_t r;

    if (s_mounted) {
        return 0;
    }
    memset(&s_fs, 0, sizeof(s_fs));
    memset(s_work, 0, sizeof(s_work));
    memset(s_fds, 0, sizeof(s_fds));
    memset(s_cache, 0, sizeof(s_cache));
    fs_cfg(&c);

    r = SPIFFS_mount(&s_fs, &c, s_work, s_fds, sizeof(s_fds), s_cache, sizeof(s_cache), 0);
    if (r != SPIFFS_OK) {
        /* 空白 Flash（或上次擦到一半）挂不上是正常的，直接建一个空的。
         * 有了这段，烧完固件第一次上电就能用，不用再单独发一次 FORMAT。 */
        printf("[fs] mount failed: %d, formatting ...\r\n", (int)r);
        r = SPIFFS_format(&s_fs);
        if (r != SPIFFS_OK) {
            s_last_err = (int)r;
            printf("[fs] format failed: %d\r\n", (int)r);
            return -1;
        }
        r = SPIFFS_mount(&s_fs, &c, s_work, s_fds, sizeof(s_fds), s_cache, sizeof(s_cache), 0);
        if (r != SPIFFS_OK) {
            s_last_err = (int)r;
            printf("[fs] remount failed: %d\r\n", (int)r);
            return -1;
        }
    }
    s_mounted = 1;
    printf("[fs] mounted, total=%u free=%u\r\n",
           (unsigned)imgstore_total(), (unsigned)imgstore_free());
    return 0;
}

int imgstore_erase_all(void)
{
    u32_t i;
    u32_t sectors = FS_SIZE / FS_SECTOR;
    s32_t r;

    if (s_mounted) {
        SPIFFS_unmount(&s_fs);
        s_mounted = 0;
    }
    printf("[fs] erasing %u sectors ...\r\n", (unsigned)sectors);
    for (i = 0; i < sectors; i++) {
        spi_flash_erase_sector((FS_ADDR / FS_SECTOR) + i);
        if ((i & 15u) == 0) {
            vTaskDelay(1); /* 让出 CPU，否则看门狗会把芯片复位 */
        }
    }
    printf("[fs] erased\r\n");

    memset(&s_fs, 0, sizeof(s_fs));
    memset(s_work, 0, sizeof(s_work));
    memset(s_fds, 0, sizeof(s_fds));
    memset(s_cache, 0, sizeof(s_cache));
    {
        spiffs_config c;

        fs_cfg(&c);
        r = SPIFFS_mount(&s_fs, &c, s_work, s_fds, sizeof(s_fds), s_cache, sizeof(s_cache), 0);
    }
    if (r != SPIFFS_OK) {
        s_last_err = (int)r;
        printf("[fs] remount failed: %d\r\n", (int)r);
        return -1;
    }
    s_mounted = 1;
    return 0;
}

/* ---------------- 文件操作 ---------------- */

/* 统一加前导 '/'，并把名字截到 IMG_NAME_MAX，顺手把 '/' 换成 '_' */
static void mk_path(char *dst, const char *name)
{
    int i;

    dst[0] = '/';
    if (!name) {
        dst[1] = '\0';
        return;
    }
    for (i = 1; i <= IMG_NAME_MAX; i++) {
        char ch = name[i - 1];

        if (ch == '\0') {
            break;
        }
        dst[i] = (ch == '/') ? '_' : ch;
    }
    dst[i] = '\0';
}

int imgstore_open_write(const char *name)
{
    char path[IMG_NAME_MAX + 2];
    spiffs_file fd;

    if (!s_mounted) {
        return -1;
    }
    mk_path(path, name);
    fd = SPIFFS_open(&s_fs, path, SPIFFS_CREAT | SPIFFS_TRUNC | SPIFFS_RDWR, 0);
    if (fd < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
        printf("[fs] open_w %s fail: %d\r\n", path, s_last_err);
    }
    return (int)fd;
}

int imgstore_open_read(const char *name)
{
    char path[IMG_NAME_MAX + 2];
    spiffs_file fd;

    if (!s_mounted) {
        return -1;
    }
    mk_path(path, name);
    fd = SPIFFS_open(&s_fs, path, SPIFFS_RDONLY, 0);
    if (fd < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
    }
    return (int)fd;
}

int imgstore_write(int fd, const void *buf, uint32_t len)
{
    s32_t r;

    if (!s_mounted || (fd < 0)) {
        return -1;
    }
    r = SPIFFS_write(&s_fs, (spiffs_file)fd, (void *)buf, (s32_t)len);
    if (r < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
        return -1;
    }
    return (int)r;
}

int imgstore_read(int fd, void *buf, uint32_t len)
{
    s32_t r;

    if (!s_mounted || (fd < 0)) {
        return -1;
    }
    r = SPIFFS_read(&s_fs, (spiffs_file)fd, buf, (s32_t)len);
    if (r < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
        return -1;
    }
    return (int)r;
}

int imgstore_seek(int fd, uint32_t off)
{
    s32_t r;

    if (!s_mounted || (fd < 0)) {
        return -1;
    }
    r = SPIFFS_lseek(&s_fs, (spiffs_file)fd, (s32_t)off, SPIFFS_SEEK_SET);
    if (r < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
        return -1;
    }
    return 0;
}

int imgstore_close(int fd)
{
    if (!s_mounted || (fd < 0)) {
        return -1;
    }
    /* 这一版 SPIFFS_close 是 void，关不关得上只能靠后续写操作报错 */
    SPIFFS_close(&s_fs, (spiffs_file)fd);
    return 0;
}

int imgstore_remove(const char *name)
{
    char path[IMG_NAME_MAX + 2];

    if (!s_mounted) {
        return -1;
    }
    mk_path(path, name);
    s32_t r = SPIFFS_remove(&s_fs, path);
    if (r < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
    }
    return (int)r;
}

int imgstore_size(const char *name, uint32_t *size)
{
    char path[IMG_NAME_MAX + 2];
    spiffs_stat st;
    s32_t r;

    if (!s_mounted) {
        return -1;
    }
    mk_path(path, name);
    r = SPIFFS_stat(&s_fs, path, &st);
    if (r < 0) {
        s_last_err = (int)SPIFFS_errno(&s_fs);
        return -1;
    }
    *size = st.size;
    return 0;
}

int imgstore_list(char *out, int outlen)
{
    spiffs_DIR d;
    struct spiffs_dirent e;
    int n = 0;

    if (!s_mounted || (outlen <= 0)) {
        return 0;
    }
    out[0] = '\0';
    if (!SPIFFS_opendir(&s_fs, "/", &d)) {
        return 0;
    }
    while (SPIFFS_readdir(&d, &e)) {
        int w = snprintf(out + n, (size_t)(outlen - n), "%s:%u\n",
                         (const char *)e.name, (unsigned)e.size);
        if (w <= 0 || n + w >= outlen) {
            break;
        }
        n += w;
    }
    SPIFFS_closedir(&d);
    return n;
}

uint32_t imgstore_total(void)
{
    u32_t total = 0;
    u32_t used = 0;

    if (!s_mounted) {
        return 0;
    }
    if (SPIFFS_info(&s_fs, &total, &used) != SPIFFS_OK) {
        return 0;
    }
    return total;
}

uint32_t imgstore_free(void)
{
    u32_t total = 0;
    u32_t used = 0;

    if (!s_mounted) {
        return 0;
    }
    if (SPIFFS_info(&s_fs, &total, &used) != SPIFFS_OK) {
        return 0;
    }
    return total - used;
}

int imgstore_last_error(void)
{
    return s_last_err;
}
