#include "tiles.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "libs/lodepng/lodepng.h"
#include "libs/tjpgd/tjpgd.h"

static const char *TAG = "tiles";

/* 800×440 的地圖最多同時看到 5×3 = 15 張（一般是 4×3）；PSRAM 還要留給拖曳快取和 field 圖層 */
#define CACHE_TILES     16
#define TILE_BYTES      (TILES_PX * TILES_PX * 2)
#define MAX_DOWNLOAD    (192 * 1024)   /* 每條連線一份；衛星圖等 JPEG 一張可到 100 KB 以上 */
#define QUEUE_LEN       24
/* 同時下載的條數：一條在等網路時，另一條可以下載或解碼 */
#define WORKERS         2
#define RETRY_FAILED_US (10 * 1000 * 1000)
/* 只下載最近兩幀還要用的圖磚；拖曳時滑過去的就不抓了 */
#define WANTED_FRAMES   2
#define JPEG_POOL       4096
/* 透明的圖磚（只有道路或文字的圖層）疊在地圖底色上 */
#define BG_R 0x0B
#define BG_G 0x1A
#define BG_B 0x26

typedef enum { T_EMPTY, T_LOADING, T_READY, T_FAILED } tile_state_t;

typedef struct {
    int z, x, y;
    uint32_t gen;
    tile_state_t state;
    uint32_t used_frame;
    int64_t failed_at;
    uint16_t *px;        /* 第一次用到時配置，之後一直留著 */
    lv_image_dsc_t dsc;
} tile_t;

typedef struct {
    int idx;
    int z, x, y;
} tile_req_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static tile_t s_tiles[CACHE_TILES];
static uint32_t s_frame;
static uint32_t s_gen;
/* [0] = IITC 的底圖，[1] = 它失敗時的替代；s_active 是目前用的那個 */
static tiles_source_t s_src[2];
static int s_active;
static unsigned s_loaded, s_failed;
static uint64_t s_dl_us_sum, s_dec_us_sum;
static uint32_t s_dl_us_max, s_connects, s_downloads;

/* 有新圖磚或換了來源，地圖要重畫。不在下載任務裡拿 LVGL 鎖：地圖很密時一次重畫要好幾秒，
 * 拿不到鎖就不會重畫，也就不會再要新的圖磚，整個停住（實測）。由 UI 的計時器來看這個旗標。 */
static bool s_dirty;

/* 每個下載任務自己的東西 */
typedef struct {
    uint8_t *dl;
    size_t dl_len;
    bool dl_overflow;
    esp_http_client_handle_t client;
    char host[96];
    uint8_t *jpeg_pool;
} worker_t;
static worker_t s_workers[WORKERS];

static bool same_key(const tile_t *t, int z, int x, int y)
{
    return t->z == z && t->x == x && t->y == y;
}

/* ---------- 給 UI 用（LVGL 任務） ---------- */

static bool same_source(const tiles_source_t *a, const tiles_source_t *b)
{
    return strcmp(a->url, b->url) == 0 && a->min_zoom == b->min_zoom && a->max_zoom == b->max_zoom &&
           strcmp(a->attr, b->attr) == 0;
}

/* 換來源：清空快取。呼叫端拿著 s_lock。下載中的圖磚由下載任務看到 gen 不同後丟掉 */
static void flush_locked(void)
{
    s_gen++;
    for (int i = 0; i < CACHE_TILES; i++) {
        if (s_tiles[i].state != T_LOADING) s_tiles[i].state = T_EMPTY;
    }
}

void tiles_set_source(const tiles_source_t *primary, const tiles_source_t *fallback)
{
    if (!s_lock) return;
    static const tiles_source_t none;
    if (!fallback) fallback = &none;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!same_source(&s_src[0], primary) || !same_source(&s_src[1], fallback)) {
        s_src[0] = *primary;
        s_src[1] = *fallback;
        s_active = 0;
        flush_locked();
        ESP_LOGI(TAG, "source %s (z%d-%d), fallback %s", primary->url[0] ? primary->url : "(none)", primary->min_zoom,
                 primary->max_zoom, fallback->url[0] ? fallback->url : "(none)");
    }
    xSemaphoreGive(s_lock);
}

void tiles_free_pixels(void)
{
    if (!s_lock) return;
    unsigned freed = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CACHE_TILES; i++) {
        tile_t *t = &s_tiles[i];
        /* 下載中的那張，下載任務正在寫它的像素，不能動 */
        if (t->state == T_LOADING || !t->px) continue;
        free(t->px);
        t->px = NULL;
        t->dsc.data = NULL;
        t->state = T_EMPTY;
        freed++;
    }
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "freed %u tiles (%u KB) for a large map", freed, freed * TILE_BYTES / 1024);
}

bool tiles_zoom_range(int *min_zoom, int *max_zoom)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const tiles_source_t *src = &s_src[s_active];
    const bool ok = src->url[0] != '\0';
    *min_zoom = src->min_zoom;
    *max_zoom = src->max_zoom;
    xSemaphoreGive(s_lock);
    return ok;
}

void tiles_attribution(char *buf, size_t size)
{
    buf[0] = '\0';
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_src[s_active].url[0]) snprintf(buf, size, "%s", s_src[s_active].attr);
    xSemaphoreGive(s_lock);
}

void tiles_frame_begin(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_frame++;
    xSemaphoreGive(s_lock);
}

const lv_image_dsc_t *tiles_get(int z, int x, int y, bool request)
{
    if (!s_lock) return NULL;
    const lv_image_dsc_t *img = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_src[s_active].url[0]) goto out;

    tile_t *found = NULL;
    for (int i = 0; i < CACHE_TILES; i++) {
        tile_t *t = &s_tiles[i];
        if (t->state != T_EMPTY && t->gen == s_gen && same_key(t, z, x, y)) {
            found = t;
            break;
        }
    }
    if (found) {
        found->used_frame = s_frame;
        if (found->state == T_READY) {
            img = &found->dsc;
            goto out;
        }
        if (found->state == T_LOADING || !request) goto out;
        if (esp_timer_get_time() - found->failed_at < RETRY_FAILED_US) goto out;
        /* 失敗很久了：再試一次，沿用這一格 */
    } else {
        if (!request) goto out;
        /* 換掉最久沒用、這一幀沒用到、也不是下載中的那一格 */
        for (int i = 0; i < CACHE_TILES; i++) {
            tile_t *t = &s_tiles[i];
            if (t->state == T_EMPTY || t->gen != s_gen) {
                found = t;   /* 空的，或屬於舊來源 */
                break;
            }
            if (t->state == T_LOADING || t->used_frame == s_frame) continue;
            if (!found || (int32_t)(t->used_frame - found->used_frame) < 0) found = t;
        }
        if (!found) goto out;
    }

    const tile_req_t req = {.idx = (int)(found - s_tiles), .z = z, .x = x, .y = y};
    found->z = z;
    found->x = x;
    found->y = y;
    found->gen = s_gen;
    found->used_frame = s_frame;
    found->state = T_LOADING;
    if (xQueueSend(s_queue, &req, 0) != pdTRUE) {
        found->state = T_EMPTY;
    }

out:
    xSemaphoreGive(s_lock);
    return img;
}


bool tiles_take_dirty(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool dirty = s_dirty;
    s_dirty = false;
    xSemaphoreGive(s_lock);
    return dirty;
}

void tiles_stats(unsigned *cached, unsigned *loaded, unsigned *failed)
{
    unsigned n = 0;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < CACHE_TILES; i++) {
            if (s_tiles[i].state == T_READY && s_tiles[i].gen == s_gen) n++;
        }
        xSemaphoreGive(s_lock);
    }
    *cached = n;
    *loaded = s_loaded;
    *failed = s_failed;
}

void tiles_timing(unsigned *dl_avg_ms, unsigned *dl_max_ms, unsigned *dec_avg_ms, unsigned *connects)
{
    *dl_avg_ms = (unsigned)(s_dl_us_sum / (s_downloads ? s_downloads : 1) / 1000);
    *dl_max_ms = s_dl_us_max / 1000;
    *dec_avg_ms = (unsigned)(s_dec_us_sum / (s_loaded ? s_loaded : 1) / 1000);
    *connects = s_connects;
}

/* ---------- 下載 ---------- */

/* 把 {z} {x} {y} {-y} {r} 換成實際值；plugin 已經先換掉 {s} 和來源自己的其他參數 */
static bool build_url(const char *tmpl, int z, int x, int y, char *out, size_t size)
{
    size_t n = 0;
    for (const char *p = tmpl; *p;) {
        char val[16] = "";
        size_t skip = 0;
        if (strncmp(p, "{s}", 3) == 0) {
            val[0] = 'a';   /* plugin 已經換成實際的子網域；這裡只是保險 */
            val[1] = '\0';
            skip = 3;
        } else if (strncmp(p, "{z}", 3) == 0) {
            snprintf(val, sizeof(val), "%d", z);
            skip = 3;
        } else if (strncmp(p, "{x}", 3) == 0) {
            snprintf(val, sizeof(val), "%d", x);
            skip = 3;
        } else if (strncmp(p, "{y}", 3) == 0) {
            snprintf(val, sizeof(val), "%d", y);
            skip = 3;
        } else if (strncmp(p, "{-y}", 4) == 0) {
            snprintf(val, sizeof(val), "%d", (1 << z) - 1 - y);
            skip = 4;
        } else if (strncmp(p, "{r}", 3) == 0) {
            skip = 3;
        }
        if (skip) {
            const size_t len = strlen(val);
            if (n + len >= size) return false;
            memcpy(out + n, val, len);
            n += len;
            p += skip;
        } else {
            if (n + 1 >= size) return false;
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return true;
}

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    worker_t *w = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (w->dl_len + evt->data_len > MAX_DOWNLOAD) {
            w->dl_overflow = true;
        } else {
            memcpy(w->dl + w->dl_len, evt->data, evt->data_len);
            w->dl_len += evt->data_len;
        }
    }
    return ESP_OK;
}

static void host_of(const char *url, char *out, size_t size)
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t n = 0;
    while (p[n] && p[n] != '/' && n + 1 < size) n++;
    memcpy(out, p, n);
    out[n] = '\0';
}

static void client_reset(worker_t *w)
{
    if (w->client) {
        esp_http_client_cleanup(w->client);
        w->client = NULL;
    }
    w->host[0] = '\0';
}

/* 下載到 w->dl。同一個主機時沿用同一條連線（keep-alive），省掉每張圖磚一次 TLS 握手。
 * Esri 會保留連線（實測一張約 115 ms）；CartoDB 對 HTTP/1.1 一律回 Connection: close，每張都重新連線（約 0.6 秒）。
 * 不要開 CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS 來加速：和 MBEDTLS_DYNAMIC_BUFFER 一起用時，
 * 關閉連線會弄壞 heap（實測 tlsf assert）。 */
/* @param[out] status HTTP 狀態碼；連線失敗時是 0 */
static bool download(worker_t *w, const char *url, int *status_out)
{
    *status_out = 0;
    char host[sizeof(w->host)];
    host_of(url, host, sizeof(host));
    if (w->client && strcmp(host, w->host) != 0) client_reset(w);

    if (!w->client) {
        const esp_http_client_config_t cfg = {
            .url = url,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = http_event,
            .timeout_ms = 10000,
            .buffer_size = 2048,
            .buffer_size_tx = 1024,
            .keep_alive_enable = true,
            .user_data = w,
            .user_agent = "IITC-display/0.2 (ESP32-S3; +https://github.com/IITC-CE/ingress-intel-total-conversion)",
        };
        w->client = esp_http_client_init(&cfg);
        if (!w->client) return false;
        s_connects++;
        strlcpy(w->host, host, sizeof(w->host));
    } else {
        esp_http_client_set_url(w->client, url);
    }

    w->dl_len = 0;
    w->dl_overflow = false;
    const esp_err_t err = esp_http_client_perform(w->client);
    const int status = err == ESP_OK ? esp_http_client_get_status_code(w->client) : 0;
    *status_out = status;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s: %s", url, esp_err_to_name(err));
        client_reset(w);
        return false;
    }
    if (status != 200 || w->dl_overflow || w->dl_len == 0) {
        ESP_LOGW(TAG, "%s: HTTP %d, %u bytes%s", url, status, (unsigned)w->dl_len, w->dl_overflow ? " (too big)" : "");
        return false;
    }
    return true;
}

/* ---------- 解碼成 RGB565 ---------- */

static inline uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static bool decode_png(const uint8_t *data, size_t len, uint16_t *out)
{
    /* LVGL 改過的 lodepng：輸出是 lv_draw_buf_t（資料是 RGBA 順序），要用 lv_draw_buf_destroy 釋放 */
    unsigned char *raw = NULL;
    unsigned w = 0, h = 0;
    const unsigned err = lodepng_decode32(&raw, &w, &h, data, len);
    lv_draw_buf_t *buf = (lv_draw_buf_t *)raw;
    if (err || !buf || w != TILES_PX || h != TILES_PX) {
        ESP_LOGW(TAG, "PNG: %s, %ux%u", err ? lodepng_error_text(err) : "ok", w, h);
        if (buf) lv_draw_buf_destroy(buf);
        return false;
    }
    for (size_t i = 0; i < TILES_PX * TILES_PX; i++) {
        const unsigned char *p = buf->data + (i / TILES_PX) * buf->header.stride + (i % TILES_PX) * 4;
        const unsigned a = p[3];
        unsigned r = p[0], g = p[1], b = p[2];
        if (a != 255) {
            r = (r * a + BG_R * (255 - a)) / 255;
            g = (g * a + BG_G * (255 - a)) / 255;
            b = (b * a + BG_B * (255 - a)) / 255;
        }
        out[i] = rgb565(r, g, b);
    }
    lv_draw_buf_destroy(buf);
    return true;
}

typedef struct {
    const uint8_t *data;
    size_t len, pos;
    uint16_t *out;
} jpeg_ctx_t;

static size_t jpeg_in(JDEC *jd, uint8_t *buf, size_t n)
{
    jpeg_ctx_t *c = jd->device;
    if (n > c->len - c->pos) n = c->len - c->pos;
    if (buf) memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

static int jpeg_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_ctx_t *c = jd->device;
    const uint8_t *p = bitmap;  /* JD_FORMAT 0：RGB888 */
    for (int y = rect->top; y <= rect->bottom; y++) {
        for (int x = rect->left; x <= rect->right; x++, p += 3) {
            if (x < TILES_PX && y < TILES_PX) c->out[y * TILES_PX + x] = rgb565(p[0], p[1], p[2]);
        }
    }
    return 1;
}

static bool decode_jpeg(worker_t *w, const uint8_t *data, size_t len, uint16_t *out)
{
    jpeg_ctx_t ctx = {.data = data, .len = len, .out = out};
    JDEC jd;
    JRESULT rc = jd_prepare(&jd, jpeg_in, w->jpeg_pool, JPEG_POOL, &ctx);
    if (rc != JDR_OK || jd.width != TILES_PX || jd.height != TILES_PX) {
        ESP_LOGW(TAG, "JPEG: prepare %d, %ux%u", rc, rc == JDR_OK ? jd.width : 0, rc == JDR_OK ? jd.height : 0);
        return false;
    }
    rc = jd_decomp(&jd, jpeg_out, 0);
    if (rc != JDR_OK) {
        ESP_LOGW(TAG, "JPEG: decomp %d", rc);
        return false;
    }
    return true;
}

static bool decode(worker_t *w, const uint8_t *data, size_t len, uint16_t *out)
{
    if (len > 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        return decode_png(data, len, out);
    }
    if (len > 4 && data[0] == 0xFF && data[1] == 0xD8) {
        return decode_jpeg(w, data, len, out);
    }
    ESP_LOGW(TAG, "not a PNG or JPEG (%u bytes, starts %02x %02x)", (unsigned)len, data[0], data[1]);
    return false;
}

/* ---------- 下載任務 ---------- */

/* 主要來源回 HTTP 錯誤（金鑰額度用完、要金鑰、被擋）：整張地圖改用替代來源。呼叫端拿著 s_lock */
static void maybe_fallback_locked(int status, int active, uint32_t gen)
{
    if (status >= 400 && active == 0 && s_active == 0 && gen == s_gen && s_src[1].url[0]) {
        s_active = 1;
        flush_locked();
        s_dirty = true;
        ESP_LOGW(TAG, "base map answered HTTP %d: switching to %s", status, s_src[1].url);
    }
}

static bool timed_download(worker_t *w, const char *url, int *status)
{
    const int64_t t0 = esp_timer_get_time();
    const bool ok = download(w, url, status);
    if (ok) {
        const uint32_t dl = (uint32_t)(esp_timer_get_time() - t0);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_downloads++;
        s_dl_us_sum += dl;
        if (dl > s_dl_us_max) s_dl_us_max = dl;
        xSemaphoreGive(s_lock);
    }
    return ok;
}


/* 配置一張圖磚的像素。開機時 16 張一次配好、連在一起；只有收超大地圖釋放過之後才會在這裡補配 */
static bool alloc_px(tile_t *t)
{
    if (t->px) return true;
    t->px = heap_caps_malloc(TILE_BYTES, MALLOC_CAP_SPIRAM);
    if (!t->px) return false;
    t->dsc = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                   .w = TILES_PX, .h = TILES_PX, .stride = TILES_PX * 2},
        .data_size = TILE_BYTES,
        .data = (const uint8_t *)t->px,
    };
    return true;
}

/* 畫面要用的圖磚：有原檔就直接解碼，沒有就下載 */
static void handle_tile(worker_t *w, const tile_req_t *req, char *url, size_t url_size)
{
    char tmpl[sizeof(s_src[0].url)];
    tile_t *t = &s_tiles[req->idx];

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool wanted = t->state == T_LOADING && same_key(t, req->z, req->x, req->y) && t->gen == s_gen &&
                        (s_frame - t->used_frame) < WANTED_FRAMES;
    const uint32_t gen = s_gen;
    const int active = s_active;
    memcpy(tmpl, s_src[active].url, sizeof(tmpl));
    if (!wanted && t->state == T_LOADING && same_key(t, req->z, req->x, req->y)) t->state = T_EMPTY;
    xSemaphoreGive(s_lock);
    if (!wanted) return;

    int status = 0;
    bool ok = alloc_px(t) && build_url(tmpl, req->z, req->x, req->y, url, url_size) && timed_download(w, url, &status);
    const int64_t t1 = esp_timer_get_time();
    ok = ok && decode(w, w->dl, w->dl_len, t->px);
    const uint32_t dec = (uint32_t)(esp_timer_get_time() - t1);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool still = t->state == T_LOADING && same_key(t, req->z, req->x, req->y) && t->gen == gen;
    if (still) {
        t->state = ok ? T_READY : T_FAILED;
        t->failed_at = ok ? 0 : esp_timer_get_time();
    }
    if (ok) {
        s_loaded++;
        s_dec_us_sum += dec;
    } else {
        s_failed++;
    }
    if (!ok) maybe_fallback_locked(status, active, gen);
    if (still && ok) s_dirty = true;
    xSemaphoreGive(s_lock);
}

static void tiles_task(void *arg)
{
    worker_t *w = arg;
    tile_req_t req;
    char url[sizeof(s_src[0].url) + 32];
    for (;;) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) == pdTRUE) handle_tile(w, &req, url, sizeof(url));
    }
}

void tiles_init(void)
{
    SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(tile_req_t));
    if (!lock || !s_queue) {
        ESP_LOGE(TAG, "out of memory: no base map");
        return;
    }
    s_lock = lock;
    /*
     * 圖磚像素（16 × 128 KB）開機時就配好：PSRAM 還沒被切碎，這 2 MB 會連在一起。
     * 以前第一次用到才配，散在第一份地圖的陣列和名稱之間，之後收地圖能用的最大連續區塊就變小。
     */
    unsigned pre = 0;
    for (int i = 0; i < CACHE_TILES; i++) pre += alloc_px(&s_tiles[i]);
    if (pre < CACHE_TILES) ESP_LOGW(TAG, "only %u of %d tile buffers at boot", pre, CACHE_TILES);
    /* 內部 RAM 很少（LCD bounce buffer 用掉大半），堆疊放 PSRAM；這些任務不寫 Flash */
    int started = 0;
    for (int i = 0; i < WORKERS; i++) {
        worker_t *w = &s_workers[i];
        w->dl = heap_caps_malloc(MAX_DOWNLOAD, MALLOC_CAP_SPIRAM);
        w->jpeg_pool = heap_caps_malloc(JPEG_POOL, MALLOC_CAP_SPIRAM);
        char name[8];
        snprintf(name, sizeof(name), "tiles%d", i);
        if (w->dl && w->jpeg_pool &&
            xTaskCreatePinnedToCoreWithCaps(tiles_task, name, 12 * 1024, w, 4, NULL, 0, MALLOC_CAP_SPIRAM) == pdPASS) {
            started++;
        }
    }
    if (!started) {
        /* s_lock 設回 NULL：其他函式都會直接返回，地圖照常顯示，只是沒有底圖 */
        s_lock = NULL;
        ESP_LOGE(TAG, "out of memory: no base map");
    }
}
