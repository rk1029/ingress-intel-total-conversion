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

/** 地圖要重畫（例如底圖圖磚下載好了）。呼叫端要拿著 LVGL 鎖。 */
void ui_map_changed(void);

/** 更新地圖右下角的底圖出處（空字串 = 隱藏）。呼叫端要拿著 LVGL 鎖。 */
void ui_set_attribution(const char *text);

/** 顯示 Portal 詳細資料（UI 接手 d）。可在任何任務呼叫。 */
void ui_set_portal(model_portal_detail_t *d);

#ifdef __cplusplus
}
#endif
