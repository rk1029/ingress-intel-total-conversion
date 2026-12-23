#include "ui_wifi.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "font.h"
#include "lvgl.h"
#include "wifi.h"

#define COLOR_BG     0x0B1A26
#define COLOR_BAR    0x0E3D4E
#define COLOR_ITEM   0x12303F
#define COLOR_ACCENT 0xFFCE00
#define COLOR_TEXT   0xE6F0F5
#define COLOR_DIM    0x8AA4B0
#define COLOR_ERROR  0xFF6B6B
#define COLOR_OK     0x5BE37D

#define HEADER_H   64
#define MAX_LIST   24

typedef enum {
    VIEW_LIST,       /* 網路清單 */
    VIEW_PASSWORD,   /* 輸入密碼 */
    VIEW_CONNECTING, /* 等連線結果 */
} view_t;

static lv_obj_t *s_root;          /* 整個畫面（在最上層），關掉時整個刪掉 */
static lv_obj_t *s_status;        /* 標題下的狀態文字 */
static lv_obj_t *s_body;          /* 下方內容：清單、密碼輸入或連線中 */
static lv_obj_t *s_list;
static lv_obj_t *s_textarea;     /* 密碼 */
static lv_obj_t *s_ssid_ta;      /* 隱藏網路：手動輸入的網路名稱（其他時候是 NULL） */
static lv_obj_t *s_keyboard;
static lv_timer_t *s_timer;
static view_t s_view;
static bool s_auto_close;
static bool s_listed;             /* 這次掃描的結果已經列出來 */
static int s_scan_retry;          /* 掃描啟動失敗（剛斷線時常見）就隔一下再試 */
static uint32_t s_connected_at;   /* 連上的時間，顯示一下再關 */
static wifi_ap_t s_aps[MAX_LIST];
static int s_ap_count;
static char s_target[33];         /* 正在輸入密碼或連線的網路 */

static void show_list(void);

/*
 * 自動打開的畫面（例如路由器重開、存的網路暫時連不上）不暫停背景重試，連回去就自己關掉；
 * 使用者一動手（掃描、選網路）才暫停重試，連線中沒辦法掃描。
 */
static void user_took_over(void)
{
    if (!s_auto_close) return;
    s_auto_close = false;
    wifi_set_paused(true);
}
static void show_password(const char *ssid);
static void start_connect(const char *ssid, const char *pass);

/* ---------- 小工具 ---------- */

static lv_obj_t *make_text_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_height(btn, 48);
    lv_obj_set_style_pad_hor(btn, 18, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_BAR), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_center(label);
    return btn;
}

/* 訊號強度（dBm）→ 大約的百分比 */
static int rssi_percent(int rssi)
{
    const int p = (rssi + 90) * 100 / 60;   /* -90 dBm 算 0%，-30 dBm 算 100% */
    return p < 0 ? 0 : (p > 100 ? 100 : p);
}

static const char *reason_text(int reason)
{
    switch (reason) {
    case 2:     /* AUTH_EXPIRE */
    case 15:    /* 4WAY_HANDSHAKE_TIMEOUT */
    case 202:   /* AUTH_FAIL */
    case 204:   /* HANDSHAKE_TIMEOUT */
        return "Wrong password?";
    case 201:   /* NO_AP_FOUND */
    case 210:   /* NO_AP_FOUND_W_COMPATIBLE_SECURITY */
    case 211:   /* NO_AP_FOUND_IN_AUTHMODE_THRESHOLD */
    case 212:   /* NO_AP_FOUND_IN_RSSI_THRESHOLD */
        return "Network not found";
    default:
        return NULL;
    }
}

static void set_status(uint32_t color, const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    lv_label_set_text(s_status, buf);
    lv_obj_set_style_text_color(s_status, lv_color_hex(color), 0);
}

/* 依目前的 Wi-Fi 狀態更新標題下的文字 */
static void update_status(void)
{
    char ip[16], ssid[33];
    const wifi_state_t st = wifi_status(ip, sizeof(ip));
    wifi_get_ssid(ssid, sizeof(ssid));
    switch (st) {
    case WIFI_CONNECTED:
        set_status(COLOR_OK, LV_SYMBOL_OK "  Connected to %s  (https://%s)", ssid, ip);
        break;
    case WIFI_CONNECTING:
        set_status(COLOR_TEXT, "Connecting to %s...", ssid);
        break;
    case WIFI_FAILED: {
        const char *why = reason_text(wifi_last_reason());
        set_status(COLOR_ERROR, LV_SYMBOL_WARNING "  Cannot connect to %s%s%s", ssid, why ? ": " : "",
                   why ? why : "");
        break;
    }
    default:
        set_status(COLOR_TEXT, "No network saved. Choose one below.");
        break;
    }
}

/* ---------- 網路清單 ---------- */

static void forget_confirm_cb(lv_event_t *e)
{
    lv_obj_t *mbox = lv_event_get_user_data(e);
    const bool yes = lv_obj_get_user_data(lv_event_get_target(e)) != NULL;
    lv_msgbox_close(mbox);
    if (!yes || !s_root) return;
    wifi_forget();
    show_list();
    set_status(COLOR_TEXT, "Network forgotten. Choose one below.");
}

static void forget_cb(lv_event_t *e)
{
    (void)e;
    user_took_over();
    char ssid[33];
    wifi_get_ssid(ssid, sizeof(ssid));
    if (!ssid[0]) return;
    lv_obj_t *mbox = lv_msgbox_create(NULL);   /* NULL：蓋在最上層，後面變暗、點不到 */
    lv_obj_set_width(mbox, 460);
    lv_obj_t *title = lv_msgbox_add_title(mbox, "Forget this network?");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_t *text = lv_msgbox_add_text(mbox, ssid);
    lv_obj_set_style_text_font(text, font_text(), 0);
    lv_obj_t *hint = lv_msgbox_add_text(mbox, "The display disconnects and will not reconnect by itself.");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, 0);
    lv_obj_t *cancel = lv_msgbox_add_footer_button(mbox, "Cancel");
    lv_obj_set_style_text_font(cancel, &lv_font_montserrat_20, 0);
    lv_obj_set_size(cancel, 150, 48);
    lv_obj_add_event_cb(cancel, forget_confirm_cb, LV_EVENT_CLICKED, mbox);
    lv_obj_t *forget = lv_msgbox_add_footer_button(mbox, "Forget");
    lv_obj_set_style_text_font(forget, &lv_font_montserrat_20, 0);
    lv_obj_set_size(forget, 150, 48);
    lv_obj_set_style_bg_color(forget, lv_color_hex(0xB3261E), 0);
    lv_obj_set_user_data(forget, (void *)1);
    lv_obj_add_event_cb(forget, forget_confirm_cb, LV_EVENT_CLICKED, mbox);
}

/*
 * 清單最上面一列：存著的網路和「Forget」按鈕。
 * 存著的網路不在附近（掃描不到）時也忘得掉。
 */
static void add_saved_row(void)
{
    char ssid[33];
    wifi_get_ssid(ssid, sizeof(ssid));
    if (!ssid[0]) return;
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), 52);
    lv_obj_set_style_pad_hor(row, 4, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = lv_label_create(row);
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(l, font_text(), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_DIM), 0);
    lv_label_set_text_fmt(l, "Saved network: %s", ssid);
    make_text_button(row, LV_SYMBOL_TRASH "  Forget", forget_cb, NULL);
}

static void other_clicked_cb(lv_event_t *e)
{
    (void)e;
    user_took_over();
    show_password(NULL);
}

/* 清單最後一列：隱藏網路（不廣播名稱，掃描不到），手動輸入名稱 */
static void add_other_row(void)
{
    lv_obj_t *item = lv_button_create(s_list);
    lv_obj_set_size(item, lv_pct(100), 56);
    lv_obj_set_style_bg_color(item, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_border_color(item, lv_color_hex(COLOR_ITEM), 0);
    lv_obj_set_style_border_width(item, 2, 0);
    lv_obj_set_style_radius(item, 6, 0);
    lv_obj_set_style_shadow_width(item, 0, 0);
    lv_obj_set_style_pad_hor(item, 16, 0);
    lv_obj_add_event_cb(item, other_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(item);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text(l, LV_SYMBOL_PLUS "  Other network (hidden)...");
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
}

/* 清空清單：最上面是存著的網路，下面接一行灰字和「其他網路」（msg 為 NULL 就都不加） */
static void list_reset(const char *msg)
{
    lv_obj_clean(s_list);
    add_saved_row();
    if (!msg) return;
    lv_obj_t *l = lv_label_create(s_list);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_DIM), 0);
    lv_label_set_text(l, msg);
    add_other_row();
}

static void rescan(void)
{
    s_listed = false;
    s_scan_retry = 0;
    if (!wifi_scan_start()) s_scan_retry = 1;
    if (s_view == VIEW_LIST && s_list) list_reset(LV_SYMBOL_REFRESH "  Scanning...");
}

static void rescan_cb(lv_event_t *e)
{
    (void)e;
    user_took_over();
    if (s_view != VIEW_LIST) show_list();
    rescan();
}

static void close_cb(lv_event_t *e)
{
    (void)e;
    if (s_timer) lv_timer_delete(s_timer);
    s_timer = NULL;
    lv_obj_delete(s_root);
    s_root = s_status = s_body = s_list = s_textarea = s_ssid_ta = s_keyboard = NULL;
    wifi_set_paused(false);
}

static void ap_clicked_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_ap_count) return;
    user_took_over();   /* 連上後顯示結果再關 */
    if (s_aps[i].secure) {
        show_password(s_aps[i].ssid);
    } else {
        start_connect(s_aps[i].ssid, "");
    }
}

static void fill_list(void)
{
    char current[33];
    wifi_get_ssid(current, sizeof(current));
    const bool connected = wifi_status(NULL, 0) == WIFI_CONNECTED;
    if (s_ap_count == 0) {
        list_reset("No networks found. Tap " LV_SYMBOL_REFRESH " to scan again.");
        return;
    }
    list_reset(NULL);
    for (int i = 0; i < s_ap_count; i++) {
        const wifi_ap_t *ap = &s_aps[i];
        lv_obj_t *item = lv_button_create(s_list);
        lv_obj_set_size(item, lv_pct(100), 56);
        lv_obj_set_style_bg_color(item, lv_color_hex(COLOR_ITEM), 0);
        lv_obj_set_style_radius(item, 6, 0);
        lv_obj_set_style_shadow_width(item, 0, 0);
        lv_obj_set_style_pad_hor(item, 16, 0);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(item, ap_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        const bool is_current = current[0] && strcmp(current, ap->ssid) == 0;
        lv_obj_t *name = lv_label_create(item);
        lv_obj_set_flex_grow(name, 1);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(name, font_text(), 0);   /* SSID 可能是中文 */
        lv_obj_set_style_text_color(name, lv_color_hex(is_current ? COLOR_ACCENT : COLOR_TEXT), 0);
        if (is_current && connected) {
            lv_label_set_text_fmt(name, LV_SYMBOL_OK "  %s", ap->ssid);
        } else {
            lv_label_set_text(name, ap->ssid);
        }

        lv_obj_t *meta = lv_label_create(item);
        lv_obj_set_style_text_font(meta, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(meta, lv_color_hex(COLOR_DIM), 0);
        lv_label_set_text_fmt(meta, "%s" LV_SYMBOL_WIFI " %d%%", ap->secure ? "Password   " : "Open   ",
                              rssi_percent(ap->rssi));
    }
    add_other_row();
}

static void show_list(void)
{
    s_view = VIEW_LIST;
    s_textarea = s_ssid_ta = s_keyboard = NULL;
    lv_obj_clean(s_body);
    s_list = lv_obj_create(s_body);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 8, 0);
    lv_obj_set_style_pad_all(s_list, 12, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    if (s_listed) {
        fill_list();
    } else {
        list_reset(LV_SYMBOL_REFRESH "  Scanning...");
    }
    update_status();
}

/* ---------- 密碼 ---------- */

static void do_connect(void);

/* 鍵盤的 ✓／↵（READY）和 ⌨（CANCEL） */
static void password_done_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CANCEL) {
        show_list();
        return;
    }
    if (s_ssid_ta && lv_keyboard_get_textarea(s_keyboard) == s_ssid_ta) {
        /* 在名稱欄按 ↵：跳到密碼欄 */
        lv_obj_send_event(s_textarea, LV_EVENT_CLICKED, NULL);
        return;
    }
    do_connect();
}

static void do_connect(void)
{
    const char *pass = lv_textarea_get_text(s_textarea);
    const size_t n = strlen(pass);
    if (s_ssid_ta) {
        /* 隱藏網路：名稱 1–32 位元組；密碼可以空著（開放網路） */
        const size_t sn = strlen(lv_textarea_get_text(s_ssid_ta));
        if (sn == 0 || sn > 32) {
            set_status(COLOR_ERROR, "Enter the network name (up to 32 characters)");
            return;
        }
        if (n != 0 && (n < 8 || n > 63)) {
            set_status(COLOR_ERROR, "The password must be 8 to 63 characters, or empty for an open network");
            return;
        }
        strlcpy(s_target, lv_textarea_get_text(s_ssid_ta), sizeof(s_target));
    } else if (n < 8 || n > 63) {
        set_status(COLOR_ERROR, "The password must be 8 to 63 characters");
        return;
    }
    char copy[65];
    strlcpy(copy, pass, sizeof(copy));
    start_connect(s_target, copy);
}

static void connect_cb(lv_event_t *e)
{
    (void)e;
    do_connect();
}

static void cancel_cb(lv_event_t *e)
{
    (void)e;
    show_list();
}

/* 點哪個輸入框，鍵盤就打到哪裡 */
static void ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    if (s_keyboard) lv_keyboard_set_textarea(s_keyboard, ta);
    lv_obj_t *other = ta == s_textarea ? s_ssid_ta : s_textarea;
    if (other) lv_obj_remove_state(other, LV_STATE_FOCUSED);
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
}

static void show_pass_cb(lv_event_t *e)
{
    lv_obj_t *cb = lv_event_get_target(e);
    lv_textarea_set_password_mode(s_textarea, !lv_obj_has_state(cb, LV_STATE_CHECKED));
}

/* ssid 為 NULL：隱藏網路，名稱和密碼都要手動輸入 */
static void show_password(const char *ssid)
{
    s_view = VIEW_PASSWORD;
    s_list = NULL;
    s_ssid_ta = NULL;
    s_target[0] = '\0';
    if (ssid) strlcpy(s_target, ssid, sizeof(s_target));
    lv_obj_clean(s_body);

    lv_obj_t *col = lv_obj_create(s_body);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_all(col, 12, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    int32_t y = 0;
    if (ssid) {
        lv_obj_t *title = lv_label_create(col);
        lv_obj_set_style_text_font(title, font_text(), 0);
        lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), 0);
        lv_label_set_text_fmt(title, "Password for %s", ssid);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);
        y = 34;
    } else {
        s_ssid_ta = lv_textarea_create(col);
        lv_textarea_set_one_line(s_ssid_ta, true);
        lv_textarea_set_max_length(s_ssid_ta, 32);
        lv_textarea_set_placeholder_text(s_ssid_ta, "Network name (SSID)");
        lv_obj_set_style_text_font(s_ssid_ta, &lv_font_montserrat_20, 0);
        lv_obj_set_width(s_ssid_ta, 360);
        lv_obj_align(s_ssid_ta, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_add_event_cb(s_ssid_ta, ta_focus_cb, LV_EVENT_CLICKED, NULL);
        y = 62;
    }

    s_textarea = lv_textarea_create(col);
    lv_textarea_set_one_line(s_textarea, true);
    lv_textarea_set_password_mode(s_textarea, true);
    lv_textarea_set_max_length(s_textarea, 63);
    lv_textarea_set_placeholder_text(s_textarea, ssid ? "Password" : "Password (empty if open)");
    lv_obj_set_style_text_font(s_textarea, &lv_font_montserrat_20, 0);
    lv_obj_set_width(s_textarea, 360);
    lv_obj_align(s_textarea, LV_ALIGN_TOP_LEFT, 0, y);
    lv_obj_add_event_cb(s_textarea, ta_focus_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *show = lv_checkbox_create(col);
    lv_checkbox_set_text(show, "Show");
    lv_obj_set_style_text_font(show, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(show, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_align_to(show, s_textarea, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    lv_obj_add_event_cb(show, show_pass_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *connect = make_text_button(col, "Connect", connect_cb, NULL);
    lv_obj_align(connect, LV_ALIGN_TOP_RIGHT, 0, ssid ? 30 : 0);
    lv_obj_t *cancel = make_text_button(col, "Cancel", cancel_cb, NULL);
    lv_obj_align_to(cancel, connect, LV_ALIGN_OUT_LEFT_MID, -10, 0);

    lv_obj_t *kb = lv_keyboard_create(col);
    s_keyboard = kb;
    lv_obj_set_size(kb, lv_pct(100), 250);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_20, 0);
    /* 鍵盤右下的 ✓ 是連線、⌨ 是取消 */
    lv_obj_add_event_cb(kb, password_done_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, password_done_cb, LV_EVENT_CANCEL, NULL);
    /* 一開始打在名稱（隱藏網路）或密碼 */
    lv_obj_send_event(s_ssid_ta ? s_ssid_ta : s_textarea, LV_EVENT_CLICKED, NULL);

    set_status(COLOR_TEXT, ssid ? "Type the password, then tap Connect"
                                : "Hidden network: type its name and password, then tap Connect");
}

/* ---------- 連線 ---------- */

static void start_connect(const char *ssid, const char *pass)
{
    s_view = VIEW_CONNECTING;
    s_list = NULL;
    s_textarea = s_ssid_ta = s_keyboard = NULL;
    s_connected_at = 0;
    strlcpy(s_target, ssid, sizeof(s_target));
    lv_obj_clean(s_body);
    lv_obj_t *spinner = lv_spinner_create(s_body);
    lv_obj_set_size(spinner, 80, 80);
    lv_obj_align(spinner, LV_ALIGN_CENTER, 0, -40);
    lv_obj_t *l = lv_label_create(s_body);
    lv_obj_set_style_text_font(l, font_text(), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text_fmt(l, "Connecting to %s...", ssid);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, 40);
    wifi_connect_to(ssid, pass);
    update_status();
}

/* ---------- 計時器：更新狀態、掃描結果、連線結果 ---------- */

static void timer_cb(lv_timer_t *t)
{
    (void)t;
    const wifi_state_t st = wifi_status(NULL, 0);

    if (s_view == VIEW_CONNECTING) {
        update_status();
        if (st == WIFI_CONNECTED) {
            /* 顯示一下「已連上」再關 */
            if (!s_connected_at) s_connected_at = lv_tick_get();
            if (lv_tick_elaps(s_connected_at) > 1500) close_cb(NULL);
        } else if (st == WIFI_FAILED || st == WIFI_NOT_CONFIGURED) {
            const char *why = reason_text(wifi_last_reason());
            show_list();
            set_status(COLOR_ERROR, LV_SYMBOL_WARNING "  Cannot connect to %s%s%s", s_target, why ? ": " : "",
                       why ? why : "");
        }
        return;
    }

    if (s_auto_close && st == WIFI_CONNECTED) {
        /* 自動打開的（例如路由器重開）：連回去了就關掉 */
        close_cb(NULL);
        return;
    }
    if (s_view == VIEW_PASSWORD) return;

    update_status();
    if (s_scan_retry && ++s_scan_retry > 3) {
        s_scan_retry = wifi_scan_start() ? 0 : 1;
    }
    bool done = false;
    const int n = wifi_scan_get(s_aps, MAX_LIST, &done);
    if (done && !s_listed && !s_scan_retry) {
        s_ap_count = n;
        s_listed = true;
        fill_list();
    }
}

/* ---------- 打開 ---------- */

void ui_wifi_open(bool auto_close)
{
    if (s_root) return;
    s_auto_close = auto_close;
    s_listed = false;
    s_ap_count = 0;
    wifi_set_paused(!auto_close);

    s_root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);   /* 不讓點擊穿到下面的地圖 */
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *header = lv_obj_create(s_root);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, BOARD_LCD_H_RES, HEADER_H);
    lv_obj_set_style_bg_color(header, lv_color_hex(COLOR_BAR), 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(header);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_ACCENT), 0);
    lv_label_set_text(title, LV_SYMBOL_WIFI "  Wi-Fi");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 14, 8);

    s_status = lv_label_create(header);
    lv_obj_set_width(s_status, BOARD_LCD_H_RES - 260);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_status, font_text(), 0);
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_LEFT, 14, -6);

    lv_obj_t *close = make_text_button(header, LV_SYMBOL_CLOSE, close_cb, NULL);
    lv_obj_align(close, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_t *scan = make_text_button(header, LV_SYMBOL_REFRESH "  Scan", rescan_cb, NULL);
    lv_obj_align_to(scan, close, LV_ALIGN_OUT_LEFT_MID, -10, 0);

    s_body = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_body);
    lv_obj_set_pos(s_body, 0, HEADER_H);
    lv_obj_set_size(s_body, BOARD_LCD_H_RES, BOARD_LCD_V_RES - HEADER_H);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    show_list();
    rescan();
    s_timer = lv_timer_create(timer_cb, 300, NULL);
}

bool ui_wifi_is_open(void)
{
    return s_root != NULL;
}
