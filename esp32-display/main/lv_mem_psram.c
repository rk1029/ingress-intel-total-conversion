/*
 * LVGL 的記憶體配置（CONFIG_LV_USE_CUSTOM_MALLOC）：優先用 PSRAM。
 *
 * 用 C 函式庫的 malloc 時，16 KB 以下的配置（SPIRAM_MALLOC_ALWAYSINTERNAL）都會放內部 RAM；
 * Tiny TTF 的字形快取、物件、樣式都是小配置，地圖上的中文 Portal 名稱一多就會吃光只剩幾十 KB 的內部 RAM。
 * PSRAM 不夠時才退回內部 RAM。
 */
#include "esp_heap_caps.h"
#include "lvgl.h"
#include "stdlib/lv_mem.h"

#define PSRAM_CAPS    (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define INTERNAL_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

void lv_mem_init(void)
{
}

void lv_mem_deinit(void)
{
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    LV_UNUSED(pool);
}

void *lv_malloc_core(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, PSRAM_CAPS, INTERNAL_CAPS);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    return heap_caps_realloc_prefer(p, new_size, 2, PSRAM_CAPS, INTERNAL_CAPS);
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    LV_UNUSED(mon_p);
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}
