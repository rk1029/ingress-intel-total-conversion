#pragma once

/*
 * IITC plugin（plugins/esp32-display.js）送來的地圖資料。
 * 座標在解析時就投影成「相對 IITC 畫面中心、IITC 縮放等級下的像素」，畫圖時只要乘上比例、加上位移。
 * 所有陣列放 PSRAM；一份 model 建好後就不再改，UI 換新的那份再釋放舊的。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "geo.h"
#include "tiles.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MODEL_PROTOCOL_VERSION 1

/* 和 plugin 的上限一致 */
#define MODEL_MAX_PORTALS 3000
#define MODEL_MAX_LINKS   3000
#define MODEL_MAX_FIELDS  2000

#define MODEL_GUID_LEN 48

/* 同 IITC：TEAM_NONE 0、TEAM_RES 1、TEAM_ENL 2、TEAM_MAC 3 */
enum { TEAM_NONE = 0, TEAM_RES = 1, TEAM_ENL = 2, TEAM_MAC = 3, TEAM_COUNT = 4 };

typedef struct {
    geo_pt_t p;
    uint8_t team;
    uint8_t level;
    uint8_t health;
    uint8_t res_count;
    int32_t lat_e6;
    int32_t lng_e6;
    char *title;  /* 可能是空字串（IITC 還沒載入名稱） */
    int16_t label_w, label_h;  /* 名稱在地圖上的大小；0 = 還沒量過（UI 第一次畫時才量） */
    char guid[MODEL_GUID_LEN];
} model_portal_t;

typedef struct {
    geo_pt_t a, b;
    uint8_t team;
} model_link_t;

typedef struct {
    geo_pt_t p[3];
    uint8_t team;
} model_field_t;

typedef struct {
    int32_t lat_e6, lng_e6;
    int zoom;
    /* IITC 可視範圍，投影後（相對中心的像素） */
    float min_x, min_y, max_x, max_y;
    char selected[MODEL_GUID_LEN];
    /* IITC 中心點在縮放等級 zoom 的世界像素座標（畫底圖圖磚用） */
    double center_x, center_y;

    /* 底圖圖磚來源（plugin 的 "tiles" 和 "tiles.fallback"；沒有時 url 是空字串） */
    tiles_source_t tiles;
    tiles_source_t tiles_fallback;

    model_portal_t *portals;
    size_t portal_count;
    model_link_t *links;
    size_t link_count;
    model_field_t *fields;
    size_t field_count;
    size_t team_portals[TEAM_COUNT];
    /* Portal 名稱集中放在幾塊 16 KB 的字串區（不是每個名稱一個小配置），減少 PSRAM 碎片 */
    void *title_chunks;
} model_map_t;

typedef struct {
    char name[40];
    char rarity[20];
    char owner[40];
    bool present;
} model_mod_t;

typedef struct {
    uint8_t level;
    int32_t energy;
    char owner[40];
    bool present;
} model_reso_t;

typedef struct {
    char guid[MODEL_GUID_LEN];
    char title[160];
    char owner[40];
    uint8_t team;
    uint8_t level;
    uint8_t health;
    uint8_t res_count;
    int32_t lat_e6, lng_e6;
    model_mod_t mods[4];
    model_reso_t resos[8];
} model_portal_detail_t;

/** 讓 cJSON 改用 PSRAM（一份地圖可能有好幾萬個 JSON 節點）。開機呼叫一次。 */
void model_init(void);

/**
 * 解析 POST /api/map 的內容。
 * @param[out] err 失敗原因（給 HTTP 回應用）
 * @return 新的 model，失敗時 NULL
 */
model_map_t *model_parse_map(const char *json, size_t len, const char **err);

/**
 * 從串流讀地圖，邊收邊解析（不用先把整份 body 讀進記憶體）。view 必須在 portals、links、fields 前面。
 * @param read    讀最多 n 個位元組到 dst，回傳讀到的位元組數；0 = 結束，負數 = 失敗
 * @param on_oom  PSRAM 不夠時呼叫一次（讓出圖磚快取等），之後再試一次；可以是 NULL
 */
typedef int (*model_read_fn)(void *ctx, char *dst, size_t n);
typedef void (*model_oom_fn)(void);
model_map_t *model_parse_map_stream(model_read_fn read, void *read_ctx, model_oom_fn on_oom, const char **err);
void model_free_map(model_map_t *m);

/** 解析 POST /api/portal。 */
model_portal_detail_t *model_parse_portal(const char *json, size_t len, const char **err);
void model_free_portal(model_portal_detail_t *d);

#ifdef __cplusplus
}
#endif
