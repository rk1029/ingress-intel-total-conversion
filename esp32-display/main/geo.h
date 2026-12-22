#pragma once

/*
 * Web Mercator 投影（同 Leaflet / IITC 的 EPSG:3857）與畫線前的裁切。
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float x;
    float y;
} geo_pt_t;

/**
 * 經緯度（E6）投影成「縮放等級 zoom 的世界像素」，再減掉中心點，得到相對中心的像素座標。
 * 先用 double 算再轉 float：相對值只有幾千像素，float 精度足夠。
 */
geo_pt_t geo_project(int32_t lat_e6, int32_t lng_e6, double center_x, double center_y, int zoom);

/** 中心點在縮放等級 zoom 的世界像素座標（給 geo_project 用）。 */
void geo_world_px(int32_t lat_e6, int32_t lng_e6, int zoom, double *x, double *y);

/**
 * Cohen–Sutherland：把線段裁到矩形內。完全在外面時回傳 false。
 * 點座標很大時 LVGL 的整數座標會溢位、方向也會錯，所以畫線前一定要先裁。
 */
bool geo_clip_line(float xmin, float ymin, float xmax, float ymax, geo_pt_t *a, geo_pt_t *b);

/**
 * Sutherland–Hodgman：把三角形裁到矩形內，結果是最多 9 個頂點的凸多邊形。
 * @return 頂點數（0 = 完全在外面）
 */
int geo_clip_triangle(float xmin, float ymin, float xmax, float ymax, const geo_pt_t in[3], geo_pt_t out[9]);

#ifdef __cplusplus
}
#endif
