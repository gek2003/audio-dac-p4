#pragma once
#include "esp_log.h"
#include "esp_heap_caps.h"

static inline void mem_report(const char *at)
{
    ESP_LOGI("MEMCHK", "[%s] internal=%u dma=%u dma_largest=%u psram=%u",
             at,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
