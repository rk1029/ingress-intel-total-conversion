#include "perf.h"

#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "perf";

#define HISTORY   120
#define MAX_TASKS 40
#define TOP_TASKS 4

typedef struct {
    uint32_t t;                  /* 開機後第幾秒 */
    uint8_t cpu[2];              /* 兩顆核心的使用率 % */
    bool pressed;                /* 這一秒內手指有按在地圖上 */
    uint16_t moves;              /* 觸控移動事件數 */
    uint16_t frames;             /* 重畫完成幾次 */
    uint16_t frame_avg_ms, frame_max_ms;
    uint16_t reads, touched;     /* 觸控讀取次數、其中讀到手指的次數 */
    uint16_t read_gap_ms;        /* 兩次觸控讀取之間最長隔多久 */
    uint16_t scrolls, scroll_ms; /* 拖曳平移快取的次數、總時間 */
    uint32_t free_internal, min_internal, free_psram;
    char top_name[TOP_TASKS][12];
    uint8_t top_pct[TOP_TASKS];  /* 佔一顆核心的 % */
    uint8_t top_core[TOP_TASKS];
} sample_t;

static sample_t *s_hist;
static int s_head, s_count;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* 這一秒的累計（LVGL 任務寫、取樣任務讀） */
static uint32_t s_frames, s_frame_sum_us, s_frame_max_us, s_moves;
static bool s_pressed_now, s_pressed_any;
static uint32_t s_reads, s_touched, s_gap_max_us, s_scrolls, s_scroll_us;
static int64_t s_last_read_us;

void perf_touch_read(bool touched)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    s_reads++;
    if (touched) s_touched++;
    if (s_last_read_us) {
        const uint32_t gap = (uint32_t)(now - s_last_read_us);
        if (gap > s_gap_max_us) s_gap_max_us = gap;
    }
    s_last_read_us = now;
    portEXIT_CRITICAL(&s_mux);
}

void perf_scroll(uint32_t us)
{
    portENTER_CRITICAL(&s_mux);
    s_scrolls++;
    s_scroll_us += us;
    portEXIT_CRITICAL(&s_mux);
}

void perf_frame(uint32_t us)
{
    portENTER_CRITICAL(&s_mux);
    s_frames++;
    s_frame_sum_us += us;
    if (us > s_frame_max_us) s_frame_max_us = us;
    portEXIT_CRITICAL(&s_mux);
}

void perf_move(void)
{
    portENTER_CRITICAL(&s_mux);
    s_moves++;
    portEXIT_CRITICAL(&s_mux);
}

void perf_set_pressed(bool pressed)
{
    portENTER_CRITICAL(&s_mux);
    s_pressed_now = pressed;
    if (pressed) s_pressed_any = true;
    portEXIT_CRITICAL(&s_mux);
}

typedef struct {
    TaskHandle_t handle;
    configRUN_TIME_COUNTER_TYPE runtime;
} prev_t;

static void perf_task(void *arg)
{
    (void)arg;
    TaskStatus_t *tasks = heap_caps_malloc(sizeof(TaskStatus_t) * MAX_TASKS, MALLOC_CAP_SPIRAM);
    prev_t *prev = heap_caps_calloc(MAX_TASKS, sizeof(prev_t), MALLOC_CAP_SPIRAM);
    if (!tasks || !prev) {
        ESP_LOGE(TAG, "out of memory");
        vTaskDelete(NULL);
        return;
    }
    int prev_n = 0;
    int64_t prev_us = esp_timer_get_time();
    TickType_t wake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000));
        const int64_t now_us = esp_timer_get_time();
        const double elapsed = (double)(now_us - prev_us);
        prev_us = now_us;
        const int n = (int)uxTaskGetSystemState(tasks, MAX_TASKS, NULL);

        sample_t s = {.t = (uint32_t)(now_us / 1000000)};
        double idle[2] = {0, 0};
        /* 依這一秒用掉的時間挑前幾名 */
        double top_delta[TOP_TASKS] = {0};
        int top_idx[TOP_TASKS];
        for (int k = 0; k < TOP_TASKS; k++) top_idx[k] = -1;

        for (int i = 0; i < n; i++) {
            configRUN_TIME_COUNTER_TYPE before = tasks[i].ulRunTimeCounter;   /* 新任務：從 0 算起會太大，當作沒用 */
            for (int j = 0; j < prev_n; j++) {
                if (prev[j].handle == tasks[i].xHandle) {
                    before = prev[j].runtime;
                    break;
                }
            }
            const double delta = (double)(configRUN_TIME_COUNTER_TYPE)(tasks[i].ulRunTimeCounter - before);
            const char *name = tasks[i].pcTaskName;
            if (strncmp(name, "IDLE", 4) == 0) {
                const int core = name[4] == '1' ? 1 : 0;
                idle[core] += delta;
                continue;
            }
            for (int k = 0; k < TOP_TASKS; k++) {
                if (top_idx[k] < 0 || delta > top_delta[k]) {
                    for (int m = TOP_TASKS - 1; m > k; m--) {
                        top_idx[m] = top_idx[m - 1];
                        top_delta[m] = top_delta[m - 1];
                    }
                    top_idx[k] = i;
                    top_delta[k] = delta;
                    break;
                }
            }
        }
        for (int c = 0; c < 2; c++) {
            const double busy = 100.0 - idle[c] * 100.0 / elapsed;
            s.cpu[c] = (uint8_t)(busy < 0 ? 0 : busy > 100 ? 100 : busy + 0.5);
        }
        for (int k = 0; k < TOP_TASKS; k++) {
            if (top_idx[k] < 0) break;
            const TaskStatus_t *ts = &tasks[top_idx[k]];
            snprintf(s.top_name[k], sizeof(s.top_name[k]), "%s", ts->pcTaskName);
            const double pct = top_delta[k] * 100.0 / elapsed;
            s.top_pct[k] = (uint8_t)(pct > 100 ? 100 : pct + 0.5);
            s.top_core[k] = ts->xCoreID > 1 ? 9 : (uint8_t)ts->xCoreID;   /* 9 = 不綁核心 */
        }

        prev_n = n;
        for (int i = 0; i < n; i++) {
            prev[i].handle = tasks[i].xHandle;
            prev[i].runtime = tasks[i].ulRunTimeCounter;
        }

        portENTER_CRITICAL(&s_mux);
        s.frames = (uint16_t)s_frames;
        s.frame_avg_ms = s_frames ? (uint16_t)(s_frame_sum_us / s_frames / 1000) : 0;
        s.frame_max_ms = (uint16_t)(s_frame_max_us / 1000);
        s.moves = (uint16_t)s_moves;
        s.pressed = s_pressed_any || s_pressed_now;
        s.reads = (uint16_t)s_reads;
        s.touched = (uint16_t)s_touched;
        s.read_gap_ms = (uint16_t)(s_gap_max_us / 1000);
        s.scrolls = (uint16_t)s_scrolls;
        s.scroll_ms = (uint16_t)(s_scroll_us / 1000);
        s_reads = s_touched = s_gap_max_us = s_scrolls = s_scroll_us = 0;
        s_frames = s_frame_sum_us = s_frame_max_us = s_moves = 0;
        s_pressed_any = false;
        portEXIT_CRITICAL(&s_mux);

        s.free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        s.min_internal = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        s.free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

        portENTER_CRITICAL(&s_mux);
        s_hist[s_head] = s;
        s_head = (s_head + 1) % HISTORY;
        if (s_count < HISTORY) s_count++;
        portEXIT_CRITICAL(&s_mux);
    }
}

void perf_init(void)
{
    s_hist = heap_caps_calloc(HISTORY, sizeof(sample_t), MALLOC_CAP_SPIRAM);
    if (!s_hist) return;
    /* 優先權比 LVGL 高一點，忙的時候也準時取樣；每秒只跑一下 */
    xTaskCreatePinnedToCoreWithCaps(perf_task, "perf", 4096, NULL, 6, NULL, 0, MALLOC_CAP_SPIRAM);
}

esp_err_t perf_send_json(httpd_req_t *req, int n)
{
    if (!s_hist) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no perf data");
    if (n < 1) n = 1;
    if (n > HISTORY) n = HISTORY;

    /* 先複製出來，不在臨界區裡送網路（放 PSRAM：內部 RAM 很少） */
    sample_t *copy = heap_caps_malloc(sizeof(sample_t) * HISTORY, MALLOC_CAP_SPIRAM);
    if (!copy) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    int count;
    portENTER_CRITICAL(&s_mux);
    count = s_count < n ? s_count : n;
    for (int i = 0; i < count; i++) {
        copy[i] = s_hist[(s_head - count + i + HISTORY) % HISTORY];
    }
    portEXIT_CRITICAL(&s_mux);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send_chunk(req, "{\"samples\":[", HTTPD_RESP_USE_STRLEN);
    char buf[512];
    for (int i = 0; i < count && err == ESP_OK; i++) {
        const sample_t *s = &copy[i];
        int len = snprintf(buf, sizeof(buf),
                           "%s{\"t\":%lu,\"cpu\":[%u,%u],\"pressed\":%s,\"moves\":%u,\"frames\":%u,\"frameAvgMs\":%u,"
                           "\"frameMaxMs\":%u,\"reads\":%u,\"touched\":%u,\"readGapMs\":%u,\"scrolls\":%u,\"scrollMs\":%u,"
                           "\"freeInternal\":%lu,\"minInternal\":%lu,\"freePsram\":%lu,\"top\":[",
                           i ? "," : "", (unsigned long)s->t, s->cpu[0], s->cpu[1], s->pressed ? "true" : "false",
                           s->moves, s->frames, s->frame_avg_ms, s->frame_max_ms, s->reads, s->touched,
                           s->read_gap_ms, s->scrolls, s->scroll_ms, (unsigned long)s->free_internal,
                           (unsigned long)s->min_internal, (unsigned long)s->free_psram);
        for (int k = 0; k < TOP_TASKS && s->top_name[k][0] && len < (int)sizeof(buf) - 64; k++) {
            len += snprintf(buf + len, sizeof(buf) - len, "%s[\"%s\",%u,%u]", k ? "," : "", s->top_name[k],
                            s->top_pct[k], s->top_core[k]);
        }
        len += snprintf(buf + len, sizeof(buf) - len, "]}");
        err = httpd_resp_send_chunk(req, buf, len);
    }
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, "]}", HTTPD_RESP_USE_STRLEN);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    heap_caps_free(copy);
    return err;
}
