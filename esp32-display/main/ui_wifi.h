#pragma once

/*
 * Wi-Fi 設定畫面：掃描附近的網路、選一個、輸入密碼後連線。
 * 開機時沒有存任何網路、或存的網路連不上時自動打開；點狀態列左邊的 Wi-Fi 也能打開。
 * 所有函式都要在拿著 LVGL 鎖時呼叫（LVGL 的事件和計時器裡本來就拿著）。
 */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 打開 Wi-Fi 畫面（已經開著就不動）。auto_close：自動打開的，連上 Wi-Fi 後自己關掉。 */
void ui_wifi_open(bool auto_close);

/** Wi-Fi 畫面是否開著 */
bool ui_wifi_is_open(void);

#ifdef __cplusplus
}
#endif
