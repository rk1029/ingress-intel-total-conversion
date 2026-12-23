#pragma once

/*
 * Wi-Fi STA 連線與 mDNS。
 * 帳密存在 NVS（在板子上的 Wi-Fi 畫面選網路、輸入密碼，連上後才存）；NVS 沒有時用 menuconfig 的預設值。
 * 本模組不碰 LVGL：UI 用計時器輪詢 wifi_status()、wifi_scan_get()。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_STARTING,         /* wifi_start() 還沒跑完 */
    WIFI_NOT_CONFIGURED,   /* 沒有存任何網路 */
    WIFI_CONNECTING,
    WIFI_CONNECTED,
    WIFI_FAILED,           /* 有存網路，但連續幾次都連不上（背景仍會定時重試） */
} wifi_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;   /* 需要密碼 */
} wifi_ap_t;

/** 啟動 Wi-Fi 和 mDNS。需先 nvs_flash_init()。 */
void wifi_start(void);

/** 目前狀態；連上時 ip_out 寫入 IP 字串（可為 NULL）。 */
wifi_state_t wifi_status(char *ip_out, size_t len);

/** 目前要連（或已連上）的網路名稱，沒有時是空字串。 */
void wifi_get_ssid(char *out, size_t len);

/** 上次斷線的原因（wifi_err_reason_t），0 表示沒有。 */
int wifi_last_reason(void);

/** 開始掃描附近的網路（非同步）。正在連線時會先停下自動重試。 */
bool wifi_scan_start(void);

/**
 * 取得掃描結果（同名的只留訊號最強的，依訊號排序）。
 * *done 為 false 表示還在掃描。回傳筆數。
 */
int wifi_scan_get(wifi_ap_t *out, int max, bool *done);

/** 連到指定網路；連上後才把帳密存進 NVS。開放網路 pass 給空字串。 */
void wifi_connect_to(const char *ssid, const char *pass);

/** 忘記存著的網路：從 NVS 清掉並斷線。之後重開機也不會再用 menuconfig 的預設網路。 */
void wifi_forget(void);

/**
 * Wi-Fi 畫面打開時設成 true：沒連上時不自動重試（連線中沒辦法掃描）。
 * 關掉畫面時設回 false，恢復重試存著的網路。
 */
void wifi_set_paused(bool paused);

#ifdef __cplusplus
}
#endif
