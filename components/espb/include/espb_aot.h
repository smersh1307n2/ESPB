#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_partition.h"
#include "espb_jit_got.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * AOT Object File Format (.espb_aot)
 * Version 3 — packed store allocation (4 KB flash sectors), MMU-mapped XIP.
 * =========================================================================
 *
 * Layout in Flash (offsets relative to start of object):
 *   0x0000  EspbAotHeader (64 bytes)
 *   0x0040  Function descriptors (count * sizeof(EspbAotFuncDesc))
 *   ...     JIT machine code blobs (concatenated, 4-byte aligned)
 *   ...     Relocation table (count * sizeof(EspbAotReloc))
 *   ...     Read-only pool: string literals + FP64 constants (4-byte aligned)
 *   ...     Global initial values table (global_count * 16 bytes: Value)
 *   ...     Function-name table (count null-terminated strings, padded to 4)
 *   last 4  CRC32 over [0x0000 .. total_size-4)
 *
 * Store layout (format v3):
 *   0x0000  Superblock A (4 KB)
 *   0x1000  Superblock B (4 KB)
 *   0x2000  Catalog page A (4 KB)
 *   0x3000  Catalog page B (4 KB)
 *   0x4000  Pool start: objects packed at 4 KB sector granularity
 *
 * Objects are stored contiguously at 4 KB flash-sector boundaries inside
 * the espb_aot partition. A single 64 KB MMU page typically holds several
 * modules. At load time the runtime mmaps the covering 64 KB-aligned range
 * (with an internal refcount for shared pages) and hands out pointers into
 * that mapping (XIP — zero code copy to RAM/PSRAM).
 *
 * GOT contract:
 *   All external calls (libc, ESP-IDF, runtime helpers) go through the fixed
 *   GOT page (ESPB_AOT_GOT_BASE). The AOT code never embeds absolute addresses
 *   of runtime functions directly — only GOT indices (0..ESPB_AOT_GOT_SLOTS-1).
 */

#define ESPB_AOT_MAGIC         0x544F4145u  /* "EAOT" little-endian */
#define ESPB_AOT_FMT_VER       3u
#define ESPB_AOT_SECTOR_SIZE   0x1000u      /* 4 KB flash sector */
#define ESPB_AOT_MMU_PAGE_SIZE 0x10000u     /* 64 KB MMU page (ESP32 & C3) */
#define ESPB_AOT_OFF_POOL      0x4000u      /* Pool start after 2x superblock + 2x catalog */

/* Allocation unit in the store: 4 KB flash erase sector. XIP mappings still
 * operate on 64 KB MMU pages, shared between objects via internal refcount. */
#define ESPB_AOT_STORE_ALLOC_ALIGN ESPB_AOT_SECTOR_SIZE

/* Round object size up to store allocation unit (4 KB sector). */
static inline size_t espb_aot_store_flash_alloc_size(size_t obj_size) {
    return (obj_size + (ESPB_AOT_STORE_ALLOC_ALIGN - 1u)) &
           ~(size_t)(ESPB_AOT_STORE_ALLOC_ALIGN - 1u);
}

/* Flags in EspbAotHeader.flags */
#define ESPB_AOT_FLAG_PIC        (1u << 0)  /* Position-independent via GOT */
#define ESPB_AOT_FLAG_XIP_SAFE   (1u << 1)  /* All pointers relocated via pool/GOT */

/* Relocation kinds */
#define ESPB_AOT_RELOC_ABS32_POOL   1u  /* 32-bit address inside RO pool (patched to XIP VA) */
#define ESPB_AOT_RELOC_FUNC_PTR     2u  /* Function pointer table entry (jit_code address) */
#define ESPB_AOT_RELOC_GOT_SLOT     3u  /* Reserved: GOT slot reference */
#define ESPB_AOT_RELOC_CALL8_FIXUP  4u  /* Xtensa CALL8 displacement (not needed for short jumps, reserved) */

#pragma pack(push, 1)

typedef struct {
    uint32_t magic;            /* ESPB_AOT_MAGIC */
    uint16_t fmt_ver;          /* ESPB_AOT_FMT_VER */
    uint16_t hdr_size;         /* sizeof(EspbAotHeader) */
    uint8_t  target_arch;      /* 1 = Xtensa ESP32, 2 = RISC-V ESP32-C3 */
    uint8_t  flags;            /* ESPB_AOT_FLAG_* */
    uint16_t func_count;       /* number of exported/compiled functions */
    uint16_t global_count;     /* number of module globals */
    uint16_t string_count;     /* number of unique string literals in pool */
    uint32_t total_size;       /* total object size including trailing CRC32 */
    uint32_t code_offset;      /* offset of machine code region */
    uint32_t code_size;        /* total machine code bytes */
    uint32_t reloc_offset;     /* offset of EspbAotReloc[] */
    uint32_t reloc_count;      /* number of relocations */
    uint32_t pool_offset;      /* offset of RO pool (strings + f64 consts) */
    uint32_t pool_size;        /* size of RO pool */
    uint32_t globals_offset;   /* offset of global init values (16 B each) */
    uint32_t names_offset;     /* offset of function name table */
    uint32_t body_size_table;  /* offset of uint32_t func_body_sizes[func_count] */
    uint32_t body_meta_table;  /* offset of EspbAotFuncDesc[func_count] (extended meta) */
    uint32_t reserved[3];      /* zero */
    uint32_t header_crc32;     /* CRC32 of header with this field = 0 */
} EspbAotHeader;

typedef struct {
    uint32_t name_offset;      /* offset in names table */
    uint32_t code_offset;      /* offset from start of object to machine code */
    uint32_t code_size;        /* machine code size in bytes */
    uint32_t param_count;      /* number of parameters */
    uint32_t local_count;      /* number of local slots (params + locals) */
    uint32_t flags;            /* bit0: is_jit_compiled, bit1: is_exported */
    uint32_t body_offset;      /* offset of serialized EspbFunctionBody tail */
    uint32_t body_size;        /* size of serialized EspbFunctionBody tail */
    uint16_t module_func_index;/* original module->function_bodies index */
    uint16_t reserved16;
    /* --- v3 additions --- */
    uint8_t  jit_compact_call_frame; /* 1 = use compact call frame at runtime */
} EspbAotFuncDesc;

typedef struct {
    uint32_t code_offset;      /* offset from start of object where patch applies */
    uint32_t target_offset;    /* for POOL/FUNC_PTR: offset from start of object */
    uint16_t kind;             /* ESPB_AOT_RELOC_* */
    uint16_t addend;           /* extra byte addend */
} EspbAotReloc;

typedef struct {
    char     name[32];         /* module name (e.g. "01_arithmetic") */
    uint32_t data_offset;      /* 4 KB sector-aligned offset inside espb_aot */
    uint32_t total_size;       /* exact object byte size (incl. CRC) */
    uint32_t flash_alloc_size; /* allocated flash bytes (4 KB multiple) */
    uint32_t crc32;            /* object CRC32 */
    uint8_t  target_arch;      /* 1 = Xtensa, 2 = RISC-V */
    uint8_t  valid;            /* 1 = entry occupied */
    uint8_t  reserved[2];
} EspbAotCatalogEntry;

#define ESPB_AOT_CATALOG_MAX 64

typedef struct {
    uint32_t magic;            /* 'EACT' */
    uint32_t seq;              /* monotonic sequence number */
    uint32_t count;            /* number of valid entries */
    uint32_t crc32;            /* CRC32 of entries[] */
    EspbAotCatalogEntry entries[ESPB_AOT_CATALOG_MAX];
} EspbAotCatalog;

typedef struct {
    uint32_t magic;            /* 'ESB1' */
    uint32_t seq;              /* generation counter (A/B ping-pong) */
    uint32_t catalog_offset;   /* active catalog offset (0x2000 or 0x3000) */
    uint32_t crc32;            /* CRC32 of [magic..crc32) */
} EspbAotSuperblock;

typedef struct {
    const esp_partition_t *part;   /* espb_aot data partition */
    uint32_t mapped_base;          /* XIP virtual base of module object start */
    uint32_t mapped_size;          /* object byte span covered by mapping (entry.total_size) */
    uintptr_t mmap_handle;         /* owning esp_partition_mmap handle (or 0) */
    int32_t page_map_slot;         /* internal shared page-map slot (-1 if unmapped) */
    EspbAotCatalogEntry entry;     /* catalog snapshot */
} EspbAotModuleHandle;

#pragma pack(pop)

/* Fixed GOT virtual address (128 slots * 4 B = 512 B, top of internal SRAM2 on ESP32,
 * top of internal SRAM on C3 before ROM .data/.bss). Chosen to be stable and
 * identical for compiler and runtime. */
#if defined(CONFIG_IDF_TARGET_ESP32)
#define ESPB_AOT_GOT_BASE_ADDR 0x3FFDFE00u
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
#define ESPB_AOT_GOT_BASE_ADDR 0x3FCCE000u
#else
#define ESPB_AOT_GOT_BASE_ADDR 0x3FCCE000u
#endif

#define ESPB_AOT_TARGET_XTENSA 1u
#define ESPB_AOT_TARGET_RISCV  2u

/* --- Compiler (JIT -> AOT object in RAM buffer) --- */

/**
 * Compile module to AOT object using existing RAM JIT.
 * Module must already be JIT-compiled (espb_jit_compile_module_ex).
 * Returns malloc'd buffer (*out_buf) and size (*out_size); caller frees.
 */
esp_err_t espb_aot_compile_module(void *rt_opaque, uint8_t target_arch,
                                  uint8_t **out_buf, size_t *out_size);

/* --- Store (espb_aot partition, superblock + A/B catalog + CRC32) --- */

esp_err_t espb_aot_store_init(void);
const esp_partition_t *espb_aot_store_partition(void);

/** Write AOT object into next free slot and atomically commit to catalog. */
esp_err_t espb_aot_store_write_module(const char *name,
                                      const uint8_t *obj, size_t obj_size,
                                      uint8_t target_arch);

/** Extended write with explicit module id (used by tests / multi-version). */
esp_err_t espb_aot_store_write_module_ex(const char *name, uint32_t module_id,
                                         const uint8_t *obj, size_t obj_size,
                                         uint8_t target_arch);

bool espb_aot_store_find(const char *name, EspbAotCatalogEntry *out_entry);

/** Number of entries currently committed in the AOT catalog. */
uint32_t espb_aot_store_count(void);

/** Read full catalog snapshot (for boot-time bulk XIP load). */
uint32_t espb_aot_store_read_all(EspbAotCatalogEntry *out_entries, uint32_t max_entries);

/** Erase all stored AOT modules (resets superblock & catalog generations). */
esp_err_t espb_aot_store_format(void);

/* --- Loader (XIP via esp_partition_mmap) --- */

/**
 * Map an AOT object into instruction address space (XIP) and instantiate
 * EspbModule with function bodies pointing directly into Flash mapping.
 *
 * Format v3 lifetime rules:
 *  - Multiple modules packed into the same 64 KB MMU page share one mapping;
 *    the store keeps an internal refcount per page. Handles MUST be released
 *    only with espb_aot_unload_module(), never with raw esp_partition_munmap().
 *  - On real ESP32/C3 silicon, do NOT erase/write flash sectors of a page while
 *    other modules hold live XIP mappings to that page (flash cache can serve
 *    stale instructions). Unload co-resident XIP handles before rewriting.
 *
 * On success, *out_handle holds mapping info (needed for unload), and
 * *out_module receives a heap-allocated EspbModule* whose function_bodies[i].jit_code
 * points directly into Flash XIP.
 *
 * Caller owns *out_module (free with espb_aot_unload_module which also unmaps).
 * Global cache / instance creation remains the caller's job (same as JIT path).
 */
esp_err_t espb_aot_load_module_xip(const char *name,
                                   void **out_module,
                                   EspbAotModuleHandle *out_handle);

esp_err_t espb_aot_load_module_xip_ex(const char *name, uint32_t module_id,
                                      void **out_module,
                                      EspbAotModuleHandle *out_handle);

/** Unload XIP module: releases runtime pointers into mapping, drops mapping ref. */
void espb_aot_unload_module(void *module_ptr, EspbAotModuleHandle *handle);

/* --- Fixed GOT runtime --- */

/** Initialize fixed GOT page (must be called once before any AOT/JIT code runs). */
esp_err_t espb_aot_got_init(void);

/** Populate slot with function pointer; returns ESP_OK or error if out of range. */
esp_err_t espb_aot_got_bind(uint32_t slot, const void *fn_ptr);

void *espb_aot_got_get(uint32_t slot);

#ifdef __cplusplus
}
#endif
