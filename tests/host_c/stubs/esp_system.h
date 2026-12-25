#pragma once
#include <stdint.h>
extern uint32_t g_fake_free_heap;
static inline uint32_t esp_get_free_heap_size(void) { return g_fake_free_heap; }
