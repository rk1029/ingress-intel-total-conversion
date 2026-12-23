#include "server.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "cJSON.h"
#include "board.h"
#include "model.h"
#include "perf.h"
#include "tiles.h"
#include "ui.h"

static const char *TAG = "server";

/* 3000 個 portal 加名稱、3000 條 link、2000 個 field 約 400 KB，留一倍餘裕 */
#define MAX_BODY (1024 * 1024)

extern const char servercert_pem_start[] asm("_binary_servercert_pem_start");
extern const char servercert_pem_end[] asm("_binary_servercert_pem_end");
extern const char prvtkey_pem_start[] asm("_binary_prvtkey_pem_start");
extern const char prvtkey_pem_end[] asm("_binary_prvtkey_pem_end");

static volatile unsigned s_map_count;
static volatile unsigned s_portal_count;
static volatile int64_t s_last_ms = -1;

/*
 * CORS：plugin 從 https://intel.ingress.com 送過來，跨來源。
 * Access-Control-Allow-Private-Network 給 Chrome 的「公開網站 → 區網裝置」預檢用。
 */
static void add_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    add_cors(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

/** 把整個 body 讀進 PSRAM；回傳的緩衝區呼叫端要 free。 */
static char *read_body(httpd_req_t *req, size_t *out_len, const char **err)
{
    const size_t len = req->content_len;
    if (len == 0) {
        *err = "empty body";
        return NULL;
    }
    if (len > MAX_BODY) {
        *err = "body too large";
        return NULL;
    }
    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        /* 很大的地圖：先讓出圖磚快取再試一次 */
        ESP_LOGW(TAG, "no %u bytes for body (largest free %u)", (unsigned)len + 1,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        ui_free_tile_memory();
        buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!buf) {
        ESP_LOGE(TAG, "still no %u bytes for body (largest free %u)", (unsigned)len + 1,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        *err = "out of memory";
        return NULL;
    }
    size_t got = 0;
    while (got < len) {
        const int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            free(buf);
            *err = "receive failed";
            return NULL;
        }
        got += r;
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static esp_err_t options_handler(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* 地圖的 body 直接從 socket 讀給解析器，不先整份讀進記憶體 */
typedef struct {
    httpd_req_t *req;
    size_t left;      /* 還沒讀的 body 位元組 */
    bool failed;
} body_reader_t;

static int body_read(void *ctx, char *dst, size_t n)
{
    body_reader_t *r = ctx;
    if (!r->left) return 0;
    if (n > r->left) n = r->left;
    for (int tries = 0; tries < 3; tries++) {
        const int got = httpd_req_recv(r->req, dst, n);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) break;
        r->left -= (size_t)got;
        return got;
    }
    r->failed = true;
    return -1;
}

/* 解析失敗時把剩下的 body 讀掉，同一條連線的下一個請求才不會讀到殘留的資料 */
static void body_drain(body_reader_t *r)
{
    char buf[256];
    while (r->left && !r->failed) {
        if (body_read(r, buf, sizeof(buf)) <= 0) break;
    }
}

static esp_err_t map_post_handler(httpd_req_t *req)
{
    if (req->content_len == 0) return send_error(req, "400 Bad Request", "empty body");
    if (req->content_len > MAX_BODY) return send_error(req, "400 Bad Request", "body too large");

    const char *err = NULL;
    body_reader_t r = {.req = req, .left = req->content_len};
    const int64_t t0 = esp_timer_get_time();
    /* PSRAM 不夠時（新舊兩份地圖都在），解析器會先叫 ui_free_tile_memory 讓出圖磚快取再試 */
    model_map_t *m = model_parse_map_stream(body_read, &r, ui_free_tile_memory, &err);
    if (!m) {
        if (r.failed) err = "receive failed";
        body_drain(&r);
        if (r.failed) httpd_resp_set_hdr(req, "Connection", "close");
        return send_error(req, "400 Bad Request", err);
    }
    if (r.left) {
        /* JSON 結束後還有東西（例如結尾的空白）：讀掉 */
        body_drain(&r);
    }
    ESP_LOGI(TAG, "map parsed in %d ms (%u bytes, streamed)", (int)((esp_timer_get_time() - t0) / 1000),
             (unsigned)req->content_len);

    ui_set_map(m); /* UI 接手這份 model */
    s_map_count++;
    s_last_ms = esp_timer_get_time() / 1000;

    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t portal_post_handler(httpd_req_t *req)
{
    const char *err = NULL;
    size_t len = 0;
    char *body = read_body(req, &len, &err);
    if (!body) return send_error(req, "400 Bad Request", err);

    model_portal_detail_t *d = model_parse_portal(body, len, &err);
    free(body);
    if (!d) return send_error(req, "400 Bad Request", err);

    ui_set_portal(d);
    s_portal_count++;
    s_last_ms = esp_timer_get_time() / 1000;

    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t status_handler(httpd_req_t *req)
{
    char buf[512];
    const int64_t now = esp_timer_get_time() / 1000;
    unsigned tiles_cached, tiles_loaded, tiles_failed, dl_avg, dl_max, dec_avg, connects;
    tiles_stats(&tiles_cached, &tiles_loaded, &tiles_failed);
    tiles_timing(&dl_avg, &dl_max, &dec_avg, &connects);
    snprintf(buf, sizeof(buf),
             "{\"v\":%d,\"maps\":%u,\"portals\":%u,\"lastAgoMs\":%lld,\"freePsram\":%u,\"largestPsram\":%u,\"freeInternal\":%u,"
             "\"tiles\":{\"cached\":%u,\"loaded\":%u,\"failed\":%u,\"downloadAvgMs\":%u,\"downloadMaxMs\":%u,"
             "\"decodeAvgMs\":%u,\"connects\":%u},"
             "\"uptimeS\":%lld,\"resetReason\":%d}",
             MODEL_PROTOCOL_VERSION, s_map_count, s_portal_count, s_last_ms < 0 ? -1LL : (long long)(now - s_last_ms),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), tiles_cached, tiles_loaded, tiles_failed, dl_avg,
             dl_max, dec_avg, connects,
             (long long)(now / 1000), (int)esp_reset_reason());
    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

/*
 * GET /api/screenshot：目前畫面的 BMP（RGB565 BI_BITFIELDS、由上而下），約 750 KB。
 * 拿 LVGL 鎖把 framebuffer 複製到 PSRAM，再放開鎖慢慢送，不卡住畫面。
 * PSRAM 零碎、配置不到一整張時，改成每 20 行拿一次鎖複製再送（畫面在送的途中變了，截圖可能有接縫）。
 */
static esp_err_t screenshot_handler(httpd_req_t *req)
{
    const size_t w = BOARD_LCD_H_RES, h = BOARD_LCD_V_RES, size = w * h * 2;
    const size_t chunk = w * 2 * 20; /* 一次 20 行 */
    uint16_t *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    const bool whole = copy != NULL;
    if (!copy) copy = heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM);
    if (!copy) {
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    bool ok = false;
    if (lvgl_port_lock(1000)) {
        const uint16_t *fb = board_screen_fb();
        if (fb) {
            if (whole) memcpy(copy, fb, size);
            ok = true;
        }
        lvgl_port_unlock();
    }
    if (!ok) {
        free(copy);
        return send_error(req, "503 Service Unavailable", "framebuffer busy");
    }

    uint8_t hdr[66] = {0};
    const uint32_t off = sizeof(hdr), file = off + size;
    const int32_t neg_h = -(int32_t)h;
    hdr[0] = 'B';
    hdr[1] = 'M';
    memcpy(&hdr[2], &file, 4);
    memcpy(&hdr[10], &off, 4);
    const uint32_t dib = 40, comp = 3, img = size, mask_r = 0xF800, mask_g = 0x07E0, mask_b = 0x001F;
    const uint16_t planes = 1, bpp = 16;
    const uint32_t w32 = w;
    memcpy(&hdr[14], &dib, 4);
    memcpy(&hdr[18], &w32, 4);
    memcpy(&hdr[22], &neg_h, 4);
    memcpy(&hdr[26], &planes, 2);
    memcpy(&hdr[28], &bpp, 2);
    memcpy(&hdr[30], &comp, 4);
    memcpy(&hdr[34], &img, 4);
    memcpy(&hdr[54], &mask_r, 4);
    memcpy(&hdr[58], &mask_g, 4);
    memcpy(&hdr[62], &mask_b, 4);

    add_cors(req);
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr));
    for (size_t pos = 0; err == ESP_OK && pos < size; pos += chunk) {
        const size_t n = size - pos < chunk ? size - pos : chunk;
        if (whole) {
            err = httpd_resp_send_chunk(req, (const char *)copy + pos, n);
            continue;
        }
        bool got = false;
        if (lvgl_port_lock(1000)) {
            const uint8_t *fb = (const uint8_t *)board_screen_fb();
            if (fb) {
                memcpy(copy, fb + pos, n);
                got = true;
            }
            lvgl_port_unlock();
        }
        err = got ? httpd_resp_send_chunk(req, (const char *)copy, n) : ESP_FAIL;
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    free(copy);
    return err;
}

/* GET /api/bench：模擬拖曳，量重畫時間（除錯用，量測時畫面會停住幾秒） */
static esp_err_t bench_handler(httpd_req_t *req)
{
    int full_ms = 0, cache_ms = 0, drag_ms = 0, l[6] = {0}, c[6] = {0};
    if (!ui_bench(10, &full_ms, &cache_ms, &drag_ms, l, c)) {
        return send_error(req, "503 Service Unavailable", "no map yet");
    }
    char buf[640];
    snprintf(buf, sizeof(buf),
             "{\"frames\":10,\"fullMs\":%d,\"cacheRenderMs\":%d,\"dragMs\":%d,"
             "\"stripLayersMs\":{\"bg\":%d,\"tiles\":%d,\"fields\":%d,\"links\":%d,\"portals\":%d,\"labels\":%d},"
             "\"cacheLayersMs\":{\"bg\":%d,\"tiles\":%d,\"fields\":%d,\"links\":%d,\"portals\":%d,\"labels\":%d}}",
             full_ms, cache_ms, drag_ms, l[0], l[1], l[2], l[3], l[4], l[5], c[0], c[1], c[2], c[3], c[4], c[5]);
    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

/* GET /api/perf?n=30：最近 n 秒的效能紀錄 */
static esp_err_t perf_handler(httpd_req_t *req)
{
    int n = 30;
    char query[32], val[8];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "n", val, sizeof(val)) == ESP_OK) {
        n = atoi(val);
    }
    return perf_send_json(req, n);
}

/*
 * 板子上最新一次點選 Portal 的事件，plugin 每秒輪詢一次，看到 seq 變了就在 IITC 選取同一個 Portal。
 * boot 是開機時的亂數：板子重開後 seq 從 0 算起，plugin 看到 boot 變了只重新對齊、不動作。
 */
static esp_err_t selection_handler(httpd_req_t *req)
{
    static uint32_t boot;
    if (!boot) boot = esp_random() | 1;
    uint32_t seq;
    char guid[MODEL_GUID_LEN];
    int32_t lat_e6, lng_e6;
    ui_get_selection_event(&seq, guid, sizeof(guid), &lat_e6, &lng_e6);
    ui_iitc_polled();

    char buf[96 + MODEL_GUID_LEN];
    snprintf(buf, sizeof(buf),
             "{\"boot\":%" PRIu32 ",\"seq\":%" PRIu32 ",\"guid\":\"%s\",\"latE6\":%" PRId32 ",\"lngE6\":%" PRId32 "}",
             boot, seq, guid, lat_e6, lng_e6);
    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

/* IITC 選取或取消選取 Portal：{"v":1,"guid":"..."}，guid 空字串代表取消選取 */
static esp_err_t selection_post_handler(httpd_req_t *req)
{
    const char *err = NULL;
    size_t len = 0;
    char *body = read_body(req, &len, &err);
    if (!body) return send_error(req, "400 Bad Request", err);
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *guid = root ? cJSON_GetObjectItemCaseSensitive(root, "guid") : NULL;
    if (!cJSON_IsString(guid) || strlen(guid->valuestring) >= MODEL_GUID_LEN) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "guid missing");
    }
    ui_select_from_iitc(guid->valuestring);
    cJSON_Delete(root);

    add_cors(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t index_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>IITC display</title></head>"
        "<body style=\"font-family:sans-serif;background:#0e3d4e;color:#ffce00;padding:1em\">"
        "<h1>IITC display</h1>"
        "<p>This browser now trusts the display. Go back to IITC: the <b>ESP32 display</b> plugin can send the map.</p>"
        "<p>這個瀏覽器已經接受顯示器的憑證，回到 IITC 就能用 <b>ESP32 display</b> plugin 傳送地圖。</p>"
        "<p><a style=\"color:#fff\" href=\"/api/status\">/api/status</a></p>"
        "</body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, page, sizeof(page) - 1);
}

static void register_handlers(httpd_handle_t h)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/api/map", .method = HTTP_POST, .handler = map_post_handler},
        {.uri = "/api/portal", .method = HTTP_POST, .handler = portal_post_handler},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/api/selection", .method = HTTP_GET, .handler = selection_handler},
        {.uri = "/api/selection", .method = HTTP_POST, .handler = selection_post_handler},
        {.uri = "/api/screenshot", .method = HTTP_GET, .handler = screenshot_handler},
        {.uri = "/api/bench", .method = HTTP_GET, .handler = bench_handler},
        {.uri = "/api/perf", .method = HTTP_GET, .handler = perf_handler},
        {.uri = "/api/*", .method = HTTP_OPTIONS, .handler = options_handler},
        {.uri = "/", .method = HTTP_GET, .handler = index_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(h, &uris[i]);
    }
}

static void tune(httpd_config_t *c)
{
    c->uri_match_fn = httpd_uri_match_wildcard;
    c->max_uri_handlers = 12;   /* 預設 8 個，超過的會默默註冊失敗 */
    c->stack_size = 10240;          /* 地圖解析和 TLS 握手在這個任務裡做 */
    /*
     * 任務的 stack 放 PSRAM：兩個 server 各 10 KB，放內部 RAM 會吃掉約 20 KB（內部 RAM 開機後只剩三十幾 KB）。
     * 這些任務不寫 Flash（寫 Flash 時 cache 關掉，stack 在 PSRAM 的任務不能跑）；Wi-Fi 帳密由 LVGL 任務存 NVS。
     */
    c->task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    c->max_open_sockets = 3;
    c->lru_purge_enable = true;
    c->recv_wait_timeout = 15;
    c->send_wait_timeout = 15;
    /* Wi-Fi 在 Core 0；HTTP 也放 Core 0，把 Core 1 留給 LVGL 和 LCD 中斷（見 board.c 的說明） */
    c->core_id = 0;
}

void server_start(void)
{
    httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
    ssl.servercert = (const uint8_t *)servercert_pem_start;
    ssl.servercert_len = servercert_pem_end - servercert_pem_start;
    ssl.prvtkey_pem = (const uint8_t *)prvtkey_pem_start;
    ssl.prvtkey_len = prvtkey_pem_end - prvtkey_pem_start;
    tune(&ssl.httpd);

    httpd_handle_t https = NULL;
    if (httpd_ssl_start(&https, &ssl) == ESP_OK) {
        register_handlers(https);
        ESP_LOGI(TAG, "HTTPS server on port %d", ssl.port_secure);
    } else {
        ESP_LOGE(TAG, "HTTPS server failed to start");
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    tune(&cfg);
    cfg.max_open_sockets = 2;
    /* 兩個 server 的控制埠要錯開：HTTPS 用預設 +1 */
    cfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 2;
    httpd_handle_t http = NULL;
    if (httpd_start(&http, &cfg) == ESP_OK) {
        register_handlers(http);
        ESP_LOGI(TAG, "HTTP server on port %d", cfg.server_port);
    } else {
        ESP_LOGE(TAG, "HTTP server failed to start");
    }
}
