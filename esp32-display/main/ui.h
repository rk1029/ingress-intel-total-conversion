#pragma once

/*
 * 畫面：上方狀態列、地圖（field、link、portal）、縮放按鈕、Portal 資訊面板。
 * 地圖可以拖曳平移、按 +／− 縮放，點 Portal 看資訊；IITC 移動地圖後會送新資料過來，畫面跟著換。
 */
#include "lvgl.h"
#include "model.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建立畫面；要拿 LVGL 鎖。 */
void ui_create(void);

/** 換上新的地圖（UI 接手 m，舊的會釋放）。可在任何任務呼叫，內部會拿 LVGL 鎖。 */
void ui_set_map(model_map_t *m);

/** 釋放圖磚快取的像素，讓出 PSRAM 給很大的地圖（收地圖時配置失敗才用） */
void ui_free_tile_memory(void);

/** 地圖要重畫（例如底圖圖磚下載好了）。呼叫端要拿著 LVGL 鎖。 */
void ui_map_changed(void);

/** 更新地圖右下角的底圖出處（空字串 = 隱藏）。呼叫端要拿著 LVGL 鎖。 */
void ui_set_attribution(const char *text);

/**
 * 效能測試：模擬拖曳 frames 幀，量每幀完整重畫、畫拖曳快取、用快取拖曳各要幾毫秒。
 * 在 LVGL 任務裡跑，這個函式等它跑完；沒有地圖資料時回傳 false。從 HTTP 任務呼叫，不要拿著 LVGL 鎖。
 */
bool ui_bench(int frames, int *full_ms, int *cache_ms, int *drag_ms, int layer_ms[6], int cache_layer_ms[6]);

/** 顯示 Portal 詳細資料（UI 接手 d）。可在任何任務呼叫。 */
void ui_set_portal(model_portal_detail_t *d);

/*
 * 使用者在板子上點選或取消選取 Portal 的最新一次事件，給 IITC 跟著選取（GET /api/selection）。
 * seq 每次事件加一；guid 空字串代表取消選取。lat_e6／lng_e6 是點的 Portal 的座標（取消選取時是 0）。IITC 那邊選的 Portal 不算事件，避免來回觸發。
 */
void ui_get_selection_event(uint32_t *seq, char *guid, size_t guid_len, int32_t *lat_e6, int32_t *lng_e6);

/*
 * IITC 選取或取消選取 Portal（POST /api/selection）：板子跟著選取、打開或關掉資訊面板。
 * 不算板子的事件，不會再回傳給 IITC。
 */
void ui_select_from_iitc(const char *guid);

/* plugin 剛輪詢過 GET /api/selection：代表 IITC 開著，點 Portal 後詳細資料會自己送來 */
void ui_iitc_polled(void);

#ifdef __cplusplus
}
#endif
