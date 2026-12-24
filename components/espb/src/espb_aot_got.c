/*
 * espb component - Fixed-address Runtime GOT (ABI v2)
 * Compiled only when CONFIG_ESPB_ENABLE_AOT=y.
 */
#include "espb_aot.h"

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT

#include "esp_log.h"
#include "esp_memory_utils.h"
#include "soc/soc_memory_layout.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Reserve the fixed GOT DRAM region so heap_caps never allocates it. */
SOC_RESERVE_MEMORY_REGION(ESPB_AOT_GOT_BASE,
                          ESPB_AOT_GOT_BASE + ESPB_AOT_GOT_SIZE,
                          espb_aot_got);

static const char *TAG = "espb_aot_got";
static bool s_got_initialized = false;
static bool s_aot_codegen_active = false;
static bool s_jit_precompile_suppressed = false;

/* Common external runtime symbols (slots 0..10; memcpy/memset from <string.h>). */
extern void espb_heap_free(void);
extern void espb_heap_malloc(void);
extern void espb_heap_realloc(void);
extern void espb_jit_call_indirect(void);
extern void espb_jit_call_indirect_ptr(void);
extern void espb_jit_heap_calloc(void);
extern void espb_jit_ld_global(void);
extern void espb_jit_ld_global_addr(void);
extern void espb_jit_st_global(void);

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
/* Xtensa external helper symbols (slots 11..87). */
extern void jit_helper_divs64(void);
extern void jit_helper_divu64(void);
extern void jit_helper_rems64(void);
extern void jit_helper_remu64(void);
extern void jit_helper_memory_init(void);
extern void jit_helper_data_drop(void);
extern void jit_helper_table_copy(void);
extern void jit_helper_table_fill(void);
extern void jit_helper_table_get(void);
extern void jit_helper_table_init(void);
extern void jit_helper_table_set(void);
extern void jit_helper_table_size(void);
extern void jit_helper_fadd_f32_bits(void);
extern void jit_helper_fsub_f32_bits(void);
extern void jit_helper_fmul_f32_bits(void);
extern void jit_helper_fdiv_f32_bits(void);
extern void jit_helper_fmin_f32_bits(void);
extern void jit_helper_fmax_f32_bits(void);
extern void jit_helper_fsqrt_f32_bits(void);
extern void jit_helper_fmin_f64_bits(void);
extern void jit_helper_fmax_f64_bits(void);
extern void jit_helper_fsqrt_f64_bits(void);
extern void jit_helper_fpromote_f32_to_f64_bits(void);
extern void jit_helper_fpround_f64_to_f32_bits(void);
extern void jit_helper_cmp_eq_f32(void);
extern void jit_helper_cmp_ne_f32(void);
extern void jit_helper_cmp_lt_f32(void);
extern void jit_helper_cmp_gt_f32(void);
extern void jit_helper_cmp_le_f32(void);
extern void jit_helper_cmp_ge_f32(void);
extern void jit_helper_cmp_eq_f64(void);
extern void jit_helper_cmp_ne_f64(void);
extern void jit_helper_cmp_lt_f64(void);
extern void jit_helper_cmp_gt_f64(void);
extern void jit_helper_cmp_le_f64(void);
extern void jit_helper_cmp_ge_f64(void);
extern void jit_helper_cvt_f64_i64(void);
extern void jit_helper_cvt_f64_u32(void);
extern void jit_helper_cvt_f64_u64(void);
extern void jit_helper_cvt_i32_f32_bits(void);
extern void jit_helper_cvt_i32_f64_bits(void);
extern void jit_helper_cvt_i64_f32_bits(void);
extern void jit_helper_cvt_i64_f64_bits(void);
extern void jit_helper_cvt_u32_f32_bits(void);
extern void jit_helper_cvt_u32_f64_bits(void);
extern void jit_helper_cvt_u64_f32_bits(void);
extern void espb_jit_alloca_ex(void);
extern void espb_jit_call_import_xt(void);
extern void jit_call_espb_function_xtensa(void);
extern void jit_helper_fadd_f64_bits(void);
extern void jit_helper_fsub_f64_bits(void);
extern void jit_helper_fmul_f64_bits(void);
extern void jit_helper_fdiv_f64_bits(void);
extern void jit_helper_cvt_f32_i32_bits(void);
extern void jit_helper_cvt_f32_i64_bits(void);
extern void jit_helper_cvt_f32_u32_bits(void);
extern void jit_helper_cvt_f32_u64_bits(void);
extern void jit_helper_cvt_f64_i32_bits(void);
extern void jit_xtensa_cmp_i64_ordered(void);
extern void jit_xtensa_atomic_load_4(void);
extern void jit_xtensa_atomic_store_4(void);
extern void jit_xtensa_atomic_fetch_add_4(void);
extern void jit_xtensa_atomic_fetch_sub_4(void);
extern void jit_xtensa_atomic_fetch_and_4(void);
extern void jit_xtensa_atomic_fetch_or_4(void);
extern void jit_xtensa_atomic_fetch_xor_4(void);
extern void jit_xtensa_atomic_exchange_4(void);
extern void jit_xtensa_atomic_cmpxchg_4_val(void);
extern void jit_xtensa_atomic_load_8(void);
extern void jit_xtensa_atomic_store_8(void);
extern void jit_xtensa_atomic_fetch_add_8(void);
extern void jit_xtensa_atomic_fetch_sub_8(void);
extern void jit_xtensa_atomic_fetch_and_8(void);
extern void jit_xtensa_atomic_fetch_or_8(void);
extern void jit_xtensa_atomic_fetch_xor_8(void);
extern void jit_xtensa_atomic_exchange_8(void);
extern void jit_xtensa_atomic_cmpxchg_8_val(void);
#elif defined(CONFIG_IDF_TARGET_ARCH_RISCV)
/* RISC-V external helper symbols (slots 89..90); 11..56, 88, 91..107 are static in jit_riscv.c. */
extern void espb_jit_call_import(void);
extern void jit_call_espb_function(void);
extern void espb_aot_got_fill_riscv_static(void **got);
#endif

uint32_t espb_aot_instance_layout_hash(void) {
    /* FNV-1a 32-bit hash over the exact EspbInstance/Value layout used by JIT codegen. */
    const uint32_t fields[4] = {
        (uint32_t)sizeof(Value),
        (uint32_t)offsetof(EspbInstance, memory_data),
        (uint32_t)offsetof(EspbInstance, globals_data),
        (uint32_t)offsetof(EspbInstance, global_offsets),
    };
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < 4; ++i) {
        uint32_t v = fields[i];
        for (int b = 0; b < 4; ++b) {
            h ^= (v & 0xFFu);
            h *= 16777619u;
            v >>= 8;
        }
    }
    return h;
}

EspbResult espb_aot_got_init(void) {
    void **const got = (void **)(uintptr_t)ESPB_AOT_GOT_BASE;
    if (!esp_ptr_in_dram((const void *)got)) {
        ESP_LOGE(TAG, "ESPB_AOT_GOT_BASE=0x%08lx is not in DRAM!", (unsigned long)ESPB_AOT_GOT_BASE);
        return ESPB_ERR_INVALID_STATE;
    }

    memset(got, 0, ESPB_AOT_GOT_SIZE);

    /* Common external slots 0..10 */
    got[ESPB_AOT_GOT_ESPB_HEAP_FREE] = (void *)&espb_heap_free;
    got[ESPB_AOT_GOT_ESPB_HEAP_MALLOC] = (void *)&espb_heap_malloc;
    got[ESPB_AOT_GOT_ESPB_HEAP_REALLOC] = (void *)&espb_heap_realloc;
    got[ESPB_AOT_GOT_ESPB_JIT_CALL_INDIRECT] = (void *)&espb_jit_call_indirect;
    got[ESPB_AOT_GOT_ESPB_JIT_CALL_INDIRECT_PTR] = (void *)&espb_jit_call_indirect_ptr;
    got[ESPB_AOT_GOT_ESPB_JIT_HEAP_CALLOC] = (void *)&espb_jit_heap_calloc;
    got[ESPB_AOT_GOT_ESPB_JIT_LD_GLOBAL] = (void *)&espb_jit_ld_global;
    got[ESPB_AOT_GOT_ESPB_JIT_LD_GLOBAL_ADDR] = (void *)&espb_jit_ld_global_addr;
    got[ESPB_AOT_GOT_ESPB_JIT_ST_GLOBAL] = (void *)&espb_jit_st_global;
    got[ESPB_AOT_GOT_MEMCPY] = (void *)&memcpy;
    got[ESPB_AOT_GOT_MEMSET] = (void *)&memset;

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
    /* Xtensa slots 11..87 */
    got[ESPB_AOT_GOT_JIT_HELPER_DIVS64] = (void *)&jit_helper_divs64;
    got[ESPB_AOT_GOT_JIT_HELPER_DIVU64] = (void *)&jit_helper_divu64;
    got[ESPB_AOT_GOT_JIT_HELPER_REMS64] = (void *)&jit_helper_rems64;
    got[ESPB_AOT_GOT_JIT_HELPER_REMU64] = (void *)&jit_helper_remu64;
    got[ESPB_AOT_GOT_JIT_HELPER_MEMORY_INIT] = (void *)&jit_helper_memory_init;
    got[ESPB_AOT_GOT_JIT_HELPER_DATA_DROP] = (void *)&jit_helper_data_drop;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_COPY] = (void *)&jit_helper_table_copy;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_FILL] = (void *)&jit_helper_table_fill;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_GET] = (void *)&jit_helper_table_get;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_INIT] = (void *)&jit_helper_table_init;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_SET] = (void *)&jit_helper_table_set;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_SIZE] = (void *)&jit_helper_table_size;
    got[ESPB_AOT_GOT_JIT_HELPER_FADD_F32_BITS] = (void *)&jit_helper_fadd_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSUB_F32_BITS] = (void *)&jit_helper_fsub_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMUL_F32_BITS] = (void *)&jit_helper_fmul_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FDIV_F32_BITS] = (void *)&jit_helper_fdiv_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMIN_F32_BITS] = (void *)&jit_helper_fmin_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMAX_F32_BITS] = (void *)&jit_helper_fmax_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSQRT_F32_BITS] = (void *)&jit_helper_fsqrt_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMIN_F64_BITS] = (void *)&jit_helper_fmin_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMAX_F64_BITS] = (void *)&jit_helper_fmax_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSQRT_F64_BITS] = (void *)&jit_helper_fsqrt_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FPROMOTE_F32_TO_F64_BITS] = (void *)&jit_helper_fpromote_f32_to_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FPROUND_F64_TO_F32_BITS] = (void *)&jit_helper_fpround_f64_to_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F32] = (void *)&jit_helper_cmp_eq_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F32] = (void *)&jit_helper_cmp_ne_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F32] = (void *)&jit_helper_cmp_lt_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F32] = (void *)&jit_helper_cmp_gt_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F32] = (void *)&jit_helper_cmp_le_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F32] = (void *)&jit_helper_cmp_ge_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F64] = (void *)&jit_helper_cmp_eq_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F64] = (void *)&jit_helper_cmp_ne_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F64] = (void *)&jit_helper_cmp_lt_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F64] = (void *)&jit_helper_cmp_gt_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F64] = (void *)&jit_helper_cmp_le_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F64] = (void *)&jit_helper_cmp_ge_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I64] = (void *)&jit_helper_cvt_f64_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U32] = (void *)&jit_helper_cvt_f64_u32;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U64] = (void *)&jit_helper_cvt_f64_u64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F32_BITS] = (void *)&jit_helper_cvt_i32_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F64_BITS] = (void *)&jit_helper_cvt_i32_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F32_BITS] = (void *)&jit_helper_cvt_i64_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F64_BITS] = (void *)&jit_helper_cvt_i64_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F32_BITS] = (void *)&jit_helper_cvt_u32_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F64_BITS] = (void *)&jit_helper_cvt_u32_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U64_F32_BITS] = (void *)&jit_helper_cvt_u64_f32_bits;
    got[ESPB_AOT_GOT_ESPB_JIT_ALLOCA_EX] = (void *)&espb_jit_alloca_ex;
    got[ESPB_AOT_GOT_ESPB_JIT_CALL_IMPORT_XT] = (void *)&espb_jit_call_import_xt;
    got[ESPB_AOT_GOT_JIT_CALL_ESPB_FUNCTION_XTENSA] = (void *)&jit_call_espb_function_xtensa;
    got[ESPB_AOT_GOT_JIT_HELPER_FADD_F64_BITS] = (void *)&jit_helper_fadd_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSUB_F64_BITS] = (void *)&jit_helper_fsub_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMUL_F64_BITS] = (void *)&jit_helper_fmul_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FDIV_F64_BITS] = (void *)&jit_helper_fdiv_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I32_BITS] = (void *)&jit_helper_cvt_f32_i32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I64_BITS] = (void *)&jit_helper_cvt_f32_i64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U32_BITS] = (void *)&jit_helper_cvt_f32_u32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U64_BITS] = (void *)&jit_helper_cvt_f32_u64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I32_BITS] = (void *)&jit_helper_cvt_f64_i32_bits;
    got[ESPB_AOT_GOT_JIT_XTENSA_CMP_I64_ORDERED] = (void *)&jit_xtensa_cmp_i64_ordered;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_LOAD_4] = (void *)&jit_xtensa_atomic_load_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_STORE_4] = (void *)&jit_xtensa_atomic_store_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_ADD_4] = (void *)&jit_xtensa_atomic_fetch_add_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_SUB_4] = (void *)&jit_xtensa_atomic_fetch_sub_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_AND_4] = (void *)&jit_xtensa_atomic_fetch_and_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_OR_4] = (void *)&jit_xtensa_atomic_fetch_or_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_XOR_4] = (void *)&jit_xtensa_atomic_fetch_xor_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_EXCHANGE_4] = (void *)&jit_xtensa_atomic_exchange_4;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_CMPXCHG_4_VAL] = (void *)&jit_xtensa_atomic_cmpxchg_4_val;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_LOAD_8] = (void *)&jit_xtensa_atomic_load_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_STORE_8] = (void *)&jit_xtensa_atomic_store_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_ADD_8] = (void *)&jit_xtensa_atomic_fetch_add_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_SUB_8] = (void *)&jit_xtensa_atomic_fetch_sub_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_AND_8] = (void *)&jit_xtensa_atomic_fetch_and_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_OR_8] = (void *)&jit_xtensa_atomic_fetch_or_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_XOR_8] = (void *)&jit_xtensa_atomic_fetch_xor_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_EXCHANGE_8] = (void *)&jit_xtensa_atomic_exchange_8;
    got[ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_CMPXCHG_8_VAL] = (void *)&jit_xtensa_atomic_cmpxchg_8_val;
#elif defined(CONFIG_IDF_TARGET_ARCH_RISCV)
    /* RISC-V external slots 89..90 + static helpers 11..56, 88, 91..107 */
    got[ESPB_AOT_GOT_ESPB_JIT_CALL_IMPORT] = (void *)&espb_jit_call_import;
    got[ESPB_AOT_GOT_JIT_CALL_ESPB_FUNCTION] = (void *)&jit_call_espb_function;
    espb_aot_got_fill_riscv_static(got);
#endif

    s_got_initialized = true;
    ESP_LOGI(TAG, "Initialized GOT ABI v%u at 0x%08lx (%u bytes, layout_hash=0x%08lx)",
             (unsigned)ESPB_AOT_GOT_VER,
             (unsigned long)ESPB_AOT_GOT_BASE,
             (unsigned)ESPB_AOT_GOT_SIZE,
             (unsigned long)espb_aot_instance_layout_hash());
    return ESPB_OK;
}

void **espb_aot_got_get_base(void) {
    return (void **)(uintptr_t)ESPB_AOT_GOT_BASE;
}

bool espb_aot_got_is_initialized(void) {
    return s_got_initialized;
}

bool espb_aot_codegen_is_active(void) {
    return s_aot_codegen_active;
}

void espb_aot_codegen_set_active(bool active) {
    s_aot_codegen_active = active;
}

bool espb_aot_is_jit_precompile_suppressed(void) {
    return s_jit_precompile_suppressed;
}

void espb_aot_set_jit_precompile_suppressed(bool suppressed) {
    s_jit_precompile_suppressed = suppressed;
}

int32_t espb_aot_got_lookup_slot(uintptr_t fn_addr) {
    if (!s_got_initialized || fn_addr == 0u) {
        return -1;
    }
    void **const got = (void **)(uintptr_t)ESPB_AOT_GOT_BASE;
    for (uint32_t i = 0; i < (uint32_t)ESPB_AOT_GOT_USED_SLOTS; ++i) {
        if ((uintptr_t)got[i] == fn_addr) {
            return (int32_t)i;
        }
    }
    return -1;
}

#endif /* CONFIG_ESPB_ENABLE_AOT */
