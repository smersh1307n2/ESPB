/*
 * espb component
 * Copyright (C) 2025 Smersh
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "espb_exec_memory.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include <string.h>

static const char *TAG = "espb_exec_mem";

/*
 * Registry of live executable allocations. esp_ptr_in_iram()/esp_ptr_executable()
 * reject memory the EXEC heap legitimately serves (ESP32 DIRAM instruction-bus
 * alias pools), so ownership is tracked here instead of re-derived from SOC
 * address windows.
 */
#define ESPB_EXEC_TRACK_MAX 256

typedef struct
{
    uintptr_t start;
    uintptr_t end;
} espb_exec_track_t;

static espb_exec_track_t s_exec_tracks[ESPB_EXEC_TRACK_MAX];
static size_t s_exec_track_count;

static void exec_track_add(const void *p, size_t size)
{
    if (!p || size == 0)
        return;

    for (size_t i = 0; i < s_exec_track_count; ++i)
    {
        if (s_exec_tracks[i].start == (uintptr_t)p)
        {
            s_exec_tracks[i].end = (uintptr_t)p + size;
            return;
        }
    }
    if (s_exec_track_count < ESPB_EXEC_TRACK_MAX)
    {
        s_exec_tracks[s_exec_track_count].start = (uintptr_t)p;
        s_exec_tracks[s_exec_track_count].end = (uintptr_t)p + size;
        ++s_exec_track_count;
    }
    else
    {
        ESP_LOGW(TAG, "exec track table full; pointer %p untracked", p);
    }
}

static void exec_track_remove(const void *p)
{
    for (size_t i = 0; i < s_exec_track_count; ++i)
    {
        if (s_exec_tracks[i].start == (uintptr_t)p)
        {
            s_exec_tracks[i] = s_exec_tracks[s_exec_track_count - 1];
            --s_exec_track_count;
            return;
        }
    }
}

bool espb_exec_ptr_valid(const void *ptr)
{
    if (!ptr)
        return false;
    const uintptr_t addr = (uintptr_t)ptr;
    for (size_t i = 0; i < s_exec_track_count; ++i)
    {
        if (addr >= s_exec_tracks[i].start && addr < s_exec_tracks[i].end)
            return true;
    }
    return false;
}

static inline void log_ptr_region(const void *p)
{
    ESP_LOGE(TAG,
             "ptr=%p exec=%d iram=%d rom=%d dram=%d",
             p,
             esp_ptr_executable(p),
             esp_ptr_in_iram(p),
             esp_ptr_in_rom(p),
             esp_ptr_in_dram(p));
}

static void *alloc_checked(size_t size, uint32_t caps, const char *caps_name)
{
    void *p = heap_caps_malloc(size, caps);
    if (!p)
    {
        ESP_LOGW(TAG,
                 "heap_caps_malloc(size=%u, caps=%s) failed; free(exec)=%u largest(exec)=%u free(internal)=%u largest(internal)=%u",
                 (unsigned)size,
                 caps_name,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return NULL;
    }

    // Note: esp_ptr_executable() may return false on some targets (e.g. ESP32-C6 with memprot
    // disabled) even when the memory IS executable. We trust heap_caps_malloc with EXEC caps
    // to return executable memory and skip the double-check to avoid false negatives.
#if 0
    if (!esp_ptr_executable(p))
    {
        ESP_LOGE(TAG, "Allocated memory is not executable (size=%u, caps=%s)", (unsigned)size, caps_name);
        log_ptr_region(p);
        heap_caps_free(p);
        return NULL;
    }
#endif

    ESP_LOGD(TAG, "Allocated exec buffer %p size=%u caps=%s free(exec)=%u largest(exec)=%u",
             p,
             (unsigned)size,
             caps_name,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC));

    /* TEMP EXEC-POOL DIAG: every non-IRAM exec result is the anomaly behind
       warmup_failed=... error=-33 (JIT code outside esp_ptr_in_iram). */
    if (!esp_ptr_in_iram(p) && size >= 256u) {
        ESP_LOGW(TAG,
                 "[EXEC-POOL-DIAG] non-iram exec alloc p=%p size=%u caps=%s "
                 "iram=%d exec=%d dram=%d rom=%d free(exec)=%u largest(exec)=%u",
                 p,
                 (unsigned)size,
                 caps_name,
                 esp_ptr_in_iram(p),
                 esp_ptr_executable(p),
                 esp_ptr_in_dram(p),
                 esp_ptr_in_rom(p),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC));
    }

    exec_track_add(p, size);

    return p;
}

void *espb_exec_alloc(size_t size)
{
    // Preferred: internal, 32-bit addressable executable memory (IRAM).
    void *p = alloc_checked(size, MALLOC_CAP_EXEC | MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT,
                            "EXEC|INTERNAL|32BIT");
    if (p) return p;

    p = alloc_checked(size, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT, "EXEC|32BIT");
    if (p) return p;

    p = alloc_checked(size, MALLOC_CAP_EXEC, "EXEC");
    if (p) return p;

#ifdef MALLOC_CAP_IRAM_8BIT
    // ESP32-C6: IRAM can be allocated with IRAM_8BIT capability (32-bit aligned access).
    p = alloc_checked(size, MALLOC_CAP_IRAM_8BIT | MALLOC_CAP_32BIT, "IRAM_8BIT|32BIT");
    if (p) return p;
#endif

#ifdef MALLOC_CAP_TCM
    p = alloc_checked(size, MALLOC_CAP_TCM, "TCM");
    if (p) return p;
#endif

    return NULL;
}

void *espb_exec_realloc(void *ptr, size_t size)
{
    void *p = heap_caps_realloc(ptr, size, MALLOC_CAP_EXEC | MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT);
    if (!p) {
        p = espb_exec_alloc(size);
        if (!p) return NULL;
        if (ptr) {
            memcpy(p, ptr, size);
            heap_caps_free(ptr);
        }
    }
    if (p != ptr) {
        exec_track_remove(ptr);
        exec_track_add(p, size);
    } else {
        exec_track_add(p, size);
    }
    /* TEMP EXEC-POOL DIAG: the shrink-to-fit realloc may MOVE the buffer; a
       move out of esp_ptr_in_iram explains the precompile -33 gate. */
    if (p != ptr && size >= 256u) {
        ESP_LOGW(TAG,
                 "[EXEC-POOL-DIAG] realloc moved exec buffer %p -> %p size=%u "
                 "iram(old)=%d iram(new)=%d exec(new)=%d dram(new)=%d",
                 ptr, p, (unsigned)size,
                 ptr ? esp_ptr_in_iram(ptr) : -1,
                 esp_ptr_in_iram(p),
                 esp_ptr_executable(p),
                 esp_ptr_in_dram(p));
    }
    return p;
}

void espb_exec_free(void *ptr)
{
    if (ptr)
    {
        exec_track_remove(ptr);
        heap_caps_free(ptr);
    }
}
