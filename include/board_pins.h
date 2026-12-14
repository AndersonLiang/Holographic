/**
 * board_pins.h — 引脚配置的唯一真相（Single Source of Truth）
 *
 * 规则：
 *   1. 全工程只有这个文件写引脚号，别的地方一律 include 本文件。
 *   2. 改引脚 = 改这里的数字 + 改接线，其它代码不用动。
 *   3. 改完直接编译，下面的 #if 检查会先把"接了 Flash 的脚""重复占用"这类错拦下来。
 *
 * 这块板：ESP8266 + ST7789 240x240，四线 SPI（只写，MISO 不接）
 */
#ifndef BOARD_PINS_H
#define BOARD_PINS_H

/* ============================================================
 * 一、SPI 侧：由 HSPI 硬件决定，不是"想接哪就接哪"
 * ============================================================ */
#define PIN_LCD_MOSI 13 /* HSPI 的 MOSI 固定在 GPIO13 */
#define PIN_LCD_SCLK 14 /* HSPI 的 SCLK 固定在 GPIO14 */

/* ============================================================
 * 二、普通 GPIO 侧：可以从 0/2/4/5/12/13/14/15 里挑
 * ============================================================ */
#define PIN_LCD_CS 15  /* 片选，低有效；总线上只有一个设备，常拉低 */
#define PIN_LCD_DC 0   /* 命令/数据选择：低=命令，高=数据 */
#define PIN_LCD_RST 2  /* 硬复位 */
#define PIN_LCD_BL 5   /* 背光 */

/* ============================================================
 * 三、背光极性：1 = 低电平点亮（这块板是这种接法）
 * ============================================================ */
#define LCD_BL_ACTIVE_LOW 1

/* ============================================================
 * 四、编译期自检（写错引脚，编译就失败，而不是烧进去才黑屏）
 * ============================================================ */

/* GPIO6~11 接了 SPI Flash，任何外设都不能占用 */
#define PIN_RESERVED(p) ((p) >= 6 && (p) <= 11)

/* SPI 脚只能是 13/14，换不了 */
#if (PIN_LCD_MOSI != 13) || (PIN_LCD_SCLK != 14)
#error "HSPI 的 MOSI 只能是 GPIO13、SCLK 只能是 GPIO14；能改的是 CS/DC/RST/BL"
#endif

#if PIN_RESERVED(PIN_LCD_CS)
#error "GPIO6~11 接了 Flash，不能用"
#endif
#if PIN_RESERVED(PIN_LCD_DC)
#error "GPIO6~11 接了 Flash，不能用"
#endif
#if PIN_RESERVED(PIN_LCD_RST)
#error "GPIO6~11 接了 Flash，不能用"
#endif
#if PIN_RESERVED(PIN_LCD_BL)
#error "GPIO6~11 接了 Flash，不能用"
#endif

/* 四个脚不能互相撞车 */
#if (PIN_LCD_CS == PIN_LCD_DC) || (PIN_LCD_CS == PIN_LCD_RST) || (PIN_LCD_CS == PIN_LCD_BL) || \
    (PIN_LCD_DC == PIN_LCD_RST) || (PIN_LCD_DC == PIN_LCD_BL) || (PIN_LCD_RST == PIN_LCD_BL)
#error "CS/DC/RST/BL 有重复的 GPIO"
#endif

/* 上电电平提醒（只写注释，不用 #warning：这块板就是要用这三根启动脚）
 * GPIO15 必须低、GPIO0 必须高、GPIO2 必须高，否则进不了正常启动。
 * 以后要加按键/传感器，优先把 DC、RST 挪到 GPIO4/GPIO5 这种"干净"脚。 */

#endif /* BOARD_PINS_H */

