/**
 * main.c — ESP8266 RTOS + ST7789 + SPIFFS 图库 + 串口收图
 *
 * 分工：
 *   display_task  —— 点屏、画一张"就绪"画面，然后把串口协议接起来，自己退出。
 *                    屏幕从此只由 link_task 驱动，避免两个任务抢 SPI。
 *   link_task     —— 挂 SPIFFS、解析上位机协议、收图/存图/放图。
 *   monitor_task  —— 每 5 秒报一次堆，纯粹用来确认系统还活着。
 *
 * user_init() 里只允许"配外设 + 建任务"，不能长时间忙等：它跑在 user_init_task
 * 上，卡住会喂不到看门狗，芯片会被复位。
 */
#include <stdio.h>

#include "esp_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "uart.h"

#include "board_pins.h"
#include "st7789.h"
#include "imgstore.h"
#include "link.h"

#define DISPLAY_TASK_STACK 1024
#define MONITOR_TASK_STACK 512
#define DISPLAY_TASK_PRIO 4
#define MONITOR_TASK_PRIO 1

/* 这个版本的 FreeRTOS 没有 pdMS_TO_TICKS，tick 类型也叫 portTickType */
#define MS_TO_TICKS(ms) ((portTickType)(((uint32_t)(ms) * configTICK_RATE_HZ) / 1000u))

/*
 * SDK 的 app_main 会问"RF 校准数据存在哪个扇区"，不实现就链接失败。
 * 4MB 的布局下返回 123，即 5 个扇区 0x7B000~0x80000 —— 所以 SPIFFS
 * 必须从 0x80000 开始，正好接在它后面。
 */
uint32 user_rf_cal_sector_set(void)
{
    flash_size_map size_map = system_get_flash_size_map();
    uint32 rf_cal_sec;

    switch (size_map) {
    case FLASH_SIZE_4M_MAP_256_256:
        rf_cal_sec = 128 - 5;
        break;
    case FLASH_SIZE_8M_MAP_512_512:
        rf_cal_sec = 256 - 5;
        break;
    case FLASH_SIZE_16M_MAP_512_512:
    case FLASH_SIZE_16M_MAP_1024_1024:
    case FLASH_SIZE_32M_MAP_512_512:
    case FLASH_SIZE_32M_MAP_1024_1024:
        rf_cal_sec = 512 - 5;
        break;
    default:
        rf_cal_sec = 128 - 5;
        break;
    }
    return rf_cal_sec;
}

/* 开机画面：黑底 + 深蓝边框 + 四角标记，表示"面板好了，等上位机发图" */
static void splash(void)
{
    const uint16_t edge = RGB565(0, 90, 160);
    int i;

    st7789_fill(COLOR_WHITE);
    vTaskDelay(MS_TO_TICKS(120));
    st7789_fill(COLOR_BLACK);

    st7789_fill_rect(0, 0, ST7789_WIDTH, 2, edge);
    st7789_fill_rect(0, ST7789_HEIGHT - 2, ST7789_WIDTH, 2, edge);
    st7789_fill_rect(0, 0, 2, ST7789_HEIGHT, edge);
    st7789_fill_rect(ST7789_WIDTH - 2, 0, 2, ST7789_HEIGHT, edge);

    for (i = 0; i < 4; i++) {
        int x = (i & 1) ? (ST7789_WIDTH - 16) : 8;
        int y = (i & 2) ? (ST7789_HEIGHT - 16) : 8;

        st7789_fill_rect(x, y, 8, 8, edge);
    }
}

static void display_task(void *arg)
{
    (void)arg;

    printf("\r\n=== Holographic / ST7789 / SPIFFS ===\r\n");
    printf("[pin] MOSI=%d SCLK=%d CS=%d DC=%d RST=%d BL=%d\r\n",
           PIN_LCD_MOSI, PIN_LCD_SCLK, PIN_LCD_CS,
           PIN_LCD_DC, PIN_LCD_RST, PIN_LCD_BL);

    st7789_init();
    printf("[display] panel up, heap=%u\r\n", system_get_free_heap_size());

    splash();
    printf("[display] ready, waiting for host\r\n");

    /* 面板就绪之后再把串口协议接起来，避免上位机的图比 panel init 更早到 */
    link_start();

    vTaskDelete(NULL);
}

static void monitor_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(MS_TO_TICKS(5000));
        /* 推流时一个字都不能打：串口是唯一通道，日志会插进帧应答里 */
        if (g_link_stream_active) continue;
        printf("[monitor] heap=%u\r\n", system_get_free_heap_size());
    }
}

void user_init(void)
{
    /* UART0 默认是 74880，先按 921600 配好，printf 和协议共用这一个口。
     * 注意：boot ROM 的启动日志永远是 74880，那几行乱码是正常的。 */
    UART_ConfigTypeDef uart_cfg = {
        .baud_rate = (UART_BautRate)LINK_BAUD,
        .data_bits = UART_WordLength_8b,
        .parity = USART_Parity_None,
        .stop_bits = USART_StopBits_1,
        .flow_ctrl = USART_HardwareFlowControl_None,
        .UART_RxFlowThresh = 120,
        .UART_InverseMask = UART_None_Inverse,
    };
    UART_ParamConfig(UART0, &uart_cfg);

    /* 这块板子只做显示，Wi-Fi 一律关掉：
     * SDK 默认会拿 Flash 里残留的 STA 配置去连热点（日志里那些 "station: ... join"
     * 就是它），既抢 CPU 又占 Flash 带宽，播放动画时会变成可感知的卡顿。 */
    wifi_set_opmode(NULL_MODE);
    wifi_station_disconnect();

    xTaskCreate(display_task, (const signed char *)"display",
                DISPLAY_TASK_STACK, NULL, DISPLAY_TASK_PRIO, NULL);
    xTaskCreate(monitor_task, (const signed char *)"monitor",
                MONITOR_TASK_STACK, NULL, MONITOR_TASK_PRIO, NULL);
}
