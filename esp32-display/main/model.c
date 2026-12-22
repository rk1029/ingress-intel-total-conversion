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

static size_t clamp_count(const cJSON *arr, size_t max)
{
    const int n = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    return n < 0 ? 0 : ((size_t)n > max ? max : (size_t)n);
}

static void parse_tile_source(const cJSON *obj, tiles_source_t *src)
{
    memset(src, 0, sizeof(*src));
    if (!cJSON_IsObject(obj)) return;
    const char *url = str_of(obj, "url");
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) return;
    copy_str(src->url, sizeof(src->url), url);
    copy_str(src->attr, sizeof(src->attr), str_of(obj, "attr"));
    src->min_zoom = num_of(obj, "min");
    src->max_zoom = cJSON_GetObjectItemCaseSensitive(obj, "max") ? num_of(obj, "max") : 18;
    if (src->min_zoom < 0) src->min_zoom = 0;
    if (src->max_zoom > 22) src->max_zoom = 22;
    if (src->max_zoom < src->min_zoom) src->max_zoom = src->min_zoom;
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

model_map_t *model_parse_map(const char *json, size_t len, const char **err)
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

    model_map_t *m = psram_calloc(1, sizeof(*m));
    if (!m) goto oom;

    const cJSON *view = cJSON_GetObjectItemCaseSensitive(root, "view");
    m->lat_e6 = num_of(view, "lat");
    m->lng_e6 = num_of(view, "lng");
    m->zoom = num_of(view, "zoom");
    if (m->zoom < 0) m->zoom = 0;
    if (m->zoom > 22) m->zoom = 22;
    copy_str(m->selected, sizeof(m->selected), str_of(root, "selected"));

    double cx, cy;
    geo_world_px(m->lat_e6, m->lng_e6, m->zoom, &cx, &cy);
    m->center_x = cx;
    m->center_y = cy;

    /* 選填：舊版 plugin 沒有 tiles，就不畫底圖 */
    const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(root, "tiles");
    if (cJSON_IsObject(tiles)) {
        parse_tile_source(tiles, &m->tiles);
        parse_tile_source(cJSON_GetObjectItemCaseSensitive(tiles, "fallback"), &m->tiles_fallback);
    }

    const cJSON *portals = cJSON_GetObjectItemCaseSensitive(root, "portals");
    const size_t np = clamp_count(portals, MODEL_MAX_PORTALS);
    if (np) {
        m->portals = psram_calloc(np, sizeof(model_portal_t));
        if (!m->portals) goto oom;
        /* portal_count 邊解析邊加：中途 oom 時 model_free_map 只釋放已經配置的 title */
        const cJSON *it;
        cJSON_ArrayForEach(it, portals) {
            if (m->portal_count >= np) break;
            if (!cJSON_IsArray(it)) continue;
            model_portal_t *p = &m->portals[m->portal_count];
            p->lat_e6 = num_at(it, 0);
            p->lng_e6 = num_at(it, 1);
            p->p = geo_project(p->lat_e6, p->lng_e6, cx, cy, m->zoom);
            p->team = team_of(num_at(it, 2));
            p->level = clamp_u8(num_at(it, 3), 8);
            p->health = clamp_u8(num_at(it, 4), 100);
            p->res_count = clamp_u8(num_at(it, 5), 8);
            p->title = dup_str(str_at(it, 6));
            if (!p->title) goto oom;
            copy_str(p->guid, sizeof(p->guid), str_at(it, 7));
            m->team_portals[p->team]++;
            m->portal_count++;
        }
    }

    const cJSON *links = cJSON_GetObjectItemCaseSensitive(root, "links");
    const size_t nl = clamp_count(links, MODEL_MAX_LINKS);
    if (nl) {
        m->links = psram_calloc(nl, sizeof(model_link_t));
        if (!m->links) goto oom;
        const cJSON *it;
        size_t i = 0;
        cJSON_ArrayForEach(it, links) {
            if (i >= nl) break;
            if (!cJSON_IsArray(it)) continue;
            model_link_t *l = &m->links[i++];
            l->a = geo_project(num_at(it, 0), num_at(it, 1), cx, cy, m->zoom);
            l->b = geo_project(num_at(it, 2), num_at(it, 3), cx, cy, m->zoom);
            l->team = team_of(num_at(it, 4));
        }
        m->link_count = i;
    }

    const cJSON *fields = cJSON_GetObjectItemCaseSensitive(root, "fields");
    const size_t nf = clamp_count(fields, MODEL_MAX_FIELDS);
    if (nf) {
        m->fields = psram_calloc(nf, sizeof(model_field_t));
        if (!m->fields) goto oom;
        const cJSON *it;
        size_t i = 0;
        cJSON_ArrayForEach(it, fields) {
            if (i >= nf) break;
            if (!cJSON_IsArray(it)) continue;
            model_field_t *f = &m->fields[i++];
            for (int k = 0; k < 3; k++) {
                f->p[k] = geo_project(num_at(it, k * 2), num_at(it, k * 2 + 1), cx, cy, m->zoom);
            }
            f->team = team_of(num_at(it, 6));
        }
        m->field_count = i;
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "map z%d: %u portals, %u links, %u fields", m->zoom, (unsigned)m->portal_count,
             (unsigned)m->link_count, (unsigned)m->field_count);
    return m;

oom:
    ESP_LOGE(TAG, "out of memory while parsing map");
    *err = "out of memory";
    cJSON_Delete(root);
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
