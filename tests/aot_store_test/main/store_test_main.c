#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "espb_aot.h"
#include "espb_blob_store.h"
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


static bool run_stub_and_verify(EspbFunctionBody *fbody) {
    if (!fbody->is_jit_compiled || !fbody->jit_code) {
        return false;
    }
    const char src_msg[] = "ESPB_PACKED_XIP_OK";
    char dst_msg[32] = {0};
    xip_memcpy_fn_t fn = (xip_memcpy_fn_t)fbody->jit_code;
    void *ret = fn(dst_msg, src_msg, (uint32_t)sizeof(src_msg));
    return (ret == dst_msg && strcmp(dst_msg, src_msg) == 0);
}

static void init_stub_instance(EspbInstance *inst, EspbModule *mod,
                               EspbFunctionBody *fbody, EspbJitCache *cache) {
    memset(fbody, 0, sizeof(*fbody));
    memset(mod, 0, sizeof(*mod));
    mod->num_functions = 1u;
    mod->num_imported_funcs = 3u;
    mod->function_bodies = fbody;
    memset(cache, 0, sizeof(*cache));
    espb_jit_cache_init(cache, 4u);
    memset(inst, 0, sizeof(*inst));
    inst->module = mod;
    inst->jit_cache = cache;
}

void app_main(void) {
    bool ok = true;

    /* 1. Initialize real GOT ABI v2 and verify all active arch slots. */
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
        if (i >= 88u && i <= 125u) expect_filled = true;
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

    /* 2. Format the dedicated test partition, including stale pool bytes, and init store. */
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESPB_AOT_PARTITION_SUBTYPE, ESPB_AOT_PARTITION_LABEL);
    if (!part) {
        printf("[AOT_STORE_TEST] FAIL: partition not found\n");
        return;
    }
    if (esp_partition_erase_range(part, 0, part->size) != ESP_OK) {
        printf("[AOT_STORE_TEST] FAIL: partition erase\n");
        return;
    }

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

    /* 3. Write module v1 -> expect gen=1, cat=0, pool_off=ESPB_AOT_OFF_POOL (4-KiB aligned). */
    uint8_t mod_buf[512];
    const uint32_t mod_id = 0x1001u;
    const size_t sz1 = build_test_module(mod_buf, sizeof(mod_buf), 1u);
    uint32_t off1 = 0u;
    const EspbResult w1 = espb_aot_store_write_module(mod_id, 1u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz1, &off1);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    const bool v1_ok = (w1 == ESPB_OK && sz1 > 0 && off1 == ESPB_AOT_OFF_POOL && gen == 1u && cat == 0u && cnt == 1u);
    printf("[AOT_STORE_TEST] write_v1 res=%d sz=%u off=0x%lx gen=%lu cat=%u cnt=%lu ok=%d\n",
           (int)w1, (unsigned)sz1, (unsigned long)off1, (unsigned long)gen, (unsigned)cat, (unsigned long)cnt, v1_ok);
    ok = ok && v1_ok;

    /* 4. Update module to v2 -> append after v1 without erasing its shared sector. */
    const size_t sz2 = build_test_module(mod_buf, sizeof(mod_buf), 2u);
    uint32_t off2 = 0u;
    const EspbResult w2 = espb_aot_store_write_module(mod_id, 2u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz2, &off2);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    const uint32_t expected_off2 = (uint32_t)((off1 + sz1 + 15u) & ~15u);
    const bool v2_ok = (w2 == ESPB_OK && off2 == expected_off2 && gen == 2u && cat == 1u && cnt == 1u);
    printf("[AOT_STORE_TEST] write_v2 res=%d off=0x%lx gen=%lu cat=%u cnt=%lu ok=%d\n",
           (int)w2, (unsigned long)off2, (unsigned long)gen, (unsigned)cat, (unsigned long)cnt, v2_ok);
    ok = ok && v2_ok;

    /* 5. Corrupt Superblock B (0x1000) and verify automatic rollback to SB A (gen=1, v1). */
    esp_partition_erase_range(part, ESPB_AOT_OFF_SB_B, ESPB_AOT_SECTOR_SIZE);
    espb_aot_store_init(ESPB_AOT_PARTITION_LABEL);
    espb_aot_store_get_info(&gen, &cat, &cnt);
    EspbAotCatalogEntry entry;
    const EspbResult f1 = espb_aot_store_find(mod_id, &entry);
    const bool rb_ok = (f1 == ESPB_OK && gen == 1u && cat == 0u && entry.module_version == 1u && entry.data_offset == off1);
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

    /*
     * 8. Packed shared-page XIP: two modules in the SAME 64-KiB MMU page at
     *    non-page-aligned 4-KiB offsets stay independently mapped, executable
     *    and unloadable. Unloading A must not unmap B (shared page-map refcount).
     *    Note: flash erase/write requires unloading XIP mappings on the affected
     *    page first (ESP32 flash cache constraint).
     */
    const uint32_t mod_id_b = 0x1002u;
    const size_t sz_b = build_test_module(mod_buf, sizeof(mod_buf), 9u);
    uint32_t off_b = 0u;
    const EspbResult wb = espb_aot_store_write_module(
        mod_id_b, 1u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf, sz_b, &off_b);

    EspbAotCatalogEntry ea, eb;
    const bool find_both = (espb_aot_store_find(mod_id, &ea) == ESPB_OK &&
                            espb_aot_store_find(mod_id_b, &eb) == ESPB_OK);
    const bool same_page = find_both &&
        ((ea.data_offset / ESPB_AOT_MMU_PAGE_SIZE) == (eb.data_offset / ESPB_AOT_MMU_PAGE_SIZE));
    const bool non_page_aligned = find_both &&
        ((ea.data_offset % ESPB_AOT_MMU_PAGE_SIZE) != 0u ||
         (eb.data_offset % ESPB_AOT_MMU_PAGE_SIZE) != 0u);
    const bool sector_packed = find_both &&
        (eb.data_offset / ESPB_AOT_SECTOR_SIZE) ==
        (ea.data_offset / ESPB_AOT_SECTOR_SIZE) &&
        (eb.data_offset % ESPB_AOT_SECTOR_SIZE) != 0u;

    EspbInstance inst_a, inst_b;
    EspbModule mod_a, mod_b;
    EspbFunctionBody fbody_a, fbody_b;
    EspbJitCache cache_a, cache_b;
    init_stub_instance(&inst_a, &mod_a, &fbody_a, &cache_a);
    init_stub_instance(&inst_b, &mod_b, &fbody_b, &cache_b);
    EspbAotModuleHandle ha, hb;
    const EspbResult la = espb_aot_load_module_xip(&inst_a, mod_id, 2u, &ha);
    const EspbResult lb = espb_aot_load_module_xip(&inst_b, mod_id_b, 1u, &hb);
    const bool both_exec = run_stub_and_verify(&fbody_a) && run_stub_and_verify(&fbody_b);

    /* Unload A: B's bindings and its XIP mapping must survive. */
    espb_aot_unload_module(&inst_a, &ha);
    espb_jit_cache_free(&cache_a);
    inst_a.jit_cache = NULL;
    const bool b_survives_a_unload = (!ha.is_mapped && hb.is_mapped &&
        fbody_b.is_jit_compiled && run_stub_and_verify(&fbody_b));

    /* Unload B before flash erase/write on its page (ESP32 flash cache rule). */
    espb_aot_unload_module(&inst_b, &hb);
    uint8_t mod_buf_v3[512];
    const size_t sz_a3 = build_test_module(mod_buf_v3, sizeof(mod_buf_v3), 3u);
    const EspbResult wa3 = espb_aot_store_write_module(
        mod_id, 3u, ESPB_AOT_MOD_FLAG_XIP_READY, mod_buf_v3, sz_a3, NULL);
    const EspbResult la3 = espb_aot_load_module_xip(&inst_a, mod_id, 3u, &ha);
    const EspbResult lb2 = espb_aot_load_module_xip(&inst_b, mod_id_b, 1u, &hb);
    EspbAotCatalogEntry ea3;
    const bool find_a3 = (espb_aot_store_find(mod_id, &ea3) == ESPB_OK);
    const bool replace_non_overlap = find_a3 &&
        (ea3.data_offset + ea3.total_size <= eb.data_offset ||
         eb.data_offset + eb.total_size <= ea3.data_offset) &&
        (wa3 == ESPB_OK && la3 == ESPB_OK && lb2 == ESPB_OK);
    const bool both_exec_after_replace = run_stub_and_verify(&fbody_a) &&
        run_stub_and_verify(&fbody_b);
    const bool object_span_ok = find_a3 &&
        ((uintptr_t)fbody_a.jit_code >= (uintptr_t)ha.mapped_base) &&
        ((uintptr_t)fbody_a.jit_code < ((uintptr_t)ha.mapped_base + ha.mapped_size));

    espb_aot_unload_module(&inst_a, &ha);
    espb_aot_unload_module(&inst_b, &hb);
    espb_jit_cache_free(&cache_a);
    espb_jit_cache_free(&cache_b);
    inst_a.jit_cache = NULL;
    inst_b.jit_cache = NULL;

    const bool packed_ok = (wb == ESPB_OK && la == ESPB_OK && lb == ESPB_OK &&
                            same_page && non_page_aligned && sector_packed &&
                            both_exec && b_survives_a_unload &&
                            replace_non_overlap && both_exec_after_replace &&
                            object_span_ok);
    printf("[AOT_STORE_TEST] packed_shared_sector wb=%d off_b=0x%lx same_page=%d non_page=%d exec=%d survive=%d replace=%d ok=%d\n",
           (int)wb, (unsigned long)off_b, (int)same_page, (int)non_page_aligned,
           (int)both_exec, (int)b_survives_a_unload, (int)replace_non_overlap, (int)packed_ok);
    ok = ok && packed_ok;

    /*
     * 9. Cross-MMU-page object: 52 KiB (13 sectors) object at a non-64-KiB-aligned
     *    data_offset spans a 64-KiB boundary and maps 2 MMU pages, executing at
     *    an interior XIP pointer while its flash allocation stays 52 KiB (not 128 KiB).
     */
    const uint32_t big_cap = 0xD000u; /* 52 KiB */
    uint8_t *big_buf = (uint8_t *)calloc(1u, big_cap);
    bool cross_page_ok = false;
    if (big_buf) {
        const size_t small_sz = build_test_module(big_buf, big_cap, 77u);
        if (small_sz > 0u && small_sz < big_cap) {
            EspbAotModuleHeader bh;
            memcpy(&bh, big_buf, sizeof(bh));
            bh.mod_crc32 = 0u;
            memcpy(big_buf, &bh, sizeof(bh));
            bh.mod_crc32 = espb_aot_calc_module_crc32(big_buf, big_cap);
            memcpy(big_buf, &bh, sizeof(bh));

            const uint32_t mod_id_c = 0x1003u;
            uint32_t off_c = 0u;
            const EspbResult wc = espb_aot_store_write_module(
                mod_id_c, 1u, ESPB_AOT_MOD_FLAG_XIP_READY, big_buf, big_cap, &off_c);
            EspbAotCatalogEntry ec;
            const bool fc = (espb_aot_store_find(mod_id_c, &ec) == ESPB_OK);
            EspbInstance inst_c;
            EspbModule mod_c;
            EspbFunctionBody fbody_c;
            EspbJitCache cache_c;
            init_stub_instance(&inst_c, &mod_c, &fbody_c, &cache_c);
            EspbAotModuleHandle hc;
            const EspbResult lc = espb_aot_load_module_xip(&inst_c, mod_id_c, 1u, &hc);
            const bool crosses_64k = fc &&
                (ec.data_offset / ESPB_AOT_MMU_PAGE_SIZE) !=
                ((ec.data_offset + ec.total_size - 1u) / ESPB_AOT_MMU_PAGE_SIZE);
            const uint32_t alloc_c = (uint32_t)espb_aot_store_flash_alloc_size(ec.total_size);
            cross_page_ok = (wc == ESPB_OK && lc == ESPB_OK && crosses_64k &&
                             (ec.data_offset % ESPB_AOT_MMU_PAGE_SIZE) != 0u &&
                             alloc_c == big_cap &&
                             (size_t)hc.mapped_size == ec.total_size &&
                             run_stub_and_verify(&fbody_c));
            printf("[AOT_STORE_TEST] cross_page off=0x%lx size=0x%lx alloc=%lu map_size=%u crosses=%d ok=%d\n",
                   (unsigned long)off_c, (unsigned long)ec.total_size, (unsigned long)alloc_c,
                   (unsigned)hc.mapped_size, (int)crosses_64k, (int)cross_page_ok);
            /* 10. Active-page write guard: the AOT partition is 256 KiB (four
             * 64-KiB pages). C occupies pages 0-1. The allocator must skip those
             * active pages and place D into pages 2-3; once both XIP objects are
             * mapped, every partition page is active and another write must fail. */
            bool active_guard_ok = false;
            if (cross_page_ok) {
                const uint32_t mod_id_d = 0x1004u;
                const uint32_t guard_big_cap = ESPB_AOT_MMU_PAGE_SIZE + 0x1000u;
                uint8_t *guard_big_buf = (uint8_t *)calloc(1u, guard_big_cap);
                if (guard_big_buf) {
                    const size_t guard_big_sz = build_test_module(guard_big_buf, guard_big_cap, 99u);
                    EspbAotModuleHeader gh;
                    memcpy(&gh, guard_big_buf, sizeof(gh));
                    gh.mod_crc32 = 0u;
                    memcpy(guard_big_buf, &gh, sizeof(gh));
                    gh.mod_crc32 = espb_aot_calc_module_crc32(guard_big_buf, guard_big_cap);
                    memcpy(guard_big_buf, &gh, sizeof(gh));

                    uint32_t off_d = 0u;
                    const EspbResult wd = (guard_big_sz > 0u && guard_big_sz < guard_big_cap)
                        ? espb_aot_store_write_module(
                            mod_id_d, 1u, ESPB_AOT_MOD_FLAG_XIP_READY,
                            guard_big_buf, guard_big_cap, &off_d)
                        : ESPB_ERR_INVALID_STATE;
                    EspbInstance inst_d;
                    EspbModule mod_d;
                    EspbFunctionBody fbody_d;
                    EspbJitCache cache_d;
                    init_stub_instance(&inst_d, &mod_d, &fbody_d, &cache_d);
                    EspbAotModuleHandle hd = {0};
                    hd.page_map_slot = -1;
                    const EspbResult ld_d = (wd == ESPB_OK)
                        ? espb_aot_load_module_xip(&inst_d, mod_id_d, 1u, &hd)
                        : ESPB_ERR_INVALID_STATE;

                    const uint32_t page_count = (uint32_t)(part->size / ESPB_AOT_MMU_PAGE_SIZE);
                    const uint32_t c_first = ec.data_offset / ESPB_AOT_MMU_PAGE_SIZE;
                    const uint32_t c_last = (ec.data_offset + ec.total_size - 1u) / ESPB_AOT_MMU_PAGE_SIZE;
                    EspbAotCatalogEntry ed;
                    const bool find_d = (espb_aot_store_find(mod_id_d, &ed) == ESPB_OK);
                    const uint32_t d_first = find_d ? ed.data_offset / ESPB_AOT_MMU_PAGE_SIZE : UINT32_MAX;
                    const uint32_t d_last = find_d
                        ? (ed.data_offset + ed.total_size - 1u) / ESPB_AOT_MMU_PAGE_SIZE
                        : UINT32_MAX;
                    const bool all_pages_mapped = find_d && page_count == 4u &&
                        c_first == 0u && c_last == 1u &&
                        d_first == 2u && d_last == 3u &&
                        hc.is_mapped && hd.is_mapped;

                    uint8_t guard_buf[512];
                    const size_t guard_sz = build_test_module(guard_buf, sizeof(guard_buf), 88u);
                    const EspbResult wg = all_pages_mapped
                        ? espb_aot_store_write_module(
                            0x1005u, 1u, ESPB_AOT_MOD_FLAG_XIP_READY,
                            guard_buf, guard_sz, NULL)
                        : ESPB_ERR_INVALID_STATE;
                    active_guard_ok = (wd == ESPB_OK && ld_d == ESPB_OK &&
                        all_pages_mapped && wg == ESPB_ERR_INVALID_STATE &&
                        run_stub_and_verify(&fbody_c) && run_stub_and_verify(&fbody_d));
                    printf("[AOT_STORE_TEST] active_page_guard wd=%d off_d=0x%lx pages=%lu wg=%d ok=%d\n",
                           (int)wd, (unsigned long)off_d, (unsigned long)page_count,
                           (int)wg, (int)active_guard_ok);

                    espb_aot_unload_module(&inst_d, &hd);
                    espb_jit_cache_free(&cache_d);
                    free(guard_big_buf);
                }
            }
            espb_aot_unload_module(&inst_c, &hc);
            espb_jit_cache_free(&cache_c);
            cross_page_ok = cross_page_ok && active_guard_ok;
        }
        free(big_buf);
    }
    ok = ok && cross_page_ok;

    /* 11. Unified espb_src (EspbBlobStore, MMAP_DATA) tests:
     *     streaming chunks, abort safety, CRC rejection, 16-byte packing,
     *     zero-copy DROM readback, and active-page guard. */
    bool src_store_ok = false;
    {
        const esp_partition_t *src_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESPB_SRC_PARTITION_SUBTYPE, ESPB_SRC_PARTITION_LABEL);
        if (src_part && esp_partition_erase_range(src_part, 0u, src_part->size) == ESP_OK) {
            EspbBlobStore *src = (EspbBlobStore *)calloc(1u, sizeof(EspbBlobStore));
            uint8_t *b1 = (uint8_t *)malloc(700u);
            uint8_t *b2 = (uint8_t *)malloc(300u);
            if (src && b1 && b2) {
                for (size_t i = 0; i < 700u; ++i) b1[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
                for (size_t i = 0; i < 300u; ++i) b2[i] = (uint8_t)((i * 19u + 71u) & 0xFFu);
                const uint32_t crc1 = espb_blob_calc_bytes_crc32(b1, 700u);
                const uint32_t crc2 = espb_blob_calc_bytes_crc32(b2, 300u);

                const EspbBlobStoreConfig scfg = {
                    .partition_label = ESPB_SRC_PARTITION_LABEL,
                    .partition_subtype = ESPB_SRC_PARTITION_SUBTYPE,
                    .magic_sb = ESPB_SRC_MAGIC_SB,
                    .format_version = ESPB_SRC_FMT_VER,
                    .mmap_type = ESP_PARTITION_MMAP_DATA,
                };
                EspbResult sr = espb_blob_store_init(src, &scfg);
                /* Chunked streaming write of 0x5001 v1 */
                EspbBlobWriter w;
                uint32_t off1 = 0u, off2 = 0u;
                bool stream_ok = (sr == ESPB_OK) &&
                    (espb_blob_store_write_begin(src, &w, 0x5001u, 1u, 0u, 0u, 0u, 0u, 700u) == ESPB_OK) &&
                    (espb_blob_store_write_chunk(&w, b1, 173u) == ESPB_OK) &&
                    (espb_blob_store_write_chunk(&w, b1 + 173u, 250u) == ESPB_OK) &&
                    (espb_blob_store_write_chunk(&w, b1 + 423u, 277u) == ESPB_OK) &&
                    (espb_blob_store_write_commit(&w, crc1, &off1) == ESPB_OK);

                /* Aborted write must leave v1 untouched */
                bool abort_ok = (espb_blob_store_write_begin(src, &w, 0x5001u, 2u, 0u, 0u, 0u, 0u, 300u) == ESPB_OK) &&
                    (espb_blob_store_write_chunk(&w, b2, 128u) == ESPB_OK);
                espb_blob_store_write_abort(&w);
                EspbBlobCatalogEntry e1;
                abort_ok = abort_ok &&
                    (espb_blob_store_find(src, 0x5001u, &e1) == ESPB_OK) &&
                    (e1.version == 1u) && (e1.mod_crc32 == crc1);

                /* Bad CRC commit must be rejected and leave v1 untouched */
                bool crc_rej_ok = (espb_blob_store_write_begin(src, &w, 0x5001u, 3u, 0u, 0u, 0u, 0u, 300u) == ESPB_OK) &&
                    (espb_blob_store_write_chunk(&w, b2, 300u) == ESPB_OK) &&
                    (espb_blob_store_write_commit(&w, 0xDEADBEEFu, NULL) == ESPB_ERR_VALIDATION_FAILED) &&
                    (espb_blob_store_find(src, 0x5001u, &e1) == ESPB_OK) &&
                    (e1.version == 1u);

                /* Second blob packed 16-byte aligned on the same 64-KiB page */
                bool pack_ok = (espb_blob_store_write_blob(
                    src, 0x5002u, 1u, 0u, 0u, 0u, 0u, b2, 300u, crc2, &off2) == ESPB_OK) &&
                    ((off2 % ESPB_BLOB_OBJECT_ALIGN) == 0u) &&
                    ((off1 / ESPB_BLOB_MMU_PAGE_SIZE) == (off2 / ESPB_BLOB_MMU_PAGE_SIZE));

                /* Zero-copy MMAP_DATA readback + active-page guard */
                EspbBlobMapHandle mh1, mh2;
                bool map_ok = (espb_blob_store_map(src, 0x5001u, &mh1) == ESPB_OK) &&
                    (espb_blob_store_map(src, 0x5002u, &mh2) == ESPB_OK) &&
                    mh1.is_mapped && mh2.is_mapped &&
                    (mh1.mapped_size == 700u) && (mh2.mapped_size == 300u) &&
                    (memcmp(mh1.mapped_base, b1, 700u) == 0) &&
                    (memcmp(mh2.mapped_base, b2, 300u) == 0);
                /* With only page 0 mapped (128-KiB partition), write must skip page 0
                 * and safely land on unmapped page 1 (>= 0x10000). */
                uint32_t off3 = 0u;
                EspbBlobMapHandle mh3;
                const EspbResult w3 = espb_blob_store_write_blob(
                    src, 0x5003u, 1u, 0u, 0u, 0u, 0u, b2, 100u, 0u, &off3);
                const bool page_skip_ok = (w3 == ESPB_OK) && (off3 >= ESPB_BLOB_MMU_PAGE_SIZE);
                const bool map3_ok = page_skip_ok && (espb_blob_store_map(src, 0x5003u, &mh3) == ESPB_OK);
                /* Now BOTH 64-KiB pages are mapped; writing must refuse with INVALID_STATE. */
                const EspbResult wg = espb_blob_store_write_blob(
                    src, 0x5004u, 1u, 0u, 0u, 0u, 0u, b2, 100u, 0u, NULL);
                const bool guard_ok = page_skip_ok && map3_ok && (wg == ESPB_ERR_INVALID_STATE);
                if (map3_ok) {
                    espb_blob_store_unmap(src, &mh3);
                }
                espb_blob_store_unmap(src, &mh1);
                espb_blob_store_unmap(src, &mh2);
                espb_blob_store_deinit(src);

                src_store_ok = stream_ok && abort_ok && crc_rej_ok && pack_ok && map_ok && guard_ok;
                printf("[AOT_STORE_TEST] src_blob_store stream=%d abort=%d crc_rej=%d pack=%d map=%d guard=%d off1=0x%lx off2=0x%lx ok=%d\n",
                       (int)stream_ok, (int)abort_ok, (int)crc_rej_ok, (int)pack_ok,
                       (int)map_ok, (int)guard_ok, (unsigned long)off1, (unsigned long)off2,
                       (int)src_store_ok);
            }
            free(b2);
            free(b1);
            free(src);
        }
    }
    ok = ok && src_store_ok;

    const bool heap_ok_final = heap_caps_check_integrity_all(true);
    printf("[AOT_STORE_TEST] final_heap_ok=%d\n", (int)heap_ok_final);
    ok = ok && heap_ok_final;

    printf("[AOT_STORE_TEST] RESULT=%s\n", ok ? "PASS" : "FAIL");
}
