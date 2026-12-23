#include "espb_aot.h"
#include "espb.h"
#include "espb_jit.h"
#include "espb_runtime.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "espb_aot_comp";

/* Saved JIT metadata to restore on function bodies after serialization */
typedef struct {
    uint8_t *jit_code;
    size_t   jit_code_size;
    bool     jit_compiled;
    bool     jit_compact_call_frame;
} SavedFuncJitMeta;

/* Minimal runtime view needed by compiler */
typedef struct {
    EspbModule *module;
} EspbAotRtView;

extern uint32_t espb_jit_target_arch(void);

static uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

esp_err_t espb_aot_compile_module(void *rt_opaque, uint8_t target_arch,
                                  uint8_t **out_buf, size_t *out_size) {
    if (!rt_opaque || !out_buf || !out_size) return ESP_ERR_INVALID_ARG;
    *out_buf = NULL;
    *out_size = 0;

    EspbModule *mod = *(EspbModule **)rt_opaque;
    if (!mod || !mod->function_bodies) return ESP_ERR_INVALID_ARG;

    uint16_t fcount = mod->function_count;
    uint32_t name_table_size = 0;
    for (uint16_t i = 0; i < fcount; i++) {
        EspbFunctionBody *fb = &mod->function_bodies[i];
        const char *nm = (fb->name && fb->name[0]) ? fb->name : "fn";
        name_table_size += (uint32_t)strlen(nm) + 1u;
    }
    name_table_size = align4(name_table_size);

    /* Serialize descriptors, code blobs, relocations and pool.
     * We keep relocations minimal: ESPB JIT already emits position-independent
     * code that references only:
     *   - L32R literal pools embedded inline in code (loaded via PC-relative L32R)
     *   - GOT slots via L32R absolute constant ESPB_AOT_GOT_BASE
     *   - PC-relative branches/calls within the same code blob
     * When copying code from RAM to Flash XIP, PC-relative offsets stay valid
     * as long as relative layout inside each function blob is unchanged.
     * However L32R literal pools may contain absolute pointers (string literals,
     * global addresses, helper addresses). We scan literal pools and relocate:
     *   - pointers into module->string_pool -> offset in AOT RO pool (patched at load)
     *   - pointers into GOT -> already fixed absolute address (no patch needed)
     */

    /* First pass: compute code size and collect literals that point to strings */
    uint32_t code_total = 0;
    for (uint16_t i = 0; i < fcount; i++) {
        EspbFunctionBody *fb = &mod->function_bodies[i];
        if (!fb->jit_compiled || !fb->jit_code || fb->jit_code_size == 0) {
            ESP_LOGE(TAG, "function %u not JIT-compiled", i);
            return ESP_ERR_INVALID_STATE;
        }
        code_total += align4((uint32_t)fb->jit_code_size);
    }

    /* Allocate temporary code buffer to hold concatenated code (aligned per func) */
    uint8_t *code_buf = calloc(1, code_total ? code_total : 4);
    if (!code_buf) return ESP_ERR_NO_MEM;

    EspbAotFuncDesc *descs = calloc(fcount ? fcount : 1, sizeof(EspbAotFuncDesc));
    if (!descs) { free(code_buf); return ESP_ERR_NO_MEM; }

    /* Pool: copy string literals referenced by literal pools + function name strings */
    uint32_t pool_cap = 65536;
    uint8_t *pool_buf = calloc(1, pool_cap);
    if (!pool_buf) { free(code_buf); free(descs); return ESP_ERR_NO_MEM; }
    uint32_t pool_used = 0;

    /* Relocation dynamic array */
    uint32_t reloc_cap = 256, reloc_count = 0;
    EspbAotReloc *relocs = malloc(reloc_cap * sizeof(EspbAotReloc));
    if (!relocs) { free(pool_buf); free(code_buf); free(descs); return ESP_ERR_NO_MEM; }

    /* Global initial values: 16 bytes per global (Value union on ESP32 is 16 bytes? check sizeof) */
    uint32_t gcount = mod->global_count;
    size_t value_sz = sizeof(Value);

    uint32_t code_pos = 0;
    uint32_t names_pos = 0;
    uint8_t *names_buf = calloc(1, name_table_size ? name_table_size : 4);
    if (!names_buf) {
        free(relocs); free(pool_buf); free(code_buf); free(descs);
        return ESP_ERR_NO_MEM;
    }

    /* Temporary storage for name offsets */
    uint32_t *name_offsets = calloc(fcount ? fcount : 1, sizeof(uint32_t));
    if (!name_offsets) {
        free(names_buf); free(relocs); free(pool_buf); free(code_buf); free(descs);
        return ESP_ERR_NO_MEM;
    }

    for (uint16_t i = 0; i < fcount; i++) {
        EspbFunctionBody *fb = &mod->function_bodies[i];
        const char *nm = (fb->name && fb->name[0]) ? fb->name : "fn";
        size_t nl = strlen(nm) + 1;
        memcpy(names_buf + names_pos, nm, nl);
        name_offsets[i] = names_pos;
        names_pos += (uint32_t)nl;

        uint32_t csz = (uint32_t)fb->jit_code_size;
        uint32_t aligned_csz = align4(csz);
        memcpy(code_buf + code_pos, fb->jit_code, csz);

        descs[i].name_offset = name_offsets[i];
        descs[i].code_offset = 0; /* filled after header layout known */
        descs[i].code_size = csz;
        descs[i].param_count = fb->param_count;
        descs[i].local_count = fb->local_count;
        descs[i].flags = (fb->jit_compiled ? 1u : 0u) | 2u;
        descs[i].module_func_index = i;
        descs[i].reserved16 = 0;
        descs[i].jit_compact_call_frame = fb->jit_compact_call_frame ? 1u : 0u;

        /* Scan literal pool words at end of function code.
         * Heuristic: any 4-byte aligned word in code that looks like a pointer
         * into mod->string_pool or mod->globals or heap string literal area
         * gets a relocation entry so loader patches it to XIP pool address.
         */
        for (uint32_t off = 0; off + 4 <= csz; off += 4) {
            uint32_t word;
            memcpy(&word, code_buf + code_pos + off, 4);
            /* Check if word points inside module's string literals array */
            if (mod->string_literals && word >= (uint32_t)(uintptr_t)mod->string_literals &&
                word < (uint32_t)(uintptr_t)(mod->string_literals + mod->string_count)) {
                /* It's a char* pointer to a string literal — copy string into pool */
                const char *s = *(const char **)(uintptr_t)word;
                if (!s) continue;
                size_t sl = strlen(s) + 1;
                if (pool_used + sl > pool_cap) break;
                uint32_t poff = pool_used;
                memcpy(pool_buf + pool_used, s, sl);
                pool_used += (uint32_t)align4((uint32_t)sl);
                if (reloc_count >= reloc_cap) {
                    reloc_cap *= 2;
                    EspbAotReloc *nr = realloc(relocs, reloc_cap * sizeof(EspbAotReloc));
                    if (!nr) goto oom;
                    relocs = nr;
                }
                relocs[reloc_count].code_offset = code_pos + off;
                relocs[reloc_count].target_offset = poff; /* patched as pool_offset + target_offset */
                relocs[reloc_count].kind = ESPB_AOT_RELOC_ABS32_POOL;
                relocs[reloc_count].addend = 0;
                reloc_count++;
            }
        }

        code_pos += aligned_csz;
    }

    {
        uint32_t off = sizeof(EspbAotHeader);
        uint32_t desc_off = off;
        off += align4((uint32_t)(fcount * sizeof(EspbAotFuncDesc)));
        uint32_t code_off = off;
        off += code_total;
        uint32_t reloc_off = off;
        off += align4((uint32_t)(reloc_count * sizeof(EspbAotReloc)));
        uint32_t pool_off = off;
        off += align4(pool_used ? pool_used : 4);
        uint32_t globals_off = off;
        off += align4((uint32_t)(gcount * value_sz));
        uint32_t names_off = off;
        off += name_table_size;
        uint32_t body_meta_off = off;
        off += align4((uint32_t)(fcount * sizeof(uint32_t))); /* body_size_table */
        uint32_t total_no_crc = align4(off);
        uint32_t total_size = total_no_crc + 4;

        /* Patch descs code_offset and body_size_table (unused tail meta) */
        uint32_t running_code = code_off;
        for (uint16_t i = 0; i < fcount; i++) {
            descs[i].code_offset = running_code;
            descs[i].body_offset = body_meta_off + i * 4;
            descs[i].body_size = 0;
            running_code += align4(descs[i].code_size);
        }

        uint8_t *buf = calloc(1, total_size);
        if (!buf) goto oom;

        EspbAotHeader *h = (EspbAotHeader *)buf;
        h->magic = ESPB_AOT_MAGIC;
        h->fmt_ver = ESPB_AOT_FMT_VER;
        h->hdr_size = sizeof(EspbAotHeader);
        h->target_arch = target_arch;
        h->flags = ESPB_AOT_FLAG_PIC | ESPB_AOT_FLAG_XIP_SAFE;
        h->func_count = fcount;
        h->global_count = (uint16_t)gcount;
        h->string_count = (uint16_t)pool_used; /* byte size marker */
        h->total_size = total_size;
        h->code_offset = code_off;
        h->code_size = code_total;
        h->reloc_offset = reloc_off;
        h->reloc_count = reloc_count;
        h->pool_offset = pool_off;
        h->pool_size = align4(pool_used ? pool_used : 4);
        h->globals_offset = globals_off;
        h->names_offset = names_off;
        h->body_size_table = body_meta_off;
        h->body_meta_table = desc_off;

        memcpy(buf + desc_off, descs, fcount * sizeof(EspbAotFuncDesc));
        memcpy(buf + code_off, code_buf, code_total);
        if (reloc_count) {
            /* Adjust reloc target_offset to absolute object offset inside pool */
            for (uint32_t r = 0; r < reloc_count; r++) {
                relocs[r].target_offset += pool_off;
            }
            memcpy(buf + reloc_off, relocs, reloc_count * sizeof(EspbAotReloc));
        }
        if (pool_used) memcpy(buf + pool_off, pool_buf, pool_used);
        if (gcount && mod->globals) {
            memcpy(buf + globals_off, mod->globals, gcount * value_sz);
        }
        memcpy(buf + names_off, names_buf, name_table_size);

        h->header_crc32 = 0;
        h->header_crc32 = esp_rom_crc32_le(0, (const uint8_t *)h, sizeof(EspbAotHeader));
        uint32_t obj_crc = esp_rom_crc32_le(0, buf, total_no_crc);
        memcpy(buf + total_no_crc, &obj_crc, 4);

        free(name_offsets);
        free(names_buf);
        free(relocs);
        free(pool_buf);
        free(code_buf);
        free(descs);

        *out_buf = buf;
        *out_size = total_size;
        ESP_LOGI(TAG, "AOT object built: %u bytes, %u funcs, %u relocs, code=%u pool=%u",
                 total_size, fcount, reloc_count, code_total, pool_used);
        return ESP_OK;
    }

oom:
    free(name_offsets);
    free(names_buf);
    free(relocs);
    free(pool_buf);
    free(code_buf);
    free(descs);
    return ESP_ERR_NO_MEM;
}
