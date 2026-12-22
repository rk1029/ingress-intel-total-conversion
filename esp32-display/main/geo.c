#include "geo.h"

#include <math.h>

#define TILE_SIZE 256.0
#define MAX_LAT   85.0511287798

void geo_world_px(int32_t lat_e6, int32_t lng_e6, int zoom, double *x, double *y)
{
    double lat = lat_e6 / 1e6;
    if (lat > MAX_LAT) lat = MAX_LAT;
    if (lat < -MAX_LAT) lat = -MAX_LAT;
    const double lng = lng_e6 / 1e6;
    const double world = TILE_SIZE * ldexp(1.0, zoom);
    const double s = sin(lat * M_PI / 180.0);
    *x = (lng + 180.0) / 360.0 * world;
    *y = (0.5 - log((1.0 + s) / (1.0 - s)) / (4.0 * M_PI)) * world;
}

geo_pt_t geo_project(int32_t lat_e6, int32_t lng_e6, double center_x, double center_y, int zoom)
{
    double x, y;
    geo_world_px(lat_e6, lng_e6, zoom, &x, &y);
    return (geo_pt_t){.x = (float)(x - center_x), .y = (float)(y - center_y)};
}

enum { OUT_LEFT = 1, OUT_RIGHT = 2, OUT_TOP = 4, OUT_BOTTOM = 8 };

static int outcode(float xmin, float ymin, float xmax, float ymax, geo_pt_t p)
{
    int code = 0;
    if (p.x < xmin) code |= OUT_LEFT;
    else if (p.x > xmax) code |= OUT_RIGHT;
    if (p.y < ymin) code |= OUT_TOP;
    else if (p.y > ymax) code |= OUT_BOTTOM;
    return code;
}

bool geo_clip_line(float xmin, float ymin, float xmax, float ymax, geo_pt_t *a, geo_pt_t *b)
{
    int ca = outcode(xmin, ymin, xmax, ymax, *a);
    int cb = outcode(xmin, ymin, xmax, ymax, *b);
    for (int iter = 0; iter < 8; iter++) {
        if (!(ca | cb)) return true;
        if (ca & cb) return false;
        const int c = ca ? ca : cb;
        geo_pt_t p;
        const float dx = b->x - a->x;
        const float dy = b->y - a->y;
        if (c & OUT_TOP) {
            p.x = a->x + dx * (ymin - a->y) / dy;
            p.y = ymin;
        } else if (c & OUT_BOTTOM) {
            p.x = a->x + dx * (ymax - a->y) / dy;
            p.y = ymax;
        } else if (c & OUT_RIGHT) {
            p.y = a->y + dy * (xmax - a->x) / dx;
            p.x = xmax;
        } else {
            p.y = a->y + dy * (xmin - a->x) / dx;
            p.x = xmin;
        }
        if (c == ca) {
            *a = p;
            ca = outcode(xmin, ymin, xmax, ymax, *a);
        } else {
            *b = p;
            cb = outcode(xmin, ymin, xmax, ymax, *b);
        }
    }
    return !(ca | cb);
}

/* 以一條邊界裁多邊形。edge：0 左、1 右、2 上、3 下 */
static int clip_edge(const geo_pt_t *in, int n, geo_pt_t *out, int edge, float v)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const geo_pt_t cur = in[i];
        const geo_pt_t prev = in[(i + n - 1) % n];
        bool cur_in, prev_in;
        switch (edge) {
        case 0: cur_in = cur.x >= v; prev_in = prev.x >= v; break;
        case 1: cur_in = cur.x <= v; prev_in = prev.x <= v; break;
        case 2: cur_in = cur.y >= v; prev_in = prev.y >= v; break;
        default: cur_in = cur.y <= v; prev_in = prev.y <= v; break;
        }
        if (cur_in != prev_in) {
            geo_pt_t p;
            if (edge < 2) {
                const float t = (v - prev.x) / (cur.x - prev.x);
                p.x = v;
                p.y = prev.y + t * (cur.y - prev.y);
            } else {
                const float t = (v - prev.y) / (cur.y - prev.y);
                p.y = v;
                p.x = prev.x + t * (cur.x - prev.x);
            }
            out[m++] = p;
        }
        if (cur_in) out[m++] = cur;
    }
    return m;
}

int geo_clip_triangle(float xmin, float ymin, float xmax, float ymax, const geo_pt_t in[3], geo_pt_t out[9])
{
    /* 每過一條邊最多多一個頂點：3 → 4 → 5 → 6 → 7，陣列留 9 夠用 */
    geo_pt_t a[9], b[9];
    int n = clip_edge(in, 3, a, 0, xmin);
    n = clip_edge(a, n, b, 1, xmax);
    n = clip_edge(b, n, a, 2, ymin);
    n = clip_edge(a, n, out, 3, ymax);
    return n >= 3 ? n : 0;
}
