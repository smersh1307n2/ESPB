#pragma once
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 0xff
#define ESP_PARTITION_MMAP_DATA 0
typedef int esp_partition_type_t;
typedef int esp_partition_subtype_t;
typedef int esp_partition_mmap_memory_t;
typedef uint32_t esp_partition_mmap_handle_t;
typedef struct esp_partition_t {
    const char *label;
    uint32_t address;
    uint32_t size;
    uint8_t *storage;
} esp_partition_t;
const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label);
esp_err_t esp_partition_read(const esp_partition_t *part, size_t off, void *dst, size_t sz);
esp_err_t esp_partition_write(const esp_partition_t *part, size_t off, const void *src, size_t sz);
esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t off, size_t sz);
esp_err_t esp_partition_mmap(const esp_partition_t *part, size_t off, size_t sz,
                             esp_partition_mmap_memory_t mem, const void **out_ptr,
                             esp_partition_mmap_handle_t *out_handle);
void esp_partition_munmap(esp_partition_mmap_handle_t handle);
