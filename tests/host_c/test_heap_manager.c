#include "espb_heap_manager.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    EspbInstance inst_a;
    EspbInstance inst_b;
    memset(&inst_a, 0, sizeof(inst_a));
    memset(&inst_b, 0, sizeof(inst_b));
    assert(espb_heap_init(&inst_a, 0u) == ESPB_OK);
    assert(espb_heap_init(&inst_b, 0u) == ESPB_OK);

    /* Allocate 240 blocks (> 64 threshold -> activates exact O(1) pointer index). */
    enum { N = 240 };
    void *ptrs[N];
    for (int i = 0; i < N; ++i) {
        if ((i % 7) == 0) {
            ptrs[i] = espb_heap_malloc_aligned(&inst_a, (size_t)(32 + (i % 19) * 8), 64u);
            assert(ptrs[i] != NULL);
            assert(((uintptr_t)ptrs[i] & 63u) == 0u);
        } else {
            ptrs[i] = espb_heap_malloc(&inst_a, (size_t)(16 + (i % 13) * 16));
            assert(ptrs[i] != NULL);
        }
        memset(ptrs[i], (uint8_t)(i & 0xFF), 16);
    }
    assert(inst_a.heap_ctx.block_count == N);
    assert(inst_a.heap_ctx.ptr_index != NULL);

    /* Cross-instance free must be rejected without mutating either instance. */
    void *b_ptr = espb_heap_malloc(&inst_b, 64u);
    assert(b_ptr != NULL);
    espb_heap_free(&inst_a, b_ptr);
    espb_heap_free(&inst_b, ptrs[10]);
    assert(inst_a.heap_ctx.block_count == N);
    assert(inst_b.heap_ctx.block_count == 1u);

    /* Free alternating blocks to leave freed gaps inside [min_user_addr, max_user_addr]. */
    void *gap_ptrs[N / 2];
    int gn = 0;
    for (int i = 0; i < N; i += 2) {
        gap_ptrs[gn++] = ptrs[i];
        espb_heap_free(&inst_a, ptrs[i]);
        ptrs[i] = NULL;
    }
    assert(inst_a.heap_ctx.block_count == N / 2);

    /* Re-freeing freed gap pointers and arbitrary interior/stack/unaligned addresses
       must safely return without reading unvalidated ptr[-1] memory. */
    int stack_var = 42;
    espb_heap_free(&inst_a, &stack_var);
    espb_heap_free(&inst_a, (void *)(uintptr_t)0x12345678u);
    espb_heap_free(&inst_a, (uint8_t *)ptrs[1] + 1);
    espb_heap_free(&inst_a, (uint8_t *)ptrs[1] + 8);
    for (int i = 0; i < gn; ++i) {
        espb_heap_free(&inst_a, gap_ptrs[i]);
        assert(espb_heap_realloc(&inst_a, gap_ptrs[i], 128u) == NULL);
    }
    assert(inst_a.heap_ctx.block_count == N / 2);

    /* Stress realloc (both over-aligned and standard growing/shrinking). */
    for (int i = 1; i < N; i += 2) {
        void *np = espb_heap_realloc(&inst_a, ptrs[i], 512u);
        assert(np != NULL);
        assert(((uint8_t *)np)[0] == (uint8_t)(i & 0xFF));
        ptrs[i] = np;
    }
    for (int i = 1; i < N; i += 2) {
        espb_heap_free(&inst_a, ptrs[i]);
        ptrs[i] = NULL;
    }
    assert(inst_a.heap_ctx.block_count == 0u);
    assert(inst_a.heap_ctx.used_bytes == 0u);
    assert(inst_a.heap_ctx.ptr_index == NULL);

    /* Verify deinit reclaims leaked blocks cleanly. */
    for (int i = 0; i < 80; ++i) {
        assert(espb_heap_malloc(&inst_a, 24u) != NULL);
    }
    espb_heap_deinit(&inst_a);
    espb_heap_deinit(&inst_b);
    puts("HEAP_TEST=PASS");
    return 0;
}
