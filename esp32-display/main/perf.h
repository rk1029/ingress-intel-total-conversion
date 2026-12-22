#pragma once

/*
 * 效能取樣：每秒記一筆（CPU 使用率、各任務、重畫幀數和時間、拖曳、記憶體），保留最近 120 秒。
 * GET /api/perf 讀取，拖曳時從電腦看板子忙在哪裡。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 啟動取樣任務。 */
void perf_init(void);

/** LVGL 完成一次重畫（從開始畫到送上螢幕），us 是花的時間。LVGL 任務呼叫。 */
void perf_frame(uint32_t us);

/** 手指在地圖上移動了一次（觸控事件）。 */
void perf_move(void);

/** 讀了一次觸控（touched：讀到手指）。LVGL 任務呼叫。 */
void perf_touch_read(bool touched);

/** 拖曳時平移快取＋補畫窄條花了 us。 */
void perf_scroll(uint32_t us);

/** 手指按下／放開地圖。 */
void perf_set_pressed(bool pressed);

/** 以 JSON 送出最近 n 秒的紀錄（給 GET /api/perf）。 */
esp_err_t perf_send_json(httpd_req_t *req, int n);

#ifdef __cplusplus
}
#endif
