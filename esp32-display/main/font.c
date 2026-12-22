#include "font.h"

#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "sdkconfig.h"

static const char *TAG = "font";

#define FONT_PARTITION_SUBTYPE 0x40

static const lv_font_t *s_text = &lv_font_montserrat_16;
static const lv_font_t *s_title = &lv_font_montserrat_20;
static const lv_font_t *s_label = &lv_font_montserrat_14;
/* 地圖上同時有幾十個中文名稱，字形快取要比預設的 256 個大，拖曳時才不必每幀重算字形 */
#define LABEL_GLYPH_CACHE 768
static bool s_has_ttf;

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/*
 * 分割區裡是一個原封不動的 .ttf 檔，沒有另外存長度。從 TrueType 的表格目錄算檔案結尾：
 * 每個表格 offset + length 取最大值。只接受 TrueType 外框（0x00010000 或 'true'）：
 * Tiny TTF（stb_truetype）不支援 CFF 外框的 .otf。
 */
static size_t ttf_size(const uint8_t *head, size_t mapped, size_t part_size)
{
    const uint32_t tag = be32(head);
    if (tag != 0x00010000 && tag != 0x74727565 /* 'true' */) return 0;
    const unsigned num_tables = ((unsigned)head[4] << 8) | head[5];
    if (num_tables == 0 || 12 + num_tables * 16 > mapped) return 0;
    size_t end = 0;
    for (unsigned i = 0; i < num_tables; i++) {
        const uint8_t *rec = head + 12 + i * 16;
        const size_t e = (size_t)be32(rec + 8) + be32(rec + 12);
        if (e > end) end = e;
    }
    return end <= part_size ? end : 0;
}

void font_init(void)
{
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, FONT_PARTITION_SUBTYPE, "font");
    if (!part) {
        ESP_LOGW(TAG, "no font partition");
        return;
    }

    const void *head = NULL;
    esp_partition_mmap_handle_t h;
    const size_t head_len = 4096;
    if (esp_partition_mmap(part, 0, head_len, ESP_PARTITION_MMAP_DATA, &head, &h) != ESP_OK) return;
    const size_t size = ttf_size(head, head_len, part->size);
    esp_partition_munmap(h);
    if (size == 0) {
        ESP_LOGW(TAG, "font partition holds no TrueType font: portal names fall back to Montserrat (no CJK)");
        return;
    }

    /* 對映後不再解除：字型整個執行期間都要用 */
    const void *data = NULL;
    if (esp_partition_mmap(part, 0, size, ESP_PARTITION_MMAP_DATA, &data, &h) != ESP_OK) {
        ESP_LOGE(TAG, "mmap %u bytes of font failed", (unsigned)size);
        return;
    }

    lv_font_t *text = lv_tiny_ttf_create_data(data, size, CONFIG_IITC_FONT_SIZE);
    lv_font_t *title = lv_tiny_ttf_create_data(data, size, CONFIG_IITC_FONT_SIZE + 6);
    lv_font_t *label =
        lv_tiny_ttf_create_data_ex(data, size, CONFIG_IITC_FONT_SIZE - 3, LV_FONT_KERNING_NONE, LABEL_GLYPH_CACHE);
    if (!text || !title || !label) {
        ESP_LOGE(TAG, "Tiny TTF could not load the font");
        return;
    }
    /* TrueType 字型沒有 LV_SYMBOL_* 圖示，缺的字退回 Montserrat */
    text->fallback = &lv_font_montserrat_16;
    title->fallback = &lv_font_montserrat_20;
    label->fallback = &lv_font_montserrat_14;
    s_text = text;
    s_title = title;
    s_label = label;
    s_has_ttf = true;
    ESP_LOGI(TAG, "TrueType font loaded (%u KB)", (unsigned)(size / 1024));
}

const lv_font_t *font_text(void)
{
    return s_text;
}

const lv_font_t *font_label(void)
{
    return s_label;
}

const lv_font_t *font_title(void)
{
    return s_title;
}

bool font_has_ttf(void)
{
    return s_has_ttf;
}
