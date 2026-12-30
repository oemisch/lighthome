// Accessory objects and HTTP event buffers are task-owned. Keep the
// internal heap available for radio drivers and flash-safe stacks.
#include "esp_heap_caps.h"
#include <hap_platform_memory.h>
void *hap_platform_memory_malloc(size_t size)
{
    return heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
}
void *hap_platform_memory_calloc(size_t count,size_t size)
{
    return heap_caps_calloc(count,size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
}
void hap_platform_memory_free(void *ptr)
{
    heap_caps_free(ptr);
}
