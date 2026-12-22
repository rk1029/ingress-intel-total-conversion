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
    strncpy(dst, src, size - 1);
    dst[size - 1] = '\0';
}

static char *dup_str(const char *s)
{
    const size_t n = strlen(s) + 1;
    char *d = psram_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

/*
 * ---------- 地圖的 JSON：自己解析，不建 cJSON 的樹 ----------
 * cJSON 每個數字都要一個節點（約 64 位元組），一份 200 KB 的地圖要 1.3 MB 以上；
 * 收到新地圖時舊地圖和圖磚快取還佔著 PSRAM，實測會配置失敗。這裡直接從原文讀進 model，
 * 除了 model 本身不用額外記憶體。格式固定（見 README 的傳輸協定），不認得的鍵直接跳過。
 */
typedef struct {
    const char *p, *end;
    bool bad;
} jp_t;

#define JP_MAX_DEPTH 32

static void jp_ws(jp_t *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

/* 下一個非空白字元是 c 就吃掉 */
static bool jp_eat(jp_t *j, char c)
{
    jp_ws(j);
    if (j->p < j->end && *j->p == c) {
        j->p++;
        return true;
    }
    return false;
}

static char jp_peek(jp_t *j)
{
    jp_ws(j);
    return j->p < j->end ? *j->p : '\0';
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
    while (j->p < j->end && *j->p != '"') {
        uint32_t cp;
        char c = *j->p++;
        if (c != '\\') {
            if (out && n + 1 < size) out[n++] = c;
            continue;
        }
        if (j->p >= j->end) return false;
        c = *j->p++;
        switch (c) {
        case 'b': cp = '\b'; break;
        case 'f': cp = '\f'; break;
        case 'n': cp = '\n'; break;
        case 'r': cp = '\r'; break;
        case 't': cp = '\t'; break;
        case 'u': {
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
    if (j->p >= j->end) return false;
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
    char *e = NULL;
    const double v = strtod(j->p, &e);   /* 原文結尾有 '\0'（server 讀 body 時補的） */
    if (!e || e == j->p || e > j->end) return false;
    j->p = e;
    *out = v;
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
    if (c == 't' && j->end - j->p >= 4 && !memcmp(j->p, "true", 4)) return (j->p += 4), true;
    if (c == 'f' && j->end - j->p >= 5 && !memcmp(j->p, "false", 5)) return (j->p += 5), true;
    if (c == 'n' && j->end - j->p >= 4 && !memcmp(j->p, "null", 4)) return (j->p += 4), true;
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

/* 陣列有幾個元素（不解析內容） */
static bool jp_count(jp_t *j, size_t *count)
{
    *count = 0;
    if (!jp_eat(j, '[')) return false;
    if (jp_eat(j, ']')) return true;
    do {
        if (!jp_skip(j)) return false;
        (*count)++;
    } while (jp_eat(j, ','));
    return jp_eat(j, ']');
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

static bool parse_tile_source(jp_t *j, tiles_source_t *src)
{
    memset(src, 0, sizeof(*src));
    if (jp_peek(j) != '{') return jp_skip(j);
    src->max_zoom = -1;
    if (!jp_object(j, tile_member, src)) return false;
    if (strncmp(src->url, "https://", 8) != 0 && strncmp(src->url, "http://", 7) != 0) {
        memset(src, 0, sizeof(*src));
        return true;
    }
    if (src->max_zoom < 0) src->max_zoom = 18;
    if (src->min_zoom < 0) src->min_zoom = 0;
    if (src->max_zoom > 22) src->max_zoom = 22;
    if (src->max_zoom < src->min_zoom) src->max_zoom = src->min_zoom;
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
    const char *portals, *links, *fields;   /* 陣列在原文裡的位置（第二遍才解析） */
    size_t np, nl, nf;
} map_ctx_t;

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

static bool map_member(jp_t *j, const char *key, void *ctx)
{
    map_ctx_t *c = ctx;
    bool ok = true;
    if (!strcmp(key, "v")) {
        c->version = jp_int(j, &ok);
        c->has_version = true;
        return ok;
    }
    if (!strcmp(key, "view")) return jp_peek(j) == '{' ? jp_object(j, view_member, c->m) : jp_skip(j);
    if (!strcmp(key, "selected")) {
        return jp_peek(j) == '"' ? jp_str(j, c->m->selected, sizeof(c->m->selected)) : jp_skip(j);
    }
    if (!strcmp(key, "tiles")) {
        if (jp_peek(j) != '{') return jp_skip(j);
        /* 先讀進 tiles 和 fallback，最後再檢查網址 */
        tiles_ctx_t t = {.m = c->m, .fallback = &c->m->tiles_fallback};
        memset(&c->m->tiles, 0, sizeof(c->m->tiles));
        c->m->tiles.max_zoom = -1;
        if (!jp_object(j, tiles_member, &t)) return false;
        tiles_source_t *src = &c->m->tiles;
        if (strncmp(src->url, "https://", 8) != 0 && strncmp(src->url, "http://", 7) != 0) {
            memset(src, 0, sizeof(*src));
        } else {
            if (src->max_zoom < 0) src->max_zoom = 18;
            if (src->min_zoom < 0) src->min_zoom = 0;
            if (src->max_zoom > 22) src->max_zoom = 22;
            if (src->max_zoom < src->min_zoom) src->max_zoom = src->min_zoom;
        }
        return true;
    }
    const char **pos = NULL;
    size_t *count = NULL;
    if (!strcmp(key, "portals")) pos = &c->portals, count = &c->np;
    else if (!strcmp(key, "links")) pos = &c->links, count = &c->nl;
    else if (!strcmp(key, "fields")) pos = &c->fields, count = &c->nf;
    if (pos && jp_peek(j) == '[') {
        *pos = j->p;
        return jp_count(j, count);
    }
    return jp_skip(j);
}

static size_t clamp_n(size_t n, size_t max)
{
    return n > max ? max : n;
}

model_map_t *model_parse_map(const char *json, size_t len, const char **err)
{
    *err = NULL;
    model_map_t *m = psram_calloc(1, sizeof(*m));
    if (!m) {
        *err = "out of memory";
        return NULL;
    }

    /* 第一遍：view、tiles 等小欄位，並記下三個大陣列的位置和長度 */
    map_ctx_t c = {.m = m};
    jp_t j = {.p = json, .end = json + len};
    if (jp_peek(&j) != '{') {
        *err = "body is not a JSON object";
        goto fail;
    }
    if (!jp_object(&j, map_member, &c)) {
        *err = "invalid JSON";
        goto fail;
    }
    if (!c.has_version || c.version != MODEL_PROTOCOL_VERSION) {
        *err = "unsupported protocol version";
        goto fail;
    }
    if (m->zoom < 0) m->zoom = 0;
    if (m->zoom > 22) m->zoom = 22;

    double cx, cy;
    geo_world_px(m->lat_e6, m->lng_e6, m->zoom, &cx, &cy);
    m->center_x = cx;
    m->center_y = cy;

    double nums[ROW_MAX];
    bool ok;

    /* 第二遍：三個大陣列 */
    const size_t np = clamp_n(c.np, MODEL_MAX_PORTALS);
    if (np) {
        m->portals = psram_calloc(np, sizeof(model_portal_t));
        if (!m->portals) goto oom;
        char title[256];
        char guid[MODEL_GUID_LEN];
        char *strs[ROW_MAX] = {[6] = title, [7] = guid};
        const size_t sizes[ROW_MAX] = {[6] = sizeof(title), [7] = sizeof(guid)};
        j = (jp_t){.p = c.portals, .end = json + len};
        jp_eat(&j, '[');
        for (size_t k = 0; k < c.np && m->portal_count < np; k++) {
            if (k && !jp_eat(&j, ',')) goto bad;
            const bool row = jp_row(&j, nums, strs, sizes, &ok);
            if (!ok) goto bad;
            if (!row) continue;
            model_portal_t *p = &m->portals[m->portal_count];
            p->lat_e6 = (int32_t)nums[0];
            p->lng_e6 = (int32_t)nums[1];
            p->p = geo_project(p->lat_e6, p->lng_e6, cx, cy, m->zoom);
            p->team = team_of((int32_t)nums[2]);
            p->level = clamp_u8((int32_t)nums[3], 8);
            p->health = clamp_u8((int32_t)nums[4], 100);
            p->res_count = clamp_u8((int32_t)nums[5], 8);
            /* portal_count 邊解析邊加：中途 oom 時 model_free_map 只釋放已經配置的 title */
            p->title = dup_str(title);
            if (!p->title) goto oom;
            copy_str(p->guid, sizeof(p->guid), guid);
            m->team_portals[p->team]++;
            m->portal_count++;
        }
    }

    const size_t nl = clamp_n(c.nl, MODEL_MAX_LINKS);
    if (nl) {
        m->links = psram_calloc(nl, sizeof(model_link_t));
        if (!m->links) goto oom;
        j = (jp_t){.p = c.links, .end = json + len};
        jp_eat(&j, '[');
        for (size_t k = 0; k < c.nl && m->link_count < nl; k++) {
            if (k && !jp_eat(&j, ',')) goto bad;
            const bool row = jp_row(&j, nums, NULL, NULL, &ok);
            if (!ok) goto bad;
            if (!row) continue;
            model_link_t *l = &m->links[m->link_count++];
            l->a = geo_project((int32_t)nums[0], (int32_t)nums[1], cx, cy, m->zoom);
            l->b = geo_project((int32_t)nums[2], (int32_t)nums[3], cx, cy, m->zoom);
            l->team = team_of((int32_t)nums[4]);
        }
    }

    const size_t nf = clamp_n(c.nf, MODEL_MAX_FIELDS);
    if (nf) {
        m->fields = psram_calloc(nf, sizeof(model_field_t));
        if (!m->fields) goto oom;
        j = (jp_t){.p = c.fields, .end = json + len};
        jp_eat(&j, '[');
        for (size_t k = 0; k < c.nf && m->field_count < nf; k++) {
            if (k && !jp_eat(&j, ',')) goto bad;
            const bool row = jp_row(&j, nums, NULL, NULL, &ok);
            if (!ok) goto bad;
            if (!row) continue;
            model_field_t *f = &m->fields[m->field_count++];
            for (int q = 0; q < 3; q++) {
                f->p[q] = geo_project((int32_t)nums[q * 2], (int32_t)nums[q * 2 + 1], cx, cy, m->zoom);
            }
            f->team = team_of((int32_t)nums[6]);
        }
    }

    ESP_LOGI(TAG, "map z%d: %u portals, %u links, %u fields", m->zoom, (unsigned)m->portal_count,
             (unsigned)m->link_count, (unsigned)m->field_count);
    return m;

bad:
    *err = "invalid JSON";
    goto fail;
oom:
    ESP_LOGE(TAG, "out of memory while parsing map");
    *err = "out of memory";
fail:
    model_free_map(m);
    return NULL;
}

void model_free_map(model_map_t *m)
{
    if (!m) return;
    if (m->portals) {
        /* 中途 oom 只會發生在配置 title 時，那一筆還沒算進 portal_count，也沒有東西要釋放 */
        for (size_t i = 0; i < m->portal_count; i++) free(m->portals[i].title);
        free(m->portals);
    }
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
