/**
 * st7789.c — ST7789 240x240（四线 SPI，只写）驱动
 *
 * ESP8266 的 HSPI 是"用户模式"控制器，不是普通 SPI 外设。光把 MOSI/SCLK
 * 复用出去、把数据塞进 FIFO 是发不出正确波形的，还得同时把下面这几个寄存器
 * 配成一套自洽的值：
 *   SPI_CLOCK  —— 分频（且不能置 bit31 的 SPI_CLK_EQU_SYSCLK，那是按 80MHz 硬打）
 *   SPI_CTRL   —— 字节序等控制位
 *   SPI_USER   —— MOSI/MISO 使能位；bit31(SPI_USR_COMMAND) 必须为 0，
 *                 否则每帧前面多插一个"命令相位"，屏收到的全是垃圾
 *   SPI_USER1  —— 本次要发多少位（bitlen），错位了等于一个字节都不发
 *   SPI_PIN    —— 空闲电平 / CS 时序
 *
 * 下面的常量不是查手册推的，是让一块能正常显示的 Arduino + TFT_eSPI 参考
 * 固件在真机上把 SPI.begin() 之后的寄存器打印出来抄的：
 *   SPI_CLK =0x00002001  SPI_CTRL=0x00000201  SPI_CTRL2=0x00000000
 *   SPI_USER=0x08000041  SPI_USER1=0x000E0700 SPI_PIN  =0x2000001E
 * SDK 自带的 SPIInit() 配出来是 CLK=0x80003043 / CTRL=0x0028A313 /
 * USER=0x88000070 / USER1=0x5C000000 —— 五个全错，屏永远黑。
 *
 * 数据在总线上的顺序：ESP8266 HSPI 把 32 位 FIFO 字的最低字节先移出去，
 * 也就是"内存里的字节顺序 = 线上的字节顺序"。所以像素按 hi,lo 顺序 memcpy
 * 进 FIFO 就对；反过来手写 b0<<24|b1<<16 会把整条流倒着发。
 */
#include <stdio.h>
#include <string.h>

#include "esp_system.h"                /* system_get_time() */
#include "esp8266/eagle_soc.h"         /* WRITE_PERI_REG / READ_PERI_REG */
#include "esp8266/ets_sys.h"
#include "esp8266/gpio_register.h"     /* GPIO_REG_WRITE / W1TS / W1TC */
#include "esp8266/pin_mux_register.h"  /* PERIPHS_IO_MUX_xxx */
#include "esp8266/spi_register.h"      /* SPI_CLOCK / SPI_USER ... */

#include "st7789.h"

#define SPI_NUM   1            /* 1 = HSPI（0 是接 Flash 的 SPI0，绝对不能碰） */
#define SPI_CHUNK 64u          /* HSPI FIFO = 16 x 32bit = 64 字节，一次上限 */
#define SPI_FIFO_WORDS 16u

/* ---------------- GPIO 直写 ---------------- */
#define PIN_HIGH(p) GPIO_REG_WRITE(GPIO_OUT_W1TS_ADDRESS, 1u << (p))
#define PIN_LOW(p)  GPIO_REG_WRITE(GPIO_OUT_W1TC_ADDRESS, 1u << (p))

#define CS_HIGH()  PIN_HIGH(PIN_LCD_CS)
#define CS_LOW()   PIN_LOW(PIN_LCD_CS)
#define DC_CMD()   PIN_LOW(PIN_LCD_DC)
#define DC_DATA()  PIN_HIGH(PIN_LCD_DC)
#define RST_HIGH() PIN_HIGH(PIN_LCD_RST)
#define RST_LOW()  PIN_LOW(PIN_LCD_RST)

/* 延时直接用 system_get_time()（微秒计时器）做忙等。
 *
 * 不要用 os_delay_us()：在 RTOS 里它的实际时长依赖 ROM 里的时钟校准，
 * 一旦它不按预期延时，复位脉冲和 SLPOUT 之后的等待就全部失效 ——
 * 面板永远等不到"允许发命令"的时刻，送什么都是黑屏。
 * 这里改成"看表等到点"，与调度器、校准都无关。 */
static void delay_ms(uint32_t ms)
{
    uint32_t start = system_get_time();
    uint32_t want = ms * 1000u;

    while ((uint32_t)(system_get_time() - start) < want) {
    }
}

/* CS 嵌套计数：对应 TFT_eSPI 的 locked/inTransaction。
 * 外层进入拉低、外层退出拉高，中间嵌套（比如 fill_rect 里连着发命令+像素）不动 CS。 */
static uint8_t cs_depth;

static inline void cs_enter(void)
{
    if (cs_depth++ == 0) {
        CS_LOW();
    }
}

static inline void cs_exit(void)
{
    if (cs_depth && (--cs_depth == 0)) {
        CS_HIGH();
    }
}

/* ---------------- SPI 底层 ---------------- */

static uint32_t fifo[SPI_FIFO_WORDS] __attribute__((aligned(4)));

static inline void spi_wait_idle(void)
{
    while (READ_PERI_REG(SPI_CMD(SPI_NUM)) & SPI_USR) {
    }
}

/* 把已经摆在 fifo[] 里的 words 个字发出去，bitlen = 位数 - 1。
 * 对应 TFT_eSPI 的：
 *   SPI1U1 = (bitlen << SPILMOSI) | (bitlen << SPILMISO);
 *   SPI1W0..W15 = ...;  SPI1CMD |= SPIBUSY;  while(SPI1CMD & SPIBUSY);
 * 注意 SDK 头文件里没有 SPILMOSI 宏，实测偏移是 MOSI→bit17、MISO→bit8。 */
static void spi_pump(uint32_t bitlen, uint32_t words)
{
    uint32_t i;

    spi_wait_idle();
    WRITE_PERI_REG(SPI_USER1(SPI_NUM), (bitlen << 17) | (bitlen << 8));
    for (i = 0; i < words; i++) {
        WRITE_PERI_REG(SPI_W0(SPI_NUM) + i * 4u, fifo[i]);
    }
    SET_PERI_REG_MASK(SPI_CMD(SPI_NUM), SPI_USR);
}

/* 发任意字节流（len <= 64）。字节按内存顺序上线，天然是"高字节先"的 RGB565。 */
static void spi_write_chunk(const uint8_t *data, uint32_t len)
{
    uint32_t words = (len + 3u) & ~3u;

    memcpy((void *)fifo, data, len);
    if (words != len) {
        memset((uint8_t *)fifo + len, 0, words - len);
    }
    spi_pump(len * 8u - 1u, words / 4u);
}

static void spi_write(const uint8_t *data, uint32_t len)
{
    while (len) {
        uint32_t n = (len > SPI_CHUNK) ? SPI_CHUNK : len;
        spi_write_chunk(data, n);
        data += n;
        len -= n;
    }
    spi_wait_idle(); /* 返回时总线必须空闲，调用方才能安全翻 DC/CS */
}

/* 纯色填充的快速路径：一次把 16 个字的 FIFO 填成"同一个像素重复 32 次"，
 * 之后只改 bitlen 反复发送。对应 TFT_eSPI 的 pushBlock()：
 *   color16 = (c>>8)|(c<<8);  color32 = color16 | color16<<16;
 * 一次 64 字节 = 32 个像素。 */
static void spi_fill_color(uint16_t color565, uint32_t pixels)
{
    uint32_t c16 = ((uint32_t)color565 >> 8) | ((uint32_t)(color565 & 0xFF) << 8);
    uint32_t c32 = c16 | (c16 << 16);
    uint32_t i;

    for (i = 0; i < SPI_FIFO_WORDS; i++) {
        fifo[i] = c32;
    }

    while (pixels) {
        uint32_t n = (pixels > 32u) ? 32u : pixels;

        spi_pump(n * 16u - 1u, (n * 16u + 31u) / 32u);
        pixels -= n;
    }
    spi_wait_idle();
}

/* ---------------- HSPI 初始化：整套常量照抄 Arduino 内核 ---------------- */

static void spi_setup(void)
{
    /* 1) 引脚复用：GPIO13=HSPID(MOSI)、GPIO14=HSPICLK，功能号都是 2。
     *    这里直接写 0x20（功能号 2 + 无上下拉），和参考固件读到的
     *    MUX g13=0x20 / g14=0x20 完全一致。 */
    WRITE_PERI_REG(PERIPHS_IO_MUX_MTCK_U, 0x20);
    WRITE_PERI_REG(PERIPHS_IO_MUX_MTMS_U, 0x20);

    /* 2) HSPI 时钟基准位：必须显式清掉。
     *
     * PERIPHS_IO_MUX_CONF_U (0x60000800) 的 BIT9 = SPI1_CLK_EQU_SYS_CLK：
     *   置位 → 分频基准是 160MHz 系统时钟
     *   清零 → 分频基准是 80MHz APB 时钟
     * 下面 SPI_CLK = 0x2001 按编码 80MHz/((pre+1)*(N+1)) 算出 26.67MHz，
     * 这个结论只在 bit9 = 0 时成立；bit9 为 1 就变成 53MHz，超出这块板
     * 排线上 ST7789 的锁存能力，命令会被整条丢掉。
     * Arduino 的 SPIClass::begin() 会顺手清这一位，SDK 里没人替你做。
     * 注意只清 BIT9，BIT8 是 SPI0（Flash）的，绝对不能碰。 */
    CLEAR_PERI_REG_MASK(PERIPHS_IO_MUX_CONF_U, SPI1_CLK_EQU_SYS_CLK);

    /* 3) 配置寄存器一次配到位（值全部来自能亮的参考固件实测）。
     *
     * ⚠ SDK 的坑：spi_register.h 把 SPI_CTRL2 定义成 base+0x14，
     *   而 ESP8266 真正的 CTRL2（Arduino 里的 SPI1C1，装 CS/MOSI/MISO
     *   的建立-保持延时）在 base+0x0C。用 SDK 的宏写 0 会写到 0x14 上去，
     *   0x0C 就一直是上电默认值 —— 所以这几个直接用绝对地址。 */
    WRITE_PERI_REG(SPI_CLOCK(SPI_NUM), 0x00002001u);        /* 0x118 分频：26.67MHz */
    WRITE_PERI_REG(SPI_CTRL(SPI_NUM),  0x00000201u);        /* 0x108 字节序等控制 */
    WRITE_PERI_REG(0x6000010Cu,        0x00000000u);        /* 0x10C 真·CTRL2：延时全 0 */
    WRITE_PERI_REG(0x60000114u,        0x00000011u);        /* 0x114 */
    WRITE_PERI_REG(SPI_USER(SPI_NUM),  0x08000041u);        /* 0x11C MOSI|MISO|SSE，命令相位关 */
    WRITE_PERI_REG(SPI_USER1(SPI_NUM), 0x000E0700u);        /* 0x120 位宽 = 8bit */
    WRITE_PERI_REG(SPI_USER2(SPI_NUM), 0x70000000u);        /* 0x124 */
    WRITE_PERI_REG(SPI_PIN(SPI_NUM),   0x2000001Eu);        /* 0x12C CS 时序 */
    WRITE_PERI_REG(0x60000130u,        0x04800210u);        /* 0x130 SLAVE：主机模式 */
    WRITE_PERI_REG(0x60000134u,        0x02000000u);        /* 0x134 */

    /* 4) 开工前留一个空转，确保没有半截传输卡在 FIFO 里 */
    spi_wait_idle();
}

/* ---------------- ST7789 命令层 ---------------- */

static void tft_cmd(uint8_t cmd)
{
    cs_enter();
    DC_CMD();
    spi_write(&cmd, 1);
    DC_DATA(); /* 空闲态留在数据模式 */
    cs_exit();
}

static void tft_data(const uint8_t *data, uint32_t len)
{
    cs_enter();
    DC_DATA();
    spi_write(data, len);
    cs_exit();
}

static void tft_data1(uint8_t v)
{
    tft_data(&v, 1);
}

/* ---------------- 引脚 / 复位 / 初始化 ---------------- */

/* 把一个引脚切成"普通 GPIO 输出"——这就是 PlatformIO 里 -D 做不到的那一步：
 * build_flags 只能把"引脚号"传进来，真正决定这个 pad 干什么活的是 IO_MUX 寄存器。
 * 每个 pad 的功能号各管各的一套（都从 0 开始），所以必须用对应 pad 的 FUNC_GPIOxx。 */
static void pin_as_gpio_output(uint8_t pin)
{
    switch (pin) {
    case 0:  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO0_U, FUNC_GPIO0); break;
    case 2:  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO2_U, FUNC_GPIO2); break;
    case 4:  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO4_U, FUNC_GPIO4); break;
    case 5:  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO5_U, FUNC_GPIO5); break;
    case 12: PIN_FUNC_SELECT(PERIPHS_IO_MUX_MTDI_U, FUNC_GPIO12); break;
    case 13: PIN_FUNC_SELECT(PERIPHS_IO_MUX_MTCK_U, FUNC_GPIO13); break;
    case 14: PIN_FUNC_SELECT(PERIPHS_IO_MUX_MTMS_U, FUNC_GPIO14); break;
    case 15: PIN_FUNC_SELECT(PERIPHS_IO_MUX_MTDO_U, FUNC_GPIO15); break;
    default:
        /* GPIO6~11 接了 Flash；GPIO16 走 RTC 那套寄存器，不能用这组宏 */
        printf("[st7789] GPIO%d 不能当普通 GPIO 用，检查 board_pins.h\r\n", pin);
        return;
    }
    GPIO_REG_WRITE(GPIO_ENABLE_W1TS_ADDRESS, 1u << pin);
}

static void gpio_setup(void)
{
    /* CS / DC / RST / BL：普通 GPIO 输出 */
    pin_as_gpio_output(PIN_LCD_CS);
    pin_as_gpio_output(PIN_LCD_DC);
    pin_as_gpio_output(PIN_LCD_RST);
    pin_as_gpio_output(PIN_LCD_BL);

    /* 先把 CS 拉高再切 HSPI 功能，避免切换瞬间选通一个假命令 */
    CS_HIGH();
    DC_DATA();
    RST_HIGH();
}

static void hw_reset(void)
{
    /* 复位之前先发一条 0x00(NOP)：TFT_eSPI 的 init() 就是这么干的，
     * 注释写着 "Put SPI bus in known state for TFT with CS tied low"。
     * 少了这一步，面板冷启动时可能还没被选中过一次，后面第一条命令
     * 会被当成垃圾丢掉。时序也照它来：HIGH→5ms→LOW→20ms→HIGH→150ms。 */
    tft_cmd(0x00);

    RST_HIGH();
    delay_ms(5);
    RST_LOW();
    delay_ms(20);
    RST_HIGH();
    delay_ms(150);
}

/* 初始化序列照抄 TFT_eSPI 的 TFT_Drivers/ST7789_2_Init.h（这块屏只认这几条）。 */
static void st7789_panel_init(void)
{
    static const uint8_t full_win[4] = {0x00, 0x00, 0x00, 0xF0}; /* 0..240 */

    tft_cmd(0x11); /* SLPOUT */
    delay_ms(500); /* TFT_eSPI 的 commandList() 把表里的 255 当 500ms 用 */

    tft_cmd(0x3A); /* COLMOD: 16bit RGB565 */
    tft_data1(0x55);
    delay_ms(10);

    tft_cmd(0x36); /* MADCTL */
    tft_data1(ST7789_MADCTL_BASE);

    tft_cmd(0x2A); /* CASET 全屏 */
    tft_data(full_win, 4);
    tft_cmd(0x2B); /* PASET 全屏 */
    tft_data(full_win, 4);

    tft_cmd(0x21); /* INVON（IPS 面板必需） */
    delay_ms(10);
    tft_cmd(0x13); /* NORON */
    delay_ms(10);
    tft_cmd(0x29); /* DISPON */
    delay_ms(500);
}

/* ---------------- 公开 API ---------------- */

void st7789_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t buf[4];

    buf[0] = (uint8_t)(x0 >> 8);
    buf[1] = (uint8_t)(x0 & 0xFF);
    buf[2] = (uint8_t)(x1 >> 8);
    buf[3] = (uint8_t)(x1 & 0xFF);
    tft_cmd(0x2A); /* CASET */
    tft_data(buf, 4);

    buf[0] = (uint8_t)(y0 >> 8);
    buf[1] = (uint8_t)(y0 & 0xFF);
    buf[2] = (uint8_t)(y1 >> 8);
    buf[3] = (uint8_t)(y1 & 0xFF);
    tft_cmd(0x2B); /* RASET */
    tft_data(buf, 4);

    tft_cmd(0x2C); /* RAMWR：之后的字节都是像素 */
}

void st7789_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color565)
{
    uint32_t pixels;

    if (w <= 0 || h <= 0) {
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > ST7789_WIDTH)  { w = ST7789_WIDTH - x; }
    if (y + h > ST7789_HEIGHT) { h = ST7789_HEIGHT - y; }
    if (w <= 0 || h <= 0) {
        return;
    }

    /* 窗口和像素流按住 CS（对应 TFT_eSPI 的 startWrite/endWrite） */
    cs_enter();
    st7789_set_window((uint16_t)x, (uint16_t)y,
                      (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));
    DC_DATA();
    pixels = (uint32_t)w * (uint32_t)h;
    spi_fill_color(color565, pixels);
    cs_exit();
}

void st7789_fill(uint16_t color565)
{
    st7789_fill_rect(0, 0, ST7789_WIDTH, ST7789_HEIGHT, color565);
}

void st7789_draw_pixel(int16_t x, int16_t y, uint16_t color565)
{
    uint8_t buf[2];

    if (x < 0 || y < 0 || x >= ST7789_WIDTH || y >= ST7789_HEIGHT) {
        return;
    }
    buf[0] = (uint8_t)(color565 >> 8);
    buf[1] = (uint8_t)(color565 & 0xFF);

    cs_enter();
    st7789_set_window((uint16_t)x, (uint16_t)y, (uint16_t)x, (uint16_t)y);
    DC_DATA();
    spi_write(buf, 2);
    cs_exit();
}

void st7789_set_rotation(uint8_t index)
{
    static const uint8_t madctl[4] = {0x00, 0x60, 0xC0, 0xA0};

    tft_cmd(0x36);
    tft_data1((uint8_t)(madctl[index & 0x03] | ST7789_MADCTL_BASE));
}

/* 流式推像素：CS 全程按住，窗口只设一次，像素按 hi,lo 字节顺序连续灌进去。
 * 调用序列 begin -> write x N -> end，中间不要让别的任务碰 SPI。 */
uint32_t g_tft_windows;   /* 诊断用：累计设窗口次数（见 hla.c 的 slow step 日志） */

void st7789_stream_begin(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    g_tft_windows++;
    cs_enter();
    st7789_set_window(x0, y0, x1, y1);
    DC_DATA();
}
void st7789_stream_write(const void *data, uint32_t len)
{
    if (len) {
        spi_write((const uint8_t *)data, len);
    }
}

void st7789_stream_end(void)
{
    cs_exit();
}

/* 在已经打开的窗口里连续填同一个颜色：走"FIFO 一次摆满 32 个像素"的快路径，
 * 比一个像素两个字节地 memcpy 快得多（动画里大片纯色全靠它）。 */
void st7789_stream_fill(uint16_t color565, uint32_t pixels)
{
    if (pixels == 0) {
        return;
    }
    spi_fill_color(color565, pixels);
}

void st7789_set_backlight(int on)
{
#if LCD_BL_ACTIVE_LOW
    if (on) { PIN_LOW(PIN_LCD_BL); } else { PIN_HIGH(PIN_LCD_BL); }
#else
    if (on) { PIN_HIGH(PIN_LCD_BL); } else { PIN_LOW(PIN_LCD_BL); }
#endif
}

void st7789_reinit(uint16_t color565)
{
    /* 软复位（0x01）+ 硬复位脉冲，两种都做，面板在哪一种模式下都能醒 */
    tft_cmd(0x01);
    delay_ms(150);
    hw_reset();

    /* 初始化序列连发两遍：第一遍把面板从睡眠里拉出来（此时它可能还没准备好
     * 接收参数），第二遍在面板完全醒来之后再落实一遍参数。 */
    st7789_panel_init();
    delay_ms(50);
    st7789_panel_init();

    st7789_fill(color565);
    st7789_set_backlight(1);
}

void st7789_init(void)
{
    gpio_setup();
    WRITE_PERI_REG(PERIPHS_IO_MUX_MTCK_U, 0x20); /* GPIO13 = HSPID  (MOSI) */
    WRITE_PERI_REG(PERIPHS_IO_MUX_MTMS_U, 0x20); /* GPIO14 = HSPICLK(SCLK) */
    spi_setup();

    st7789_reinit(COLOR_WHITE);
}
