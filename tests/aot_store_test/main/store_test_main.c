#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "espb_aot.h"
#include "espb_jit.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"

extern const uint8_t aot_xip_stub_start[];
extern const uint8_t aot_xip_fn_memcpy[];
extern const uint8_t aot_xip_stub_end[];

extern uint8_t _data_start[];
extern uint8_t _bss_end[];

typedef void *(*xip_memcpy_fn_t)(void *dst, const void *src, uint32_t n);

static bool ranges_overlap(uintptr_t a0, size_t alen, uintptr_t b0, size_t blen) {
    return (a0 < b0 + blen) && (b0 < a0 + alen);
}

static size_t build_test_module(uint8_t *out, size_t cap, uint32_t version_marker) {
    const size_t stub_size = (size_t)(aot_xip_stub_end - aot_xip_stub_start);
    const size_t entry_off = (size_t)(aot_xip_fn_memcpy - aot_xip_stub_start);
    const uint32_t code_off = (uint32_t)((sizeof(EspbAotModuleHeader) + 3u) & ~3u);
    const uint32_t func_off = (uint32_t)((code_off + stub_size + 3u) & ~3u);
    const size_t total = func_off + sizeof(EspbAotFuncDesc);
    if (total > cap) {
        return 0;
    }

    memset(out, 0, total);
    EspbAotModuleHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ESPB_AOT_MAGIC_MOD;
    hdr.format_version = ESPB_AOT_FMT_VER;
    hdr.arch_id = ESPB_AOT_ARCH_ID;
    hdr.got_abi_version = ESPB_AOT_GOT_VER;
    hdr.got_base_addr = ESPB_AOT_GOT_BASE;
    hdr.instance_hash = espb_aot_instance_layout_hash();
    hdr.code_offset = code_off;
    hdr.code_size = (uint32_t)stub_size;
    hdr.func_count = 1u;
    hdr.func_table_off = func_off;
    hdr.reloc_count = 0u;
    hdr.reloc_table_off = 0u;
    hdr.mod_crc32 = 0u;

    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + code_off, aot_xip_stub_start, stub_size);

    EspbAotFuncDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.local_func_idx = 0u;
    desc.entry_offset = (uint32_t)entry_off;
    desc.internal_entry_offset = UINT32_MAX;
    desc.code_size = (uint32_t)(stub_size - entry_off);
    desc.jit_num_args = 3u;
    desc.jit_max_reg_used = (uint8_t)(version_marker & 0xFFu);
    memcpy(out + func_off, &desc, sizeof(desc));

    hdr.mod_crc32 = espb_aot_calc_module_crc32(out, total);
    memcpy(out, &hdr, sizeof(hdr));
    return total;
}

void app_main(void) {
    bool ok = true;

    /* 1. Initialize real GOT ABI v1 and verify all active arch slots. */
    if (espb_aot_got_init() != ESPB_OK) {
        printf("[AOT_STORE_TEST] FAIL: got_init\n");
        return;
    }
    void **got = espb_aot_got_get_base();
    const bool in_dram = esp_ptr_in_dram((const void *)got);
    const bool hit_static = ranges_overlap(
        (uintptr_t)got, ESPB_AOT_GOT_SIZE,
        (uintptr_t)_data_start, (size_t)(_bss_end - _data_start));
    bool hit_heap = false;
    void *blocks[16] = {0};
    for (int i = 0; i < 16; ++i) {
        blocks[i] = malloc(2048u);
        if (blocks[i] && ranges_overlap((uintptr_t)got, ESPB_AOT_GOT_SIZE, (uintptr_t)blocks[i], 2048u)) {
            hit_heap = true;
        }
    }
    for (int i = 0; i < 16; ++i) free(blocks[i]);

    int missing_slots = 0;
    int expected_slots = 0;
    for (uint32_t i = 0; i < (uint32_t)ESPB_AOT_GOT_SLOTS; ++i) {
        bool expect_filled = false;
        if (i <= 56u) expect_filled = true;
#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
        if (i >= 57u && i <= 87u) expect_filled = true;
#elif defined(CONFIG_IDF_TARGET_ARCH_RISCV)
        if (i >= 88u && i <= 107u) expect_filled = true;
#endif
        if (expect_filled) {
            expected_slots++;
            if (!got[i]) missing_slots++;
        } else {
            if (got[i]) missing_slots++;
        }
    }
    const int32_t slot_memcpy = espb_aot_got_lookup_slot((uintptr_t)&memcpy);
    const bool got_ok = in_dram && !hit_static && !hit_heap &&
                        missing_slots == 0 && slot_memcpy == (int32_t)ESPB_AOT_GOT_MEMCPY;
    printf("[AOT_STORE_TEST] got base=%p expected_slots=%d missing=%d memcpy_slot=%ld ok=%d\n",
           (void *)got, expected_slots, missing_slots, (long)slot_memcpy, got_ok);
    ok = ok && got_ok;

    /* 2. Format clean partition state (erase SB A/B + Cat A/B) and init store. */
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESPB_AOT_PARTITION_SUBTYPE, ESPB_AOT_PARTITION_LABEL);
    if (!part) {
        printf("[AOT_STORE_TEST] FAIL: partition not found\n");
        return;
    }
    esp_partition_erase_range(part, 0, 0x4000u);

    if (espb_aot_store_init(ESPB_AOT_PARTITION_LABEL) != ESPB_OK) {
        printf("[AOT_STORE_TEST] FAIL: store_init empty\n");
        return;
    }
    uint32_t gen = 99, cnt = 99;
    uint16_t cat = 99;
    espb_aot_store_get_info(&gen, &cat, &cnt);
    const bool empty_ok = (gen == 0u && cnt == 0u);
    printf("[AOT_STORE_TEST] init_empty gen=%lu cat=%u cnt=%lu ok=%d\n",
           (unsigned long)gen, (unsigned)cat, (unsigned long)cnt, empty_ok);
    ok = ok && empty_ok;

    /* 3. Write module v1 -> expect gen=1, cat=0, pool_off=0x10000. */
    uint8_t mod_buf[512];
    const uint32_t mod_id = 0x1001u;
    const size_t sz1 = build_test_module(mod_buf, sizeof(mod_buf), 1u);
    uint32_t off1 = 0u;
    const EspbResult w1 = espb_aot_store_write_module(mod_id, 1u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz1, &off1);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    const bool v1_ok = (w1 == ESPB_OK && sz1 > 0 && off1 == 0x10000u && gen == 1u && cat == 0u && cnt == 1u);
    printf("[AOT_STORE_TEST] write_v1 res=%d sz=%u off=0x%lx gen=%lu cat=%u cnt=%lu ok=%d\n",
           (int)w1, (unsigned)sz1, (unsigned long)off1, (unsigned long)gen, (unsigned)cat, (unsigned long)cnt, v1_ok);
    ok = ok && v1_ok;

    /* 4. Update module to v2 -> expect non-overlapping off2=0x20000, gen=2, cat=1. */
    const size_t sz2 = build_test_module(mod_buf, sizeof(mod_buf), 2u);
    uint32_t off2 = 0u;
    const EspbResult w2 = espb_aot_store_write_module(mod_id, 2u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz2, &off2);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    const bool v2_ok = (w2 == ESPB_OK && off2 != off1 && off2 == 0x20000u && gen == 2u && cat == 1u && cnt == 1u);
    printf("[AOT_STORE_TEST] write_v2 res=%d off=0x%lx gen=%lu cat=%u cnt=%lu ok=%d\n",
           (int)w2, (unsigned long)off2, (unsigned long)gen, (unsigned)cat, (unsigned long)cnt, v2_ok);
    ok = ok && v2_ok;

    /* 5. Corrupt Superblock B (0x1000) and verify automatic rollback to SB A (gen=1, v1). */
    esp_partition_erase_range(part, ESPB_AOT_OFF_SB_B, ESPB_AOT_SECTOR_SIZE);
    espb_aot_store_init(ESPB_AOT_PARTITION_LABEL);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    EspbAotCatalogEntry entry;
    const EspbResult f1 = espb_aot_store_find(mod_id, &entry);
    const bool rb_ok = (f1 == ESPB_OK && gen == 1u && cat == 0u && entry.module_version == 1u && entry.data_offset == 0x10000u);
    printf("[AOT_STORE_TEST] rollback gen=%lu cat=%u ver=%lu off=0x%lx ok=%d\n",
           (unsigned long)gen, (unsigned)cat, (unsigned long)entry.module_version, (unsigned long)entry.data_offset, rb_ok);
    ok = ok && rb_ok;

    /* 6. Reject corrupt instance_hash & corrupt CRC. */
    uint8_t bad_buf[512];
    memcpy(bad_buf, mod_buf, sz2);
    EspbAotModuleHeader bad_hdr;
    memcpy(&bad_hdr, bad_buf, sizeof(bad_hdr));
    bad_hdr.instance_hash ^= 0x12345678u;
    memcpy(bad_buf, &bad_hdr, sizeof(bad_hdr));
    bad_hdr.mod_crc32 = espb_aot_calc_module_crc32(bad_buf, sz2);
    memcpy(bad_buf, &bad_hdr, sizeof(bad_hdr));
    const EspbResult rej_hash = espb_aot_store_write_module(0x2002u, 1u, 0u, bad_buf, sz2, NULL);

    memcpy(bad_buf, mod_buf, sz2);
    bad_buf[sz2 - 1] ^= 0xAAu;
    const EspbResult rej_crc = espb_aot_store_write_module(0x2003u, 1u, 0u, bad_buf, sz2, NULL);
    const bool rej_ok = (rej_hash == ESPB_ERR_VALIDATION_FAILED && rej_crc == ESPB_ERR_VALIDATION_FAILED);
    printf("[AOT_STORE_TEST] reject hash=%d crc=%d ok=%d\n", (int)rej_hash, (int)rej_crc, rej_ok);
    ok = ok && rej_ok;

    /* 7. Re-commit valid v2, load XIP, execute GOT[MEMCPY] from Flash, test cache ownership! */
    const EspbResult w2b = espb_aot_store_write_module(mod_id, 2u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz2, &off2);
    EspbFunctionBody fbody;
    memset(&fbody, 0, sizeof(fbody));
    EspbModule mod;
    memset(&mod, 0, sizeof(mod));
    mod.num_functions = 1u;
    mod.num_imported_funcs = 3u;
    mod.function_bodies = &fbody;
    EspbJitCache cache;
    memset(&cache, 0, sizeof(cache));
    espb_jit_cache_init(&cache, 4u);
    EspbInstance inst;
    memset(&inst, 0, sizeof(inst));
    inst.module = &mod;
    inst.jit_cache = &cache;

    EspbAotModuleHandle handle;
    const EspbResult ld = espb_aot_load_module_xip(&inst, mod_id, 2u, &handle);
    bool exec_ok = false;
    if (w2b == ESPB_OK && ld == ESPB_OK && fbody.is_jit_compiled && fbody.jit_code != NULL) {
        const char src_msg[] = "ESPB_AOT_XIP_GOT_OK!";
        char dst_msg[32] = {0};
        xip_memcpy_fn_t fn = (xip_memcpy_fn_t)fbody.jit_code;
        void *ret = fn(dst_msg, src_msg, (uint32_t)sizeof(src_msg));
        void *cached = espb_jit_cache_lookup(&cache, 3u);
        exec_ok = (ret == dst_msg &&
                   strcmp(dst_msg, src_msg) == 0 &&
                   cached == fbody.jit_code &&
                   fbody.jit_max_reg_used == 2u);
        printf("[AOT_STORE_TEST] xip_exec ptr=%p cached=%p copied='%s' ok=%d\n",
               fbody.jit_code, cached, dst_msg, exec_ok);
    } else {
        printf("[AOT_STORE_TEST] FAIL: load w2b=%d ld=%d\n", (int)w2b, (int)ld);
    }
    ok = ok && exec_ok;

    /* Prove espb_jit_cache_free() does NOT call heap_caps_free() on XIP pointer. */
    espb_jit_cache_free(&cache);
    inst.jit_cache = NULL;
    espb_aot_unload_module(&inst, &handle);
    const bool heap_ok = heap_caps_check_integrity_all(true);
    const bool unload_ok = (!handle.is_mapped && !fbody.is_jit_compiled && fbody.jit_code == NULL && heap_ok);
    printf("[AOT_STORE_TEST] unload_and_cache_owner heap_ok=%d ok=%d\n", heap_ok, unload_ok);
    ok = ok && unload_ok;

    printf("[AOT_STORE_TEST] RESULT=%s\n", ok ? "PASS" : "FAIL");
}
