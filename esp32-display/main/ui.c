#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "font.h"
#include "geo.h"
#include "perf.h"
#include "tiles.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "ui_wifi.h"
#include "wifi.h"

#define BAR_H    40
#define MAP_W    BOARD_LCD_H_RES
#define MAP_H    (BOARD_LCD_V_RES - BAR_H)
#define PANEL_W  330
#define HIT_R    26      /* 點 Portal 的判定半徑（像素） */
/* 地圖上的 Portal 名稱：同 IITC 的 portal-names plugin，縮放 16 以上才顯示，互相重疊的就不畫 */
#define LABEL_MIN_ZOOM 16
#define LABEL_MAX      80     /* 一個畫面最多幾個名稱 */
#define LABEL_MAX_W    150    /* 名稱最寬幾像素，再長就截掉 */
#define LABEL_PAD      3
#define DRAG_MIN 8       /* 移動超過這麼多像素才算拖曳，不算點擊 */
/* 縮放一律是 2 的次方，圖磚才能 1:1 直接貼上（不必縮放，清楚也快） */
#define ZOOM_STEP 2.0f
#define SCALE_MIN (1.0f / 32)
#define SCALE_MAX 32.0f

/* 同 IITC 的 window.COLORS：中立、反抗軍、啟蒙軍、Machina */
static const uint32_t TEAM_COLORS[TEAM_COUNT] = {0xFF6600, 0x0088FF, 0x03DC03, 0xFF0028};
static const char *const TEAM_NAMES[TEAM_COUNT] = {"Neutral", "Resistance", "Enlightened", "Machina"};
/* 同 IITC 的 window.COLORS_LVL */
static const uint32_t LEVEL_COLORS[9] = {0x000000, 0xFECE5A, 0xFFA630, 0xFF7315, 0xE40000,
                                         0xFD2992, 0xEB26CD, 0xC124E0, 0x9627F4};
/* 各等級共振器的最大能量 */
static const int RESO_MAX_ENERGY[9] = {0, 1000, 1500, 2000, 2500, 3000, 4000, 5000, 6000};

#define COLOR_BG       0x0B1A26
#define COLOR_BAR      0x0E3D4E
#define COLOR_ACCENT   0xFFCE00
#define COLOR_TEXT     0xE6F0F5
#define COLOR_SELECTED 0xFFFF00

/* 以下只在 LVGL 任務裡（或拿著 LVGL 鎖）存取 */
static model_map_t *s_map;
static model_portal_detail_t *s_detail;
static char s_selected[MODEL_GUID_LEN];

/* 板子上點選 Portal 的事件：LVGL 任務寫、HTTP 任務讀 */
static portMUX_TYPE s_sel_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_sel_seq;
static char s_sel_guid[MODEL_GUID_LEN];
static int32_t s_sel_lat_e6, s_sel_lng_e6;   /* 點的 Portal 的座標，IITC 畫面外時 plugin 移過去用 */

/*
 * 板子上剛點的 Portal（只在 LVGL 任務裡用）。IITC 因此平移過去、送來新地圖時，
 * 不重設檢視：保留板子的縮放，並把這個 Portal 放回原本在螢幕上的位置，畫面看起來不動。
 */
#define TAP_FOLLOW_US (20 * 1000 * 1000)
static char s_tap_guid[MODEL_GUID_LEN];
static int64_t s_tap_us;

static void selection_event(const char *guid, int32_t lat_e6, int32_t lng_e6)
{
    taskENTER_CRITICAL(&s_sel_lock);
    strlcpy(s_sel_guid, guid, sizeof(s_sel_guid));
    s_sel_lat_e6 = lat_e6;
    s_sel_lng_e6 = lng_e6;
    s_sel_seq++;
    taskEXIT_CRITICAL(&s_sel_lock);
}

/* 最近一次 plugin 輪詢的時間（毫秒，32 位元讀寫是原子的） */
static volatile uint32_t s_iitc_poll_ms;
#define IITC_POLL_FRESH_MS 5000   /* plugin 每秒問一次，連不上時每 5 秒 */

void ui_iitc_polled(void)
{
    s_iitc_poll_ms = (uint32_t)(esp_timer_get_time() / 1000) | 1;
}

static bool iitc_connected(void)
{
    const uint32_t t = s_iitc_poll_ms;
    return t && (uint32_t)(esp_timer_get_time() / 1000) - t < IITC_POLL_FRESH_MS + 1000;
}

void ui_get_selection_event(uint32_t *seq, char *guid, size_t guid_len, int32_t *lat_e6, int32_t *lng_e6)
{
    taskENTER_CRITICAL(&s_sel_lock);
    *seq = s_sel_seq;
    strlcpy(guid, s_sel_guid, guid_len);
    *lat_e6 = s_sel_lat_e6;
    *lng_e6 = s_sel_lng_e6;
    taskEXIT_CRITICAL(&s_sel_lock);
}
static int64_t s_map_time_us = -1;

/* 檢視：螢幕座標 = off + scale * 投影座標（相對地圖物件左上角） */
static float s_scale = 1.0f;
static float s_off_x = MAP_W / 2.0f;
static float s_off_y = MAP_H / 2.0f;
static bool s_dragging;
static int32_t s_drag_dist;

/*
 * 拖曳快取：把整張地圖畫進一張螢幕大小的圖（PSRAM），拖曳中每一幀只要貼這張圖、
 * 再把邊緣新露出來的那一條完整畫出來。不必每幀重畫幾百個 field、link、portal 和名稱。
 * 不只拖曳中：只要快取有效，畫面就是「平移過的快取 + 露出來的窄條」，放開手指不必完整重畫
 * （觸控晶片偶爾會短暫回報放開，或使用者一下一下地拖，每次都完整重畫會卡住，實測）。
 * 畫快取要半秒，所以在畫面靜止 0.8 秒、沒人摸的時候才在新位置重畫（cache_idle_cb）。
 * 內容改變（新資料、縮放、選取）時作廢：之後完整重畫，靜止後再畫快取。
 * 位置移動、新圖磚只標記「過時」：照用，靜止後重畫。在那之前新圖磚只出現在快取外的窄條裡。
 */
static lv_obj_t *s_cache_canvas;
static lv_draw_buf_t *s_cache_buf;
static lv_image_dsc_t s_cache_img;
static bool s_cache_valid;
static bool s_cache_stale;             /* 還能用，但內容舊了（例如有新圖磚），靜止後重畫 */
static float s_cache_ox, s_cache_oy;   /* 畫快取時的 s_off_x／s_off_y */
/*
 * 快取是環形的：檢視裡的 (x, y) 存在緩衝區的 ((x + s_ring_x) mod W, (y + s_ring_y) mod H)。
 * 拖曳時只改起點，不搬資料。
 */
static int32_t s_ring_x, s_ring_y;
static bool s_pressed;                 /* 手指在地圖上 */
static int64_t s_last_change_us;       /* 最後一次作廢快取的時間 */

static void cache_invalidate(void)
{
    s_cache_valid = false;
    s_last_change_us = esp_timer_get_time();
}

static void cache_mark_stale(void)
{
    s_cache_stale = true;
    s_last_change_us = esp_timer_get_time();
}

static lv_obj_t *s_map_obj;
static lv_obj_t *s_status_left;
static lv_obj_t *s_status_right;   /* Link／Field 數、縮放、更新時間 */
static lv_obj_t *s_status_team[TEAM_COUNT];  /* 各陣營 Portal 數（只用 RES、ENL、MAC） */
static lv_obj_t *s_empty_label;
static lv_obj_t *s_attr_label;
static lv_obj_t *s_panel;
static lv_obj_t *s_panel_title;
static lv_obj_t *s_panel_body;

/*
 * 打開或關掉資訊面板。面板蓋住地圖右邊 PANEL_W 像素，底圖出處（右下角）跟著移到面板左邊，
 * 寬度也限制在面板和左下縮放按鈕之間，太長時截斷。
 */
#define ATTR_LEFT_MARGIN 80   /* 左下 +／−／⌂ 按鈕的寬度 */

static void panel_set_visible(bool visible)
{
    if (visible) lv_obj_remove_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    if (!s_attr_label) return;
    const int32_t right = visible ? PANEL_W : 0;
    lv_obj_set_style_max_width(s_attr_label, MAP_W - right - ATTR_LEFT_MARGIN, 0);
    lv_obj_align(s_attr_label, LV_ALIGN_BOTTOM_RIGHT, -right, 0);
}

/* ---------- 檢視 ---------- */

static void view_fit(void)
{
    if (!s_map) {
        s_scale = 1.0f;
        s_off_x = MAP_W / 2.0f;
        s_off_y = MAP_H / 2.0f;
        return;
    }
    const float w = s_map->max_x - s_map->min_x;
    const float h = s_map->max_y - s_map->min_y;
    float s = 1.0f;
    if (w > 1 && h > 1) {
        /* 取最接近的 2 的次方：IITC 的範圍大致都在畫面裡，圖磚也能 1:1 顯示 */
        s = exp2f(roundf(log2f(fminf(MAP_W / w, MAP_H / h))));
    }
    s_scale = fmaxf(SCALE_MIN, fminf(SCALE_MAX, s));
    s_off_x = MAP_W / 2.0f - s_scale * (s_map->min_x + s_map->max_x) / 2.0f;
    s_off_y = MAP_H / 2.0f - s_scale * (s_map->min_y + s_map->max_y) / 2.0f;
}

static void view_zoom(float factor)
{
    const float ns = fmaxf(SCALE_MIN, fminf(SCALE_MAX, s_scale * factor));
    factor = ns / s_scale;
    /* 以畫面中心為準縮放 */
    s_off_x = MAP_W / 2.0f + (s_off_x - MAP_W / 2.0f) * factor;
    s_off_y = MAP_H / 2.0f + (s_off_y - MAP_H / 2.0f) * factor;
    s_scale = ns;
    cache_invalidate();
    lv_obj_invalidate(s_map_obj);
}

static inline geo_pt_t to_screen(geo_pt_t p)
{
    return (geo_pt_t){.x = s_off_x + s_scale * p.x, .y = s_off_y + s_scale * p.y};
}

/* ---------- 繪圖 ---------- */

/* 裁切範圍：比地圖物件大一點，線條端點和外框不會在邊緣被截斷 */
#define CLIP_MARGIN 12.0f
/* 這次要畫的範圍（地圖物件座標）：整張地圖，或拖曳時新露出來的窄條。範圍外的東西不交給 LVGL */
static float s_cull_x0 = -CLIP_MARGIN, s_cull_y0 = -CLIP_MARGIN;
static float s_cull_x1 = MAP_W + CLIP_MARGIN, s_cull_y1 = MAP_H + CLIP_MARGIN;
#define CLIP_X0 s_cull_x0
#define CLIP_Y0 s_cull_y0
#define CLIP_X1 s_cull_x1
#define CLIP_Y1 s_cull_y1

/*
 * Field 圖層：LVGL 的軟體三角形很慢（300 個半透明 field 一幀要 2 秒），所以大範圍重畫時自己掃描線填色：
 * 每個陣營一張 A8 圖（每個像素記被幾個 field 蓋到），換成透明度後用一次貼圖畫上去。
 * 檢視或資料沒變時沿用上次算好的圖。拖曳時新露出來的窄條還是用 LVGL 的三角形（面積小，很快）。
 */
#define FIELD_MAX_OVERLAP 15
static uint8_t *s_field_buf[TEAM_COUNT];
static lv_image_dsc_t s_field_img[TEAM_COUNT];
static bool s_field_used[TEAM_COUNT];
static unsigned s_map_gen;
static struct {
    bool valid;
    unsigned gen;
    float ox, oy, scale;
} s_field_key;

/* 這次要更新的範圍（地圖物件座標，含邊界）：整張，或拖曳時新露出來的窄條。只寫這個範圍裡的像素 */
static int s_rx0, s_ry0, s_rx1 = MAP_W - 1, s_ry1 = MAP_H - 1;

/* 窄直條用的對調暫存區（見 field_layer_build）：一次最多拖 64 像素寬 */
#define TR_MAX (64 * MAP_H)
static uint8_t *s_tr_buf[TEAM_COUNT];

/* 點都在三角形 abc 裡（含邊上） */
static bool tri_contains_all(geo_pt_t a, geo_pt_t b, geo_pt_t c, const geo_pt_t *pts, int n)
{
    const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0.0f) return false;
    for (int i = 0; i < n; i++) {
        const geo_pt_t p = pts[i];
        const float d0 = (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
        const float d1 = (c.x - b.x) * (p.y - b.y) - (c.y - b.y) * (p.x - b.x);
        const float d2 = (a.x - c.x) * (p.y - c.y) - (a.y - c.y) * (p.x - c.x);
        if (area > 0 ? (d0 < 0 || d1 < 0 || d2 < 0) : (d0 > 0 || d1 > 0 || d2 > 0)) return false;
    }
    return true;
}

/*
 * 掃描線填三角形：像素中心在三角形裡的才算（共用的邊只算一次，相鄰的 field 不會疊出一條深色線）。
 * 每一列只記起點 +1、終點的下一格 -1（uint8 取 256 的餘數），field_layer_build 最後逐列累加，
 * 就得到每個像素被幾個 field 蓋住。這樣不管三角形多大，每一列都只寫兩個位元組；
 * 放大到 z17 以上時，幾百個大 field 都蓋住大半個畫面，逐點加要好幾秒（實測）。
 * 疊超過 255 層才會算錯（取餘數），實際上不會發生。
 * buf 只放範圍 (rx0, ry0)–(rx1, ry1) 裡的像素，每列 stride 個位元組，緊密排列：
 * 小範圍會落在連續的幾 KB 裡，不會每一列都打到 PSRAM 的不同地方。
 */
static void raster_triangle(uint8_t *buf, int stride, geo_pt_t p0, geo_pt_t p1, geo_pt_t p2, int rx0, int ry0,
                            int rx1, int ry1)
{
    /* 依 y 排序：v0 最上面 */
    geo_pt_t t;
    if (p1.y < p0.y) t = p0, p0 = p1, p1 = t;
    if (p2.y < p1.y) t = p1, p1 = p2, p2 = t;
    if (p1.y < p0.y) t = p0, p0 = p1, p1 = t;
    const float xmin = fminf(p0.x, fminf(p1.x, p2.x));
    const float xmax = fmaxf(p0.x, fmaxf(p1.x, p2.x));
    if (xmax < rx0 || xmin > rx1 + 1 || p2.y < ry0 || p0.y > ry1 + 1) return;
    if (p2.y - p0.y <= 0.0f) return;
    int y0 = (int)ceilf(p0.y - 0.5f), y1 = (int)ceilf(p2.y - 0.5f) - 1;
    if (y0 < ry0) y0 = ry0;
    if (y1 > ry1) y1 = ry1;
    /* 長邊 p0→p2，短邊 p0→p1（p1 以上）和 p1→p2（p1 以下）的斜率 dx/dy */
    const float k02 = (p2.x - p0.x) / (p2.y - p0.y);
    const float k01 = p1.y > p0.y ? (p1.x - p0.x) / (p1.y - p0.y) : 0.0f;
    const float k12 = p2.y > p1.y ? (p2.x - p1.x) / (p2.y - p1.y) : 0.0f;
    for (int y = y0; y <= y1; y++) {
        const float yc = y + 0.5f;
        const float xa = p0.x + (yc - p0.y) * k02;
        const float xb = yc < p1.y ? p0.x + (yc - p0.y) * k01 : p1.x + (yc - p1.y) * k12;
        const float xl = fminf(xa, xb), xr = fmaxf(xa, xb);
        int x0 = (int)ceilf(xl - 0.5f), x1 = (int)ceilf(xr - 0.5f) - 1;
        if (x0 < rx0) x0 = rx0;
        if (x1 > rx1) x1 = rx1;
        if (x0 > x1) continue;
        uint8_t *row = buf + (size_t)(y - ry0) * stride - rx0;
        row[x0]++;
        if (x1 + 1 <= rx1) row[x1 + 1]--;
    }
}

/* Wu 反鋸齒線：亮度取最大值寫進 A8（不會因為重疊變得比 255 更不透明） */
static inline void plot_max(uint8_t *buf, int x, int y, float c)
{
    if (x < s_rx0 || x > s_rx1 || y < s_ry0 || y > s_ry1) return;
    const uint8_t v = (uint8_t)(c * 255.0f + 0.5f);
    uint8_t *p = buf + (size_t)y * MAP_W + x;
    if (v > *p) *p = v;
}

static void raster_line(uint8_t *buf, geo_pt_t a, geo_pt_t b)
{
    if (!geo_clip_line(s_rx0 - 2, s_ry0 - 2, s_rx1 + 3, s_ry1 + 3, &a, &b)) return;
    float x0 = a.x - 0.5f, y0 = a.y - 0.5f, x1 = b.x - 0.5f, y1 = b.y - 0.5f;  /* 像素中心在 +0.5 */
    const bool steep = fabsf(y1 - y0) > fabsf(x1 - x0);
    if (steep) {
        float t = x0; x0 = y0; y0 = t;
        t = x1; x1 = y1; y1 = t;
    }
    if (x0 > x1) {
        float t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
    }
    const float dx = x1 - x0;
    const float g = dx < 0.001f ? 0.0f : (y1 - y0) / dx;
    /* 寬 2 時再畫一條往次要軸偏 1 像素的線（同 LVGL 原本 s_scale >= 0.5 時寬 2） */
    const int width = s_scale >= 0.5f ? 2 : 1;
    const int xs = (int)lroundf(x0), xe = (int)lroundf(x1);
    float y = y0 + g * (xs - x0);
    for (int x = xs; x <= xe; x++, y += g) {
        const int yi = (int)floorf(y);
        const float f = y - yi;
        for (int k = 0; k < width; k++) {
            if (steep) {
                plot_max(buf, yi + k, x, 1.0f - f);
                plot_max(buf, yi + k + 1, x, f);
            } else {
                plot_max(buf, x, yi + k, 1.0f - f);
                plot_max(buf, x, yi + k + 1, f);
            }
        }
        if (width == 2) {
            /* 兩條線中間那一格補滿 */
            if (steep) {
                plot_max(buf, yi + 1, x, 1.0f);
            } else {
                plot_max(buf, x, yi + 1, 1.0f);
            }
        }
    }
}

/*
 * 更新 field／link 圖層裡 r 這個範圍（地圖物件座標）。整張地圖時記下檢視，檢視沒變就沿用；
 * 只更新一部分（拖曳時的窄條）時，其他地方是舊的，所以下次整張重畫時一定重算。
 */
static bool s_strip_mode;         /* 拖曳中補畫窄條：不畫名稱（接縫會切到，靜止後整張重畫時再畫） */
static bool s_prof;               /* 效能測試的分層計時 */
static unsigned s_prof_us[6];     /* 底色、圖磚、field、link、portal、名稱 */

/* 某陣營的 field 圖層。第一次用到才配置，之後一直留著（RES、ENL 在 ui_create 就先配好） */
static bool field_buf_alloc(int t)
{
    if (s_field_buf[t]) return true;
    s_field_buf[t] = heap_caps_malloc(MAP_W * MAP_H, MALLOC_CAP_SPIRAM);
    if (!s_field_buf[t]) return false;
    s_field_img[t] = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .w = MAP_W, .h = MAP_H,
                   .stride = MAP_W},
        .data_size = MAP_W * MAP_H,
        .data = s_field_buf[t],
    };
    return true;
}

static bool field_layer_build(const lv_area_t *r)
{
    const bool full = r->x1 <= 0 && r->y1 <= 0 && r->x2 >= MAP_W - 1 && r->y2 >= MAP_H - 1;
    if (full && s_field_key.valid && s_field_key.gen == s_map_gen && s_field_key.ox == s_off_x &&
        s_field_key.oy == s_off_y && s_field_key.scale == s_scale) {
        return true;
    }
    s_rx0 = LV_MAX(0, r->x1);
    s_ry0 = LV_MAX(0, r->y1);
    s_rx1 = LV_MIN(MAP_W - 1, r->x2);
    s_ry1 = LV_MIN(MAP_H - 1, r->y2);
    if (s_rx0 > s_rx1 || s_ry0 > s_ry1) return false;
    const int w = s_rx1 - s_rx0 + 1, h = s_ry1 - s_ry0 + 1;
    /*
     * 三角形一列一列畫，每一列的計算是固定成本。左右拖曳時新露出來的是又窄又高的直條
     * （4×440），每個三角形要算 440 列，幾百個大 field 一條就要 150 ms（實測）。
     * 這種時候把 x、y 對調，改成一欄一欄畫（只有 4 欄），畫進另一塊暫存區再轉回來。
     */
    const bool tr = w < h && (size_t)w * h <= TR_MAX;

    bool need[TEAM_COUNT] = {false};
    for (size_t i = 0; i < s_map->field_count; i++) need[s_map->fields[i].team] = true;
    for (size_t i = 0; i < s_map->link_count; i++) need[s_map->links[i].team] = true;
    for (int t = 0; t < TEAM_COUNT; t++) {
        s_field_used[t] = false;
        if (!need[t]) continue;
        if (!field_buf_alloc(t)) return false;
        if (tr && !s_tr_buf[t]) {
            s_tr_buf[t] = heap_caps_malloc(TR_MAX, MALLOC_CAP_SPIRAM);
            if (!s_tr_buf[t]) return false;
        }
        memset(tr ? s_tr_buf[t] : s_field_buf[t], 0, (size_t)w * h);   /* 緊密排列的暫存區 */
        s_field_used[t] = true;
    }

    /*
     * 整個範圍都在三角形裡的 field（放大時很常見：好幾層大 field 蓋滿畫面）不逐點畫，
     * 只把這個陣營整片的疊加層數加一，套透明度時再加上。範圍的四個角（像素中心）都在三角形裡，
     * 三角形是凸的，所以範圍裡每個像素中心都在裡面，結果和逐點畫一樣。
     */
    int base[TEAM_COUNT] = {0};
    const geo_pt_t corners[4] = {{s_rx0 + 0.5f, s_ry0 + 0.5f}, {s_rx1 + 0.5f, s_ry0 + 0.5f},
                                 {s_rx0 + 0.5f, s_ry1 + 0.5f}, {s_rx1 + 0.5f, s_ry1 + 0.5f}};
    for (size_t i = 0; i < s_map->field_count; i++) {
        const model_field_t *f = &s_map->fields[i];
        const geo_pt_t a = to_screen(f->p[0]), b = to_screen(f->p[1]), c = to_screen(f->p[2]);
        if (tri_contains_all(a, b, c, corners, 4)) {
            base[f->team]++;
            continue;
        }
        if (tr) {
            raster_triangle(s_tr_buf[f->team], h, (geo_pt_t){a.y, a.x}, (geo_pt_t){b.y, b.x}, (geo_pt_t){c.y, c.x},
                            s_ry0, s_rx0, s_ry1, s_rx1);
        } else {
            raster_triangle(s_field_buf[f->team], w, a, b, c, s_rx0, s_ry0, s_rx1, s_ry1);
        }
    }

    /* 被 n 個 field 蓋到的透明度：同 n 層 20% 的半透明疊起來 */
    static uint8_t lut[256];
    if (!lut[1]) {
        for (int n = 0; n < 256; n++) {
            lut[n] = n > FIELD_MAX_OVERLAP ? 0 : (uint8_t)lroundf(255.0f * (1.0f - powf(0.8f, (float)n)));
        }
    }
    for (int t = 0; t < TEAM_COUNT; t++) {
        if (!s_field_used[t]) continue;
        const int bt = base[t];
        uint8_t *const buf = s_field_buf[t];
        if (tr) {
            /* 對調過的暫存區：每一欄是畫面上的一直行，沿著 y 累加 */
            for (int x = 0; x < w; x++) {
                const uint8_t *src = s_tr_buf[t] + (size_t)x * h;
                uint8_t *dst = buf + (size_t)s_ry0 * MAP_W + s_rx0 + x;
                uint8_t acc = 0;
                for (int y = 0; y < h; y++, dst += MAP_W) {
                    acc += src[y];
                    const int n = acc + bt;
                    *dst = lut[n > FIELD_MAX_OVERLAP ? FIELD_MAX_OVERLAP : n];
                }
            }
            continue;
        }
        /*
         * 逐列累加 raster_triangle 記下的起點／終點，得到每個像素的層數，換成透明度，
         * 再從緊密的暫存區搬回整張圖的位置（同一塊記憶體）。目的地永遠不在來源前面，
         * 所以從最後一列、每列從右往左做，就不會蓋掉還沒讀的資料。範圍外的內容不會再用到
         * （只有這個範圍會貼到畫面上，整張圖的快取 s_field_key 也只在整張畫時才有效）。
         */
        for (int y = s_ry1; y >= s_ry0; y--) {
            const uint8_t *src = buf + (size_t)(y - s_ry0) * w;
            uint8_t acc = 0;
            for (int x = 0; x < w; x++) acc += src[x];   /* 這一列最右邊的層數 */
            uint8_t *dst = buf + (size_t)y * MAP_W + s_rx0;
            for (int x = w - 1; x >= 0; x--) {
                const uint8_t d = src[x];
                const int n = acc + bt;
                dst[x] = lut[n > FIELD_MAX_OVERLAP ? FIELD_MAX_OVERLAP : n];
                acc -= d;
            }
        }
    }

    /* link 也畫進同一張（不透明）：比 LVGL 的斜線快很多，LVGL 的斜線要算整個外框矩形的遮罩 */
    for (size_t i = 0; i < s_map->link_count; i++) {
        const model_link_t *l = &s_map->links[i];
        raster_line(s_field_buf[l->team], to_screen(l->a), to_screen(l->b));
    }
    for (int t = 0; t < TEAM_COUNT; t++) {
        if (s_field_used[t]) lv_image_cache_drop(&s_field_img[t]);
    }

    s_field_key.valid = full;
    s_field_key.gen = s_map_gen;
    s_field_key.ox = s_off_x;
    s_field_key.oy = s_off_y;
    s_field_key.scale = s_scale;
    return true;
}

/* field 和 link 一律用自己畫的圖層，只更新這次要畫的範圍（整張或窄條） */
static bool s_vector_drawn;   /* 這一輪 draw_map_content 已經畫過 field／link 圖層 */

static bool use_vector_layer(const lv_layer_t *layer, const lv_area_t *a)
{
    const lv_area_t *c = &layer->_clip_area;
    const lv_area_t r = {c->x1 - a->x1, c->y1 - a->y1, c->x2 - a->x1, c->y2 - a->y1};
    return field_layer_build(&r);
}

static void layer_flush(lv_layer_t *layer);

/*
 * 把 field／link 圖層直接混進目標的 RGB565 緩衝區，只處理裁切範圍裡的像素。
 * 交給 LVGL 畫 A8 圖時，不管裁切多小，它都會處理整張 800×440，一次窄條就要 80 多 ms。
 * 目標不是 RGB565 時回傳 false，改用 LVGL 畫。
 */
static bool blend_vector_layer(lv_layer_t *layer, const lv_area_t *a)
{
    lv_draw_buf_t *db = layer->draw_buf;
    if (!db || db->header.cf != LV_COLOR_FORMAT_RGB565) return false;
    const lv_area_t *c = &layer->_clip_area;
    const int32_t x1 = LV_MAX(c->x1, a->x1), y1 = LV_MAX(c->y1, a->y1);
    const int32_t x2 = LV_MIN(c->x2, a->x1 + MAP_W - 1), y2 = LV_MIN(c->y2, a->y1 + MAP_H - 1);
    if (x1 > x2 || y1 > y2) return true;

    layer_flush(layer);   /* 底下的底圖要先畫好 */
    const uint32_t stride = db->header.stride;
    for (int t = 0; t < TEAM_COUNT; t++) {
        if (!s_field_used[t]) continue;
        const uint32_t col = TEAM_COLORS[t];
        const int cr = (col >> 19) & 0x1F, cg = (col >> 10) & 0x3F, cb = (col >> 3) & 0x1F;
        for (int32_t y = y1; y <= y2; y++) {
            const uint8_t *src = s_field_buf[t] + (size_t)(y - a->y1) * MAP_W + (x1 - a->x1);
            uint16_t *dst = (uint16_t *)(db->data + (size_t)(y - layer->buf_area.y1) * stride) +
                            (x1 - layer->buf_area.x1);
            for (int32_t x = 0; x <= x2 - x1; x++) {
                const int al = src[x];
                if (!al) continue;
                const uint16_t d = dst[x];
                if (al == 255) {
                    dst[x] = (uint16_t)((cr << 11) | (cg << 5) | cb);
                    continue;
                }
                const int dr = d >> 11, dg = (d >> 5) & 0x3F, dbl = d & 0x1F;
                const int r = dr + (((cr - dr) * al + 128) >> 8);
                const int g = dg + (((cg - dg) * al + 128) >> 8);
                const int b = dbl + (((cb - dbl) * al + 128) >> 8);
                dst[x] = (uint16_t)((r << 11) | (g << 5) | b);
            }
        }
    }
    return true;
}

static void draw_fields(lv_layer_t *layer, const lv_area_t *a)
{
    if (use_vector_layer(layer, a)) {
        s_vector_drawn = true;
        if (blend_vector_layer(layer, a)) return;
        lv_draw_image_dsc_t img;
        lv_draw_image_dsc_init(&img);
        const lv_area_t area = {a->x1, a->y1, a->x1 + MAP_W - 1, a->y1 + MAP_H - 1};
        for (int t = 0; t < TEAM_COUNT; t++) {
            if (!s_field_used[t]) continue;
            img.src = &s_field_img[t];
            img.recolor = lv_color_hex(TEAM_COLORS[t]);
            lv_draw_image(layer, &img, &area);
        }
        return;
    }

    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.bg_opa = LV_OPA_20;

    for (size_t i = 0; i < s_map->field_count; i++) {
        const model_field_t *f = &s_map->fields[i];
        const geo_pt_t tri[3] = {to_screen(f->p[0]), to_screen(f->p[1]), to_screen(f->p[2])};
        geo_pt_t poly[9];
        const int n = geo_clip_triangle(CLIP_X0, CLIP_Y0, CLIP_X1, CLIP_Y1, tri, poly);
        if (n < 3) continue;
        dsc.bg_color = lv_color_hex(TEAM_COLORS[f->team]);
        /* 裁過的多邊形是凸的，用扇形拆成三角形 */
        for (int k = 1; k + 1 < n; k++) {
            dsc.p[0].x = a->x1 + (int32_t)lroundf(poly[0].x);
            dsc.p[0].y = a->y1 + (int32_t)lroundf(poly[0].y);
            dsc.p[1].x = a->x1 + (int32_t)lroundf(poly[k].x);
            dsc.p[1].y = a->y1 + (int32_t)lroundf(poly[k].y);
            dsc.p[2].x = a->x1 + (int32_t)lroundf(poly[k + 1].x);
            dsc.p[2].y = a->y1 + (int32_t)lroundf(poly[k + 1].y);
            lv_draw_triangle(layer, &dsc);
        }
    }
}

static void draw_links(lv_layer_t *layer, const lv_area_t *a)
{
    if (s_vector_drawn) return;   /* 已經和 field 一起畫了 */
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.width = s_scale >= 0.5f ? 2 : 1;
    dsc.opa = LV_OPA_COVER;

    for (size_t i = 0; i < s_map->link_count; i++) {
        const model_link_t *l = &s_map->links[i];
        geo_pt_t p = to_screen(l->a);
        geo_pt_t q = to_screen(l->b);
        if (!geo_clip_line(CLIP_X0, CLIP_Y0, CLIP_X1, CLIP_Y1, &p, &q)) continue;
        dsc.color = lv_color_hex(TEAM_COLORS[l->team]);
        dsc.p1.x = a->x1 + (int32_t)lroundf(p.x);
        dsc.p1.y = a->y1 + (int32_t)lroundf(p.y);
        dsc.p2.x = a->x1 + (int32_t)lroundf(q.x);
        dsc.p2.y = a->y1 + (int32_t)lroundf(q.y);
        lv_draw_line(layer, &dsc);
    }
}

/* 目前的縮放等級（IITC 的等級加上板子上的縮放），四捨五入成整數 */
static int view_zoom_level(void)
{
    static float last_scale = -1.0f;
    static int last_map_zoom = -1, level;
    if (s_scale != last_scale || s_map->zoom != last_map_zoom) {
        last_scale = s_scale;
        last_map_zoom = s_map->zoom;
        level = s_map->zoom + (int)lroundf(log2f(s_scale));
    }
    return level;
}

/*
 * 縮小時 Portal 太擠：z15 圓點縮小，z14 以下再小，z13 以下只畫 L5 以上（跟 Intel 地圖一樣，縮小時先藏低等級）。
 * 只從 link／field 端點得知的 Portal（IITC 的 placeholder，沒有等級）z15 以下不畫。選取中的 Portal 一律畫。
 */
#define PORTAL_MIN_LEVEL_FAR 5   /* z13 以下只畫這個等級以上 */

static bool portal_visible(const model_portal_t *p)
{
    const int z = view_zoom_level();
    if (z >= 16) return true;
    if (s_selected[0] && strcmp(p->guid, s_selected) == 0) return true;
    if (!p->level) return false;
    return z >= 14 || p->level >= PORTAL_MIN_LEVEL_FAR;
}

static int portal_radius(const model_portal_t *p)
{
    const int z = view_zoom_level();
    if (z >= 16) return p->level ? 3 + (p->level * 3) / 4 : 2;   /* L1 3 … L8 9 */
    if (z == 15) return p->level ? 2 + p->level / 2 : 2;          /* L1 2 … L8 6 */
    return p->level >= 7 ? 3 : 2;
}

/*
 * Portal 圓點自己畫：縮小（z15 以下）時畫面上有上千個 Portal，交給 LVGL 每個都是一個繪圖工作
 * （圓角矩形＋外框，還要檢查和前面的工作有沒有重疊），3000 個要 1 秒以上，真實資料實測 3.8 秒。
 * 每種半徑先算好一張透明度遮罩（同 LVGL 的樣子：整個圓 50% 透明的底色，外面一圈不透明的外框，
 * 邊緣 4×4 超取樣反鋸齒），再直接混進 RGB565 緩衝區。
 */
#define DOT_R_MAX 16
static uint8_t *s_dot_mask[DOT_R_MAX + 1];

static const uint8_t *dot_mask(int r)
{
    if (r < 1 || r > DOT_R_MAX) return NULL;
    if (s_dot_mask[r]) return s_dot_mask[r];
    const int n = 2 * r + 1;
    uint8_t *m = heap_caps_malloc((size_t)n * n, MALLOC_CAP_SPIRAM);
    if (!m) return NULL;
    const float R = r + 0.5f;                     /* 圓的範圍同 LVGL：中心像素往外 r 格，到像素邊緣 */
    const float Ri = R - (r > 3 ? 2.0f : 1.0f);   /* 外框寬度同 draw_portals */
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < n; i++) {
            int in = 0, ring = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    const float dx = i - r + (sx + 0.5f) / 4.0f - 0.5f;
                    const float dy = j - r + (sy + 0.5f) / 4.0f - 0.5f;
                    const float d2 = dx * dx + dy * dy;
                    if (d2 <= R * R) {
                        in++;
                        if (d2 > Ri * Ri) ring++;
                    }
                }
            }
            /* 底色 50% 再疊不透明外框，兩層同一個顏色：合起來的不透明度 */
            const float a = 1.0f - (1.0f - 0.5f * in / 16.0f) * (1.0f - ring / 16.0f);
            m[j * n + i] = (uint8_t)lroundf(a * 255.0f);
        }
    }
    s_dot_mask[r] = m;
    return m;
}

/* 自己畫圓點；不能畫（不是 RGB565 緩衝區、半徑太大）就回傳 false，交給 LVGL */
static bool blit_dot(lv_layer_t *layer, int32_t cx, int32_t cy, int r, uint32_t color)
{
    lv_draw_buf_t *db = layer->draw_buf;
    const uint8_t *m = dot_mask(r);
    if (!db || db->header.cf != LV_COLOR_FORMAT_RGB565 || !m) return false;
    const lv_area_t *c = &layer->_clip_area;
    const int n = 2 * r + 1;
    const int32_t x0 = LV_MAX(c->x1, cx - r), x1 = LV_MIN(c->x2, cx + r);
    const int32_t y0 = LV_MAX(c->y1, cy - r), y1 = LV_MIN(c->y2, cy + r);
    if (x0 > x1 || y0 > y1) return true;
    const int cr = (color >> 19) & 0x1F, cg = (color >> 10) & 0x3F, cb = (color >> 3) & 0x1F;
    const uint32_t stride = db->header.stride;
    for (int32_t y = y0; y <= y1; y++) {
        const uint8_t *src = m + (size_t)(y - (cy - r)) * n + (x0 - (cx - r));
        uint16_t *dst = (uint16_t *)(db->data + (size_t)(y - layer->buf_area.y1) * stride) + (x0 - layer->buf_area.x1);
        for (int32_t x = 0; x <= x1 - x0; x++) {
            const int al = src[x];
            if (!al) continue;
            const uint16_t d = dst[x];
            const int dr = d >> 11, dg = (d >> 5) & 0x3F, dbl = d & 0x1F;
            const int rr = dr + (((cr - dr) * al + 128) >> 8);
            const int gg = dg + (((cg - dg) * al + 128) >> 8);
            const int bb = dbl + (((cb - dbl) * al + 128) >> 8);
            dst[x] = (uint16_t)((rr << 11) | (gg << 5) | bb);
        }
    }
    return true;
}

static void draw_portals(lv_layer_t *layer, const lv_area_t *a)
{
    /* 自己畫之前，先把排在前面的繪圖工作（底圖等）做完 */
    const bool direct = layer->draw_buf && layer->draw_buf->header.cf == LV_COLOR_FORMAT_RGB565;
    if (direct) layer_flush(layer);

    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.bg_opa = LV_OPA_50;
    dsc.border_opa = LV_OPA_COVER;
    dsc.border_width = 2;

    const model_portal_t *selected = NULL;
    /* 分兩輪：先畫低等級，高等級畫在上面，擠的時候看得到重要的 Portal */
    for (int pass = 0; pass < 2; pass++)
    for (size_t i = 0; i < s_map->portal_count; i++) {
        const model_portal_t *p = &s_map->portals[i];
        if ((p->level >= PORTAL_MIN_LEVEL_FAR) != (pass == 1)) continue;
        const geo_pt_t s = to_screen(p->p);
        if (s.x < CLIP_X0 || s.x > CLIP_X1 || s.y < CLIP_Y0 || s.y > CLIP_Y1) continue;
        if (!portal_visible(p)) continue;
        const int r = portal_radius(p);
        const lv_color_t c = lv_color_hex(TEAM_COLORS[p->team]);
        dsc.bg_color = c;
        dsc.border_color = c;
        dsc.border_width = r > 3 ? 2 : 1;
        const int32_t x = a->x1 + (int32_t)lroundf(s.x);
        const int32_t y = a->y1 + (int32_t)lroundf(s.y);
        if (s_selected[0] && strcmp(p->guid, s_selected) == 0) selected = p;
        if (direct && blit_dot(layer, x, y, r, TEAM_COLORS[p->team])) continue;
        const lv_area_t area = {x - r, y - r, x + r, y + r};
        lv_draw_rect(layer, &dsc, &area);
    }

    if (selected) {
        /* 選取中的 Portal：外面加一圈黃色 */
        lv_draw_rect_dsc_t ring;
        lv_draw_rect_dsc_init(&ring);
        ring.radius = LV_RADIUS_CIRCLE;
        ring.bg_opa = LV_OPA_TRANSP;
        ring.border_color = lv_color_hex(COLOR_SELECTED);
        ring.border_width = 3;
        const geo_pt_t s = to_screen(selected->p);
        const int r = portal_radius(selected) + 6;
        const int32_t x = a->x1 + (int32_t)lroundf(s.x);
        const int32_t y = a->y1 + (int32_t)lroundf(s.y);
        const lv_area_t area = {x - r, y - r, x + r, y + r};
        lv_draw_rect(layer, &ring, &area);
    }
}

/* ---------- 底圖 ---------- */

/*
 * 不縮放的圖磚直接逐列複製進目標的 RGB565 緩衝區，只複製裁切範圍裡的部分。
 * 交給 LVGL 畫時，拖曳中一條窄窄的範圍也要花很多時間。目標或圖磚不是 RGB565 時回傳 false。
 */
static bool blit_tile(lv_layer_t *layer, const lv_image_dsc_t *img, int32_t x, int32_t y)
{
    lv_draw_buf_t *db = layer->draw_buf;
    if (!db || db->header.cf != LV_COLOR_FORMAT_RGB565 || img->header.cf != LV_COLOR_FORMAT_RGB565) return false;
    const lv_area_t *c = &layer->_clip_area;
    const int32_t x1 = LV_MAX(c->x1, x), y1 = LV_MAX(c->y1, y);
    const int32_t x2 = LV_MIN(c->x2, x + (int32_t)img->header.w - 1), y2 = LV_MIN(c->y2, y + (int32_t)img->header.h - 1);
    if (x1 > x2 || y1 > y2) return true;
    layer_flush(layer);   /* 底色要先畫好，不然會蓋掉圖磚 */
    const uint32_t sstride = img->header.stride ? img->header.stride : img->header.w * 2;
    const uint32_t dstride = db->header.stride;
    const size_t bytes = (size_t)(x2 - x1 + 1) * 2;
    for (int32_t yy = y1; yy <= y2; yy++) {
        memcpy(db->data + (size_t)(yy - layer->buf_area.y1) * dstride + (size_t)(x1 - layer->buf_area.x1) * 2,
               img->data + (size_t)(yy - y) * sstride + (size_t)(x1 - x) * 2, bytes);
    }
    return true;
}

/*
 * 整數倍放大的圖磚（超過來源最大縮放等級、或用上一級的圖磚頂著時）：每個像素複製成 k×k，
 * 只處理裁切範圍裡的部分。交給 LVGL 縮放時非常慢（實測 z17 完整重畫要 3 秒多）。
 * 目標或圖磚不是 RGB565 時回傳 false。
 */
static bool blit_tile_scaled(lv_layer_t *layer, const lv_image_dsc_t *img, int32_t x, int32_t y, int k)
{
    lv_draw_buf_t *db = layer->draw_buf;
    if (!db || db->header.cf != LV_COLOR_FORMAT_RGB565 || img->header.cf != LV_COLOR_FORMAT_RGB565) return false;
    const lv_area_t *c = &layer->_clip_area;
    const int32_t x1 = LV_MAX(c->x1, x), y1 = LV_MAX(c->y1, y);
    const int32_t x2 = LV_MIN(c->x2, x + (int32_t)img->header.w * k - 1);
    const int32_t y2 = LV_MIN(c->y2, y + (int32_t)img->header.h * k - 1);
    if (x1 > x2 || y1 > y2) return true;
    layer_flush(layer);   /* 底色要先畫好，不然會蓋掉圖磚 */
    const uint32_t sstride = img->header.stride ? img->header.stride : img->header.w * 2;
    const uint32_t dstride = db->header.stride;
    for (int32_t yy = y1; yy <= y2; yy++) {
        const uint16_t *src = (const uint16_t *)(img->data + (size_t)((yy - y) / k) * sstride);
        uint16_t *dst = (uint16_t *)(db->data + (size_t)(yy - layer->buf_area.y1) * dstride) + (x1 - layer->buf_area.x1);
        for (int32_t xx = x1; xx <= x2; xx++) *dst++ = src[(xx - x) / k];
    }
    return true;
}

static void draw_tile(lv_layer_t *layer, const lv_image_dsc_t *img, int32_t x, int32_t y, double scale)
{
    const int32_t s = (int32_t)lround(scale * LV_SCALE_NONE);
    if (s == LV_SCALE_NONE && blit_tile(layer, img, x, y)) return;
    if (s > LV_SCALE_NONE && s % LV_SCALE_NONE == 0 && blit_tile_scaled(layer, img, x, y, s / LV_SCALE_NONE)) return;
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = img;
    if (s != LV_SCALE_NONE) {
        dsc.scale_x = s;
        dsc.scale_y = s;
        dsc.pivot.x = 0;
        dsc.pivot.y = 0;
    }
    const lv_area_t area = {x, y, x + TILES_PX - 1, y + TILES_PX - 1};
    lv_draw_image(layer, &dsc, &area);
}

/*
 * 畫的時候還沒下載好的圖磚。下載好之後，把快取裡那一格補畫上去（拖曳中也是），
 * 不然要等放開手指、整張重畫快取時才會出現，拖曳中看到的是一塊塊黑色。
 */
#define MISSING_MAX 48
static struct { int8_t z; int32_t x, y; } s_missing[MISSING_MAX];
static int s_missing_n;

static void missing_add(int z, int32_t x, int32_t y)
{
    for (int i = 0; i < s_missing_n; i++) {
        if (s_missing[i].z == z && s_missing[i].x == x && s_missing[i].y == y) return;
    }
    if (s_missing_n < MISSING_MAX) s_missing[s_missing_n++] = (typeof(s_missing[0])){(int8_t)z, x, y};
}

static void draw_tiles(lv_layer_t *layer, const lv_area_t *a)
{
    int zmin, zmax;
    if (!tiles_zoom_range(&zmin, &zmax)) return;
    tiles_frame_begin();

    /* 圖磚的縮放等級：檢視比例 2^k 對應 IITC 縮放等級 + k；超過來源上限時把上限那一級放大 */
    const int z = s_map->zoom;
    int tz = z + (int)lroundf(log2f(s_scale));
    if (tz > zmax) tz = zmax;
    if (tz < zmin) tz = zmin;
    if (tz < 0 || tz > 22) return;
    const double scale = s_scale * ldexp(1.0, z - tz);  /* 圖磚像素 → 螢幕像素 */
    const double unit = TILES_PX * scale;                /* 一張圖磚在螢幕上的邊長 */
    if (unit < 32) return;
    /* 世界原點（左上角）在地圖物件裡的螢幕座標 */
    const double ox = s_off_x - s_scale * s_map->center_x;
    const double oy = s_off_y - s_scale * s_map->center_y;

    const int n = 1 << tz;
    int tx0 = (int)floor(-ox / unit), tx1 = (int)floor((MAP_W - 1 - ox) / unit);
    int ty0 = (int)floor(-oy / unit), ty1 = (int)floor((MAP_H - 1 - oy) / unit);
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 > n - 1) tx1 = n - 1;
    if (ty1 > n - 1) ty1 = n - 1;
    if ((tx1 - tx0 + 1) * (ty1 - ty0 + 1) > 24) return;

    /* 從畫面中心往外排下載順序：先抓中間的 */
    const double cx = (MAP_W / 2.0 - ox) / unit, cy = (MAP_H / 2.0 - oy) / unit;
    struct { int x, y; double d; } order[24];
    int count = 0;
    for (int ty = ty0; ty <= ty1; ty++) {
        for (int tx = tx0; tx <= tx1; tx++) {
            const double dx = tx + 0.5 - cx, dy = ty + 0.5 - cy;
            int i = count++;
            for (; i > 0 && order[i - 1].d > dx * dx + dy * dy; i--) order[i] = order[i - 1];
            order[i].x = tx;
            order[i].y = ty;
            order[i].d = dx * dx + dy * dy;
        }
    }

    const lv_area_t clip = layer->_clip_area;
    for (int i = 0; i < count; i++) {
        const int tx = order[i].x, ty = order[i].y;
        const int32_t x = a->x1 + (int32_t)lround(ox + tx * unit);
        const int32_t y = a->y1 + (int32_t)lround(oy + ty * unit);
        const lv_image_dsc_t *img = tiles_get(tz, tx, ty, true);
        if (img) {
            draw_tile(layer, img, x, y, scale);
            continue;
        }
        missing_add(tz, tx, ty);
        /* 還沒下載好：先把上一級的圖磚放大兩倍頂著（縮放時比較不會整片空白） */
        if (tz <= zmin) continue;
        const lv_image_dsc_t *parent = tiles_get(tz - 1, tx >> 1, ty >> 1, false);
        if (!parent) continue;
        const int32_t w = (int32_t)lround(unit);
        const lv_area_t cell = {x, y, x + w - 1, y + w - 1};
        const lv_area_t cell_clip = {LV_MAX(clip.x1, cell.x1), LV_MAX(clip.y1, cell.y1),
                                     LV_MIN(clip.x2, cell.x2), LV_MIN(clip.y2, cell.y2)};
        if (cell_clip.x1 > cell_clip.x2 || cell_clip.y1 > cell_clip.y2) continue;
        layer->_clip_area = cell_clip;
        const int32_t px = a->x1 + (int32_t)lround(ox + (tx >> 1) * 2 * unit);
        const int32_t py = a->y1 + (int32_t)lround(oy + (ty >> 1) * 2 * unit);
        draw_tile(layer, parent, px, py, scale * 2);
        layer->_clip_area = clip;
    }
}

/* ---------- Portal 名稱 ---------- */

static bool overlaps(const lv_area_t *r, const lv_area_t *placed, int n)
{
    for (int i = 0; i < n; i++) {
        if (r->x1 <= placed[i].x2 + 2 && r->x2 >= placed[i].x1 - 2 && r->y1 <= placed[i].y2 + 1 &&
            r->y2 >= placed[i].y1 - 1) {
            return true;
        }
    }
    return false;
}

static void draw_labels(lv_layer_t *layer, const lv_area_t *a)
{
    if (s_map->zoom + log2f(s_scale) < LABEL_MIN_ZOOM - 0.01f) return;
    const lv_font_t *font = font_label();

    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_hex(COLOR_BG);
    bg.bg_opa = LV_OPA_60;
    bg.radius = 3;

    lv_draw_label_dsc_t text;
    lv_draw_label_dsc_init(&text);
    text.font = font;
    text.color = lv_color_hex(COLOR_TEXT);
    text.flag = LV_TEXT_FLAG_EXPAND;  /* 不換行；太長的部分由裁切範圍截掉 */

    lv_area_t placed[LABEL_MAX];
    int n = 0;
    const lv_area_t clip = layer->_clip_area;

    /* 先畫選取中的 Portal，再從 8 級往下：名稱擠不下時，留下比較重要的 */
    for (int pass = -1; pass <= 8 && n < LABEL_MAX; pass++) {
        for (size_t i = 0; i < s_map->portal_count && n < LABEL_MAX; i++) {
            model_portal_t *p = &s_map->portals[i];
            if (!p->title || !p->title[0]) continue;
            const bool selected = s_selected[0] && strcmp(p->guid, s_selected) == 0;
            if (pass < 0 ? !selected : (selected || p->level != 8 - pass)) continue;
            const geo_pt_t s = to_screen(p->p);
            if (s.x < 0 || s.x >= MAP_W || s.y < 0 || s.y >= MAP_H) continue;

            if (p->label_w == 0) {
                lv_point_t size;
                lv_text_get_size(&size, p->title, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
                p->label_w = (int16_t)LV_CLAMP(1, size.x, INT16_MAX);
                p->label_h = (int16_t)LV_CLAMP(1, size.y, INT16_MAX);
            }
            const int32_t w = LV_MIN(p->label_w, LABEL_MAX_W);
            const int32_t x = a->x1 + (int32_t)lroundf(s.x) - w / 2;
            const int32_t y = a->y1 + (int32_t)lroundf(s.y) + portal_radius(p) + 3;
            const lv_area_t box = {x - LABEL_PAD, y - 1, x + w - 1 + LABEL_PAD, y + p->label_h};
            if (overlaps(&box, placed, n)) continue;
            placed[n++] = box;

            lv_draw_rect(layer, &bg, &box);
            const lv_area_t text_clip = {LV_MAX(clip.x1, box.x1), LV_MAX(clip.y1, box.y1), LV_MIN(clip.x2, box.x2),
                                         LV_MIN(clip.y2, box.y2)};
            if (text_clip.x1 > text_clip.x2 || text_clip.y1 > text_clip.y2) continue;
            layer->_clip_area = text_clip;
            text.text = p->title;
            const lv_area_t area = {x, y, x + p->label_w - 1, y + p->label_h - 1};
            lv_draw_label(layer, &text, &area);
            layer->_clip_area = clip;
        }
    }
}

/* 要畫哪幾層（效能測試時一次只開一層） */
enum { LAYER_TILES = 1, LAYER_FIELDS = 2, LAYER_LINKS = 4, LAYER_PORTALS = 8, LAYER_LABELS = 16, LAYER_ALL = 31 };
static unsigned s_layers = LAYER_ALL;

/* 把這一層已經排好的 LVGL 繪圖工作馬上做完（同 lv_canvas_finish_layer），之後才能直接寫緩衝區 */
static void layer_flush(lv_layer_t *layer)
{
    while (layer->draw_task_head) {
        lv_draw_dispatch_wait_for_request();
        if (!lv_draw_dispatch_layer(lv_display_get_default(), layer)) {
            lv_draw_wait_for_finish();
            lv_draw_dispatch_request();
        }
    }
}

static void draw_map_content(lv_layer_t *layer, const lv_area_t *a)
{
    const lv_area_t *c = &layer->_clip_area;
    s_cull_x0 = LV_MAX(0, c->x1 - a->x1) - CLIP_MARGIN;
    s_cull_y0 = LV_MAX(0, c->y1 - a->y1) - CLIP_MARGIN;
    s_cull_x1 = LV_MIN(MAP_W, c->x2 - a->x1 + 1) + CLIP_MARGIN;
    s_cull_y1 = LV_MIN(MAP_H, c->y2 - a->y1 + 1) + CLIP_MARGIN;

    /* 底色自己畫（地圖物件和畫面本身都不畫背景）：拖曳時被快取蓋住的地方就不必每幀填一次 */
    lv_draw_rect_dsc_t bg;
    lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_hex(COLOR_BG);
    bg.bg_opa = LV_OPA_COVER;
    lv_draw_rect(layer, &bg, a);

    /* 順序同 IITC：底圖、field、link，portal 在最上面 */
    s_vector_drawn = false;
    if (!s_prof) {
        if (s_layers & LAYER_TILES) draw_tiles(layer, a);
        if (s_layers & LAYER_FIELDS) draw_fields(layer, a);
        if (s_layers & LAYER_LINKS) draw_links(layer, a);
        if (s_layers & LAYER_PORTALS) draw_portals(layer, a);
        if ((s_layers & LAYER_LABELS) && !s_strip_mode) draw_labels(layer, a);
        return;
    }
    /* 效能測試的分層計時：每層畫完馬上執行 */
    int64_t t = esp_timer_get_time();
#define PROF(k)                                         \
    do {                                                \
        layer_flush(layer);                             \
        const int64_t t2 = esp_timer_get_time();        \
        s_prof_us[k] += (unsigned)(t2 - t);             \
        t = t2;                                         \
    } while (0)
    PROF(0);
    draw_tiles(layer, a);
    PROF(1);
    draw_fields(layer, a);
    PROF(2);
    draw_links(layer, a);
    PROF(3);
    draw_portals(layer, a);
    PROF(4);
    if (!s_strip_mode) draw_labels(layer, a);
    PROF(5);
#undef PROF
}

/* 拖曳快取（800×440 RGB565，約 700 KB）。ui_create 就先配好，配不到時第一次用才再試 */
static bool cache_alloc(void)
{
    if (s_cache_buf) return true;
    s_cache_buf = lv_draw_buf_create(MAP_W, MAP_H, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    if (!s_cache_buf) return false;
    s_cache_canvas = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(s_cache_canvas, LV_OBJ_FLAG_HIDDEN);
    lv_canvas_set_draw_buf(s_cache_canvas, s_cache_buf);
    s_cache_img = (lv_image_dsc_t){
        .header = s_cache_buf->header,
        .data_size = s_cache_buf->data_size,
        .data = s_cache_buf->data,
    };
    return true;
}

/* 把目前的檢視畫進拖曳快取。不能在重繪途中呼叫（在觸控事件裡呼叫）。 */
static bool cache_render(void)
{
    if (!s_map) return false;
    if (!cache_alloc()) return false;   /* 記憶體不夠：照舊每幀完整重畫 */
    s_missing_n = 0;   /* 整張重畫：還缺的會在這次重新記下 */
    lv_layer_t layer;
    lv_canvas_init_layer(s_cache_canvas, &layer);
    const lv_area_t a = {0, 0, MAP_W - 1, MAP_H - 1};
    draw_map_content(&layer, &a);
    lv_canvas_finish_layer(s_cache_canvas, &layer);
    lv_image_cache_drop(&s_cache_img);
    s_ring_x = s_ring_y = 0;
    s_cache_ox = s_off_x;
    s_cache_oy = s_off_y;
    s_cache_valid = true;
    s_cache_stale = false;
    return true;
}

/*
 * 拖曳中：把快取跟著手指平移，只補畫這一次新露出來的那一條，畫進快取裡。
 * 這樣每幀的工作量只跟這一幀移動的距離有關，不會隨著拖得越遠越慢。
 * 窄條接縫上的 portal 名稱可能被切掉或重疊，靜止後整張重畫快取時就會修正。
 */
static void cache_scroll_impl(void);

/* 把檢視座標裡的幾個範圍重畫進環形快取（不畫名稱：範圍邊上會被切到，靜止後整張重畫時再畫） */
static void cache_draw_rects(const lv_area_t *rects, int n)
{
    lv_layer_t layer;
    lv_canvas_init_layer(s_cache_canvas, &layer);
    s_strip_mode = true;
    const lv_area_t full = layer._clip_area;
    for (int k = 0; k < n; k++) {
        /* 一個範圍在緩衝區裡最多被環形切成四塊：每塊用對應的原點畫 */
        for (int qy = 0; qy < 2; qy++) {
            const int32_t sy = qy ? s_ring_y - MAP_H : s_ring_y;
            for (int qx = 0; qx < 2; qx++) {
                const int32_t sx = qx ? s_ring_x - MAP_W : s_ring_x;
                const lv_area_t c = {LV_MAX(0, rects[k].x1 + sx), LV_MAX(0, rects[k].y1 + sy),
                                     LV_MIN(MAP_W - 1, rects[k].x2 + sx), LV_MIN(MAP_H - 1, rects[k].y2 + sy)};
                if (c.x1 > c.x2 || c.y1 > c.y2) continue;
                layer._clip_area = c;
                const lv_area_t a = {sx, sy, sx + MAP_W - 1, sy + MAP_H - 1};
                draw_map_content(&layer, &a);
            }
        }
    }
    layer._clip_area = full;
    s_strip_mode = false;
    lv_canvas_finish_layer(s_cache_canvas, &layer);
}

/* 下載好的圖磚補畫進快取。回傳有沒有補。 */
static bool cache_patch_tiles(void)
{
    if (!s_cache_valid || !s_map || !s_missing_n) return false;
    int zmin, zmax;
    if (!tiles_zoom_range(&zmin, &zmax)) return false;
    int tz = s_map->zoom + (int)lroundf(log2f(s_scale));
    if (tz > zmax) tz = zmax;
    if (tz < zmin) tz = zmin;
    const double unit = TILES_PX * s_scale * ldexp(1.0, s_map->zoom - tz);
    /* 快取的檢視（s_cache_ox／oy）裡，世界原點的位置 */
    const double ox = s_cache_ox - s_scale * s_map->center_x;
    const double oy = s_cache_oy - s_scale * s_map->center_y;
    lv_area_t rects[MISSING_MAX];
    int n = 0;
    for (int i = 0; i < s_missing_n;) {
        const bool stale = s_missing[i].z != tz;   /* 縮放過了：不用補 */
        if (!stale && !tiles_get(s_missing[i].z, s_missing[i].x, s_missing[i].y, false)) {
            i++;
            continue;
        }
        if (!stale) {
            const int32_t x = (int32_t)lround(ox + s_missing[i].x * unit);
            const int32_t y = (int32_t)lround(oy + s_missing[i].y * unit);
            const int32_t w = (int32_t)lround(unit);
            const lv_area_t r = {LV_MAX(0, x), LV_MAX(0, y), LV_MIN(MAP_W - 1, x + w - 1), LV_MIN(MAP_H - 1, y + w - 1)};
            if (r.x1 <= r.x2 && r.y1 <= r.y2) rects[n++] = r;
        }
        s_missing[i] = s_missing[--s_missing_n];
    }
    if (!n) return false;
    cache_draw_rects(rects, n);
    return true;
}

/*
 * 畫面上還缺的圖磚再要一次。圖磚只在重畫時才會要求下載：下載失敗（要等一段時間才能重試），
 * 或拖曳時被丟掉的請求，畫面靜止之後就沒有人再要，那一格會一直是黑的（實測）。
 */
static void request_missing_tiles(void)
{
    if (!s_map || !s_missing_n) return;
    int zmin, zmax;
    if (!tiles_zoom_range(&zmin, &zmax)) return;
    int tz = s_map->zoom + (int)lroundf(log2f(s_scale));
    if (tz > zmax) tz = zmax;
    if (tz < zmin) tz = zmin;
    for (int i = 0; i < s_missing_n; i++) {
        if (s_missing[i].z == tz) tiles_get(s_missing[i].z, s_missing[i].x, s_missing[i].y, true);
    }
}

static void cache_scroll(void)
{
    const int64_t t0 = esp_timer_get_time();
    cache_scroll_impl();
    perf_scroll((uint32_t)(esp_timer_get_time() - t0));
}

static void cache_scroll_impl(void)
{
    if (!s_cache_valid) return;
    const int32_t dx = (int32_t)lroundf(s_off_x - s_cache_ox);
    const int32_t dy = (int32_t)lroundf(s_off_y - s_cache_oy);
    if (dx == 0 && dy == 0) return;
    if (LV_ABS(dx) >= MAP_W / 2 || LV_ABS(dy) >= MAP_H / 2) {
        cache_render();   /* 一次移動太多：整張重畫比較快 */
        return;
    }

    /* 平移 (dx, dy)：新的 (x, y) = 舊的 (x - dx, y - dy)，只要移動環形的起點 */
    s_ring_x = ((s_ring_x - dx) % MAP_W + MAP_W) % MAP_W;
    s_ring_y = ((s_ring_y - dy) % MAP_H + MAP_H) % MAP_H;
    s_cache_ox += dx;
    s_cache_oy += dy;

    /* 補畫露出來的左右一條和上下一條（不重疊，檢視座標） */
    lv_area_t strips[2];
    int n = 0;
    int32_t x1 = 0, x2 = MAP_W - 1;
    if (dx > 0) {
        strips[n++] = (lv_area_t){0, 0, dx - 1, MAP_H - 1};
        x1 = dx;
    } else if (dx < 0) {
        strips[n++] = (lv_area_t){MAP_W + dx, 0, MAP_W - 1, MAP_H - 1};
        x2 = MAP_W + dx - 1;
    }
    if (dy > 0) {
        strips[n++] = (lv_area_t){x1, 0, x2, dy - 1};
    } else if (dy < 0) {
        strips[n++] = (lv_area_t){x1, MAP_H + dy, x2, MAP_H - 1};
    }

    cache_draw_rects(strips, n);
    s_cache_stale = true;   /* 接縫上的名稱：靜止後整張重畫 */
}

/*
 * 把環形快取貼到畫面上（自己逐列複製，比 LVGL 貼圖快），檢視再偏移 (dx, dy)。
 * 目標不是 RGB565 時回傳 false。
 */
static bool ring_blit(lv_layer_t *layer, const lv_area_t *a, int32_t dx, int32_t dy)
{
    lv_draw_buf_t *db = layer->draw_buf;
    if (!db || db->header.cf != LV_COLOR_FORMAT_RGB565) return false;
    const lv_area_t *c = &layer->_clip_area;
    const int32_t vx0 = LV_MAX(LV_MAX(c->x1 - a->x1, dx), 0);
    const int32_t vx1 = LV_MIN(LV_MIN(c->x2 - a->x1, MAP_W - 1 + dx), MAP_W - 1);
    const int32_t y1 = LV_MAX(c->y1, a->y1), y2 = LV_MIN(c->y2, a->y1 + MAP_H - 1);
    if (vx0 > vx1 || y1 > y2) return true;

    layer_flush(layer);
    const uint32_t cstride = s_cache_buf->header.stride, stride = db->header.stride;
    const int32_t n = vx1 - vx0 + 1;
    const int32_t bx0 = ((vx0 - dx + s_ring_x) % MAP_W + MAP_W) % MAP_W;
    const int32_t first = LV_MIN(n, MAP_W - bx0);
    for (int32_t y = y1; y <= y2; y++) {
        const int32_t cy = y - a->y1 - dy;
        if (cy < 0 || cy >= MAP_H) continue;
        const uint8_t *src = s_cache_buf->data + (size_t)((cy + s_ring_y) % MAP_H) * cstride;
        uint8_t *dst = db->data + (size_t)(y - layer->buf_area.y1) * stride + (size_t)(a->x1 + vx0 - layer->buf_area.x1) * 2;
        memcpy(dst, src + (size_t)bx0 * 2, (size_t)first * 2);
        if (n > first) memcpy(dst + (size_t)first * 2, src, (size_t)(n - first) * 2);
    }
    return true;
}

/* 在 clip 和 r 的交集裡完整畫一次地圖 */
static void draw_map_clipped(lv_layer_t *layer, const lv_area_t *a, const lv_area_t *clip, lv_area_t r)
{
    r.x1 = LV_MAX(r.x1, clip->x1);
    r.y1 = LV_MAX(r.y1, clip->y1);
    r.x2 = LV_MIN(r.x2, clip->x2);
    r.y2 = LV_MIN(r.y2, clip->y2);
    if (r.x1 > r.x2 || r.y1 > r.y2) return;
    layer->_clip_area = r;
    draw_map_content(layer, a);
    layer->_clip_area = *clip;
}

static void map_draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_current_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    if (!s_map) {
        lv_draw_rect_dsc_t bg;
        lv_draw_rect_dsc_init(&bg);
        bg.bg_color = lv_color_hex(COLOR_BG);
        bg.bg_opa = LV_OPA_COVER;
        lv_draw_rect(layer, &bg, &a);
        return;
    }

    const int32_t dx = (int32_t)lroundf(s_off_x - s_cache_ox);
    const int32_t dy = (int32_t)lroundf(s_off_y - s_cache_oy);
    if (!s_cache_valid || LV_ABS(dx) >= MAP_W || LV_ABS(dy) >= MAP_H) {
        draw_map_content(layer, &a);
        return;
    }

    /* 貼上快取，再補畫露出來的左右一條和上下一條（兩條不重疊，半透明的 field 才不會疊兩次） */
    if (!ring_blit(layer, &a, dx, dy)) {
        draw_map_content(layer, &a);
        return;
    }

    const lv_area_t clip = layer->_clip_area;
    int32_t x1 = a.x1, x2 = a.x2;   /* 上下那一條的左右範圍：扣掉左右那一條 */
    if (dx > 0) {
        draw_map_clipped(layer, &a, &clip, (lv_area_t){a.x1, a.y1, a.x1 + dx - 1, a.y2});
        x1 = a.x1 + dx;
    } else if (dx < 0) {
        draw_map_clipped(layer, &a, &clip, (lv_area_t){a.x2 + dx + 1, a.y1, a.x2, a.y2});
        x2 = a.x2 + dx;
    }
    if (dy > 0) {
        draw_map_clipped(layer, &a, &clip, (lv_area_t){x1, a.y1, x2, a.y1 + dy - 1});
    } else if (dy < 0) {
        draw_map_clipped(layer, &a, &clip, (lv_area_t){x1, a.y2 + dy + 1, x2, a.y2});
    }
}

/* ---------- 資訊面板 ---------- */

static const model_portal_t *find_portal(const char *guid)
{
    if (!s_map || !guid[0]) return NULL;
    for (size_t i = 0; i < s_map->portal_count; i++) {
        if (strcmp(s_map->portals[i].guid, guid) == 0) return &s_map->portals[i];
    }
    return NULL;
}

static void panel_show(void)
{
    const bool have_detail = s_detail && strcmp(s_detail->guid, s_selected) == 0;
    const model_portal_t *p = find_portal(s_selected);
    if (!have_detail && !p) {
        panel_set_visible(false);
        return;
    }

    char body[1400];
    size_t n = 0;
#define APPEND(...)                                                              \
    do {                                                                         \
        if (n < sizeof(body)) n += snprintf(body + n, sizeof(body) - n, __VA_ARGS__); \
    } while (0)

    uint8_t team, level, health, res_count;
    int32_t lat, lng;
    const char *title;
    if (have_detail) {
        team = s_detail->team;
        level = s_detail->level;
        health = s_detail->health;
        res_count = s_detail->res_count;
        lat = s_detail->lat_e6;
        lng = s_detail->lng_e6;
        title = s_detail->title;
    } else {
        team = p->team;
        level = p->level;
        health = p->health;
        res_count = p->res_count;
        lat = p->lat_e6;
        lng = p->lng_e6;
        title = p->title;
    }

    lv_label_set_text(s_panel_title, title[0] ? title : "(name not loaded)");
    lv_obj_set_style_text_color(s_panel_title, lv_color_hex(TEAM_COLORS[team]), 0);

    APPEND("L%u  %s\n", level, TEAM_NAMES[team]);
    APPEND("Health %u%%   Resonators %u/8\n", health, res_count);
    if (have_detail && s_detail->owner[0]) APPEND("Owner: %s\n", s_detail->owner);
    APPEND("%.6f, %.6f\n", lat / 1e6, lng / 1e6);

    if (have_detail) {
        APPEND("\nMods\n");
        bool any = false;
        for (int i = 0; i < 4; i++) {
            const model_mod_t *m = &s_detail->mods[i];
            if (!m->present) continue;
            any = true;
            APPEND("  %s (%s)\n", m->name, m->rarity);
        }
        if (!any) APPEND("  -\n");

        APPEND("\nResonators\n");
        any = false;
        for (int i = 0; i < 8; i++) {
            const model_reso_t *r = &s_detail->resos[i];
            if (!r->present) continue;
            any = true;
            const int max = RESO_MAX_ENERGY[r->level];
            APPEND("  L%u  %3d%%  %s\n", r->level, max ? (int)(r->energy * 100 / max) : 0, r->owner);
        }
        if (!any) APPEND("  -\n");
    } else {
        /* 點了 Portal 之後 IITC 會自動選取並送回詳細資料；IITC 沒開或 plugin 太舊（0.3.0 以前不輪詢）時才提示 */
        if (iitc_connected()) {
            APPEND("\nLoading mods and resonators\nfrom IITC...\n");
        } else {
            APPEND("\nOpen IITC with the ESP32 display\nplugin 0.3.0+ to see mods\nand resonators.\n");
        }
    }
#undef APPEND

    lv_label_set_text(s_panel_body, body);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(level ? LEVEL_COLORS[level] : TEAM_COLORS[team]), 0);
    panel_set_visible(true);
    lv_obj_scroll_to_y(s_panel, 0, LV_ANIM_OFF);
}

static void panel_close_cb(lv_event_t *e)
{
    (void)e;
    s_selected[0] = '\0';
    selection_event("", 0, 0);
    panel_set_visible(false);
    cache_invalidate();
    lv_obj_invalidate(s_map_obj);
}

/* ---------- 觸控 ---------- */

static void select_at(lv_point_t pt)
{
    if (!s_map) return;
    lv_area_t a;
    lv_obj_get_coords(s_map_obj, &a);
    const float x = (float)(pt.x - a.x1);
    const float y = (float)(pt.y - a.y1);

    const model_portal_t *best = NULL;
    float best_d2 = (float)(HIT_R * HIT_R);
    for (size_t i = 0; i < s_map->portal_count; i++) {
        if (!portal_visible(&s_map->portals[i])) continue;   /* 縮小時沒畫出來的 Portal 點不到 */
        const geo_pt_t s = to_screen(s_map->portals[i].p);
        const float dx = s.x - x;
        const float dy = s.y - y;
        const float d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = &s_map->portals[i];
        }
    }

    if (best && best->guid[0]) {
        strlcpy(s_selected, best->guid, sizeof(s_selected));
        selection_event(best->guid, best->lat_e6, best->lng_e6);
        strlcpy(s_tap_guid, best->guid, sizeof(s_tap_guid));
        s_tap_us = esp_timer_get_time();
        panel_show();
    } else {
        if (s_selected[0]) selection_event("", 0, 0);   /* 原本就沒選的話，點空白處不用通知 IITC */
        s_selected[0] = '\0';
        panel_set_visible(false);
    }
    cache_invalidate();
    lv_obj_invalidate(s_map_obj);
}

static void map_input_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    if (code == LV_EVENT_PRESSED) {
        s_dragging = false;
        s_drag_dist = 0;
        s_pressed = true;
        perf_set_pressed(true);
    } else if (code == LV_EVENT_PRESSING) {
        lv_point_t v;
        lv_indev_get_vect(indev, &v);
        if (v.x == 0 && v.y == 0) return;
        perf_move();
        s_drag_dist += LV_ABS(v.x) + LV_ABS(v.y);
        if (s_drag_dist >= DRAG_MIN) s_dragging = true;
        /* 拖曳一開始（或拖曳中收到新資料後）先用移動前的位置畫快取 */
        if (s_dragging && !s_cache_valid) cache_render();
        s_off_x += v.x;
        s_off_y += v.y;
        if (s_dragging) cache_scroll();
        lv_obj_invalidate(s_map_obj);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const bool was_dragging = s_dragging;
        s_dragging = false;
        s_pressed = false;
        perf_set_pressed(false);
        if (was_dragging) {
            cache_mark_stale();   /* 畫面不必重畫；靜止後在新位置重畫快取 */
        } else if (code == LV_EVENT_RELEASED) {
            lv_point_t pt;
            lv_indev_get_point(indev, &pt);
            select_at(pt);
        }
    }
}

static void zoom_in_cb(lv_event_t *e)
{
    (void)e;
    view_zoom(ZOOM_STEP);
}

static void zoom_out_cb(lv_event_t *e)
{
    (void)e;
    view_zoom(1.0f / ZOOM_STEP);
}

static void zoom_fit_cb(lv_event_t *e)
{
    (void)e;
    view_fit();
    cache_invalidate();
    lv_obj_invalidate(s_map_obj);
}

/* ---------- 狀態列 ---------- */

/* 圖磚下載好或換了來源：重畫地圖、更新出處（見 tiles_take_dirty 的說明） */
static void tiles_timer_cb(lv_timer_t *t)
{
    (void)t;
    static int64_t last_retry_us;
    const int64_t now = esp_timer_get_time();
    if (s_missing_n && !s_pressed && now - last_retry_us > 3 * 1000 * 1000) {
        last_retry_us = now;
        request_missing_tiles();
    }
    if (!tiles_take_dirty()) return;
    /* 不作廢快取：下載好的那幾格直接補畫進快取，拖曳中也馬上看得到 */
    cache_patch_tiles();
    cache_mark_stale();
    char attr[sizeof(((tiles_source_t *)0)->attr)];
    tiles_attribution(attr, sizeof(attr));
    ui_set_attribution(attr);
    lv_obj_invalidate(s_map_obj);
}

/* 畫面靜止 0.3 秒、沒人摸時，在目前的位置重畫快取，再用新快取重畫一次畫面（很快） */
static void cache_idle_cb(lv_timer_t *t)
{
    (void)t;
    if (s_pressed || !s_map) return;
    if (s_cache_valid && !s_cache_stale && s_cache_ox == s_off_x && s_cache_oy == s_off_y) return;
    /* 0.8 秒：一下一下地拖時，兩次之間的空檔不要剛好開始重畫快取（要半秒，期間觸控會卡住） */
    if (esp_timer_get_time() - s_last_change_us < 800 * 1000) return;
    const bool was_valid = s_cache_valid;
    if (cache_render() && was_valid) lv_obj_invalidate(s_map_obj);
}

static bool s_wifi_prompted;   /* 這次斷線已經自動打開過 Wi-Fi 畫面 */

static void status_bar_click_cb(lv_event_t *e)
{
    (void)e;
    ui_wifi_open(false);
}

static void status_timer_cb(lv_timer_t *t)
{
    (void)t;
    char ip[16];
    switch (wifi_status(ip, sizeof(ip))) {
    case WIFI_CONNECTED:
        lv_label_set_text_fmt(s_status_left, LV_SYMBOL_WIFI "  https://%s", ip);
        if (!s_map) {
            lv_label_set_text_fmt(s_empty_label,
                                  "Waiting for IITC\n\n"
                                  "1. Open https://%s in the browser that runs IITC\n"
                                  "    and accept the certificate\n"
                                  "2. Enable the \"ESP32 display\" plugin, set the address\n"
                                  "    https://%s and move the map",
                                  ip, ip);
        }
        break;
    case WIFI_STARTING:
    case WIFI_CONNECTING:
        lv_label_set_text(s_status_left, LV_SYMBOL_WIFI "  connecting...");
        break;
    case WIFI_FAILED:
        lv_label_set_text(s_status_left, LV_SYMBOL_WARNING "  Wi-Fi: cannot connect (tap here)");
        if (!s_map) lv_label_set_text(s_empty_label, "Cannot connect to Wi-Fi\n\nTap the status bar to choose a network");
        break;
    default:
        lv_label_set_text(s_status_left, LV_SYMBOL_WARNING "  Wi-Fi not set (tap here)");
        if (!s_map) lv_label_set_text(s_empty_label, "Wi-Fi is not set\n\nTap the status bar to choose a network");
        break;
    }

    /*
     * 沒有存網路，或存的網路連不上：自動打開 Wi-Fi 畫面（每次斷線只開一次，使用者關掉就不再跳出來，
     * 之後要設定請點狀態列）。連上之後重新算。
     */
    const wifi_state_t st = wifi_status(NULL, 0);
    if (st == WIFI_CONNECTED) {
        s_wifi_prompted = false;
    } else if (ui_wifi_is_open()) {
        s_wifi_prompted = true;   /* 畫面開著（例如剛忘記網路）：使用者關掉後不要馬上又跳出來 */
    } else if ((st == WIFI_NOT_CONFIGURED || st == WIFI_FAILED) && !s_wifi_prompted && !ui_wifi_is_open()) {
        s_wifi_prompted = true;
        ui_wifi_open(true);
    }

    if (s_map) {
        const int ago = (int)((esp_timer_get_time() - s_map_time_us) / 1000000);
        lv_label_set_text_fmt(s_status_team[TEAM_RES], "R %u", (unsigned)s_map->team_portals[TEAM_RES]);
        lv_label_set_text_fmt(s_status_team[TEAM_ENL], "E %u", (unsigned)s_map->team_portals[TEAM_ENL]);
        lv_label_set_text_fmt(s_status_team[TEAM_MAC], "M %u", (unsigned)s_map->team_portals[TEAM_MAC]);
        lv_label_set_text_fmt(s_status_right, "L %u  F %u   z%d   %ds ago", (unsigned)s_map->link_count,
                              (unsigned)s_map->field_count, s_map->zoom, ago);
    }
}

/* ---------- 建立畫面 ---------- */

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, int32_t y)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 56, 56);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_LEFT, 12, y);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_BAR), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_center(label);
    return btn;
}

/* 每次重畫：從開始畫（RENDER_START，只在真的有東西要畫時才有）到送上螢幕（REFR_READY） */
static void disp_event_cb(lv_event_t *e)
{
    static int64_t t0 = -1;
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RENDER_START) {
        t0 = esp_timer_get_time();
    } else if (code == LV_EVENT_REFR_READY && t0 >= 0) {
        perf_frame((uint32_t)(esp_timer_get_time() - t0));
        t0 = -1;
    }
}

void ui_create(void)
{
    lv_display_add_event_cb(lv_display_get_default(), disp_event_cb, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(lv_display_get_default(), disp_event_cb, LV_EVENT_REFR_READY, NULL);
    lv_obj_t *scr = lv_screen_active();
    /* 畫面由狀態列和地圖整個蓋滿，不畫背景（地圖的底色由 map_draw_cb 畫，拖曳時省下全畫面填色） */
    lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /*
     * 一直會用到的大塊暫存區開機就配好（拖曳快取約 700 KB、RES／ENL 的 field 圖層各 352 KB）：
     * 以前第一份地圖送來才配，夾在那份地圖的陣列中間，之後收大地圖能用的最大連續區塊就變小。
     */
    cache_alloc();
    field_buf_alloc(TEAM_RES);
    field_buf_alloc(TEAM_ENL);

    /* 狀態列 */
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, BOARD_LCD_H_RES, BAR_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COLOR_BAR), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_status_left = lv_label_create(bar);
    lv_obj_set_style_text_font(s_status_left, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_status_left, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_align(s_status_left, LV_ALIGN_LEFT_MID, 10, 0);
    lv_label_set_text(s_status_left, "IITC display");
    /* 點狀態列左邊（Wi-Fi 和網址）打開 Wi-Fi 設定；觸控範圍往外放大，比較好點 */
    lv_obj_add_flag(s_status_left, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_status_left, 12);
    lv_obj_add_event_cb(s_status_left, status_bar_click_cb, LV_EVENT_CLICKED, NULL);

    /* 右邊一排：R、E、M 各用陣營顏色，後面接 Link／Field 數和更新時間 */
    lv_obj_t *row = lv_obj_create(bar);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 14, 0);
    lv_obj_align(row, LV_ALIGN_RIGHT_MID, -10, 0);
    static const int team_order[] = {TEAM_RES, TEAM_ENL, TEAM_MAC};
    for (size_t i = 0; i < sizeof(team_order) / sizeof(team_order[0]); i++) {
        lv_obj_t *l = lv_label_create(row);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(TEAM_COLORS[team_order[i]]), 0);
        lv_label_set_text(l, "");
        s_status_team[team_order[i]] = l;
    }
    s_status_right = lv_label_create(row);
    lv_obj_set_style_text_font(s_status_right, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_status_right, lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text(s_status_right, "");

    /* 地圖 */
    s_map_obj = lv_obj_create(scr);
    lv_obj_remove_style_all(s_map_obj);
    lv_obj_set_pos(s_map_obj, 0, BAR_H);
    lv_obj_set_size(s_map_obj, MAP_W, MAP_H);

    lv_obj_remove_flag(s_map_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_map_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_map_obj, map_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_PRESS_LOST, NULL);

    s_empty_label = lv_label_create(s_map_obj);
    lv_obj_set_style_text_font(s_empty_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_empty_label, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_align(s_empty_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_center(s_empty_label);
    lv_label_set_text(s_empty_label, "Starting Wi-Fi...");

    /* 底圖出處（CARTO、OpenStreetMap 等的授權要求標示） */
    s_attr_label = lv_label_create(s_map_obj);
    lv_obj_set_style_text_font(s_attr_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_attr_label, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_bg_color(s_attr_label, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_attr_label, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(s_attr_label, 4, 0);
    lv_obj_align(s_attr_label, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_label_set_text(s_attr_label, "");
    lv_obj_add_flag(s_attr_label, LV_OBJ_FLAG_HIDDEN);

    make_button(s_map_obj, LV_SYMBOL_PLUS, zoom_in_cb, -144);
    make_button(s_map_obj, LV_SYMBOL_MINUS, zoom_out_cb, -78);
    make_button(s_map_obj, LV_SYMBOL_HOME, zoom_fit_cb, -12);

    /* Portal 資訊面板（右側） */
    s_panel = lv_obj_create(scr);
    lv_obj_set_pos(s_panel, BOARD_LCD_H_RES - PANEL_W, BAR_H);
    lv_obj_set_size(s_panel, PANEL_W, MAP_H);
    lv_obj_set_style_bg_color(s_panel, lv_color_hex(0x0E2430), 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_panel, 2, 0);
    lv_obj_set_style_border_side(s_panel, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_radius(s_panel, 0, 0);
    lv_obj_set_style_pad_all(s_panel, 12, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_panel, 8, 0);
    panel_set_visible(false);

    lv_obj_t *close = lv_button_create(s_panel);
    lv_obj_add_flag(close, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(close, 44, 44);
    lv_obj_align(close, LV_ALIGN_TOP_RIGHT, 4, -4);
    lv_obj_set_style_bg_color(close, lv_color_hex(COLOR_BAR), 0);
    lv_obj_add_event_cb(close, panel_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *x = lv_label_create(close);
    lv_label_set_text(x, LV_SYMBOL_CLOSE);
    lv_obj_center(x);

    s_panel_title = lv_label_create(s_panel);
    lv_obj_set_width(s_panel_title, PANEL_W - 24 - 48);
    lv_label_set_long_mode(s_panel_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_panel_title, font_title(), 0);

    s_panel_body = lv_label_create(s_panel);
    lv_obj_set_width(s_panel_body, PANEL_W - 24);
    lv_label_set_long_mode(s_panel_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_panel_body, font_text(), 0);
    lv_obj_set_style_text_color(s_panel_body, lv_color_hex(COLOR_TEXT), 0);

    lv_timer_create(status_timer_cb, 1000, NULL);
    lv_timer_create(tiles_timer_cb, 100, NULL);
    lv_timer_create(cache_idle_cb, 100, NULL);
    status_timer_cb(NULL);
}

/* ---------- 從其他任務更新 ---------- */

void ui_free_tile_memory(void)
{
    if (!lvgl_port_lock(0)) return;
    tiles_free_pixels();
    lvgl_port_unlock();
}

static const model_portal_t *portal_in(const model_map_t *m, const char *guid)
{
    if (!m || !guid[0]) return NULL;
    for (size_t i = 0; i < m->portal_count; i++) {
        if (strcmp(m->portals[i].guid, guid) == 0) return &m->portals[i];
    }
    return NULL;
}

/*
 * 新地圖是不是 IITC 因為板子上的點選才移過來的：位置變了、在點選後 20 秒內、IITC 選的是板子剛點的那個 Portal，
 * 而且新地圖正好以它為中心（plugin 用 panTo 移到它；使用者自己拖 IITC 不會剛好停在那裡）。
 * 是的話保留縮放，把那個 Portal 放回原本在螢幕上的位置。只看位置變了之後的第一張地圖。
 */
static bool view_follow_tap(const model_map_t *old, const model_map_t *m)
{
    if (!s_tap_guid[0] || esp_timer_get_time() - s_tap_us > TAP_FOLLOW_US) return false;
    if (strcmp(m->selected, s_tap_guid) != 0) return false;
    const model_portal_t *before = portal_in(old, s_tap_guid);
    const model_portal_t *after = portal_in(m, s_tap_guid);
    s_tap_guid[0] = '\0';
    if (!before || !after) return false;
    if (fabsf(after->p.x) > 2.0f || fabsf(after->p.y) > 2.0f) return false;   /* 投影座標以 IITC 中心為原點 */

    /* 縮放等級變了（panTo 不會，但保險起見）時換算，畫面上的大小不變 */
    const float scale = fmaxf(SCALE_MIN, fminf(SCALE_MAX, s_scale * exp2f((float)(old->zoom - m->zoom))));
    const geo_pt_t at = to_screen(before->p);
    s_scale = scale;
    s_off_x = at.x - scale * after->p.x;
    s_off_y = at.y - scale * after->p.y;
    return true;
}

void ui_set_map(model_map_t *m)
{
    tiles_set_source(&m->tiles, &m->tiles_fallback);
    char attr[sizeof(m->tiles.attr)];
    tiles_attribution(attr, sizeof(attr));
    model_map_t *old = NULL;
    if (lvgl_port_lock(0)) {
        old = s_map;
        /* IITC 只是定時重新整理、畫面位置沒變時，保留使用者在板子上拖曳／縮放的檢視 */
        const bool same_view = old && old->lat_e6 == m->lat_e6 && old->lng_e6 == m->lng_e6 && old->zoom == m->zoom;
        s_map = m;
        s_map_time_us = esp_timer_get_time();
        cache_invalidate();      /* 拖曳中收到新資料時，下一次移動前重畫快取 */
        s_map_gen++;             /* field 圖層要重算 */
        if (!same_view && !view_follow_tap(old, m)) view_fit();
        if (m->selected[0] && !same_view) {
            strlcpy(s_selected, m->selected, sizeof(s_selected));
            }
        lv_obj_add_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
        ui_set_attribution(attr);
        if (!lv_obj_has_flag(s_panel, LV_OBJ_FLAG_HIDDEN)) panel_show();
        lv_obj_invalidate(s_map_obj);
        status_timer_cb(NULL);
        lvgl_port_unlock();
    } else {
        old = m;
    }
    model_free_map(old);
}

void ui_set_attribution(const char *text)
{
    if (!s_attr_label) return;
    if (text[0]) {
        lv_label_set_text(s_attr_label, text);
        lv_obj_remove_flag(s_attr_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_attr_label, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---------- 效能測試（GET /api/bench） ---------- */

typedef struct {
    int frames;
    int full_ms, cache_ms, drag_ms;
    int layer_ms[6];   /* 補畫 10 條窄條時各層的時間：底色、圖磚、field、link、portal、名稱 */
    int cache_layer_ms[6];
    SemaphoreHandle_t done;
} bench_t;

static int refresh_ms(void)
{
    const int64_t t0 = esp_timer_get_time();
    lv_refr_now(NULL);
    return (int)((esp_timer_get_time() - t0) / 1000);
}

/* 在 LVGL 任務裡跑：模擬拖曳，比較每幀完整重畫和用快取的時間 */
static void bench_cb(void *arg)
{
    bench_t *b = arg;
    const float ox = s_off_x, oy = s_off_y;
    int total = 0;

    /* 分層計時：整張畫進快取一次，再補畫 10 條 4 像素的窄條（每層畫完馬上執行，才量得到真正的時間） */
    s_dragging = true;
    s_off_x += 4;   /* 檢視變了，field 圖層要重算 */
    memset(s_prof_us, 0, sizeof(s_prof_us));
    s_prof = true;
    cache_render();
    s_prof = false;
    for (int k = 0; k < 6; k++) b->cache_layer_ms[k] = (int)(s_prof_us[k] / 1000);
    memset(s_prof_us, 0, sizeof(s_prof_us));
    s_prof = true;
    for (int i = 0; i < 10; i++) {
        s_off_x -= 4;
        cache_scroll();
    }
    s_prof = false;
    for (int k = 0; k < 6; k++) b->layer_ms[k] = (int)(s_prof_us[k] / 1000);
    s_off_x = ox;
    s_dragging = false;
    s_cache_valid = false;
    s_layers = LAYER_ALL;
    total = 0;

    s_dragging = false;
    for (int i = 0; i < b->frames; i++) {
        s_off_x += 4;
        lv_obj_invalidate(s_map_obj);
        total += refresh_ms();
    }
    b->full_ms = total / b->frames;

    s_dragging = true;
    s_cache_valid = false;
    const int64_t t0 = esp_timer_get_time();
    cache_render();
    b->cache_ms = (int)((esp_timer_get_time() - t0) / 1000);
    total = 0;
    for (int i = 0; i < b->frames; i++) {
        s_off_x -= 4;
        const int64_t s0 = esp_timer_get_time();
        cache_scroll();
        total += (int)((esp_timer_get_time() - s0) / 1000);
        lv_obj_invalidate(s_map_obj);
        total += refresh_ms();
    }
    b->drag_ms = total / b->frames;

    s_dragging = false;
    s_cache_valid = false;
    s_off_x = ox;
    s_off_y = oy;
    lv_obj_invalidate(s_map_obj);
    xSemaphoreGive(b->done);
}

bool ui_bench(int frames, int *full_ms, int *cache_ms, int *drag_ms, int layer_ms[6], int cache_layer_ms[6])
{
    if (frames < 1) frames = 1;
    bench_t b = {.frames = frames, .done = xSemaphoreCreateBinary()};
    if (!b.done) return false;
    bool ok = false;
    if (lvgl_port_lock(15000)) {   /* 資料多時一次重畫要好幾秒，等久一點 */
        ok = s_map && lv_async_call(bench_cb, &b) == LV_RESULT_OK;
        lvgl_port_unlock();
    }
    if (ok) ok = xSemaphoreTake(b.done, pdMS_TO_TICKS(60000)) == pdTRUE;
    vSemaphoreDelete(b.done);
    if (ok) {
        *full_ms = b.full_ms;
        *cache_ms = b.cache_ms;
        *drag_ms = b.drag_ms;
        memcpy(layer_ms, b.layer_ms, sizeof(b.layer_ms));
        memcpy(cache_layer_ms, b.cache_layer_ms, sizeof(b.cache_layer_ms));
    }
    return ok;
}

void ui_map_changed(void)
{
    if (s_map_obj) lv_obj_invalidate(s_map_obj);
}

void ui_select_from_iitc(const char *guid)
{
    if (!lvgl_port_lock(0)) return;
    if (strcmp(guid, s_selected) != 0) {
        strlcpy(s_selected, guid, sizeof(s_selected));
        if (s_selected[0]) {
            panel_show();   /* 板子上沒有這個 Portal 的資料時會自己關掉 */
        } else {
            panel_set_visible(false);
        }
        cache_invalidate();
        lv_obj_invalidate(s_map_obj);
    }
    lvgl_port_unlock();
}

void ui_set_portal(model_portal_detail_t *d)
{
    model_portal_detail_t *old = NULL;
    if (lvgl_port_lock(0)) {
        old = s_detail;
        s_detail = d;
        /* IITC 選了這個 Portal：板子上也選它並打開面板 */
        strlcpy(s_selected, d->guid, sizeof(s_selected));
        panel_show();
        cache_invalidate();
        lv_obj_invalidate(s_map_obj);
        lvgl_port_unlock();
    } else {
        old = d;
    }
    model_free_portal(old);
}
