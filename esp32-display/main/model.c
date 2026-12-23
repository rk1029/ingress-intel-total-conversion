#include "model.h"

#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "model";

static void *psram_malloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(size);
}

static void *psram_calloc(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, size);
}

void model_init(void)
{
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
}

static int32_t num_at(const cJSON *arr, int i)
{
    const cJSON *it = cJSON_GetArrayItem(arr, i);
    return cJSON_IsNumber(it) ? (int32_t)it->valuedouble : 0;
}

static const char *str_at(const cJSON *arr, int i)
{
    const cJSON *it = cJSON_GetArrayItem(arr, i);
    return cJSON_IsString(it) ? it->valuestring : "";
}

static int32_t num_of(const cJSON *obj, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(it) ? (int32_t)it->valuedouble : 0;
}

static const char *str_of(const cJSON *obj, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(it) ? it->valuestring : "";
}

static uint8_t team_of(int32_t t)
{
    return (t >= 0 && t < TEAM_COUNT) ? (uint8_t)t : TEAM_NONE;
}

static uint8_t clamp_u8(int32_t v, int32_t max)
{
    if (v < 0) return 0;
    if (v > max) return (uint8_t)max;
    return (uint8_t)v;
}

static void copy_str(char *dst, size_t size, const char *src)
{
    strlcpy(dst, src, size);
}

/*
 * ---------- 地圖的 JSON：自己解析，不建 cJSON 的樹 ----------
 * cJSON 每個數字都要一個節點（約 64 位元組），一份 200 KB 的地圖要 1.3 MB 以上；
 * 收到新地圖時舊地圖和圖磚快取還佔著 PSRAM，實測會配置失敗。這裡直接從原文讀進 model，
 * 除了 model 本身不用額外記憶體。格式固定（見 README 的傳輸協定），不認得的鍵直接跳過。
 */
/*
 * 原文從 socket 邊收邊解析：只用一塊小緩衝區（窗口），不必先把整份 body（最大 1 MB）讀進一塊連續的 PSRAM。
 * 窗口裡的資料用完時呼叫 read 補；補之前把還沒用到的部分搬到最前面。窗口結尾永遠補一個 '\0'（strtod 用）。
 * 一個 token 最長是字串裡的一個跳脫序列（\uXXXX\uXXXX）或一個數字，遠小於窗口。
 */
#define JP_WINDOW 4096

typedef struct {
    char *buf;                 /* JP_WINDOW + 1 位元組 */
    const char *p, *end;       /* 窗口裡還沒解析的部分 */
    model_read_fn read;
    void *ctx;
    bool eof;
} jp_t;

#define JP_MAX_DEPTH 32

/* 確保窗口裡至少有 need 個位元組；原文結束、讀取失敗時可能不夠，回傳 false */
static bool jp_fill(jp_t *j, size_t need)
{
    if ((size_t)(j->end - j->p) >= need) return true;
    if (j->eof) return false;
    size_t have = (size_t)(j->end - j->p);
    memmove(j->buf, j->p, have);
    while (have < need && !j->eof) {
        const int r = j->read(j->ctx, j->buf + have, JP_WINDOW - have);
        if (r <= 0) {
            j->eof = true;
            break;
        }
        have += (size_t)r;
    }
    j->buf[have] = '\0';
    j->p = j->buf;
    j->end = j->buf + have;
    return have >= need;
}

static inline bool jp_more(jp_t *j)
{
    return j->p < j->end || jp_fill(j, 1);
}

static void jp_ws(jp_t *j)
{
    while (jp_more(j) && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

/* 下一個非空白字元是 c 就吃掉 */
static bool jp_eat(jp_t *j, char c)
{
    jp_ws(j);
    if (jp_more(j) && *j->p == c) {
        j->p++;
        return true;
    }
    return false;
}

static char jp_peek(jp_t *j)
{
    jp_ws(j);
    return jp_more(j) ? *j->p : '\0';
}

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        const char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

/* 讀一個字串到 out（UTF-8，超過 size 就截斷，不切斷多位元組字元）；out 可以是 NULL（跳過） */
static bool jp_str(jp_t *j, char *out, size_t size)
{
    if (!jp_eat(j, '"')) return false;
    size_t n = 0;
    for (;;) {
        if (!jp_more(j)) return false;
        if (*j->p == '"') break;
        uint32_t cp;
        char c = *j->p++;
        if (c != '\\') {
            if (out && n + 1 < size) out[n++] = c;
            continue;
        }
        if (!jp_more(j)) return false;
        c = *j->p++;
        switch (c) {
        case 'b': cp = '\b'; break;
        case 'f': cp = '\f'; break;
        case 'n': cp = '\n'; break;
        case 'r': cp = '\r'; break;
        case 't': cp = '\t'; break;
        case 'u': {
            jp_fill(j, 10);   /* XXXX 加上可能的 \uXXXX（代理對的下半） */
            if (j->end - j->p < 4) return false;
            int v = hex4(j->p);
            if (v < 0) return false;
            j->p += 4;
            cp = (uint32_t)v;
            /* UTF-16 代理對 */
            if (cp >= 0xD800 && cp <= 0xDBFF && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                const int lo = hex4(j->p + 2);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (uint32_t)(lo - 0xDC00);
                    j->p += 6;
                }
            }
            break;
        }
        default: cp = (unsigned char)c; break;   /* \" \\ \/ */
        }
        if (!out) continue;
        char u[4];
        size_t k;
        if (cp < 0x80) {
            u[0] = (char)cp;
            k = 1;
        } else if (cp < 0x800) {
            u[0] = (char)(0xC0 | (cp >> 6));
            u[1] = (char)(0x80 | (cp & 0x3F));
            k = 2;
        } else if (cp < 0x10000) {
            u[0] = (char)(0xE0 | (cp >> 12));
            u[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u[2] = (char)(0x80 | (cp & 0x3F));
            k = 3;
        } else {
            u[0] = (char)(0xF0 | (cp >> 18));
            u[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
            u[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u[3] = (char)(0x80 | (cp & 0x3F));
            k = 4;
        }
        if (n + k < size) {
            memcpy(out + n, u, k);
            n += k;
        }
    }
    j->p++;   /* 結尾的 " */
    if (out && size) {
        /* 原文直接複製的 UTF-8 被截斷時，退回到完整字元為止 */
        if (n + 1 >= size) {
            while (n > 0 && ((unsigned char)out[n - 1] & 0xC0) == 0x80) n--;
            if (n > 0 && ((unsigned char)out[n - 1] & 0xC0) == 0xC0) n--;
        }
        out[n] = '\0';
    }
    return true;
}

static bool jp_num(jp_t *j, double *out)
{
    jp_ws(j);
    jp_fill(j, 64);   /* 一個數字一定在窗口裡；原文結尾時可能不到 64 個位元組 */
    char *e = NULL;
    const double v = strtod(j->p, &e);   /* 窗口結尾有 '\0' */
    if (!e || e == j->p || e > j->end) return false;
    j->p = e;
    *out = v;
    return true;
}

static bool jp_word(jp_t *j, const char *w, size_t n)
{
    if (!jp_fill(j, n) || memcmp(j->p, w, n) != 0) return false;
    j->p += n;
    return true;
}

static bool jp_skip_depth(jp_t *j, int depth)
{
    if (depth > JP_MAX_DEPTH) return false;
    const char c = jp_peek(j);
    if (c == '"') return jp_str(j, NULL, 0);
    if (c == '{' || c == '[') {
        const char close = c == '{' ? '}' : ']';
        j->p++;
        if (jp_eat(j, close)) return true;
        do {
            if (c == '{') {
                if (!jp_str(j, NULL, 0) || !jp_eat(j, ':')) return false;
            }
            if (!jp_skip_depth(j, depth + 1)) return false;
        } while (jp_eat(j, ','));
        return jp_eat(j, close);
    }
    if (c == 't') return jp_word(j, "true", 4);
    if (c == 'f') return jp_word(j, "false", 5);
    if (c == 'n') return jp_word(j, "null", 4);
    double d;
    return jp_num(j, &d);
}

static bool jp_skip(jp_t *j)
{
    return jp_skip_depth(j, 0);
}

static int32_t jp_int(jp_t *j, bool *ok)
{
    double d = 0;
    if (jp_peek(j) == 'n') {   /* null 當 0 */
        *ok = jp_skip(j);
        return 0;
    }
    *ok = jp_num(j, &d);
    return (int32_t)d;
}

/*
 * 讀一列 [數字或字串, ...]：第 i 個是數字時放 nums[i]，是字串且 strs[i] 不是 NULL 時放 strs[i]。
 * 不是陣列（例如 null）時跳過，回傳 false 但 *ok 仍是 true。
 */
#define ROW_MAX 8
static bool jp_row(jp_t *j, double nums[ROW_MAX], char *strs[ROW_MAX], const size_t sizes[ROW_MAX], bool *ok)
{
    for (int i = 0; i < ROW_MAX; i++) nums[i] = 0;
    for (int i = 0; i < ROW_MAX; i++) {
        if (strs && strs[i]) strs[i][0] = '\0';
    }
    if (jp_peek(j) != '[') {
        *ok = jp_skip(j);
        return false;
    }
    j->p++;
    *ok = true;
    if (jp_eat(j, ']')) return true;
    int i = 0;
    do {
        const char c = jp_peek(j);
        if (i < ROW_MAX && c == '"' && strs && strs[i]) {
            if (!jp_str(j, strs[i], sizes[i])) return (*ok = false);
        } else if (i < ROW_MAX && (c == '-' || (c >= '0' && c <= '9'))) {
            if (!jp_num(j, &nums[i])) return (*ok = false);
        } else if (!jp_skip(j)) {
            return (*ok = false);
        }
        i++;
    } while (jp_eat(j, ','));
    if (!jp_eat(j, ']')) return (*ok = false);
    return true;
}

/* 物件的每個鍵：key 已讀好，回呼負責讀值。回呼回傳 false 表示格式錯 */
typedef bool (*jp_member_fn)(jp_t *j, const char *key, void *ctx);

static bool jp_object(jp_t *j, jp_member_fn fn, void *ctx)
{
    if (!jp_eat(j, '{')) return false;
    if (jp_eat(j, '}')) return true;
    do {
        char key[24];
        if (!jp_str(j, key, sizeof(key)) || !jp_eat(j, ':')) return false;
        if (!fn(j, key, ctx)) return false;
    } while (jp_eat(j, ','));
    return jp_eat(j, '}');
}

static bool tile_member(jp_t *j, const char *key, void *ctx)
{
    tiles_source_t *src = ctx;
    bool ok = true;
    if (!strcmp(key, "url")) return jp_peek(j) == '"' ? jp_str(j, src->url, sizeof(src->url)) : jp_skip(j);
    if (!strcmp(key, "attr")) return jp_peek(j) == '"' ? jp_str(j, src->attr, sizeof(src->attr)) : jp_skip(j);
    if (!strcmp(key, "min")) {
        src->min_zoom = jp_int(j, &ok);
        return ok;
    }
    if (!strcmp(key, "max")) {
        src->max_zoom = jp_int(j, &ok);
        return ok;
    }
    return jp_skip(j);
}

/* 網址不是 http(s) 就清空；補上縮放範圍的預設值 */
static void check_tile_source(tiles_source_t *src)
{
    if (strncmp(src->url, "https://", 8) != 0 && strncmp(src->url, "http://", 7) != 0) {
        memset(src, 0, sizeof(*src));
        return;
    }
    if (src->max_zoom < 0) src->max_zoom = 18;
    if (src->min_zoom < 0) src->min_zoom = 0;
    if (src->max_zoom > 22) src->max_zoom = 22;
    if (src->max_zoom < src->min_zoom) src->max_zoom = src->min_zoom;
}

static bool parse_tile_source(jp_t *j, tiles_source_t *src)
{
    memset(src, 0, sizeof(*src));
    if (jp_peek(j) != '{') return jp_skip(j);
    src->max_zoom = -1;
    if (!jp_object(j, tile_member, src)) return false;
    check_tile_source(src);
    return true;
}

typedef struct {
    model_map_t *m;
    tiles_source_t *fallback;
} tiles_ctx_t;

static bool tiles_member(jp_t *j, const char *key, void *ctx)
{
    tiles_ctx_t *t = ctx;
    if (!strcmp(key, "fallback")) return parse_tile_source(j, t->fallback);
    return tile_member(j, key, &t->m->tiles);
}

typedef struct {
    model_map_t *m;
    int32_t version;
    bool has_version;
    bool has_view;
    double cx, cy;              /* IITC 中心的世界像素座標（view 讀完才知道） */
    size_t cap_p, cap_l, cap_f; /* 三個陣列目前配置的筆數 */
    size_t hint_p, hint_l, hint_f; /* plugin 0.4.1 起先送 "counts"：第一次就配剛好的大小，不用一路加倍 */
    model_oom_fn on_oom;
    bool oom_tried;             /* on_oom 只叫一次 */
    const char *err;            /* 失敗原因，NULL 表示格式錯（invalid JSON） */
} map_ctx_t;

/* PSRAM 不夠時先請呼叫端讓出記憶體（例如圖磚快取），再試一次 */
static void *map_realloc(map_ctx_t *c, void *old, size_t size)
{
    void *p = heap_caps_realloc(old, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p && c->on_oom && !c->oom_tried) {
        c->oom_tried = true;
        ESP_LOGW(TAG, "map parse out of memory (%u bytes, largest free %u): freeing memory",
                 (unsigned)size, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        c->on_oom();
        p = heap_caps_realloc(old, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!p) c->err = "out of memory";
    return p;
}

/*
 * 陣列還不知道有幾筆（邊收邊解析），滿了就加倍。*cap 和 *arr 只在成功時更新。
 * 用完後 shrink_array 把多配的還回去。
 */
/*
 * 陣列不夠時加大。有 counts 時第一次就配那麼多；沒有（舊版 plugin）就從 64 筆開始加倍。
 * 加倍時每次換一塊新的、舊的放掉，留下一串大小不一的空洞，PSRAM 會越來越碎。
 */
static bool grow_array(map_ctx_t *c, void **arr, size_t *cap, size_t count, size_t elem, size_t max, size_t hint)
{
    if (count < *cap) return true;
    size_t ncap = *cap ? *cap * 2 : (hint ? hint : 64);
    if (ncap > max) ncap = max;
    void *p = map_realloc(c, *arr, ncap * elem);
    if (!p) return false;
    memset((char *)p + *cap * elem, 0, (ncap - *cap) * elem);
    *arr = p;
    *cap = ncap;
    return true;
}

static void shrink_array(void **arr, size_t count, size_t elem)
{
    if (!*arr) return;
    if (!count) {
        free(*arr);
        *arr = NULL;
        return;
    }
    void *p = heap_caps_realloc(*arr, count * elem, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) *arr = p;
}

static bool view_member(jp_t *j, const char *key, void *ctx)
{
    model_map_t *m = ctx;
    bool ok = true;
    if (!strcmp(key, "lat")) m->lat_e6 = jp_int(j, &ok);
    else if (!strcmp(key, "lng")) m->lng_e6 = jp_int(j, &ok);
    else if (!strcmp(key, "zoom")) m->zoom = jp_int(j, &ok);
    else ok = jp_skip(j);
    return ok;
}

/*
 * Portal 名稱的字串區：一塊 16 KB 放滿了才配下一塊，跟著地圖一起釋放。
 * 以前每個名稱一個小配置，3000 個散在 PSRAM 各處；舊地圖釋放後，新地圖的名稱把空間切得很碎。
 */
#define TITLE_CHUNK (16 * 1024)

typedef struct title_chunk {
    struct title_chunk *next;
    size_t used;
    char data[];
} title_chunk_t;

static char s_empty_title[1];

static char *store_title(map_ctx_t *c, const char *s)
{
    const size_t n = strlen(s) + 1;
    if (n == 1) return s_empty_title;
    title_chunk_t *ch = c->m->title_chunks;
    if (!ch || ch->used + n > TITLE_CHUNK) {
        title_chunk_t *nc = map_realloc(c, NULL, sizeof(*nc) + TITLE_CHUNK);
        if (!nc) return NULL;
        nc->next = ch;
        nc->used = 0;
        c->m->title_chunks = ch = nc;
    }
    char *dst = ch->data + ch->used;
    memcpy(dst, s, n);
    ch->used += n;
    return dst;
}

static bool parse_portals(jp_t *j, map_ctx_t *c)
{
    model_map_t *m = c->m;
    if (!jp_eat(j, '[')) return false;
    if (jp_eat(j, ']')) return true;
    double nums[ROW_MAX];
    char title[256];
    char guid[MODEL_GUID_LEN];
    char *strs[ROW_MAX] = {[6] = title, [7] = guid};
    const size_t sizes[ROW_MAX] = {[6] = sizeof(title), [7] = sizeof(guid)};
    do {
        bool ok;
        const bool row = jp_row(j, nums, strs, sizes, &ok);
        if (!ok) return false;
        if (!row || m->portal_count >= MODEL_MAX_PORTALS) continue;   /* 超過上限的照樣讀完、丟掉 */
        if (!grow_array(c, (void **)&m->portals, &c->cap_p, m->portal_count, sizeof(model_portal_t), MODEL_MAX_PORTALS,
                        c->hint_p)) {
            return false;
        }
        model_portal_t *p = &m->portals[m->portal_count];
        p->lat_e6 = (int32_t)nums[0];
        p->lng_e6 = (int32_t)nums[1];
        p->p = geo_project(p->lat_e6, p->lng_e6, c->cx, c->cy, m->zoom);
        p->team = team_of((int32_t)nums[2]);
        p->level = clamp_u8((int32_t)nums[3], 8);
        p->health = clamp_u8((int32_t)nums[4], 100);
        p->res_count = clamp_u8((int32_t)nums[5], 8);
        p->title = store_title(c, title);   /* title 最長 255 bytes，一定放得進一塊 */
        if (!p->title) return false;
        copy_str(p->guid, sizeof(p->guid), guid);
        m->team_portals[p->team]++;
        m->portal_count++;
    } while (jp_eat(j, ','));
    return jp_eat(j, ']');
}

static bool parse_links(jp_t *j, map_ctx_t *c)
{
    model_map_t *m = c->m;
    if (!jp_eat(j, '[')) return false;
    if (jp_eat(j, ']')) return true;
    double nums[ROW_MAX];
    do {
        bool ok;
        const bool row = jp_row(j, nums, NULL, NULL, &ok);
        if (!ok) return false;
        if (!row || m->link_count >= MODEL_MAX_LINKS) continue;
        if (!grow_array(c, (void **)&m->links, &c->cap_l, m->link_count, sizeof(model_link_t), MODEL_MAX_LINKS, c->hint_l)) {
            return false;
        }
        model_link_t *l = &m->links[m->link_count++];
        l->a = geo_project((int32_t)nums[0], (int32_t)nums[1], c->cx, c->cy, m->zoom);
        l->b = geo_project((int32_t)nums[2], (int32_t)nums[3], c->cx, c->cy, m->zoom);
        l->team = team_of((int32_t)nums[4]);
    } while (jp_eat(j, ','));
    return jp_eat(j, ']');
}

static bool parse_fields(jp_t *j, map_ctx_t *c)
{
    model_map_t *m = c->m;
    if (!jp_eat(j, '[')) return false;
    if (jp_eat(j, ']')) return true;
    double nums[ROW_MAX];
    do {
        bool ok;
        const bool row = jp_row(j, nums, NULL, NULL, &ok);
        if (!ok) return false;
        if (!row || m->field_count >= MODEL_MAX_FIELDS) continue;
        if (!grow_array(c, (void **)&m->fields, &c->cap_f, m->field_count, sizeof(model_field_t), MODEL_MAX_FIELDS, c->hint_f)) {
            return false;
        }
        model_field_t *f = &m->fields[m->field_count++];
        for (int q = 0; q < 3; q++) {
            f->p[q] = geo_project((int32_t)nums[q * 2], (int32_t)nums[q * 2 + 1], c->cx, c->cy, m->zoom);
        }
        f->team = team_of((int32_t)nums[6]);
    } while (jp_eat(j, ','));
    return jp_eat(j, ']');
}

static bool counts_member(jp_t *j, const char *key, void *ctx)
{
    map_ctx_t *c = ctx;
    bool ok = true;
    const int32_t n = jp_int(j, &ok);
    const size_t v = n > 0 ? (size_t)n : 0;
    if (!strcmp(key, "portals")) c->hint_p = v;
    else if (!strcmp(key, "links")) c->hint_l = v;
    else if (!strcmp(key, "fields")) c->hint_f = v;
    return ok;
}

static bool map_member(jp_t *j, const char *key, void *ctx)
{
    map_ctx_t *c = ctx;
    model_map_t *m = c->m;
    bool ok = true;
    if (!strcmp(key, "v")) {
        c->version = jp_int(j, &ok);
        c->has_version = true;
        return ok;
    }
    if (!strcmp(key, "view")) {
        if (jp_peek(j) != '{') return jp_skip(j);
        if (!jp_object(j, view_member, m)) return false;
        if (m->zoom < 0) m->zoom = 0;
        if (m->zoom > 22) m->zoom = 22;
        geo_world_px(m->lat_e6, m->lng_e6, m->zoom, &c->cx, &c->cy);
        m->center_x = c->cx;
        m->center_y = c->cy;
        c->has_view = true;
        return true;
    }
    if (!strcmp(key, "counts")) {
        /* 只是配置的提示：數字不對也照樣解析（不夠再加倍，多的最後還回去） */
        return jp_peek(j) == '{' ? jp_object(j, counts_member, c) : jp_skip(j);
    }
    if (!strcmp(key, "selected")) {
        return jp_peek(j) == '"' ? jp_str(j, m->selected, sizeof(m->selected)) : jp_skip(j);
    }
    if (!strcmp(key, "tiles")) {
        if (jp_peek(j) != '{') return jp_skip(j);
        /* 先讀進 tiles 和 fallback，最後再檢查網址 */
        tiles_ctx_t t = {.m = m, .fallback = &m->tiles_fallback};
        memset(&m->tiles, 0, sizeof(m->tiles));
        m->tiles.max_zoom = -1;
        if (!jp_object(j, tiles_member, &t)) return false;
        check_tile_source(&m->tiles);
        return true;
    }
    const bool portals = !strcmp(key, "portals"), links = !strcmp(key, "links"), fields = !strcmp(key, "fields");
    if ((portals || links || fields) && jp_peek(j) == '[') {
        /* 邊收邊解析，座標要馬上投影，所以 view 必須在這三個陣列前面（plugin 就是這個順序） */
        if (!c->has_view) {
            c->err = "view must come before portals, links and fields";
            return false;
        }
        if (portals) return parse_portals(j, c);
        if (links) return parse_links(j, c);
        return parse_fields(j, c);
    }
    return jp_skip(j);
}

model_map_t *model_parse_map_stream(model_read_fn read, void *read_ctx, model_oom_fn on_oom, const char **err)
{
    *err = NULL;
    model_map_t *m = heap_caps_calloc(1, sizeof(*m), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *window = heap_caps_malloc(JP_WINDOW + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m || !window) {
        free(m);
        free(window);
        *err = "out of memory";
        return NULL;
    }
    window[0] = '\0';

    map_ctx_t c = {.m = m, .on_oom = on_oom};
    jp_t j = {.buf = window, .p = window, .end = window, .read = read, .ctx = read_ctx};
    if (jp_peek(&j) != '{') {
        *err = "body is not a JSON object";
        goto fail;
    }
    if (!jp_object(&j, map_member, &c)) {
        *err = c.err ? c.err : "invalid JSON";
        goto fail;
    }
    if (!c.has_version || c.version != MODEL_PROTOCOL_VERSION) {
        *err = "unsupported protocol version";
        goto fail;
    }
    if (!c.has_view) {
        geo_world_px(m->lat_e6, m->lng_e6, m->zoom, &c.cx, &c.cy);
        m->center_x = c.cx;
        m->center_y = c.cy;
    }
    free(window);

    /* 加倍配置多出來的還回去 */
    shrink_array((void **)&m->portals, m->portal_count, sizeof(model_portal_t));
    shrink_array((void **)&m->links, m->link_count, sizeof(model_link_t));
    shrink_array((void **)&m->fields, m->field_count, sizeof(model_field_t));

    ESP_LOGI(TAG, "map z%d: %u portals, %u links, %u fields", m->zoom, (unsigned)m->portal_count,
             (unsigned)m->link_count, (unsigned)m->field_count);
    return m;

fail:
    if (*err && !strcmp(*err, "out of memory")) ESP_LOGE(TAG, "out of memory while parsing map");
    free(window);
    model_free_map(m);
    return NULL;
}

typedef struct {
    const char *p, *end;
} mem_reader_t;

static int mem_read(void *ctx, char *dst, size_t n)
{
    mem_reader_t *r = ctx;
    const size_t left = (size_t)(r->end - r->p);
    if (n > left) n = left;
    memcpy(dst, r->p, n);
    r->p += n;
    return (int)n;
}

model_map_t *model_parse_map(const char *json, size_t len, const char **err)
{
    mem_reader_t r = {.p = json, .end = json + len};
    return model_parse_map_stream(mem_read, &r, NULL, err);
}

void model_free_map(model_map_t *m)
{
    if (!m) return;
    for (title_chunk_t *ch = m->title_chunks; ch;) {
        title_chunk_t *next = ch->next;
        free(ch);
        ch = next;
    }
    free(m->portals);
    free(m->links);
    free(m->fields);
    free(m);
}

static bool check_version(const cJSON *root, const char **err)
{
    if (!cJSON_IsObject(root)) {
        *err = "body is not a JSON object";
        return false;
    }
    if (num_of(root, "v") != MODEL_PROTOCOL_VERSION) {
        *err = "unsupported protocol version";
        return false;
    }
    return true;
}

model_portal_detail_t *model_parse_portal(const char *json, size_t len, const char **err)
{
    *err = NULL;
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        *err = "invalid JSON";
        return NULL;
    }
    if (!check_version(root, err)) {
        cJSON_Delete(root);
        return NULL;
    }
    model_portal_detail_t *d = psram_calloc(1, sizeof(*d));
    if (!d) {
        *err = "out of memory";
        cJSON_Delete(root);
        return NULL;
    }

    copy_str(d->guid, sizeof(d->guid), str_of(root, "guid"));
    copy_str(d->title, sizeof(d->title), str_of(root, "title"));
    copy_str(d->owner, sizeof(d->owner), str_of(root, "owner"));
    d->team = team_of(num_of(root, "team"));
    d->level = clamp_u8(num_of(root, "level"), 8);
    d->health = clamp_u8(num_of(root, "health"), 100);
    d->res_count = clamp_u8(num_of(root, "resCount"), 8);
    d->lat_e6 = num_of(root, "latE6");
    d->lng_e6 = num_of(root, "lngE6");

    const cJSON *mods = cJSON_GetObjectItemCaseSensitive(root, "mods");
    for (int i = 0; i < 4 && i < cJSON_GetArraySize(mods); i++) {
        const cJSON *it = cJSON_GetArrayItem(mods, i);
        if (!cJSON_IsArray(it)) continue;
        model_mod_t *mod = &d->mods[i];
        mod->present = true;
        copy_str(mod->name, sizeof(mod->name), str_at(it, 0));
        copy_str(mod->rarity, sizeof(mod->rarity), str_at(it, 1));
        copy_str(mod->owner, sizeof(mod->owner), str_at(it, 2));
    }

    const cJSON *resos = cJSON_GetObjectItemCaseSensitive(root, "resonators");
    for (int i = 0; i < 8 && i < cJSON_GetArraySize(resos); i++) {
        const cJSON *it = cJSON_GetArrayItem(resos, i);
        if (!cJSON_IsArray(it)) continue;
        model_reso_t *r = &d->resos[i];
        r->present = true;
        r->level = clamp_u8(num_at(it, 0), 8);
        r->energy = num_at(it, 1);
        copy_str(r->owner, sizeof(r->owner), str_at(it, 2));
    }

    cJSON_Delete(root);
    return d;
}

void model_free_portal(model_portal_detail_t *d)
{
    free(d);
}
