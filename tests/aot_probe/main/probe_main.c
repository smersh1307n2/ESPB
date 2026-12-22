#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aot_probe_cfg.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "soc/soc_memory_layout.h"

/* Reserve the fixed GOT region so heap_caps never hands it out. */
SOC_RESERVE_MEMORY_REGION(ESPB_AOT_GOT_BASE,
                          ESPB_AOT_GOT_BASE + ESPB_AOT_GOT_SIZE,
                          espb_aot_got);

extern const uint8_t aot_stub_start[];
extern const uint8_t aot_stub_fn_helper[];
extern const uint8_t aot_stub_fn_slot1[];
extern const uint8_t aot_stub_fn_nested[];
extern const uint8_t aot_stub_end[];

extern uint8_t _data_start[];
extern uint8_t _bss_end[];

typedef uint32_t (*aot_probe_fn_t)(uint32_t x);

static uint32_t helper_mul_add(uint32_t x) {
    return x * 7u + 13u;
}

static uint32_t helper_xor_add(uint32_t x) {
    return (x ^ 0x5Au) + 1000u;
}

static uint32_t helper_alt_mul(uint32_t x) {
    return x * 3u + 5u;
}

static bool ranges_overlap(uintptr_t a0, size_t alen, uintptr_t b0, size_t blen) {
    return (a0 < b0 + blen) && (b0 < a0 + alen);
}

void app_main(void) {
    const uintptr_t got_addr = (uintptr_t)ESPB_AOT_GOT_BASE;
    void **const got = (void **)got_addr;

    printf("[AOT_PROBE] arch=%s got_base=0x%08lx got_size=%u\n",
           ESPB_AOT_ARCH_NAME, (unsigned long)got_addr, (unsigned)ESPB_AOT_GOT_SIZE);
    printf("[AOT_PROBE] static_data=0x%08lx..0x%08lx\n",
           (unsigned long)(uintptr_t)_data_start,
           (unsigned long)(uintptr_t)_bss_end);

    /* 1. Verify GOT region placement & non-overlap with static RAM and heap. */
    const bool in_dram = esp_ptr_in_dram((const void *)got_addr);
    const bool hit_static = ranges_overlap(
        got_addr, ESPB_AOT_GOT_SIZE,
        (uintptr_t)_data_start, (size_t)(_bss_end - _data_start));
    bool hit_heap = false;
    void *ptrs[20] = {0};
    for (int i = 0; i < 20; ++i) {
        const size_t sz = (i < 10) ? 4096u : 1024u;
        ptrs[i] = malloc(sz);
        if (ptrs[i] && ranges_overlap(got_addr, ESPB_AOT_GOT_SIZE, (uintptr_t)ptrs[i], sz)) {
            hit_heap = true;
        }
    }
    memset(got, 0, ESPB_AOT_GOT_SIZE);
    got[0] = (void *)&helper_mul_add;
    got[1] = (void *)&helper_xor_add;
    const bool heap_ok_before = heap_caps_check_integrity_all(true);
    for (int i = 0; i < 20; ++i) free(ptrs[i]);
    const bool heap_ok_after = heap_caps_check_integrity_all(true);

    printf("[AOT_PROBE] got_mem in_dram=%d hit_static=%d hit_heap=%d heap_ok=%d/%d\n",
           in_dram, hit_static, hit_heap, heap_ok_before, heap_ok_after);

    /* 2. Locate espb_aot partition (must be 64 KB aligned for MMU XIP). */
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, 0x40, "espb_aot");
    if (!part) {
        printf("[AOT_PROBE] FAIL: espb_aot partition not found\n");
        return;
    }
    const bool aligned_64k = ((part->address & 0xFFFFu) == 0u) && ((part->size & 0xFFFFu) == 0u);
    printf("[AOT_PROBE] part addr=0x%08lx size=0x%lx aligned_64k=%d\n",
           (unsigned long)part->address, (unsigned long)part->size, aligned_64k);

    /* 3. Write stub bytes to espb_aot and verify readback CRC32. */
    const size_t stub_size = (size_t)(aot_stub_end - aot_stub_start);
    const size_t off_helper = (size_t)(aot_stub_fn_helper - aot_stub_start);
    const size_t off_slot1  = (size_t)(aot_stub_fn_slot1  - aot_stub_start);
    const size_t off_nested = (size_t)(aot_stub_fn_nested - aot_stub_start);
    printf("[AOT_PROBE] stub_size=%u off_helper=%u off_slot1=%u off_nested=%u\n",
           (unsigned)stub_size, (unsigned)off_helper,
           (unsigned)off_slot1, (unsigned)off_nested);
    printf("[AOT_PROBE] stub_w0=0x%08lx stub_w1=0x%08lx\n",
           (unsigned long)((const uint32_t *)aot_stub_start)[0],
           (unsigned long)((const uint32_t *)aot_stub_start)[1]);

    esp_err_t err = esp_partition_erase_range(part, 0, 0x10000u);
    if (err != ESP_OK) {
        printf("[AOT_PROBE] FAIL: erase err=%d\n", (int)err);
        return;
    }
    err = esp_partition_write(part, 0, aot_stub_start, stub_size);
    if (err != ESP_OK) {
        printf("[AOT_PROBE] FAIL: write err=%d\n", (int)err);
        return;
    }
    uint8_t verify_buf[256] = {0};
    err = esp_partition_read(part, 0, verify_buf, stub_size);
    if (err != ESP_OK ||
        esp_rom_crc32_le(0, verify_buf, stub_size) !=
        esp_rom_crc32_le(0, aot_stub_start, stub_size)) {
        printf("[AOT_PROBE] FAIL: readback CRC mismatch err=%d\n", (int)err);
        return;
    }

    /* 4. Map espb_aot as executable instruction memory (XIP). */
    const void *map_ptr = NULL;
    esp_partition_mmap_handle_t handle = 0;
    err = esp_partition_mmap(part, 0, 0x10000u, ESP_PARTITION_MMAP_INST, &map_ptr, &handle);
    if (err != ESP_OK || !map_ptr) {
        printf("[AOT_PROBE] FAIL: esp_partition_mmap(INST) err=%d\n", (int)err);
        return;
    }
    const uint8_t *xip = (const uint8_t *)map_ptr;
    printf("[AOT_PROBE] mmap_inst_ptr=%p (flash_stub_in_app=%p)\n",
           (const void *)xip, (const void *)aot_stub_start);

    /* 5. Execute XIP functions directly from Flash via fixed GOT! */
    const aot_probe_fn_t fn_helper = (aot_probe_fn_t)(xip + off_helper);
    const aot_probe_fn_t fn_slot1  = (aot_probe_fn_t)(xip + off_slot1);
    const aot_probe_fn_t fn_nested = (aot_probe_fn_t)(xip + off_nested);

    const uint32_t r0 = fn_helper(10u);   /* 10*7+13 = 83 */
    const uint32_t r1 = fn_slot1(0x12u);  /* (0x12^0x5A)+1000 = 1072 */
    const uint32_t r2 = fn_nested(5u);    /* (5*7+13)+100 = 148 */

    /* 6. Swap GOT[0] at runtime (simulating firmware OTA) without rewriting Flash. */
    got[0] = (void *)&helper_alt_mul;
    const uint32_t r3 = fn_helper(10u);   /* 10*3+5 = 35 */
    const uint32_t r4 = fn_nested(5u);    /* (5*3+5)+100 = 120 */

    esp_partition_munmap(handle);

    const bool ok = in_dram && !hit_static && !hit_heap &&
                    heap_ok_before && heap_ok_after && aligned_64k &&
                    r0 == 83u && r1 == 1072u && r2 == 148u &&
                    r3 == 35u && r4 == 120u;
    printf("[AOT_PROBE] results r0=%lu(83) r1=%lu(1072) r2=%lu(148) r3=%lu(35) r4=%lu(120)\n",
           (unsigned long)r0, (unsigned long)r1, (unsigned long)r2,
           (unsigned long)r3, (unsigned long)r4);
    printf("[AOT_PROBE] RESULT=%s\n", ok ? "PASS" : "FAIL");
}
