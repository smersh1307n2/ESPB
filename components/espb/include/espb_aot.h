/*
 * espb component - On-device AOT runtime contract (ABI v2)
 * Compiled only when CONFIG_ESPB_ENABLE_AOT=y (zero overhead otherwise).
 */
#pragma once

#include "sdkconfig.h"

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT

#ifndef __ASSEMBLER__
#include "espb_blob_store.h"
#include "espb_interpreter_common_types.h"
#include "esp_partition.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
#endif /* __ASSEMBLER__ */

#define ESPB_AOT_PARTITION_LABEL  "espb_aot"
#define ESPB_AOT_PARTITION_SUBTYPE 0x40u

#define ESPB_AOT_MAGIC_SB         0x544F4145u  /* "EAOT" */
#define ESPB_AOT_MAGIC_MOD        0x4D544F41u  /* "AOTM" */
#define ESPB_AOT_FMT_VER          3u
#define ESPB_AOT_GOT_VER          2u
#define ESPB_AOT_GOT_SLOTS        128u
#define ESPB_AOT_GOT_SIZE         (ESPB_AOT_GOT_SLOTS * 4u) /* 512 bytes */

#define ESPB_AOT_SECTOR_SIZE      0x1000u   /* 4 KB flash erase sector */
#define ESPB_AOT_MMU_PAGE_SIZE    0x10000u  /* 64 KB MMU XIP alignment */

#define ESPB_AOT_OFF_SB_A         0x0000u
#define ESPB_AOT_OFF_SB_B         0x1000u
#define ESPB_AOT_OFF_CAT_A        0x2000u
#define ESPB_AOT_OFF_CAT_B        0x3000u
/* Four 4-KiB metadata sectors (SB A/B, Catalog A/B); packed pool follows. */
#define ESPB_AOT_OFF_POOL         0x4000u
/* Flash allocation unit: one erase sector. Multiple objects share 64-KiB MMU pages. */
#define ESPB_AOT_STORE_ALLOC_ALIGN ESPB_AOT_SECTOR_SIZE

#define ESPB_AOT_MAX_MODULES      64u

#define ESPB_AOT_ARCH_ESP32       1u
#define ESPB_AOT_ARCH_ESP32C3     2u

#define ESPB_AOT_MOD_FLAG_INTERNAL_ABI (1u << 0)
#define ESPB_AOT_MOD_FLAG_XIP_READY    (1u << 1)
#define ESPB_AOT_MOD_FLAG_USE_A15_LEAF (1u << 2)

#if defined(CONFIG_IDF_TARGET_ESP32)
/* Verified in QEMU (run 51058684434): top 512 B of SRAM2 below ROM data (0x3FFE0000). */
#define ESPB_AOT_GOT_BASE         0x3FFDFE00
#define ESPB_AOT_ARCH_ID          ESPB_AOT_ARCH_ESP32
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
/* Verified in QEMU (run 51058684434): 512 B below ROM boundary (0x3FCCE710). */
#define ESPB_AOT_GOT_BASE         0x3FCCE000
#define ESPB_AOT_ARCH_ID          ESPB_AOT_ARCH_ESP32C3
#else
#error "ESPB_ENABLE_AOT currently supports CONFIG_IDF_TARGET_ESP32 and CONFIG_IDF_TARGET_ESP32C3"
#endif

#define ESPB_AOT_GOT_SLOT_MEMCPY  9

#ifndef __ASSEMBLER__
typedef enum {
    ESPB_AOT_GOT_ESPB_HEAP_FREE = 0,
    ESPB_AOT_GOT_ESPB_HEAP_MALLOC = 1,
    ESPB_AOT_GOT_ESPB_HEAP_REALLOC = 2,
    ESPB_AOT_GOT_ESPB_JIT_CALL_INDIRECT = 3,
    ESPB_AOT_GOT_ESPB_JIT_CALL_INDIRECT_PTR = 4,
    ESPB_AOT_GOT_ESPB_JIT_HEAP_CALLOC = 5,
    ESPB_AOT_GOT_ESPB_JIT_LD_GLOBAL = 6,
    ESPB_AOT_GOT_ESPB_JIT_LD_GLOBAL_ADDR = 7,
    ESPB_AOT_GOT_ESPB_JIT_ST_GLOBAL = 8,
    ESPB_AOT_GOT_MEMCPY = 9,
    ESPB_AOT_GOT_MEMSET = 10,
    ESPB_AOT_GOT_JIT_HELPER_DIVS64 = 11,
    ESPB_AOT_GOT_JIT_HELPER_DIVU64 = 12,
    ESPB_AOT_GOT_JIT_HELPER_REMS64 = 13,
    ESPB_AOT_GOT_JIT_HELPER_REMU64 = 14,
    ESPB_AOT_GOT_JIT_HELPER_MEMORY_INIT = 15,
    ESPB_AOT_GOT_JIT_HELPER_DATA_DROP = 16,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_COPY = 17,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_FILL = 18,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_GET = 19,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_INIT = 20,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_SET = 21,
    ESPB_AOT_GOT_JIT_HELPER_TABLE_SIZE = 22,
    ESPB_AOT_GOT_JIT_HELPER_FADD_F32_BITS = 23,
    ESPB_AOT_GOT_JIT_HELPER_FSUB_F32_BITS = 24,
    ESPB_AOT_GOT_JIT_HELPER_FMUL_F32_BITS = 25,
    ESPB_AOT_GOT_JIT_HELPER_FDIV_F32_BITS = 26,
    ESPB_AOT_GOT_JIT_HELPER_FMIN_F32_BITS = 27,
    ESPB_AOT_GOT_JIT_HELPER_FMAX_F32_BITS = 28,
    ESPB_AOT_GOT_JIT_HELPER_FSQRT_F32_BITS = 29,
    ESPB_AOT_GOT_JIT_HELPER_FMIN_F64_BITS = 30,
    ESPB_AOT_GOT_JIT_HELPER_FMAX_F64_BITS = 31,
    ESPB_AOT_GOT_JIT_HELPER_FSQRT_F64_BITS = 32,
    ESPB_AOT_GOT_JIT_HELPER_FPROMOTE_F32_TO_F64_BITS = 33,
    ESPB_AOT_GOT_JIT_HELPER_FPROUND_F64_TO_F32_BITS = 34,
    ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F32 = 35,
    ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F32 = 36,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F32 = 37,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F32 = 38,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F32 = 39,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F32 = 40,
    ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F64 = 41,
    ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F64 = 42,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F64 = 43,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F64 = 44,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F64 = 45,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F64 = 46,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I64 = 47,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U32 = 48,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U64 = 49,
    ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F32_BITS = 50,
    ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F64_BITS = 51,
    ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F32_BITS = 52,
    ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F64_BITS = 53,
    ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F32_BITS = 54,
    ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F64_BITS = 55,
    ESPB_AOT_GOT_JIT_HELPER_CVT_U64_F32_BITS = 56,
    ESPB_AOT_GOT_ESPB_JIT_ALLOCA_EX = 57,
    ESPB_AOT_GOT_ESPB_JIT_CALL_IMPORT_XT = 58,
    ESPB_AOT_GOT_JIT_CALL_ESPB_FUNCTION_XTENSA = 59,
    ESPB_AOT_GOT_JIT_HELPER_FADD_F64_BITS = 60,
    ESPB_AOT_GOT_JIT_HELPER_FSUB_F64_BITS = 61,
    ESPB_AOT_GOT_JIT_HELPER_FMUL_F64_BITS = 62,
    ESPB_AOT_GOT_JIT_HELPER_FDIV_F64_BITS = 63,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I32_BITS = 64,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I64_BITS = 65,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U32_BITS = 66,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U64_BITS = 67,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I32_BITS = 68,
    ESPB_AOT_GOT_JIT_XTENSA_CMP_I64_ORDERED = 69,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_LOAD_4 = 70,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_STORE_4 = 71,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_ADD_4 = 72,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_SUB_4 = 73,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_AND_4 = 74,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_OR_4 = 75,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_XOR_4 = 76,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_EXCHANGE_4 = 77,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_CMPXCHG_4_VAL = 78,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_LOAD_8 = 79,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_STORE_8 = 80,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_ADD_8 = 81,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_SUB_8 = 82,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_AND_8 = 83,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_OR_8 = 84,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_FETCH_XOR_8 = 85,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_EXCHANGE_8 = 86,
    ESPB_AOT_GOT_JIT_XTENSA_ATOMIC_CMPXCHG_8_VAL = 87,
    ESPB_AOT_GOT_ESPB_JIT_ALLOCA_EX_RETURN_REGS = 88,
    ESPB_AOT_GOT_ESPB_JIT_CALL_IMPORT = 89,
    ESPB_AOT_GOT_JIT_CALL_ESPB_FUNCTION = 90,
    ESPB_AOT_GOT_JIT_HELPER_ADD_F64 = 91,
    ESPB_AOT_GOT_JIT_HELPER_SUB_F64 = 92,
    ESPB_AOT_GOT_JIT_HELPER_MUL_F64 = 93,
    ESPB_AOT_GOT_JIT_HELPER_DIV_F64 = 94,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I32 = 95,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I64 = 96,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U32 = 97,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U64 = 98,
    ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I32 = 99,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LTS_I64 = 100,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LTU_I64 = 101,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GT_I64 = 102,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GTU_I64 = 103,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LE_I64 = 104,
    ESPB_AOT_GOT_JIT_HELPER_CMP_LEU_I64 = 105,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GE_I64 = 106,
    ESPB_AOT_GOT_JIT_HELPER_CMP_GEU_I64 = 107,

    /* RISC-V atomic helper entry points (reserved GOT slots 108..125). */
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_ADD_4 = 108,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_SUB_4 = 109,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_AND_4 = 110,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_OR_4 = 111,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XOR_4 = 112,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XCHG_4 = 113,
    ESPB_AOT_GOT_RISCV_ATOMIC_LOAD_4 = 114,
    ESPB_AOT_GOT_RISCV_ATOMIC_STORE_4 = 115,
    ESPB_AOT_GOT_RISCV_ATOMIC_LOAD_8 = 116,
    ESPB_AOT_GOT_RISCV_ATOMIC_STORE_8 = 117,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_ADD_8 = 118,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_SUB_8 = 119,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_AND_8 = 120,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_OR_8 = 121,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XOR_8 = 122,
    ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XCHG_8 = 123,
    ESPB_AOT_GOT_RISCV_ATOMIC_CMPXCHG_4 = 124,
    ESPB_AOT_GOT_RISCV_ATOMIC_CMPXCHG_8 = 125,

    ESPB_AOT_GOT_USED_SLOTS = 126
} EspbAotGotSlot;

typedef struct __attribute__((packed)) {
    uint32_t magic;            /* ESPB_AOT_MAGIC_SB */
    uint16_t format_version;   /* ESPB_AOT_FMT_VER */
    uint16_t active_catalog;   /* 0 = A, 1 = B */
    uint32_t generation;       /* monotonic counter */
    uint32_t catalog_count;    /* valid entries in active catalog */
    uint32_t catalog_crc32;    /* CRC32 over catalog_count * sizeof(EspbAotCatalogEntry) */
    uint32_t sb_crc32;         /* CRC32 of header bytes before sb_crc32 */
} EspbAotSuperblock;

typedef struct __attribute__((packed)) {
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;     /* CRC32 of source .espb bytes (0 if unspecified) */
    uint32_t data_offset;      /* 16-byte aligned object offset inside espb_aot; objects may share sectors */
    uint32_t total_size;       /* full serialized object size */
    uint32_t abi_version;      /* ESPB_AOT_GOT_VER */
    uint32_t instance_hash;    /* espb_aot_instance_layout_hash() */
    uint32_t flags;
    uint32_t mod_crc32;        /* CRC32 of object with header.mod_crc32 zeroed */
} EspbAotCatalogEntry;

typedef struct __attribute__((packed)) {
    uint32_t magic;            /* ESPB_AOT_MAGIC_MOD */
    uint16_t format_version;   /* ESPB_AOT_FMT_VER */
    uint16_t arch_id;          /* ESPB_AOT_ARCH_* */
    uint32_t got_abi_version;  /* ESPB_AOT_GOT_VER */
    uint32_t got_base_addr;    /* expected ESPB_AOT_GOT_BASE */
    uint32_t instance_hash;    /* espb_aot_instance_layout_hash() */
    uint32_t source_crc32;     /* CRC32 of source .espb bytes (0 if unspecified) */
    uint32_t code_offset;      /* 4-byte aligned offset from object start */
    uint32_t code_size;
    uint32_t func_count;
    uint32_t func_table_off;   /* offset of EspbAotFuncDesc[func_count] */
    uint32_t reloc_count;
    uint32_t reloc_table_off;
    uint32_t mod_crc32;        /* CRC32 of entire object with this field zeroed */
} EspbAotModuleHeader;

typedef struct __attribute__((packed)) {
    uint32_t local_func_idx;
    uint32_t entry_offset;          /* offset from code_offset */
    uint32_t internal_entry_offset; /* UINT32_MAX if no internal_abi */
    uint32_t code_size;
    uint8_t  jit_internal_abi;
    uint8_t  jit_internal_i32_abi;
    uint8_t  jit_num_args;
    uint8_t  jit_max_reg_used;
    uint8_t  jit_call_zero_mask;
    uint8_t  jit_i32_high_clear_mask;
    uint16_t jit_ssa_frame_regs;
    uint8_t  jit_vreg_phys_lo[16];
    uint8_t  jit_vreg_phys_hi[16];
    uint8_t  jit_compact_call_frame;
} EspbAotFuncDesc;

typedef struct {
    esp_partition_mmap_handle_t mmap_handle;
    const uint8_t *mapped_base; /* Module object start (inside the XIP mapping). */
    size_t mapped_size;         /* Object byte span (entry.total_size), not MMU page span. */
    int32_t page_map_slot;      /* Internal shared page-map reference (managed by store). */
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;
    uint32_t func_count;
    bool is_mapped;
} EspbAotModuleHandle;

/* Layout hash binding AOT modules to EspbInstance/Value ABI. */
uint32_t espb_aot_instance_layout_hash(void);

/* Compute CRC32 for arbitrary byte buffer (source .espb verification). */
uint32_t espb_aot_calc_bytes_crc32(const uint8_t *data, size_t size);

/* Compute CRC32 for a serialized module object (header.mod_crc32 treated as 0). */
uint32_t espb_aot_calc_module_crc32(const uint8_t *obj, size_t obj_size);

/* Fixed-address runtime GOT (ABI v2). */
EspbResult espb_aot_got_init(void);
void **espb_aot_got_get_base(void);
bool espb_aot_got_is_initialized(void);
int32_t espb_aot_got_lookup_slot(uintptr_t fn_addr);

/* Sector-rounded span used when reclaiming an otherwise unreferenced flash extent. */
static inline size_t espb_aot_store_flash_alloc_size(size_t obj_size) {
    return (obj_size + (ESPB_AOT_STORE_ALLOC_ALIGN - 1u)) &
           ~(size_t)(ESPB_AOT_STORE_ALLOC_ALIGN - 1u);
}

/* Persistent A/B catalog store on espb_aot partition. */
EspbResult espb_aot_store_init(const char *partition_label);
EspbResult espb_aot_store_get_info(uint32_t *out_generation, uint16_t *out_active_catalog, uint32_t *out_count);
EspbResult espb_aot_store_get_space_info(EspbBlobSpaceInfo *out_space);
EspbResult espb_aot_store_find(uint32_t module_id, EspbAotCatalogEntry *out_entry);
EspbResult espb_aot_store_write_module_ex(uint32_t module_id,
                                          uint32_t module_version,
                                          uint32_t source_crc32,
                                          uint32_t flags,
                                          const uint8_t *obj,
                                          size_t obj_size,
                                          uint32_t *out_data_offset);
EspbResult espb_aot_store_write_module_parts(uint32_t module_id,
                                             uint32_t module_version,
                                             uint32_t source_crc32,
                                             uint32_t flags,
                                             const EspbAotModuleHeader *hdr,
                                             const uint8_t *code_buf,
                                             size_t code_bytes,
                                             const EspbAotFuncDesc *descs,
                                             uint32_t *out_data_offset);
EspbResult espb_aot_store_write_module(uint32_t module_id,
                                       uint32_t module_version,
                                       uint32_t flags,
                                       const uint8_t *obj,
                                       size_t obj_size,
                                       uint32_t *out_data_offset);
EspbResult espb_aot_store_remove_module(uint32_t module_id);

/* AOT codegen / precompile-suppression flags (active only during AOT calls). */
bool espb_aot_codegen_is_active(void);
void espb_aot_codegen_set_active(bool active);
bool espb_aot_is_jit_precompile_suppressed(void);
void espb_aot_set_jit_precompile_suppressed(bool suppressed);

/* Backend hook: compile one function into caller-provided contiguous buffer. */
EspbResult espb_jit_compile_into_buf(EspbInstance *instance,
                                     uint32_t func_idx,
                                     const EspbFunctionBody *body,
                                     uint8_t *buf,
                                     size_t cap,
                                     size_t *out_size);

/* Compile all functions of an instantiated module into espb_aot (XIP + GOT). */
EspbResult espb_aot_compile_module_ex(EspbInstance *instance,
                                      uint32_t module_id,
                                      uint32_t module_version,
                                      uint32_t source_crc32);
EspbResult espb_aot_compile_module(EspbInstance *instance,
                                   uint32_t module_id,
                                   uint32_t module_version);

/* Optional one-shot preload registration consumed by the next espb_instantiate(). */
void espb_aot_set_preload_module_ex(uint32_t module_id,
                                    uint32_t expected_version,
                                    uint32_t expected_source_crc32,
                                    EspbAotModuleHandle *out_handle);
void espb_aot_set_preload_module(uint32_t module_id,
                                 uint32_t expected_version,
                                 EspbAotModuleHandle *out_handle);
bool espb_aot_try_preload_pending(EspbInstance *instance);

/* Validate & map AOT module via Flash XIP and bind EspbFunctionBody + EspbJitCache.
 * Handles may share one physical 64-KiB XIP mapping (refcounted); always unmap with
 * espb_aot_unload_module(), never raw esp_partition_munmap(). Unload XIP mappings
 * on a store page before erasing/writing its flash sectors (flash cache rule). */
EspbResult espb_aot_load_module_xip_ex(EspbInstance *instance,
                                       uint32_t module_id,
                                       uint32_t expected_version,
                                       uint32_t expected_source_crc32,
                                       EspbAotModuleHandle *out_handle);
EspbResult espb_aot_load_module_xip(EspbInstance *instance,
                                    uint32_t module_id,
                                    uint32_t expected_version,
                                    EspbAotModuleHandle *out_handle);
void espb_aot_unload_module(EspbInstance *instance, EspbAotModuleHandle *handle);

/* Storage-agnostic .espb source interface (works with LittleFS, SPIFFS, FATFS/SD,
 * embedded memory/ROM, raw flash partitions, network buffers, etc.). */
typedef struct {
    uint32_t module_id;
    uint32_t module_version; /* 0 = ignore version check */
    uint32_t source_crc32;   /* 0 = compute CRC32 from acquired bytes */
    size_t   source_size;    /* 0 if unknown before acquire */
} EspbAotSourceMeta;

typedef struct EspbAotModuleSource {
    void *ctx;
    /* Optional metadata probe (NULL if unsupported). */
    EspbResult (*probe)(void *ctx, EspbAotSourceMeta *out_meta);
    /* Acquire contiguous .espb bytes (must remain valid until release()). */
    EspbResult (*acquire)(void *ctx,
                          const uint8_t **out_data,
                          size_t *out_size,
                          EspbAotSourceMeta *out_meta);
    /* Optional release callback invoked on unload (NULL for static/borrowed memory). */
    void (*release)(void *ctx, const uint8_t *data, size_t size);
} EspbAotModuleSource;

typedef struct {
    uint32_t module_id;
    uint32_t module_version;
    const uint8_t *data;
    size_t size;
    uint32_t source_crc32; /* optional precomputed CRC32, or 0 */
} EspbAotMemorySourceCtx;

typedef struct {
    uint32_t module_id;
    uint32_t module_version;
    const char *path;
    uint32_t source_crc32; /* optional expected/override CRC32, or 0 */
} EspbAotFileSourceCtx;

typedef struct {
    uint32_t module_id;
    uint32_t module_version;
    const esp_partition_t *partition;
    size_t offset;
    size_t size;
    uint32_t source_crc32; /* optional precomputed CRC32, or 0 */
} EspbAotPartitionSourceCtx;

void espb_aot_source_init_memory(EspbAotModuleSource *out_source,
                                 EspbAotMemorySourceCtx *ctx,
                                 uint32_t module_id,
                                 uint32_t module_version,
                                 const uint8_t *data,
                                 size_t size,
                                 uint32_t source_crc32);

/* Generic POSIX VFS adapter (fopen/fread/stat): works with LittleFS, SPIFFS,
 * FATFS/SD, or host files without pulling any filesystem component into espb. */
void espb_aot_source_init_file(EspbAotModuleSource *out_source,
                               EspbAotFileSourceCtx *ctx,
                               uint32_t module_id,
                               uint32_t module_version,
                               const char *vfs_path);

void espb_aot_source_init_partition(EspbAotModuleSource *out_source,
                                    EspbAotPartitionSourceCtx *ctx,
                                    uint32_t module_id,
                                    uint32_t module_version,
                                    const esp_partition_t *partition,
                                    size_t offset,
                                    size_t size);

/* Zero-copy MMAP_DATA adapter backed by an EspbBlobStore (typically espb_src). */
typedef struct {
    EspbBlobStore *store;
    uint32_t module_id;
    uint32_t module_version; /* 0 = use stored entry.version */
    EspbBlobMapHandle map;
} EspbAotBlobStoreSourceCtx;

void espb_aot_source_init_blob_store(EspbAotModuleSource *out_source,
                                     EspbAotBlobStoreSourceCtx *ctx,
                                     EspbBlobStore *store,
                                     uint32_t module_id,
                                     uint32_t module_version);

typedef enum {
    ESPB_AOT_EXEC_NONE = 0,
    ESPB_AOT_EXEC_XIP_REUSED = 1,
    ESPB_AOT_EXEC_XIP_COMPILED = 2,
    ESPB_AOT_EXEC_JIT_FALLBACK = 3,
    ESPB_AOT_EXEC_INTERP_FALLBACK = 4,
} EspbAotExecMode;

typedef enum {
    ESPB_AOT_POLICY_AUTO = 0,            /* Reuse XIP if valid; compile+store+XIP on miss/stale; fallback */
    ESPB_AOT_POLICY_XIP_ONLY = 1,        /* Reuse valid XIP only; never AOT-compile */
    ESPB_AOT_POLICY_FORCE_RECOMPILE = 2, /* Always compile from source & replace catalog atomically */
} EspbAotLoadPolicy;

typedef struct {
    EspbAotLoadPolicy policy;
    bool check_source_crc;
    bool allow_jit_fallback;
    bool allow_interp_fallback;
} EspbAotLoadOptions;

typedef struct {
    EspbModule *module;
    EspbInstance *instance;
    EspbAotModuleHandle aot_handle;
    EspbAotModuleSource source;
    const uint8_t *src_data;
    size_t src_size;
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;
    EspbAotExecMode exec_mode;
    bool stale_replaced;
} EspbAotRuntimeModule;

EspbAotLoadOptions espb_aot_default_load_options(void);

EspbResult espb_aot_load_or_compile(const EspbAotModuleSource *source,
                                    const EspbAotLoadOptions *opts,
                                    EspbAotRuntimeModule *out_mod);

/* Resolve an export once when repeatedly calling the same AOT function. */
EspbResult espb_aot_runtime_module_resolve(const EspbAotRuntimeModule *rt_mod,
                                           const char *func_name,
                                           uint32_t *out_global_func_idx);
EspbResult espb_aot_runtime_module_call_index(EspbAotRuntimeModule *rt_mod,
                                              uint32_t global_func_idx,
                                              const Value *args,
                                              uint32_t num_args,
                                              Value *results);
/* Convenience name-based call; resolves the export on each invocation. */
EspbResult espb_aot_runtime_module_call(EspbAotRuntimeModule *rt_mod,
                                        const char *func_name,
                                        const Value *args,
                                        uint32_t num_args,
                                        Value *results);

void espb_aot_runtime_module_unload(EspbAotRuntimeModule *rt_mod);

#ifdef __cplusplus
}
#endif
#endif /* __ASSEMBLER__ */

#endif /* CONFIG_ESPB_ENABLE_AOT */
