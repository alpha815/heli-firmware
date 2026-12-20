/**
 * lv_mem_psram.c
 * LVGL heap (LV_STDLIB_CUSTOM) preferring PSRAM, internal RAM only as fallback. Plain malloc()
 * would put every allocation <= 4 KB (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL) in internal RAM and
 * exhaust it (abort() in lock_init_generic). Draw buffers are allocated by lv_port.cpp.
 **/
#include "lvgl.h"

#if LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM
#include "esp_heap_caps.h"

#define LV_HEAP_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define LV_HEAP_CAPS_FALLBACK (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

void lv_mem_init(void) {}
void lv_mem_deinit(void) {}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL;
}
void lv_mem_remove_pool(lv_mem_pool_t pool) { LV_UNUSED(pool); }

void *lv_malloc_core(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, LV_HEAP_CAPS, LV_HEAP_CAPS_FALLBACK);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    return heap_caps_realloc_prefer(p, new_size, 2, LV_HEAP_CAPS, LV_HEAP_CAPS_FALLBACK);
}

void lv_free_core(void *p) { heap_caps_free(p); }

void lv_mem_monitor_core(lv_mem_monitor_t *mon)
{
    multi_heap_info_t i;
    heap_caps_get_info(&i, LV_HEAP_CAPS);
    mon->total_size = i.total_free_bytes + i.total_allocated_bytes;
    mon->free_size = i.total_free_bytes;
    mon->free_biggest_size = i.largest_free_block;
    mon->free_cnt = i.free_blocks;
    mon->max_used = mon->total_size - i.minimum_free_bytes;
    mon->used_cnt = i.allocated_blocks;
    mon->used_pct = mon->total_size ? (uint8_t)(100 - 100 * (uint64_t)i.total_free_bytes / mon->total_size) : 0;
    mon->frag_pct = i.total_free_bytes ? (uint8_t)(100 - 100 * (uint64_t)i.largest_free_block / i.total_free_bytes) : 0;
}

lv_result_t lv_mem_test_core(void)
{
    return heap_caps_check_integrity(LV_HEAP_CAPS, false) ? LV_RESULT_OK : LV_RESULT_INVALID;
}
#endif
