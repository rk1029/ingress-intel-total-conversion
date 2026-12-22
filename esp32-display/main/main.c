/*
 * IITC display：把 IITC（Ingress Intel Total Conversion）目前畫面的 portal、link、field
 * 顯示在 Waveshare ESP32-S3-Touch-LCD-7 上。資料由 IITC 的 "ESP32 display" plugin
 * （plugins/esp32-display.js）經區網送過來，板子本身不連 Ingress 伺服器。
 */
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "font.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model.h"
#include "nvs_flash.h"
#include "perf.h"
#include "server.h"
#include "tiles.h"
#include "ui.h"
#include "wifi.h"

static const char *TAG = "main";

void app_main(void)
{
    /* NVS：Wi-Fi 驅動的射頻校正資料存這裡 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    model_init();

    lv_display_t *disp = NULL;
    lv_indev_t *touch = NULL;
    ESP_ERROR_CHECK(board_init(&disp, &touch));

    if (lvgl_port_lock(0)) {
        font_init();
        ui_create();
        lvgl_port_unlock();
    }

    /* 先啟動 Wi-Fi 再開背光：第一次開機射頻校正會寫 Flash，寫的時候不能同時從 font 分割區讀字型，
     * 所以拿著 LVGL 鎖（不畫圖）做完（同 diguaqiu 的做法） */
    if (lvgl_port_lock(0)) {
        wifi_start();
        vTaskDelay(pdMS_TO_TICKS(120));
        lvgl_port_unlock();
    }
    board_lcd_resync();
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_ERROR_CHECK(board_set_backlight(true));

    perf_init();
    tiles_init();
    server_start();

    ESP_LOGI(TAG, "IITC display ready; internal RAM free %u KB (largest %u KB), PSRAM free %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
