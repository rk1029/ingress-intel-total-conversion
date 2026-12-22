#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_LCD_H_RES 800
#define BOARD_LCD_V_RES 480

/**
 * 初始化 Waveshare ESP32-S3-Touch-LCD-7：I2C、CH422G、RGB LCD、GT911 觸控、LVGL。
 * 背光在這裡維持關閉，等第一個畫面建好再呼叫 board_set_backlight(true)，避免開機閃雜訊。
 *
 * @param[out] out_disp  LVGL display
 * @param[out] out_touch LVGL 觸控 indev；觸控初始化失敗時為 NULL（螢幕照常可用）
 */
esp_err_t board_init(lv_display_t **out_disp, lv_indev_t **out_touch);

/**
 * 要求 RGB LCD 在下一個 VSYNC 重新同步（DMA 從畫面開頭重送）。
 * RGB 驅動只在偵測到「這一幀資料沒送完」時才自動重新同步；中斷被寫 Flash 或 PSRAM 擁擠拖慢時，
 * 有可能錯位卻沒被偵測到，整個畫面就會一直往下捲。寫完 Flash 後呼叫一次；board.c 另外每 10 秒自動呼叫。
 * 可在任何任務呼叫（只設旗標）。
 */
void board_lcd_resync(void);

/**
 * 目前顯示在螢幕上的 framebuffer（RGB565，BOARD_LCD_H_RES × BOARD_LCD_V_RES）。
 * 呼叫端要持有 LVGL 鎖（lvgl_port_lock），避免讀到畫到一半的畫面。
 */
const uint16_t *board_screen_fb(void);

/** 背光開關（經 CH422G EXIO2）。 */
esp_err_t board_set_backlight(bool on);

/** I2C bus（GPIO8/9，觸控、CH422G 和外接 I2C 端子共用）。board_init() 之後才有效。 */
i2c_master_bus_handle_t board_i2c_bus(void);

#ifdef __cplusplus
}
#endif
