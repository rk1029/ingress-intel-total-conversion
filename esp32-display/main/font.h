#pragma once

/*
 * Portal 名稱用的字型。Montserrat 沒有中文，所以從 font 分割區載入使用者燒進去的 TrueType 字型
 * （用 LVGL Tiny TTF 即時算字形）。沒燒字型時退回 Montserrat，中文會顯示成方框。
 */
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 載入字型；在 LVGL 初始化之後、建立 UI 之前呼叫（要拿 LVGL 鎖）。 */
void font_init(void);

/** 內文字型（Portal 名稱、擁有者） */
const lv_font_t *font_text(void);

/** 大字（面板標題） */
const lv_font_t *font_title(void);

/** 地圖上的 Portal 名稱（比內文小一點） */
const lv_font_t *font_label(void);

/** 是否有載入 TrueType 字型 */
bool font_has_ttf(void);

#ifdef __cplusplus
}
#endif
