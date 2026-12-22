#pragma once

/*
 * Wi-Fi STA 連線（帳密在 menuconfig → IITC display）與 mDNS。
 * 本模組不碰 LVGL：UI 用計時器輪詢 wifi_status()。
 */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_NOT_CONFIGURED,
    WIFI_CONNECTING,
    WIFI_CONNECTED,
} wifi_state_t;

/** 啟動 Wi-Fi 和 mDNS。需先 nvs_flash_init()。 */
void wifi_start(void);

/** 目前狀態；連上時 ip_out 寫入 IP 字串（可為 NULL）。 */
wifi_state_t wifi_status(char *ip_out, size_t len);

#ifdef __cplusplus
}
#endif
