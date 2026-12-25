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

#include "espb_heap_manager.h"
#include "esp_log.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef CONFIG_ESPB_HEAP_LIMIT_BYTES
#define CONFIG_ESPB_HEAP_LIMIT_BYTES 0
#endif

#ifdef CONFIG_ESPB_DEBUG_CHECKS
static const char *TAG = "espb_heap";
#endif

#define ESPB_HEAP_BLOCK_MAGIC    0x45535042u /* 'ESPB' */
#define ESPB_HEAP_SAFE_WALK_LIMIT 64u
#define ESPB_HEAP_INDEX_INIT_CAP  256u

struct EspbHeapPtrSlot {
    uintptr_t user_addr;
    EspbHeapBlock *block;
};

/*
 * Intrusive doubly-linked block header for per-instance dynamic allocations.
 * Decouples dynamic heap (malloc/calloc/realloc/alloca) from static linear
 * memory_data so modules only pay for the static bytes they actually declare,
 * while guaranteeing O(1) alloc/free/realloc and automatic leak-free cleanup
 * in espb_heap_deinit().
 *
 * `owner` records the owning EspbHeapContext so Release-mode validation rejects
 * cross-instance frees in O(1). `back_offset` MUST remain the final 32-bit field
 * so ((uint32_t *)user_ptr)[-1] always yields the exact byte distance from the
 * raw malloc() base to user_ptr for both standard and over-aligned allocations.
 */
struct EspbHeapBlock {
    struct EspbHeapBlock *prev;
    struct EspbHeapBlock *next;
    size_t size;
    const EspbHeapContext *owner;
    uint32_t magic;
    uint32_t back_offset;
};

#if UINTPTR_MAX > 0xFFFFFFFFu
_Static_assert(sizeof(EspbHeapBlock) == 40u, "Unexpected 64-bit EspbHeapBlock size");
#else
_Static_assert(sizeof(EspbHeapBlock) == 24u, "Unexpected 32-bit EspbHeapBlock size");
#endif
_Static_assert(offsetof(EspbHeapBlock, back_offset) == sizeof(EspbHeapBlock) - sizeof(uint32_t),
               "back_offset must be the last field in EspbHeapBlock");

static inline bool espb_heap_quota_allows(const EspbHeapContext *ctx, size_t add_bytes) {
    if (__builtin_expect(ctx->limit_bytes == 0u, 1)) {
        return true;
    }
    return add_bytes <= ctx->limit_bytes &&
           ctx->used_bytes <= ctx->limit_bytes - add_bytes;
}

static inline void espb_heap_reset_range(EspbHeapContext *ctx) {
    ctx->min_block_addr = 0u;
    ctx->min_user_addr = 0u;
    ctx->max_user_addr = 0u;
    ctx->max_back_offset = 0u;
}

static inline void espb_heap_note_block_range(EspbHeapContext *ctx, const EspbHeapBlock *block) {
    const uintptr_t block_addr = (uintptr_t)block;
    const uintptr_t user_addr = block_addr + (uintptr_t)block->back_offset;
    if (ctx->min_user_addr == 0u) {
        ctx->min_block_addr = block_addr;
        ctx->min_user_addr = user_addr;
        ctx->max_user_addr = user_addr;
        ctx->max_back_offset = block->back_offset;
        return;
    }
    if (block_addr < ctx->min_block_addr) {
        ctx->min_block_addr = block_addr;
    }
    if (user_addr < ctx->min_user_addr) {
        ctx->min_user_addr = user_addr;
    }
    if (user_addr > ctx->max_user_addr) {
        ctx->max_user_addr = user_addr;
    }
    if (block->back_offset > ctx->max_back_offset) {
        ctx->max_back_offset = block->back_offset;
    }
}

static inline size_t espb_heap_hash_addr(uintptr_t addr) {
#if UINTPTR_MAX > 0xFFFFFFFFu
    uint64_t x = (uint64_t)addr;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (size_t)x;
#else
    uint32_t x = (uint32_t)addr;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (size_t)x;
#endif
}

static inline void espb_heap_index_free(EspbHeapContext *ctx) {
    free(ctx->ptr_index);
    ctx->ptr_index = NULL;
    ctx->ptr_index_cap = 0u;
    ctx->ptr_index_used = 0u;
}

static inline void espb_heap_index_raw_insert(EspbHeapPtrSlot *table,
                                              size_t mask,
                                              uintptr_t user_addr,
                                              EspbHeapBlock *block) {
    size_t idx = espb_heap_hash_addr(user_addr) & mask;
    while (table[idx].user_addr != 0u) {
        idx = (idx + 1u) & mask;
    }
    table[idx].user_addr = user_addr;
    table[idx].block = block;
}

static bool espb_heap_index_rebuild(EspbHeapContext *ctx, size_t new_cap) {
    EspbHeapPtrSlot *table = (EspbHeapPtrSlot *)calloc(new_cap, sizeof(EspbHeapPtrSlot));
    if (!table) {
        return false;
    }
    const size_t mask = new_cap - 1u;
    size_t used = 0u;
    for (EspbHeapBlock *curr = ctx->head; curr != NULL; curr = curr->next) {
        const uintptr_t user_addr = (uintptr_t)curr + (uintptr_t)curr->back_offset;
        espb_heap_index_raw_insert(table, mask, user_addr, curr);
        used++;
    }
    free(ctx->ptr_index);
    ctx->ptr_index = table;
    ctx->ptr_index_cap = new_cap;
    ctx->ptr_index_used = used;
    return true;
}

static inline void espb_heap_index_sync_insert(EspbHeapContext *ctx, EspbHeapBlock *block) {
    const uintptr_t user_addr = (uintptr_t)block + (uintptr_t)block->back_offset;
    if (ctx->ptr_index == NULL) {
        if (ctx->block_count > ESPB_HEAP_SAFE_WALK_LIMIT) {
            (void)espb_heap_index_rebuild(ctx, ESPB_HEAP_INDEX_INIT_CAP);
        }
        return;
    }
    if ((ctx->ptr_index_used + 1u) * 2u > ctx->ptr_index_cap) {
        if (ctx->ptr_index_cap > SIZE_MAX / 2u ||
            !espb_heap_index_rebuild(ctx, ctx->ptr_index_cap * 2u)) {
            /* Drop incomplete index so validation falls back safely to list walk. */
            espb_heap_index_free(ctx);
        }
        return;
    }
    espb_heap_index_raw_insert(ctx->ptr_index, ctx->ptr_index_cap - 1u, user_addr, block);
    ctx->ptr_index_used++;
}

static inline void espb_heap_index_remove(EspbHeapContext *ctx, uintptr_t user_addr) {
    if (!ctx->ptr_index || ctx->ptr_index_cap == 0u) {
        return;
    }
    const size_t mask = ctx->ptr_index_cap - 1u;
    size_t idx = espb_heap_hash_addr(user_addr) & mask;
    while (ctx->ptr_index[idx].user_addr != 0u) {
        if (ctx->ptr_index[idx].user_addr == user_addr) {
            /* Backward-shift deletion keeps probe chains intact without tombstones. */
            size_t hole = idx;
            size_t scan = (hole + 1u) & mask;
            while (ctx->ptr_index[scan].user_addr != 0u) {
                const size_t ideal = espb_heap_hash_addr(ctx->ptr_index[scan].user_addr) & mask;
                const bool displaced = (hole < scan)
                    ? (ideal <= hole || ideal > scan)
                    : (ideal <= hole && ideal > scan);
                if (displaced) {
                    ctx->ptr_index[hole] = ctx->ptr_index[scan];
                    hole = scan;
                }
                scan = (scan + 1u) & mask;
            }
            ctx->ptr_index[hole].user_addr = 0u;
            ctx->ptr_index[hole].block = NULL;
            if (ctx->ptr_index_used > 0u) {
                ctx->ptr_index_used--;
            }
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

static inline EspbHeapBlock *espb_heap_index_find(const EspbHeapContext *ctx, uintptr_t user_addr) {
    if (!ctx->ptr_index || ctx->ptr_index_cap == 0u) {
        return NULL;
    }
    const size_t mask = ctx->ptr_index_cap - 1u;
    size_t idx = espb_heap_hash_addr(user_addr) & mask;
    while (ctx->ptr_index[idx].user_addr != 0u) {
        if (ctx->ptr_index[idx].user_addr == user_addr) {
            return ctx->ptr_index[idx].block;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static inline void espb_heap_link(EspbHeapContext *ctx, EspbHeapBlock *block) {
    block->owner = ctx;
    block->prev = NULL;
    block->next = ctx->head;
    if (ctx->head) {
        ctx->head->prev = block;
    }
    ctx->head = block;
    ctx->block_count++;
    espb_heap_note_block_range(ctx, block);
    espb_heap_index_sync_insert(ctx, block);
}

static inline void espb_heap_unlink(EspbHeapContext *ctx, EspbHeapBlock *block) {
    const uintptr_t user_addr = (uintptr_t)block + (uintptr_t)block->back_offset;
    espb_heap_index_remove(ctx, user_addr);
    if (block->prev) {
        block->prev->next = block->next;
    } else {
        ctx->head = block->next;
    }
    if (block->next) {
        block->next->prev = block->prev;
    }
    block->prev = NULL;
    block->next = NULL;
    if (ctx->block_count > 0u) {
        ctx->block_count--;
    }
    if (ctx->block_count == 0u) {
        espb_heap_index_free(ctx);
        espb_heap_reset_range(ctx);
    }
}

static inline void espb_heap_poison_block(EspbHeapBlock *block) {
    block->owner = NULL;
    block->magic = 0u;
    block->back_offset = 0u;
}

static inline EspbHeapBlock *espb_heap_validate_block_from_ptr(const EspbHeapContext *ctx,
                                                               const void *ptr,
                                                               uint32_t *out_offset) {
    if (__builtin_expect(!ctx || !ptr || ctx->block_count == 0u ||
                         (((uintptr_t)ptr & (sizeof(uint32_t) - 1u)) != 0u), 0)) {
        return NULL;
    }
    const uintptr_t addr = (uintptr_t)ptr;
    /* Reject arbitrary/unmapped/ROM/stack/out-of-range pointers before any dereference. */
    if (__builtin_expect(addr < ctx->min_user_addr || addr > ctx->max_user_addr, 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
        ESP_LOGE(TAG, "Foreign or out-of-range heap pointer %p", ptr);
#endif
        return NULL;
    }
    /* When > ESPB_HEAP_SAFE_WALK_LIMIT live blocks exist and the exact pointer index
       is available, validate in O(1) without ever reading unvalidated ptr[-1] memory. */
    if (ctx->ptr_index != NULL && ctx->ptr_index_cap != 0u) {
        EspbHeapBlock *block = espb_heap_index_find(ctx, addr);
        if (__builtin_expect(!block, 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
            ESP_LOGE(TAG, "Foreign or already-freed heap pointer %p", ptr);
#endif
            return NULL;
        }
        if (__builtin_expect(block->owner != ctx ||
                             block->magic != ESPB_HEAP_BLOCK_MAGIC ||
                             (const uint8_t *)block + block->back_offset != (const uint8_t *)ptr, 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
            ESP_LOGE(TAG, "Corrupted heap block header at %p", ptr);
#endif
            return NULL;
        }
        if (out_offset) {
            *out_offset = block->back_offset;
        }
        return block;
    }
    /* Safe list walk for small allocations (<= 64) or when index allocation fell back on OOM. */
    for (EspbHeapBlock *curr = ctx->head; curr != NULL; curr = curr->next) {
        if ((const uint8_t *)curr + curr->back_offset == (const uint8_t *)ptr) {
            if (curr->owner != ctx || curr->magic != ESPB_HEAP_BLOCK_MAGIC) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
                ESP_LOGE(TAG, "Corrupted heap block header at %p", ptr);
#endif
                return NULL;
            }
            if (out_offset) {
                *out_offset = curr->back_offset;
            }
            return curr;
        }
    }
#ifdef CONFIG_ESPB_DEBUG_CHECKS
    ESP_LOGE(TAG, "Foreign or already-freed heap pointer %p", ptr);
#endif
    return NULL;
}

static inline EspbHeapBlock *espb_heap_alloc_std_block(const EspbHeapContext *owner, size_t size) {
    EspbHeapBlock *block = (EspbHeapBlock *)malloc(sizeof(EspbHeapBlock) + size);
    if (__builtin_expect(block == NULL, 0)) {
        return NULL;
    }
    block->owner = owner;
    block->size = size;
    block->magic = ESPB_HEAP_BLOCK_MAGIC;
    block->back_offset = (uint32_t)sizeof(EspbHeapBlock);
    return block;
}

EspbResult espb_heap_init(EspbInstance *instance, uint32_t heap_start_offset) {
    (void)heap_start_offset;
    if (!instance) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    instance->heap_ctx.head = NULL;
    instance->heap_ctx.ptr_index = NULL;
    instance->heap_ctx.ptr_index_cap = 0u;
    instance->heap_ctx.ptr_index_used = 0u;
    instance->heap_ctx.used_bytes = 0;
    instance->heap_ctx.limit_bytes = (size_t)CONFIG_ESPB_HEAP_LIMIT_BYTES;
    instance->heap_ctx.block_count = 0u;
    espb_heap_reset_range(&instance->heap_ctx);
    instance->heap_ctx.initialized = true;
    return ESPB_OK;
}

void* espb_heap_malloc(EspbInstance *instance, size_t size) {
    if (__builtin_expect(!instance || !instance->heap_ctx.initialized || size == 0, 0)) {
        return NULL;
    }
    if (__builtin_expect(size > SIZE_MAX - sizeof(EspbHeapBlock), 0)) {
        return NULL;
    }
    if (__builtin_expect(!espb_heap_quota_allows(&instance->heap_ctx, size), 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
        ESP_LOGW(TAG, "Heap quota exceeded: size=%zu used=%zu limit=%zu",
                 size, instance->heap_ctx.used_bytes, instance->heap_ctx.limit_bytes);
#endif
        return NULL;
    }
    EspbHeapBlock *block = espb_heap_alloc_std_block(&instance->heap_ctx, size);
    if (__builtin_expect(block == NULL, 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
        ESP_LOGW(TAG, "Malloc failed: size=%zu", size);
#endif
        return NULL;
    }
    espb_heap_link(&instance->heap_ctx, block);
    instance->heap_ctx.used_bytes += size;
    return (uint8_t *)block + sizeof(EspbHeapBlock);
}

void* espb_heap_malloc_aligned(EspbInstance *instance, size_t size, size_t alignment) {
    if (__builtin_expect(!instance || !instance->heap_ctx.initialized ||
                         size == 0 || alignment == 0 ||
                         (alignment & (alignment - 1u)) != 0u, 0)) {
        return NULL;
    }
    /* Standard malloc() already guarantees >= 8-byte alignment on ESP32/C3
       and >= 16-byte on 64-bit hosts, and sizeof(EspbHeapBlock) preserves it. */
    if (alignment <= 8u) {
        return espb_heap_malloc(instance, size);
    }
    if (__builtin_expect(alignment > (size_t)UINT32_MAX - sizeof(EspbHeapBlock) ||
                         size > SIZE_MAX - sizeof(EspbHeapBlock) - (alignment - 1u), 0)) {
        return NULL;
    }
    if (__builtin_expect(!espb_heap_quota_allows(&instance->heap_ctx, size), 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
        ESP_LOGW(TAG, "Aligned heap quota exceeded: size=%zu used=%zu limit=%zu",
                 size, instance->heap_ctx.used_bytes, instance->heap_ctx.limit_bytes);
#endif
        return NULL;
    }
    size_t total_size = sizeof(EspbHeapBlock) + (alignment - 1u) + size;
    uint8_t *raw = (uint8_t *)malloc(total_size);
    if (__builtin_expect(raw == NULL, 0)) {
#ifdef CONFIG_ESPB_DEBUG_CHECKS
        ESP_LOGW(TAG, "Aligned malloc failed: size=%zu align=%zu", size, alignment);
#endif
        return NULL;
    }
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t user_addr = (raw_addr + sizeof(EspbHeapBlock) + (alignment - 1u)) & ~(alignment - 1u);
    uint32_t offset = (uint32_t)(user_addr - raw_addr);
    EspbHeapBlock *block = (EspbHeapBlock *)raw;
    block->owner = &instance->heap_ctx;
    block->size = size;
    block->magic = ESPB_HEAP_BLOCK_MAGIC;
    block->back_offset = offset;
    ((uint32_t *)user_addr)[-1] = offset;
    espb_heap_link(&instance->heap_ctx, block);
    instance->heap_ctx.used_bytes += size;
    return (void *)user_addr;
}

void espb_heap_free(EspbInstance *instance, void* ptr) {
    if (__builtin_expect(!instance || !instance->heap_ctx.initialized || ptr == NULL, 0)) {
        return;
    }
    EspbHeapBlock *block = espb_heap_validate_block_from_ptr(&instance->heap_ctx, ptr, NULL);
    if (__builtin_expect(!block, 0)) {
        return;
    }
    espb_heap_unlink(&instance->heap_ctx, block);
    instance->heap_ctx.used_bytes -= block->size;
    espb_heap_poison_block(block);
    free(block);
}

void* espb_heap_realloc(EspbInstance *instance, void* ptr, size_t new_size) {
    if (__builtin_expect(!instance || !instance->heap_ctx.initialized, 0)) {
        return NULL;
    }
    if (ptr == NULL) {
        return espb_heap_malloc(instance, new_size);
    }
    if (__builtin_expect(new_size == 0, 0)) {
        espb_heap_free(instance, ptr);
        return NULL;
    }
    if (__builtin_expect(new_size > SIZE_MAX - sizeof(EspbHeapBlock), 0)) {
        return NULL;
    }
    uint32_t offset = 0;
    EspbHeapBlock *old_block = espb_heap_validate_block_from_ptr(&instance->heap_ctx, ptr, &offset);
    if (__builtin_expect(!old_block, 0)) {
        return NULL;
    }
    size_t old_size = old_block->size;
    if (new_size > old_size &&
        __builtin_expect(!espb_heap_quota_allows(&instance->heap_ctx, new_size - old_size), 0)) {
        return NULL;
    }
    /* Rare over-aligned allocation: allocate directly without double-counting old_size
       against quota, copy, update accounting, and free the old block. */
    if (__builtin_expect(offset != (uint32_t)sizeof(EspbHeapBlock), 0)) {
        EspbHeapBlock *new_block = espb_heap_alloc_std_block(&instance->heap_ctx, new_size);
        if (!new_block) {
            return NULL;
        }
        void *new_ptr = (uint8_t *)new_block + sizeof(EspbHeapBlock);
        size_t copy_size = (new_size < old_size) ? new_size : old_size;
        memcpy(new_ptr, ptr, copy_size);
        espb_heap_unlink(&instance->heap_ctx, old_block);
        espb_heap_link(&instance->heap_ctx, new_block);
        if (new_size >= old_size) {
            instance->heap_ctx.used_bytes += (new_size - old_size);
        } else {
            instance->heap_ctx.used_bytes -= (old_size - new_size);
        }
        espb_heap_poison_block(old_block);
        free(old_block);
        return new_ptr;
    }
    EspbHeapBlock *old_prev = old_block->prev;
    EspbHeapBlock *old_next = old_block->next;
    EspbHeapBlock *new_block = (EspbHeapBlock *)realloc(old_block, sizeof(EspbHeapBlock) + new_size);
    if (__builtin_expect(new_block == NULL, 0)) {
        return NULL;
    }
    const uintptr_t old_user_addr = (uintptr_t)ptr;
    if (new_block != old_block) {
        espb_heap_index_remove(&instance->heap_ctx, old_user_addr);
        if (old_prev) {
            old_prev->next = new_block;
        } else {
            instance->heap_ctx.head = new_block;
        }
        if (old_next) {
            old_next->prev = new_block;
        }
    }
    if (new_size >= old_size) {
        instance->heap_ctx.used_bytes += (new_size - old_size);
    } else {
        instance->heap_ctx.used_bytes -= (old_size - new_size);
    }
    new_block->owner = &instance->heap_ctx;
    new_block->size = new_size;
    new_block->magic = ESPB_HEAP_BLOCK_MAGIC;
    new_block->back_offset = (uint32_t)sizeof(EspbHeapBlock);
    if (new_block != old_block) {
        espb_heap_note_block_range(&instance->heap_ctx, new_block);
        espb_heap_index_sync_insert(&instance->heap_ctx, new_block);
    }
    return (uint8_t *)new_block + sizeof(EspbHeapBlock);
}

void espb_heap_deinit(EspbInstance *instance) {
    if (!instance) {
        return;
    }
    EspbHeapBlock *curr = instance->heap_ctx.head;
    while (curr) {
        EspbHeapBlock *next = curr->next;
        espb_heap_poison_block(curr);
        free(curr);
        curr = next;
    }
    espb_heap_index_free(&instance->heap_ctx);
    instance->heap_ctx.head = NULL;
    instance->heap_ctx.used_bytes = 0;
    instance->heap_ctx.block_count = 0u;
    espb_heap_reset_range(&instance->heap_ctx);
    instance->heap_ctx.initialized = false;
}
