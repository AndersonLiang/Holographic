/**
 * st7789.h — ST7789 240x240 四线 SPI 屏驱动（ESP8266 + ESP8266_RTOS_SDK）
 *
 * 只写不读：不需要 MISO，不做 ID 探测，直接按 ST7789 初始化。
 * 无显存：所有绘制直接变成 SPI 命令流打进屏的 GRAM。
 *
 * 引脚不在这里定义，见 board_pins.h
 */
#ifndef ST7789_H
#define ST7789_H

#include <stdint.h>

#include "board_pins.h"

/* ---------------- 分辨率 ---------------- */
#ifndef ST7789_WIDTH
#define ST7789_WIDTH 240
#endif
#ifndef ST7789_HEIGHT
#define ST7789_HEIGHT 240
#endif

/*
 * MADCTL 基值：0x00 = RGB 顺序。
 * 若红蓝互换，改成 0x08（BGR）。
 */
#ifndef ST7789_MADCTL_BASE
#define ST7789_MADCTL_BASE 0x00
#endif

/* ---------------- 颜色：标准 RGB565 ---------------- */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define COLOR_BLACK 0x0000
#define COLOR_WHITE 0xFFFF
#define COLOR_RED 0xF800
#define COLOR_GREEN 0x07E0
#define COLOR_BLUE 0x001F
#define COLOR_YELLOW 0xFFE0
#define COLOR_CYAN 0x07FF
#define COLOR_MAGENTA 0xF81F
#define COLOR_GREY 0x8410
#define COLOR_ORANGE 0xFD20

/* ---------------- API ---------------- */

/* 上电初始化：引脚复用 + 复位 + ST7789 初始化序列 + 清屏 + 开背光 */
void st7789_init(void);

/* 重新复位 + 初始化 + 整屏填充（面板工作异常时可以用来救回来） */
void st7789_reinit(uint16_t color565);

/* 背光开/关（on != 0 为点亮）。只支持开关，调光需要接 PWM */
void st7789_set_backlight(int on);

/* 旋转：0/1/2/3，对应 0/90/180/270 度（240x240 无需偏移） */
void st7789_set_rotation(uint8_t index);

/* 设置绘制窗口（含端点），随后的像素数据自动写入该窗口 */
void st7789_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);

/* 整屏 / 矩形填充（自动裁剪到屏幕范围内） */
void st7789_fill(uint16_t color565);
void st7789_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color565);

/* 画 1 像素（慢，仅调试用；批量绘制请用 fill_rect / 自己写行缓冲） */
void st7789_draw_pixel(int16_t x, int16_t y, uint16_t color565);

/* ---------------- 流式推像素（给"从串口收一张图直接上屏"用） ----------------
 * begin 设定窗口并进入 RAMWR，write 可以调用任意多次、长度任意（不必对齐），
 * end 收尾。三段调用之间不能有别的任务碰 SPI。 */
void st7789_stream_begin(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void st7789_stream_write(const void *data, uint32_t len);
/* 往当前窗口填 pixels 个同一颜色（纯色快路径，动画里大片背景用它） */
void st7789_stream_fill(uint16_t color565, uint32_t pixels);
void st7789_stream_end(void);

#endif /* ST7789_H */
