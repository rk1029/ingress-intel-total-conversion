#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "font.h"
#include "geo.h"
#include "tiles.h"
#include "wifi.h"

#define BAR_H    40
#define MAP_W    BOARD_LCD_H_RES
#define MAP_H    (BOARD_LCD_V_RES - BAR_H)
#define PANEL_W  330
#define HIT_R    26      /* 點 Portal 的判定半徑（像素） */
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
static int64_t s_map_time_us = -1;

/* 檢視：螢幕座標 = off + scale * 投影座標（相對地圖物件左上角） */
static float s_scale = 1.0f;
static float s_off_x = MAP_W / 2.0f;
static float s_off_y = MAP_H / 2.0f;
static bool s_dragging;
static int32_t s_drag_dist;

static lv_obj_t *s_map_obj;
static lv_obj_t *s_status_left;
static lv_obj_t *s_status_right;   /* Link／Field 數、縮放、更新時間 */
static lv_obj_t *s_status_team[TEAM_COUNT];  /* 各陣營 Portal 數（只用 RES、ENL、MAC） */
static lv_obj_t *s_empty_label;
static lv_obj_t *s_attr_label;
static lv_obj_t *s_panel;
static lv_obj_t *s_panel_title;
static lv_obj_t *s_panel_body;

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
    lv_obj_invalidate(s_map_obj);
}

static inline geo_pt_t to_screen(geo_pt_t p)
{
    return (geo_pt_t){.x = s_off_x + s_scale * p.x, .y = s_off_y + s_scale * p.y};
}

/* ---------- 繪圖 ---------- */

/* 裁切範圍：比地圖物件大一點，線條端點和外框不會在邊緣被截斷 */
#define CLIP_MARGIN 12.0f
#define CLIP_X0     (-CLIP_MARGIN)
#define CLIP_Y0     (-CLIP_MARGIN)
#define CLIP_X1     (MAP_W + CLIP_MARGIN)
#define CLIP_Y1     (MAP_H + CLIP_MARGIN)

static void draw_fields(lv_layer_t *layer, const lv_area_t *a)
{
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

static int portal_radius(const model_portal_t *p)
{
    /* 只從 link／field 端點得知的 portal（IITC 的 placeholder）沒有等級，畫小點 */
    int r = p->level ? 3 + (p->level * 3) / 4 : 2;
    if (s_scale < 0.35f && r > 3) r = 3;
    return r;
}

static void draw_portals(lv_layer_t *layer, const lv_area_t *a)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.bg_opa = LV_OPA_50;
    dsc.border_opa = LV_OPA_COVER;
    dsc.border_width = 2;

    const model_portal_t *selected = NULL;
    for (size_t i = 0; i < s_map->portal_count; i++) {
        const model_portal_t *p = &s_map->portals[i];
        const geo_pt_t s = to_screen(p->p);
        if (s.x < CLIP_X0 || s.x > CLIP_X1 || s.y < CLIP_Y0 || s.y > CLIP_Y1) continue;
        const int r = portal_radius(p);
        const lv_color_t c = lv_color_hex(TEAM_COLORS[p->team]);
        dsc.bg_color = c;
        dsc.border_color = c;
        dsc.border_width = r > 3 ? 2 : 1;
        const int32_t x = a->x1 + (int32_t)lroundf(s.x);
        const int32_t y = a->y1 + (int32_t)lroundf(s.y);
        const lv_area_t area = {x - r, y - r, x + r, y + r};
        lv_draw_rect(layer, &dsc, &area);
        if (s_selected[0] && strcmp(p->guid, s_selected) == 0) selected = p;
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

static void draw_tile(lv_layer_t *layer, const lv_image_dsc_t *img, int32_t x, int32_t y, double scale)
{
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = img;
    const int32_t s = (int32_t)lround(scale * LV_SCALE_NONE);
    if (s != LV_SCALE_NONE) {
        dsc.scale_x = s;
        dsc.scale_y = s;
        dsc.pivot.x = 0;
        dsc.pivot.y = 0;
    }
    const lv_area_t area = {x, y, x + TILES_PX - 1, y + TILES_PX - 1};
    lv_draw_image(layer, &dsc, &area);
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

static void map_draw_cb(lv_event_t *e)
{
    if (!s_map) return;
    lv_obj_t *obj = lv_event_get_current_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);

    /* 順序同 IITC：底圖、field、link，portal 在最上面 */
    draw_tiles(layer, &a);
    draw_fields(layer, &a);
    draw_links(layer, &a);
    draw_portals(layer, &a);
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
        lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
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
        APPEND("\nSelect this portal in IITC\nto see mods and resonators.\n");
    }
#undef APPEND

    lv_label_set_text(s_panel_body, body);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(level ? LEVEL_COLORS[level] : TEAM_COLORS[team]), 0);
    lv_obj_remove_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_y(s_panel, 0, LV_ANIM_OFF);
}

static void panel_close_cb(lv_event_t *e)
{
    (void)e;
    s_selected[0] = '\0';
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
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
        strncpy(s_selected, best->guid, sizeof(s_selected) - 1);
        s_selected[sizeof(s_selected) - 1] = '\0';
        panel_show();
    } else {
        s_selected[0] = '\0';
        lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    }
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
    } else if (code == LV_EVENT_PRESSING) {
        lv_point_t v;
        lv_indev_get_vect(indev, &v);
        if (v.x == 0 && v.y == 0) return;
        s_drag_dist += LV_ABS(v.x) + LV_ABS(v.y);
        if (s_drag_dist >= DRAG_MIN) s_dragging = true;
        s_off_x += v.x;
        s_off_y += v.y;
        lv_obj_invalidate(s_map_obj);
    } else if (code == LV_EVENT_RELEASED) {
        if (!s_dragging) {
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
    lv_obj_invalidate(s_map_obj);
}

/* ---------- 狀態列 ---------- */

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
    case WIFI_CONNECTING:
        lv_label_set_text(s_status_left, LV_SYMBOL_WIFI "  connecting...");
        break;
    default:
        lv_label_set_text(s_status_left, LV_SYMBOL_WARNING "  Wi-Fi not set (idf.py menuconfig)");
        if (!s_map) {
            lv_label_set_text(s_empty_label,
                              "Wi-Fi is not configured\n\n"
                              "Set the SSID and password in\n"
                              "idf.py menuconfig -> IITC display, then flash again");
        }
        break;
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

void ui_create(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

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
    lv_obj_set_style_bg_color(s_map_obj, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_map_obj, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_map_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_map_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_map_obj, map_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_map_obj, map_input_cb, LV_EVENT_RELEASED, NULL);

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
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);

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
    status_timer_cb(NULL);
}

/* ---------- 從其他任務更新 ---------- */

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
        if (!same_view) view_fit();
        if (m->selected[0] && !same_view) {
            strncpy(s_selected, m->selected, sizeof(s_selected) - 1);
            s_selected[sizeof(s_selected) - 1] = '\0';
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

void ui_map_changed(void)
{
    if (s_map_obj) lv_obj_invalidate(s_map_obj);
}

void ui_set_portal(model_portal_detail_t *d)
{
    model_portal_detail_t *old = NULL;
    if (lvgl_port_lock(0)) {
        old = s_detail;
        s_detail = d;
        /* IITC 選了這個 Portal：板子上也選它並打開面板 */
        strncpy(s_selected, d->guid, sizeof(s_selected) - 1);
        s_selected[sizeof(s_selected) - 1] = '\0';
        panel_show();
        lv_obj_invalidate(s_map_obj);
        lvgl_port_unlock();
    } else {
        old = d;
    }
    model_free_portal(old);
}
