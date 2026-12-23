#pragma once

/*
 * 底圖圖磚：從網路下載 256×256 的 PNG／JPEG 圖磚，解碼成 RGB565 放在 PSRAM 的快取裡。
 * 圖磚網址格式由 IITC plugin 送來（IITC 目前的底圖；Google 底圖時是 CartoDB Dark Matter）。
 *
 * 下載和解碼在兩個任務（Core 0）裡做，各用一條保留的連線；UI 在畫圖時呼叫 tiles_get()，
 * 沒有的圖磚會排進下載佇列，下載好之後設旗標，UI 的計時器看到就重畫地圖（tiles_take_dirty）。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TILES_PX 256

/** 建立快取和下載任務。Wi-Fi 啟動後呼叫一次。 */
void tiles_init(void);

/** 一個圖磚來源。 */
typedef struct {
    char url[320];    /* 例如 https://a.basemaps.cartocdn.com/dark_all/{z}/{x}/{y}.png；空字串 = 沒有 */
    int min_zoom;     /* 來源有圖磚的縮放範圍；再放大時把 max_zoom 那一級的圖磚放大顯示 */
    int max_zoom;
    char attr[128];   /* 出處，顯示在地圖右下角 */
} tiles_source_t;

/**
 * 設定圖磚來源。和目前的不同時清空快取，從 primary 開始用。任何任務都可以呼叫。
 * primary 回 HTTP 錯誤（例如 CARTO 金鑰額度用完的 429）時，整張地圖改用 fallback，
 * 直到來源改變或重開機。
 * @param fallback 可以是 NULL
 */
void tiles_set_source(const tiles_source_t *primary, const tiles_source_t *fallback);

/** 目前來源的縮放範圍；沒有來源時回傳 false。 */
/**
 * 釋放快取裡所有圖磚的像素（下載中的除外），讓出 PSRAM 給很大的地圖；之後用到時再下載。
 * 呼叫端要拿著 LVGL 鎖：UI 畫圖時會直接讀圖磚的像素。
 */
void tiles_free_pixels(void);

bool tiles_zoom_range(int *min_zoom, int *max_zoom);

/** 目前來源的出處（沒有來源時是空字串）。 */
void tiles_attribution(char *buf, size_t size);

/** 每次畫地圖前呼叫一次（LVGL 任務），用來判斷哪些圖磚這一幀還在用、不能被換掉。 */
void tiles_frame_begin(void);

/**
 * 取得圖磚（LVGL 任務）。已經下載好時回傳可直接給 lv_draw_image 的影像；
 * 還沒有時回傳 NULL，request 為 true 就排進下載佇列。
 * 回傳的影像在這一幀畫完之前都有效。
 */
const lv_image_dsc_t *tiles_get(int z, int x, int y, bool request);

/**
 * 下載任務有新圖磚、或換成替代來源時為 true（讀了就清掉）。UI 用計時器定期呼叫，
 * true 時重畫地圖並更新出處。
 */
bool tiles_take_dirty(void);

/** 給 /api/status：快取中的圖磚數、成功和失敗的下載次數。 */
void tiles_stats(unsigned *cached, unsigned *loaded, unsigned *failed);

/** 下載的時間統計（成功的圖磚）：平均和最長下載毫秒、平均解碼毫秒、開過幾條新連線。 */
void tiles_timing(unsigned *dl_avg_ms, unsigned *dl_max_ms, unsigned *dec_avg_ms, unsigned *connects);

#ifdef __cplusplus
}
#endif
