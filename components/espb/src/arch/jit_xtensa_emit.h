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
// Xtensa machine-code emitters (header-only, static inline): JIT context,
// low-level instruction encoders, branches/jumps, literal pool, calls.

#ifndef ESPB_JIT_XTENSA_EMIT_H
#define ESPB_JIT_XTENSA_EMIT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// ===== JIT Context =====
typedef struct {
    uint8_t* buffer;
    size_t capacity;   // bytes
    size_t offset;     // logical byte offset
    bool error;

    // Physical write buffer for IRAM (word-only writes)
    uint32_t word_buf;
    uint8_t word_fill; // 0..3 bytes filled in word_buf
    
    // For updating bc_to_native after literal pool flush
    uint32_t* bc_to_native;
    size_t current_bc_off;
    size_t code_size;

    // Compile-time diagnostics only; these do not affect generated machine code.
    uint32_t emitted_loads;
    uint32_t emitted_stores;
} XtensaJitContext;

// ===== Low-level Xtensa Emitters =====

// Forward declarations (some emitters call others defined later)
static inline void emit_mov_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as);
static inline void emit_addi(XtensaJitContext* ctx, uint8_t ar, uint8_t as, int8_t imm);

// Forward declaration (emit_u8 calls emit_flush_words)
static inline void emit_flush_words(XtensaJitContext* ctx);

static inline void emit_u8(XtensaJitContext* ctx, uint8_t byte) {
    if (ctx->error) return;
    if (ctx->offset >= ctx->capacity) {
        ctx->error = true;
        return;
    }

    // IRAM requires 32-bit aligned writes. We accumulate bytes into a word buffer
    // and commit when we have a full word at a word-aligned boundary.
    //
    // Key insight: byte position within word is determined by (offset % 4), NOT by word_fill!
    // word_fill tracks how many bytes we've accumulated since last commit.
    
    uint32_t byte_pos_in_word = ctx->offset & 3u;  // 0, 1, 2, or 3
    
    // If starting a new word (byte_pos == 0), ensure word_buf is clean
    if (byte_pos_in_word == 0 && ctx->word_fill != 0) {
        // We have leftover bytes from previous non-aligned sequence - this shouldn't happen
        // if alignment is done correctly, but let's handle it by flushing first.
        emit_flush_words(ctx);
        if (ctx->error) return;
    }
    
    // Place byte at correct position in word buffer
    ctx->word_buf |= ((uint32_t)byte) << (8u * byte_pos_in_word);
    ctx->word_fill++;
    ctx->offset++;

    // Commit when we complete a word (offset is now at next word boundary)
    if ((ctx->offset & 3u) == 0) {
        size_t word_start = ctx->offset - 4;
        if (word_start + 4 > ctx->capacity) {
            ctx->error = true;
            return;
        }
        // CRITICAL FIX: If we didn't fill all 4 bytes of the word (word_fill < 4),
        // we must use RMW merge to preserve bytes that were written by emit_flush_words
        // or store_u8_exec earlier. This happens when emit_flush_words is called mid-word
        // and then the next opcode continues emitting into the same word.
        if (ctx->word_fill < 4) {
            // RMW merge: preserve bytes we didn't write
            uint32_t existing = *(uint32_t*)(ctx->buffer + word_start);
            // Calculate which byte positions we filled (from offset - word_fill to offset - 1)
            uint32_t first_byte_pos = (ctx->offset - ctx->word_fill) & 3u;
            uint32_t mask = 0;
            for (uint32_t i = 0; i < (uint32_t)ctx->word_fill; i++) {
                mask |= (0xFFu << (8u * (first_byte_pos + i)));
            }
            uint32_t merged = (existing & ~mask) | (ctx->word_buf & mask);
            *(uint32_t*)(ctx->buffer + word_start) = merged;
        } else {
            // Full word write - we wrote all 4 bytes
            *(uint32_t*)(ctx->buffer + word_start) = ctx->word_buf;
        }
        ctx->word_buf = 0;
        ctx->word_fill = 0;
    }
}

static inline void emit_flush_words(XtensaJitContext* ctx) {
    // Commit a partially filled word WITHOUT changing logical ctx->offset.
    // This is used before patching operations that need to read-modify-write existing bytes.
    if (ctx->error) return;
    if (ctx->word_fill == 0) return;

    // word_start is the aligned address where our current word buffer should be written
    size_t word_start = ctx->offset & ~3u;
    
    // If offset is at word boundary, the bytes are from the previous word
    if ((ctx->offset & 3u) == 0) {
        word_start = ctx->offset - 4;
    }
    
    if (word_start + 4 > ctx->capacity) {
        ctx->error = true;
        return;
    }

    // Read existing word, merge our bytes, write back
    // This handles the case where we're writing to a partially-filled word
    uint32_t existing = *(uint32_t*)(ctx->buffer + word_start);
    
    // Create mask for bytes we've written (based on positions we filled)
    // Our bytes start at position (word_start) and we have word_fill bytes
    uint32_t first_byte_pos = (ctx->offset - ctx->word_fill) & 3u;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < (uint32_t)ctx->word_fill; i++) {
        mask |= (0xFFu << (8u * (first_byte_pos + i)));
    }
    
    // Merge: keep existing bytes where we didn't write, use our bytes where we did
    uint32_t merged = (existing & ~mask) | (ctx->word_buf & mask);
    
    *(uint32_t*)(ctx->buffer + word_start) = merged;
    ctx->word_buf = 0;
    ctx->word_fill = 0;
}
static inline void emit_u16(XtensaJitContext* ctx, uint16_t val) {
    emit_u8(ctx, val & 0xFF);
    emit_u8(ctx, (val >> 8) & 0xFF);
}

static inline void emit_u24(XtensaJitContext* ctx, uint32_t val) {
    emit_u8(ctx, val & 0xFF);
    emit_u8(ctx, (val >> 8) & 0xFF);
    emit_u8(ctx, (val >> 16) & 0xFF);
}

// ===== Safe patching stores for EXEC memory (no byte stores) =====
static inline void store_u8_exec(uint8_t* buf, uint32_t pos, uint8_t v) {
    uint32_t word_pos = pos & ~3u;
    uint32_t shift = (pos & 3u) * 8u;
    uint32_t w = *(uint32_t*)(buf + word_pos);
    w = (w & ~(0xFFu << shift)) | ((uint32_t)v << shift);
    *(uint32_t*)(buf + word_pos) = w;
}

static inline void store_u16_exec(uint8_t* buf, uint32_t pos, uint16_t v) {
    // Little-endian 16-bit store via two byte RMWs.
    store_u8_exec(buf, pos + 0, (uint8_t)(v & 0xFF));
    store_u8_exec(buf, pos + 1, (uint8_t)((v >> 8) & 0xFF));
}

// MOVI.N aR, imm4s (narrow, -1..15)
static inline void emit_movi_n(XtensaJitContext* ctx, uint8_t ar, int8_t imm) {
    // Verified by objdump:
    //   movi.n a8,0  => word 0x080C (bytes 0C 08)
    //   movi.n a11,6 => word 0x6B0C (bytes 0C 6B)
    // Encoding: low byte = 0x0C, high byte = (imm4<<4) | reg
    // => ins = 0x000C | (reg<<8) | (imm4<<12)
    uint8_t imm4 = (uint8_t)imm & 0xF;
    uint16_t ins = (uint16_t)(0x000C | ((ar & 0xF) << 8) | ((imm4 & 0xF) << 12));
    emit_u16(ctx, ins);
}

// MOVI aR, imm12s (full, -2048..2047)
static inline void emit_movi(XtensaJitContext* ctx, uint8_t ar, int16_t imm) {
    // Verified by objdump (memory byte order):
    //   movi a12, -128 => bytes C2 AF 80
    //   movi a12, 127  => bytes C2 A0 7F
    // Encoding (memory order):
    //   byte0 = (ar << 4) | 0x02
    //   byte1 = 0xA0 | imm[11:8]
    //   byte2 = imm[7:0]
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | 0x02));     // byte0: ar/opcode
    emit_u8(ctx, (uint8_t)(0xA0 | ((imm >> 8) & 0x0F)));   // byte1: high 4 bits of imm
    emit_u8(ctx, (uint8_t)(imm & 0xFF));                   // byte2: low 8 bits of imm
}

// MOVEQZ ar, as, at - Move if equal to zero
// if (at == 0) ar = as
// Encoding: RRR format - op0=0, op1=3, op2=8
// Byte order: byte0 = (at<<4)|op0, byte1 = (as<<4)|(ar), byte2 = (op2<<4)|op1
static inline void emit_moveqz(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    // MOVEQZ encoding: op0=0, op1=3, op2=8
    // From Xtensa ISA: MOVEQZ ar, as, at
    //   byte0 = (at << 4) | 0x00
    //   byte1 = (as << 4) | ar
    //   byte2 = 0x83  (op2=8, op1=3)
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));              // byte0
    emit_u8(ctx, (uint8_t)(((as & 0xF) << 4) | (ar & 0xF)));  // byte1
    emit_u8(ctx, 0x83);                                    // byte2: op2=8, op1=3
}

// L32I aT, aS, offset (load 32-bit, offset in words 0-1020)
// NOTE: Xtensa immediate field is 8-bit in words. For larger offsets we synthesize address arithmetic
// into a scratch register (a7) and then use l32i with offset 0.
static inline void emit_l32i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    // Narrow form verified:
    //   l32i.n a8, a11, 0 => word 0x0B88 (bytes 88 0B)
    // Encoding: low byte encodes op+dest (a8), high byte = (offw<<4) | base
    // NOTE: we currently only support dest=a8 in narrow form.
    if (at == 8 && (offset_bytes % 4) == 0 && offset_bytes <= 60) {
        uint8_t offw = (uint8_t)(offset_bytes / 4);
        emit_u8(ctx, 0x88);
        emit_u8(ctx, (uint8_t)(((offw & 0xF) << 4) | (as & 0xF)));
        if (!ctx->error) ctx->emitted_loads++;
        return;
    }

    // Full 24-bit form verified by objdump:
    //   l32i a8, a11, 64  => 102b82 (bytes 82 2B 10)
    //   l32i a8, a11, 128 => 202b82 (bytes 82 2B 20)
    //   l32i a9, a11, 64  => 102b92 (bytes 92 2B 10)
    //   l32i a8, a10, 64  => 102a82 (bytes 82 2A 10)
    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            // Encoding (LE bytes):
            //   b0 = (at<<4) | 0x2
            //   b1 = (0x2<<4) | as
            //   b2 = offw
            emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x20u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offw);
            if (!ctx->error) ctx->emitted_loads++;
            return;
        }
    }

    ESP_LOGE(TAG, "emit_l32i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_l32i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_l32i_raw(ctx, at, as, offset_bytes);
            return;
        }

        // Large offset: use a7 as scratch address
        // Requirements: a7 must not conflict with src/base/dst regs.
        if (at == 7 || as == 7) {
            ESP_LOGE(TAG, "emit_l32i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
            ctx->error = true;
            return;
        }

        emit_mov_n(ctx, 7, as); // a7 = base

        // Add offset in chunks of +/-127 bytes using ADDI (imm8s)
        int32_t rem = (int32_t)offset_bytes;
        while (rem > 127) {
            emit_addi(ctx, 7, 7, 127);
            rem -= 127;
        }
        while (rem < -128) {
            emit_addi(ctx, 7, 7, -128);
            rem += 128;
        }
        if (rem != 0) {
            emit_addi(ctx, 7, 7, (int8_t)rem);
        }

        emit_l32i_raw(ctx, at, 7, 0);
        return;
    }

    ESP_LOGE(TAG, "emit_l32i: unsupported unaligned offset at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

// S32I aT, aS, offset (store 32-bit, offset in words 0-1020)
static inline void emit_s32i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    // Narrow form verified:
    //   s32i.n a8, a1, 0  => word 0x0189 (bytes 89 01)
    //   s32i.n a8, a1,16  => word 0x4189 (bytes 89 41)
    // Encoding: low byte 0x89 for src=a8, high byte = (offw<<4) | base
    // NOTE: we currently only support src=a8 in narrow form.
    if (at == 8 && (offset_bytes % 4) == 0 && offset_bytes <= 60) {
        uint8_t offw = (uint8_t)(offset_bytes / 4);
        emit_u8(ctx, 0x89);
        emit_u8(ctx, (uint8_t)(((offw & 0xF) << 4) | (as & 0xF)));
        if (!ctx->error) ctx->emitted_stores++;
        return;
    }

    // Full 24-bit form verified by objdump:
    //   s32i a8, a11, 64  => 106b82 (bytes 82 6B 10)
    //   s32i a8, a11, 128 => 206b82 (bytes 82 6B 20)
    //   s32i a9, a11, 64  => 106b92 (bytes 92 6B 10)
    //   s32i a8, a10, 64  => 106a82 (bytes 82 6A 10)
    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x60u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offw);
            if (!ctx->error) ctx->emitted_stores++;
            return;
        }
    }

    ESP_LOGE(TAG, "emit_s32i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

/* 16-bit L32I.N: registers a8-a15, base a8-a15, offset 0..60 / 4. */
static inline void emit_l32i_n(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if (at < 8u || at > 15u || as < 8u || as > 15u ||
        (offset_bytes & 3u) != 0 || offset_bytes > 60u) {
        ctx->error = true; return;
    }
    const uint16_t instr = (uint16_t)(((offset_bytes / 4u) << 12) |
                                      ((uint16_t)as << 8) |
                                      ((uint16_t)at << 4) | 0x0008u);
    emit_u16(ctx, instr);
}

static inline void emit_s32i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_s32i_raw(ctx, at, as, offset_bytes);
            return;
        }

        // Large offset: use a7 as scratch address
        if (at == 7 || as == 7) {
            ESP_LOGE(TAG, "emit_s32i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
            ctx->error = true;
            return;
        }

        emit_mov_n(ctx, 7, as);
        int32_t rem = (int32_t)offset_bytes;
        while (rem > 127) {
            emit_addi(ctx, 7, 7, 127);
            rem -= 127;
        }
        while (rem < -128) {
            emit_addi(ctx, 7, 7, -128);
            rem += 128;
        }
        if (rem != 0) {
            emit_addi(ctx, 7, 7, (int8_t)rem);
        }

        emit_s32i_raw(ctx, at, 7, 0);
        return;
    }

    ESP_LOGE(TAG, "emit_s32i: unsupported unaligned offset at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

// S8I aT, aS, off (store byte)
// Verified by objdump:
//   s8i a8,a1,16 => 104182 (82 41 10)
//   s8i a8,a1,17 => 114182 (82 41 11)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x40|aS, byte2 = off
static inline void emit_s8i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (offset_bytes <= 0xFFu) {
        emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
        emit_u8(ctx, (uint8_t)(0x40u | (as & 0xFu)));
        emit_u8(ctx, (uint8_t)offset_bytes);
        return;
    }

    ESP_LOGE(TAG, "emit_s8i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_s8i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if (offset_bytes <= 0xFFu) {
        emit_s8i_raw(ctx, at, as, offset_bytes);
        return;
    }

    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_s8i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }

    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);

    emit_s8i_raw(ctx, at, 7, 0);
}

// S16I aT, aS, off (store halfword)
// Verified by objdump:
//   s16i a8,a1,16 => 085182 (82 51 08)
//   s16i a8,a1,18 => 095182 (82 51 09)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x50|aS, byte2 = off/2
static inline void emit_s16i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x50u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }

    ESP_LOGE(TAG, "emit_s16i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_s16i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_s16i_raw(ctx, at, as, offset_bytes);
            return;
        }
    }

    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_s16i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }

    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);

    emit_s16i_raw(ctx, at, 7, 0);
}

// L8UI aT, aS, off (load unsigned byte)
// Encoding (3-byte RRI8): byte0 = (t<<4)|op0, byte1 = (op1<<4)|s, byte2 = imm8
// For L8UI: op0=2, op1=0
// Verified by Xtensa ISA: L8UI uses op0=2, op1=0
static inline void emit_l8ui_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (offset_bytes <= 0xFFu) {
        emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));       // byte0: t[7:4], op0=2[3:0]
        emit_u8(ctx, (uint8_t)(0x00u | (as & 0xFu)));             // byte1: op1=0[7:4], s[3:0]
        emit_u8(ctx, (uint8_t)offset_bytes);                      // byte2: imm8
        return;
    }
    ESP_LOGE(TAG, "emit_l8ui_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_l8ui(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if (offset_bytes <= 0xFFu) {
        emit_l8ui_raw(ctx, at, as, offset_bytes);
        return;
    }
    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l8ui: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l8ui_raw(ctx, at, 7, 0);
}

// L16UI aT, aS, off (load unsigned 16-bit)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x10|aS, byte2 = off/2
// Verified by Xtensa ISA: L16UI uses op0=2, op1=1
static inline void emit_l16ui_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x10u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }
    ESP_LOGE(TAG, "emit_l16ui_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_l16ui(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_l16ui_raw(ctx, at, as, offset_bytes);
            return;
        }
    }
    // Large offset or unaligned: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l16ui: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l16ui_raw(ctx, at, 7, 0);
}

// L16SI aT, aS, off (load signed 16-bit)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x90|aS, byte2 = off/2
// Verified by Xtensa ISA: L16SI uses op0=2, op1=9
static inline void emit_l16si_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x90u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }
    ESP_LOGE(TAG, "emit_l16si_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static inline void emit_l16si(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_l16si_raw(ctx, at, as, offset_bytes);
            return;
        }
    }
    // Large offset or unaligned: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l16si: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l16si_raw(ctx, at, 7, 0);
}

// SLLI aR, aS, sa (shift left logical immediate)
// Verified by objdump (big-endian display, little-endian memory):
//   slli a8, a8, 1   => f08811 => bytes: f0 88 11 (imm=31)
//   slli a8, a8, 8   => 808811 => bytes: 80 88 11 (imm=24)
//   slli a8, a8, 16  => 008811 => bytes: 00 88 11 (imm=16)
//   slli a8, a8, 24  => 808801 => bytes: 80 88 01 (imm=8)
//   slli a8, a9, 16  => 008911 => bytes: 00 89 11 (imm=16)
// Encoding: imm = 32 - sa
//   byte0 = (imm & 0xF) << 4
//   byte1 = (ar << 4) | as
//   byte2 = ((imm >> 4) << 4) | 0x01
static inline void emit_slli(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa == 0 || sa > 31) {
        ESP_LOGE(TAG, "emit_slli: invalid shift amount sa=%u", (unsigned)sa);
        ctx->error = true;
        return;
    }
    uint8_t imm = (uint8_t)(32 - sa);
    emit_u8(ctx, (uint8_t)((imm & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, (uint8_t)(((imm >> 4) << 4) | 0x01u));
}

// SRAI aR, aS, sa (shift right arithmetic immediate)
// Verified by objdump (big-endian display, little-endian memory):
//   srai a8, a8, 1   => 808121 => bytes: 80 81 21
//   srai a8, a8, 8   => 808821 => bytes: 80 88 21
//   srai a8, a8, 16  => 808031 => bytes: 80 80 31
//   srai a8, a8, 24  => 808831 => bytes: 80 88 31
//   srai a8, a9, 16  => 908031 => bytes: 90 80 31
// Encoding (byte0 carries the SOURCE, like the verified srli layout):
//   byte0 = (as << 4)
//   byte1 = (ar << 4) | (sa & 0xF)
//   byte2 = ((sa >> 4) << 4) | 0x21
static inline void emit_srai(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa > 31) {
        ESP_LOGE(TAG, "emit_srai: invalid shift amount sa=%u", (unsigned)sa);
        ctx->error = true;
        return;
    }
    emit_u8(ctx, (uint8_t)((as & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (sa & 0xF)));
    emit_u8(ctx, (uint8_t)(((sa >> 4) << 4) | 0x21u));
}

// Sign-extend 8-bit to 32-bit using shift left then arithmetic shift right
// result = (val << 24) >> 24  (arithmetic)
static inline void emit_sext_i8(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    emit_slli(ctx, ar, as, 24);
    emit_srai(ctx, ar, ar, 24);
}

// ADDI a8, a1, 16
// Verified by objdump: addi a8, a1, 16 => 10c182 (bytes 82 C1 10)
static inline void emit_addi_a8_a1_16(XtensaJitContext* ctx) {
    emit_u8(ctx, 0x82);
    emit_u8(ctx, 0xC1);
    emit_u8(ctx, 0x10);
}

// MOV.N aR, aS (narrow move, 2 bytes)
static inline void emit_mov_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    // Verified by objdump:
    //   mov.n a12,a11 => bytes CD 0B
    // Encoding: base 0x0D, reg fields packed.
    uint16_t ins = (uint16_t)(0x000D | ((ar & 0xF) << 4) | ((as & 0xF) << 8));
    emit_u16(ctx, ins);
}

// SUB a8, a8, a9 (3-byte)
static inline void emit_sub_a8_a8_a9(XtensaJitContext* ctx) {
    // Verified by objdump: sub a8, a8, a9 => bytes 90 88 C0
    emit_u8(ctx, 0x90);
    emit_u8(ctx, 0x88);
    emit_u8(ctx, 0xC0);
}

// ADD.N aR, aS, aT (2-byte)
// Verified by objdump:
//   add.n a8,  a8, a9  => bytes 88 9A
//   add.n a10, a8, a9  => bytes A8 9A
// Encoding (verified by objdump):
//   add.n a8,  a8, a9  => halfword 0x889A => bytes 9A 88
// So:
//   byte0 = (aT << 4) | 0xA
//   byte1 = (aS << 4) | aR
static inline void emit_add_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    if ((ar | as | at) & 0xF0) {
        ESP_LOGE(TAG, "emit_add_n: regs out of range ar=%u as=%u at=%u", (unsigned)ar, (unsigned)as, (unsigned)at);
        ctx->error = true;
        return;
    }
    uint8_t b0 = (uint8_t)(((at & 0xF) << 4) | 0xAu);
    uint8_t b1 = (uint8_t)(((as & 0xF) << 4) | (ar & 0xF));
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
}

// OR aR, aS, aT (3-byte) - bitwise OR
// Verified by objdump:
//   or a9, a9, a10 => 2099a0 (bytes a0 99 20)
//   or a8, a9, a10 => 2089a0 (bytes a0 89 20)
// Encoding: byte0 = (at << 4) | 0x0, byte1 = (as << 4) | ar, byte2 = 0x20
static inline void emit_or(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    if ((ar | as | at) & 0xF0) {
        ESP_LOGE(TAG, "emit_or: regs out of range ar=%u as=%u at=%u", (unsigned)ar, (unsigned)as, (unsigned)at);
        ctx->error = true;
        return;
    }
    uint8_t b0 = (uint8_t)(((at & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((as & 0xF) << 4) | (ar & 0xF));
    uint8_t b2 = 0x20u;
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// EXTUI aR, aS, shift, width (3-byte) - extract unsigned immediate
// Verified by objdump (big-endian display, little-endian memory):
//   extui a10, a9, 8, 8   => 74a890 => bytes: a0 98 74 (shift=8, width=8)
//   extui a10, a9, 16, 8  => 75a090 => bytes: a0 90 75 (shift=16, width=8)
//   extui a10, a9, 24, 8  => 75a890 => bytes: a0 98 75 (shift=24, width=8)
//   extui a8, a8, 0, 16   => 8080f4 => bytes: 80 80 f4 (shift=0, width=16)
// Encoding (gas-verified: extui a4,a5,24,8 => 50 48 75):
//   byte0 = (as << 4) | 0x0
//   byte1 = (ar << 4) | (shift & 0xF)
//   byte2 = ((width-1) << 4) | 0x04 | (shift >= 16 ? 1 : 0)
static inline void emit_extui(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t shift, uint8_t width) {
    if ((ar | as) & 0xF0) {
        ESP_LOGE(TAG, "emit_extui: regs out of range ar=%u as=%u", (unsigned)ar, (unsigned)as);
        ctx->error = true;
        return;
    }
    uint8_t shift_low = shift & 0xF;
    uint8_t shift_high = (shift >> 4) & 0x1;
    uint8_t b0 = (uint8_t)(((as & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | shift_low);
    uint8_t b2 = (uint8_t)(((width - 1) << 4) | 0x04u | shift_high);
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// SRLI aR, aS, sa - shift right logical immediate (for sa <= 15)
// For sa > 15, use emit_extui instead
static inline void emit_srli(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa > 15) {
        // Use EXTUI for larger shifts - extract remaining bits
        // This effectively does ar = (as >> sa) with zero-extension
        emit_extui(ctx, ar, as, sa, 32 - sa);
        return;
    }
    if ((ar | as) & 0xF0) {
        ESP_LOGE(TAG, "emit_srli: regs out of range ar=%u as=%u", (unsigned)ar, (unsigned)as);
        ctx->error = true;
        return;
    }
    // Verified by objdump: srli a10, a9, 8 => 90 a8 41
    // Encoding:
    //   byte0 = (as << 4) | 0x0
    //   byte1 = (ar << 4) | sa
    //   byte2 = 0x41
    uint8_t b0 = (uint8_t)(((as & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | (sa & 0xF));
    uint8_t b2 = 0x41u;
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// BLTU aS, aT, target (3-byte) -- forward patchable, small range
// Verified by objdump:
//   bltu a8, a12, +? => bytes C7 38 imm
//   bltu a8, a13, +? => bytes D7 38 imm
//   bltu a9, a12, +? => bytes C7 39 imm
// Encoding (LE bytes) verified by objdump:
//   bltu a8, a13, +? => bytes D7 38 imm
//   bltu a8, a12, +? => bytes C7 38 imm
//   bltu a9, a12, +? => bytes C7 39 imm
// So:
//   byte0 = (aT << 4) | 0x7
//   byte1 = 0x30 | (aS & 0xF)
//   byte2 = imm8, where delta_bytes = (imm8 + 1)
static inline uint32_t emit_bltu_placeholder(XtensaJitContext* ctx, uint8_t as, uint8_t at) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x7u));
    emit_u8(ctx, (uint8_t)(0x30u | (as & 0xFu)));
    emit_u8(ctx, 0x00); // imm placeholder (delta=1)
    return pos;
}

static inline void patch_bltu_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    // pc_after = br_pos + 3
    int32_t delta = target - (int32_t)(br_pos + 3);
    // encoding uses delta = imm + 1
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bltu_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// BGEU aS, aT, target (3-byte) forward patchable.
// Verified by objdump:
//   bgeu a8, a13, +? => bytes D7 B8 imm
// So:
//   byte0 = (aT << 4) | 0x7
//   byte1 = 0xB0 | (aS & 0xF)
//   byte2 = imm8, where delta_bytes = (imm8 + 1)
static inline uint32_t emit_bgeu_placeholder(XtensaJitContext* ctx, uint8_t as, uint8_t at) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x7u));
    emit_u8(ctx, (uint8_t)(0xB0u | (as & 0xFu)));
    emit_u8(ctx, 0x00);
    return pos;
}

static inline void patch_bgeu_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    int32_t delta = target - (int32_t)(br_pos + 3);
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bgeu_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// Generic conditional branches for a8,a9 using 0x97 form (3 bytes), patchable forward.
// Verified by objdump for a8,a9:
//   beq  => bytes 97 18 imm
//   bne  => bytes 97 98 imm
//   blt  => bytes 97 28 imm
//   bge  => bytes 97 A8 imm
//   bltu => bytes 97 38 imm
//   bgeu => bytes 97 B8 imm
// Encoding:
//   byte0 = 0x97
//   byte1 = (cond_nibble << 4) | 0x8
//   byte2 = imm8, delta_bytes = (imm8 + 1)

static inline uint32_t emit_bcc_reg_placeholder(XtensaJitContext* ctx, uint8_t cond_nibble,
                                         uint8_t rs, uint8_t rt) {
    if (rs > 15u || rt > 15u || cond_nibble > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)((rt << 4) | 0x07u));
    emit_u8(ctx, (uint8_t)((cond_nibble << 4) | rs));
    emit_u8(ctx, 0);
    return pos;
}

static inline void patch_bcc_reg_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    const int32_t delta = target - (int32_t)(br_pos + 3u);
    const int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bcc_reg_at: out of range br_pos=%u target=%d imm=%d",
                 (unsigned)br_pos, (int)target, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2u, (uint8_t)imm);
}

static inline uint32_t emit_bcc_a8_a9_placeholder(XtensaJitContext* ctx, uint8_t cond_nibble) {
    // BNE/BEQ a8, a9 - verified by objdump:
    //   bne a8, a9, +6 => bytes 97 98 02 in memory
    // So: byte0=0x97, byte1=(cond<<4)|0x8, byte2=imm8
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x97);  // byte 0: opcode base
    emit_u8(ctx, (uint8_t)((cond_nibble << 4) | 0x08));  // byte 1: (cond << 4) | 0x8
    emit_u8(ctx, 0x00);  // byte 2: imm8 placeholder
    return pos;
}

static inline void patch_bcc_a8_a9_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    // BNE/BEQ a8, a9 - verified by objdump:
    //   bne a8, a9, +6 => bytes 97 98 02 in memory
    // imm8 is in byte 2 (third byte)
    // Formula: target = PC + 4 + imm8, so imm8 = target - (br_pos + 4)
    // But from testing: delta_bytes = imm8 + 1, so imm8 = delta - 1 where delta = target - (br_pos + 3)
    int32_t delta = target - (int32_t)(br_pos + 3);
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bcc_a8_a9_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);  // imm8 is in byte 2
}

// Forward decl for literal pool (used by some emitters before the full definition)
typedef struct XtensaLiteralPool XtensaLiteralPool;

// NOP.N (2-byte)
static inline void emit_nop_n(XtensaJitContext* ctx) {
    // Verified by objdump: nop.n => halfword 0xF03D (bytes 3D F0)
    emit_u16(ctx, 0xF03D);
}

// NOP (3-byte)
static inline void emit_nop3(XtensaJitContext* ctx) {
    // Verified by objdump: nop => 0020f0 (bytes F0 20 00)
    emit_u8(ctx, 0xF0);
    emit_u8(ctx, 0x20);
    emit_u8(ctx, 0x00);
}

static inline void emit_align4_with_nops(XtensaJitContext* ctx) {
    // Align code position to 4 bytes.
    // Handle both odd and even misalignment cases:
    //   offset % 4 == 1: emit 3-byte NOP to reach 4-byte boundary
    //   offset % 4 == 2: emit 2-byte NOP.N to reach 4-byte boundary
    //   offset % 4 == 3: emit 3-byte NOP (to reach 6, mod 4 = 2), then 2-byte NOP.N
    //   offset % 4 == 0: already aligned
    uint32_t rem = ctx->offset & 3u;
    if (rem == 0) {
        return;
    } else if (rem == 1) {
        emit_nop3(ctx);  // +3 -> offset % 4 == 0
    } else if (rem == 2) {
        emit_nop_n(ctx); // +2 -> offset % 4 == 0
    } else { // rem == 3
        emit_nop3(ctx);  // +3 -> offset % 4 == 2
        emit_nop_n(ctx); // +2 -> offset % 4 == 0
    }
}

/* Xtensa zero-overhead LOOP.  LOOP starts at 2 mod 4; LEND is
   encoded as (target - (loop_pc + 4)) in byte 2. */
static inline void emit_align_loop_start(XtensaJitContext* ctx) {
    const uint32_t rem = ctx->offset & 3u;
    if (rem == 0u) {
        emit_nop_n(ctx);
    } else if (rem == 1u) {
        emit_nop3(ctx);
        emit_nop_n(ctx);
    } else if (rem == 3u) {
        emit_nop3(ctx);
    }
}

static inline uint32_t emit_loop_placeholder(XtensaJitContext* ctx, uint8_t ar) {
    if (ar > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x76u);
    emit_u8(ctx, (uint8_t)(0x80u | ar));
    emit_u8(ctx, 0u);
    return pos;
}

// JX a8 (absolute jump via register) (3-byte)
static inline void emit_jx_a8(XtensaJitContext* ctx) {
    // Verified by objdump: jx a8 => bytes A0 08 00
    emit_u8(ctx, 0xA0);
    emit_u8(ctx, 0x08);
    emit_u8(ctx, 0x00);
}

// BEQZ.N a8, target (2-byte) -- patchable
// Encoding derived from multiple objdump samples (a8 only):
//   word = 0x?88C / 0x?89C, where immediate imm5 encodes delta_bytes.
// We use the form emitted by the assembler for 'beqz a8, label' which becomes 'beqz.n'.
// imm = (delta_bytes - 2), where delta_bytes = target - pc_after_branch.
// imm is 5 bits (0..31) split as: imm[3:0] -> bits[15:12], imm[4] -> bit[4].
static inline uint32_t emit_beqz_n_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, 0x088C); // imm=0 placeholder (beqz.n a8, +2)
    return pos;
}

static inline void patch_beqz_n_a8_at(uint8_t* buf, uint32_t br_pos, int32_t delta_bytes) {
    int32_t imm = delta_bytes - 2;
    if (imm < 0 || imm > 31) {
        ESP_LOGE(TAG, "patch_beqz_n_a8_at: delta=%d imm=%d OUT OF RANGE! br_pos=%u",
                 (int)delta_bytes, (int)imm, (unsigned)br_pos);
        return;
    }
    uint16_t ins = (uint16_t)(0x088C | ((imm & 0xF) << 12) | (imm & 0x10));
    store_u16_exec(buf, br_pos, ins);
}

// BEQZ.N with a selectable register (a8..a15), including vcache GPRs a12..a15.
static inline uint32_t emit_beqz_n_reg_placeholder(XtensaJitContext* ctx, uint8_t reg) {
    if (reg < 8u || reg > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, (uint16_t)(0x008Cu | ((uint16_t)reg << 8)));
    return pos;
}

static inline void patch_beqz_n_reg_at(uint8_t* buf, uint32_t br_pos, uint8_t reg, int32_t delta_bytes) {
    const int32_t imm = delta_bytes - 2;
    if (reg < 8u || reg > 15u || imm < 0 || imm > 31) {
        ESP_LOGE(TAG, "patch_beqz_n_reg_at: reg=%u delta=%d imm=%d OUT OF RANGE!",
                 (unsigned)reg, (int)delta_bytes, (int)imm);
        return;
    }
    const uint16_t ins = (uint16_t)(0x008Cu | ((uint16_t)reg << 8) |
                                    ((imm & 0x0F) << 12) | (imm & 0x10));
    store_u16_exec(buf, br_pos, ins);
}

// BEQZ a8, target (3-byte, wider range) -- patchable
// Derived from objdump for far branches:
//   beqz a8, L => word 0x195816 => bytes 16 58 19
// Displacement unit appears to be 16 bytes, relative to pc_after (3-byte insn).
static inline uint32_t emit_beqz_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x16);
    emit_u8(ctx, 0x58);
    emit_u8(ctx, 0x00);
    return pos;
}

static inline void patch_beqz_a8_at(uint8_t* buf, uint32_t br_pos, int32_t delta_bytes) {
    // pc_after = br_pos + 3
    // imm8 = floor(delta/16)
    if (delta_bytes < 0) return;
    uint32_t imm = (uint32_t)delta_bytes >> 4;
    if (imm > 0xFFu) return;
    // NOTE: IRAM does not support byte writes - use word RMW via store_u8_exec
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// BNEZ.N a8, target (2-byte) -- patchable (same imm encoding as BEQZ.N, different base opcode)
static inline uint32_t emit_bnez_n_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, 0x08CC); // imm=0 placeholder
    return pos;
}

static inline void patch_bnez_n_a8_at(uint8_t* buf, uint32_t br_pos, int32_t delta_bytes) {
    int32_t imm = delta_bytes - 2;
    if (imm < 0 || imm > 31) return;
    uint16_t ins = (uint16_t)(0x08CC | ((imm & 0xF) << 12) | (imm & 0x10));
    store_u16_exec(buf, br_pos, ins);
}

// ADDI aR, aS, imm8s (add immediate -128..127)
static inline void emit_addi(XtensaJitContext* ctx, uint8_t ar, uint8_t as, int8_t imm) {
    // Format verified by objdump:
    //   addi a8, a8, 100 => 64 c8 82 (bytes in memory order)
    //   addi a8, a9, 50  => 32 c9 82
    // 
    // Encoding (24-bit, little-endian):
    //   byte0 = (ar << 4) | 0x02   (ar in bits [7:4], opcode=2 in bits [3:0])
    //   byte1 = (op1 << 4) | as    (op1=0xC in bits [7:4], as in bits [3:0])
    //   byte2 = imm                (signed 8-bit immediate)
    //
    // As 24-bit word: ((imm & 0xFF) << 16) | (0xC0 << 8) | ((as & 0xF) << 8) | ((ar & 0xF) << 4) | 0x02
    //               = ((imm & 0xFF) << 16) | ((0xC0 | (as & 0xF)) << 8) | ((ar & 0xF) << 4) | 0x02
    uint32_t instr = (((uint8_t)imm) << 16) | ((0xC0 | (as & 0xF)) << 8) | ((ar & 0xF) << 4) | 0x02;
    emit_u24(ctx, instr);
}

/* Split large stack adjustments into encodable signed ADDI chunks. */
static inline void emit_addi_large(XtensaJitContext* ctx, uint8_t reg, int32_t delta) {
    while (delta > 112) { emit_addi(ctx, reg, reg, 112); delta -= 112; }
    while (delta < -112) { emit_addi(ctx, reg, reg, -112); delta += 112; }
    if (delta != 0) emit_addi(ctx, reg, reg, (int8_t)delta);
}

// ENTRY aS, framesize (windowed call entry)
// framesize is in units of 8 bytes (0-4095, representing 0-32760 bytes)
static inline void emit_entry(XtensaJitContext* ctx, uint8_t as, uint16_t framesize_bytes) {
    // Xtensa ENTRY encodes the stack decrement in 16-byte units:
    // entry a1,16 => 36 21 00; entry a1,64 => 36 81 00.
    if (as == 1 && framesize_bytes >= 16 && framesize_bytes <= 2048 &&
        (framesize_bytes & 0x0Fu) == 0) {
        emit_u8(ctx, 0x36);
        emit_u8(ctx, (uint8_t)(0x01u | ((framesize_bytes / 16u) << 5)));
        emit_u8(ctx, 0x00);
        return;
    }
    ctx->error = true;
}

// RETW (windowed return)
static inline void emit_retw(XtensaJitContext* ctx) {
    // Verified by objdump: retw.n => bytes 1D F0
    emit_u16(ctx, 0xF01D);
}

// CALL8 offset (windowed call, offset in words, PC-relative)
static inline void emit_call8(XtensaJitContext* ctx, int32_t offset_bytes) {
    // CALL8 opcode 0x25 verified against xtensa-esp32-elf-gcc/objdump.
    int32_t offset_words = offset_bytes / 4;
    uint32_t instr = 0x000025 | (((uint32_t)offset_words & 0x3FFFF) << 6);
    emit_u24(ctx, instr);
}

// L32R a8, <literal_back>
// Verified by objdump:
//   NOPs=0  : ffff81  (bytes 81 FF FF)
//   NOPs=1  : fffe81  (bytes 81 FE FF)
// Encoding:
//   byte0 encodes target reg (we use a8 only => 0x81)
//   bytes1..2 are signed 16-bit offset_words (little-endian) relative to base = ((PC+3) & ~3)
static inline void emit_l32r_a8_back_to(XtensaJitContext* ctx, uintptr_t pc_abs, uintptr_t lit_abs) {
    // PC here is address of first byte of l32r
    uintptr_t base = (pc_abs + 3u) & ~3u;
    int32_t off_bytes = (int32_t)((intptr_t)lit_abs - (intptr_t)base);
    if ((off_bytes % 4) != 0) {
        ESP_LOGE(TAG, "l32r: off_bytes not aligned: pc=%p base=%p lit=%p off_bytes=%d", (void*)pc_abs, (void*)base, (void*)lit_abs, (int)off_bytes);
        ctx->error = true;
        return;
    }
    int32_t off_words = off_bytes / 4;
    if (off_words < -32768 || off_words > 32767) {
        ESP_LOGE(TAG, "l32r: off_words out of range: pc=%p base=%p lit=%p off_words=%d", (void*)pc_abs, (void*)base, (void*)lit_abs, (int)off_words);
        ctx->error = true;
        return;
    }

    emit_u8(ctx, 0x81);
    emit_u8(ctx, (uint8_t)(off_words & 0xFF));
    emit_u8(ctx, (uint8_t)((off_words >> 8) & 0xFF));
}

// CALLX8 a8
// Verified by objdump (.text bytes) for callx8 a8: 0008e0 => bytes E0 08 00
static inline void emit_callx8_a8(XtensaJitContext* ctx) {
    emit_u8(ctx, 0xE0);
    emit_u8(ctx, 0x08);
    emit_u8(ctx, 0x00);
}

// ===== Literal pool manager (backward) =====
#define XTENSA_LIT_MAX 64

typedef struct {
    uint32_t value;
    uint32_t offset; // offset within code buffer
} XtensaLitEntry;

typedef struct XtensaLiteralPool {
    XtensaLitEntry entries[XTENSA_LIT_MAX];
    uint32_t count;
    bool has_pool; // whether we have emitted at least one pool
} XtensaLiteralPool;

static inline int lit_find(const XtensaLiteralPool* pool, uint32_t value) {
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].value == value) return (int)i;
    }
    return -1;
}

static inline int lit_add(XtensaLiteralPool* pool, uint32_t value) {
    if (pool->count >= XTENSA_LIT_MAX) return -1;
    pool->entries[pool->count] = (XtensaLitEntry){ .value = value, .offset = 0xFFFFFFFFu };
    return (int)(pool->count++);
}

// Emit unconditional jump (j) with a 16-bit immediate.
// Encoding verified by objdump:
//   j +4  => 0000c6 (bytes C6 00 00)
//   j +8  => 0001c6 (bytes C6 01 00)
//   j +12 => 0002c6 (bytes C6 02 00)
// Immediate encoding is in 4-byte units and is relative to the address *after* the 3-byte j instruction:
//   imm16 = (delta_bytes/4) - 1
// where delta_bytes = target - (pc_after_j)
static inline int32_t floor_div4(int32_t x) {
    // floor(x/4) for signed x (C division truncates toward 0).
    if (x >= 0) return x >> 2;
    int32_t ax = -x;
    return -((ax + 3) >> 2);
}

static inline int32_t compute_j_imm18_from_jpos(uint32_t j_pos, uint32_t target) {
    // Xtensa 'j' instruction encoding:
    //   target = PC + 4 + sign_extend(imm18)
    // where PC is the address of the 'j' instruction (NOT aligned!)
    // and imm18 is a RAW BYTE OFFSET.
    //
    // IMPORTANT: The formula does NOT mask PC to alignment!
    // This was verified by objdump testing:
    //   - j at PC=0 with imm=19 jumps to target=23 (0 + 4 + 19 = 23) ✓
    //   - j at PC=13 with imm=20 jumps to target=37 (13 + 4 + 20 = 37) ✓
    //
    // The 18-bit immediate is encoded as:
    //   byte0[7:6] = imm[1:0]
    //   byte1[7:0] = imm[9:2]
    //   byte2[7:0] = imm[17:10]
    
    int32_t imm = (int32_t)target - (int32_t)(j_pos + 4u);
    return imm;  // Return raw byte offset
}

static inline void emit_j_imm18(XtensaJitContext* ctx, int32_t imm18) {
    // Encode Xtensa 'j' instruction with 18-bit signed immediate (raw byte offset).
    //
    // Instruction format (3 bytes, little-endian):
    //   byte0 = 0x06 | (imm[1:0] << 6)
    //   byte1 = imm[9:2]
    //   byte2 = imm[17:10]
    //
    // Range check: imm18 is signed 18-bit, so -131072 to +131071
    if (imm18 < -131072 || imm18 > 131071) { 
        ESP_LOGE(TAG, "emit_j_imm18: imm out of 18-bit range: %d", (int)imm18);
        ctx->error = true; 
        return; 
    }
    
    uint32_t uimm = (uint32_t)imm18 & 0x3FFFFu;  // 18 bits
    uint8_t byte0 = 0x06u | (uint8_t)((uimm & 0x3u) << 6);       // opcode | imm[1:0]
    uint8_t byte1 = (uint8_t)((uimm >> 2) & 0xFFu);              // imm[9:2]
    uint8_t byte2 = (uint8_t)((uimm >> 10) & 0xFFu);             // imm[17:10]
    
    JIT_LOGI(TAG, "[j] off=%u imm=%d -> bytes %02X %02X %02X", 
             (unsigned)ctx->offset, (int)imm18, byte0, byte1, byte2);
    
    emit_u8(ctx, byte0);
    emit_u8(ctx, byte1);
    emit_u8(ctx, byte2);
}

static inline void emit_j_to_target(XtensaJitContext* ctx, uint32_t target) {
    uint32_t j_pos = (uint32_t)ctx->offset;
    int32_t imm = compute_j_imm18_from_jpos(j_pos, target);
    emit_j_imm18(ctx, imm);
}

static inline void emit_j_rel_bytes(XtensaJitContext* ctx, int32_t delta_bytes) {
    // Backward-compat helper: compute target from current position.
    uint32_t j_pos = (uint32_t)ctx->offset;
    uint32_t after_j = j_pos + 3u;
    uint32_t target = (uint32_t)((int32_t)after_j + delta_bytes);
    emit_j_to_target(ctx, target);
}

// Emit unconditional jump (j) forward by byte offset.
// Kept for literal-pool skipping code.
static inline void emit_j_fwd_bytes(XtensaJitContext* ctx, uint32_t bytes) {
    // We want to skip 'bytes' forward from the END of the j instruction (j_pos + 3),
    // so target = j_pos + 3 + bytes.
    //
    // IMPORTANT: We require that (j_pos + 3 + bytes) is 4-byte aligned (caller's responsibility).
    
    uint32_t j_pos = (uint32_t)ctx->offset;
    uint32_t target = j_pos + 3u + bytes;
    
    // Verify target is 4-byte aligned
    if ((target & 3u) != 0) {
        ESP_LOGE(TAG, "emit_j_fwd_bytes: target not 4-aligned! j_pos=%u bytes=%u target=%u",
                 (unsigned)j_pos, (unsigned)bytes, (unsigned)target);
        ctx->error = true;
        return;
    }
    
    // Use the unified imm calculation and encoding
    emit_j_to_target(ctx, target);
}

// Emit a patchable j placeholder (delta_bytes computed later). Returns patch position.
static inline uint32_t emit_j_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    // Emit j with imm18=0 as placeholder (opcode 0x06, imm[1:0]=0 -> byte0=0x06)
    emit_u8(ctx, 0x06);
    emit_u8(ctx, 0x00);
    emit_u8(ctx, 0x00);
    return pos;
}

static inline void patch_j_at(uint8_t* buf, uint32_t j_pos, int32_t delta_bytes) {
    uint32_t target = (uint32_t)((int32_t)(j_pos + 3u) + delta_bytes);
    
    // Log alignment issue but don't abort - j can jump to any address
    if ((target & 3u) != 0) {
        JIT_LOGW(TAG, "patch_j_at: target not 4-byte aligned (ok for j): j_pos=%u delta=%d target=%u", 
                 (unsigned)j_pos, (int)delta_bytes, (unsigned)target);
    }
    
    int32_t imm = compute_j_imm18_from_jpos(j_pos, target);
    
    // Range check
    if (imm < -131072 || imm > 131071) {
        ESP_LOGE(TAG, "patch_j_at: imm out of 18-bit range: %d", (int)imm);
        return;
    }
    
    // Encode imm18 into 3 bytes:
    //   byte0 = 0x06 | (imm[1:0] << 6)
    //   byte1 = imm[9:2]
    //   byte2 = imm[17:10]
    uint32_t uimm = (uint32_t)imm & 0x3FFFFu;
    uint8_t byte0 = 0x06u | (uint8_t)((uimm & 0x3u) << 6);
    uint8_t byte1 = (uint8_t)((uimm >> 2) & 0xFFu);
    uint8_t byte2 = (uint8_t)((uimm >> 10) & 0xFFu);
    
    store_u8_exec(buf, j_pos + 0, byte0);
    store_u8_exec(buf, j_pos + 1, byte1);
    store_u8_exec(buf, j_pos + 2, byte2);
}

static inline void flush_literal_pool(XtensaJitContext* ctx, XtensaLiteralPool* pool) {
    JIT_LOGI(TAG, "[litpool] flush at off=%u", (unsigned)ctx->offset);
    // Emit only literals with offset unset.
    // IMPORTANT: literal pool is data and must NOT be executed.
    // We therefore emit a forward jump over the pool, then emit the pool bytes.

    // Compute how many bytes will be emitted.
    uint32_t new_count = 0;
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].offset == 0xFFFFFFFFu) new_count++;
    }
    if (new_count == 0) { pool->has_pool = true; return; }

    // Strategy: we want j to land on a 4-byte aligned address for clean code generation.
    // 
    // Layout after flush:
    //   [j instruction, 3 bytes]
    //   [pre-align padding, 0-3 bytes to align to 4]
    //   [literals, new_count * 4 bytes, 4-byte aligned]
    //   [post-align padding, 0-3 bytes to make total skip multiple of 4 AND land on 4-byte aligned]
    //   <- j lands here, this should be 4-byte aligned
    //
    // j encoding: j skips (skip_bytes) where skip_bytes must be multiple of 4.
    // j lands at: j_pos + 3 + skip_bytes
    // We want (j_pos + 3 + skip_bytes) % 4 == 0
    //
    // Let's compute:
    //   j_pos = ctx->offset (current)
    //   after_j = j_pos + 3
    //   pre_align = bytes to align after_j to 4
    //   literals_bytes = new_count * 4 (always multiple of 4)
    //   
    // After pre_align + literals, offset = after_j + pre_align + literals_bytes
    // This is 4-byte aligned because (after_j + pre_align) is 4-byte aligned and literals_bytes is multiple of 4.
    //
    // So if we set skip_bytes = pre_align + literals_bytes, then:
    //   landing = j_pos + 3 + skip_bytes = after_j + pre_align + literals_bytes
    // This is 4-byte aligned!
    //
    // But wait, skip_bytes must be multiple of 4 for j encoding.
    // pre_align can be 0,1,2,3, so skip_bytes = pre_align + literals_bytes may not be multiple of 4.
    //
    // Solution: add post_pad to make skip_bytes multiple of 4.
    //   skip_bytes = pre_align + literals_bytes + post_pad, where post_pad makes it multiple of 4.
    //   post_pad = (4 - ((pre_align + literals_bytes) % 4)) % 4
    //
    // Then landing = after_j + skip_bytes = after_j + pre_align + literals_bytes + post_pad
    // Is this 4-byte aligned?
    //   after_j % 4 can be anything (0,1,2,3)
    //   (after_j + pre_align) % 4 == 0 (by definition of pre_align)
    //   (after_j + pre_align + literals_bytes) % 4 == 0 (literals_bytes is multiple of 4)
    //   (after_j + pre_align + literals_bytes + post_pad) % 4 == post_pad % 4
    //
    // So landing is 4-byte aligned only if post_pad % 4 == 0, i.e., post_pad == 0.
    // But post_pad can be 0,1,2,3.
    //
    // NEW APPROACH: Always ensure skip_bytes is such that landing is 4-byte aligned.
    //   landing = j_pos + 3 + skip_bytes
    //   We want landing % 4 == 0.
    //   Minimum content = pre_align + literals_bytes
    //   We need skip_bytes >= minimum content AND skip_bytes % 4 == 0 AND (j_pos + 3 + skip_bytes) % 4 == 0.
    //
    // Since (j_pos + 3 + skip_bytes) % 4 == 0 and skip_bytes % 4 == 0:
    //   (j_pos + 3) % 4 == 0 is required for both conditions to be satisfied.
    //
    // But (j_pos + 3) % 4 can be anything! So we need to add extra padding.
    //
    // SIMPLEST FIX: Align ctx->offset to 4 BEFORE emitting j, so j_pos % 4 == 0.
    // Then after_j = j_pos + 3, after_j % 4 == 3.
    // pre_align = 1 (to get to 4-byte boundary).
    // skip_bytes = 1 + literals_bytes, which is NOT multiple of 4 unless literals_bytes % 4 == 3.
    // literals_bytes = new_count * 4, so literals_bytes % 4 == 0.
    // So skip_bytes = 1 + 0 = 1 (mod 4), not valid.
    //
    // OK let's try a different approach: pad to make skip_bytes work, then set ctx->offset to landing.
    
    // Current position
    uint32_t j_pos = (uint32_t)ctx->offset;
    
    // Literals
    uint32_t literals_bytes = new_count * 4u;
    
    // We need:
    // 1) skip_bytes >= content_bytes
    // 2) skip_bytes % 4 == 0 (for j encoding)
    // 3) (after_j + skip_bytes) % 4 == 0 (so landing is 4-byte aligned)
    //
    // Condition 3: (after_j + skip_bytes) % 4 == 0
    //   => skip_bytes % 4 == (4 - (after_j % 4)) % 4 == (4 - (after_j & 3)) & 3
    //
    // But condition 2 requires skip_bytes % 4 == 0.
    // So we need (4 - (after_j & 3)) & 3 == 0, i.e., after_j % 4 == 0.
    //
    // after_j = j_pos + 3. For after_j % 4 == 0, we need j_pos % 4 == 1.
    //
    // If j_pos % 4 != 1, conditions 2 and 3 cannot both be satisfied with same skip_bytes.
    //
    // SOLUTION: Add pre-j padding to make j_pos % 4 == 1, so after_j % 4 == 0.
    // Then skip_bytes % 4 == 0 automatically satisfies condition 3.
    
    // Compute pre-j padding to align j_pos to (j_pos % 4 == 1)
    uint32_t pre_j_pad = (1u - (j_pos & 3u)) & 3u;  // 0,1,2,3 to reach j_pos % 4 == 1
    
    // Adjusted positions
    uint32_t adj_j_pos = j_pos + pre_j_pad;
    uint32_t adj_after_j = adj_j_pos + 3u;  // adj_after_j % 4 == 0
    
    // Pre-align after adjusted j: since adj_after_j % 4 == 0, no pre-align needed
    uint32_t adj_pre_align = 0u;
    
    // Content bytes with adjusted pre-align
    uint32_t adj_content_bytes = adj_pre_align + literals_bytes;
    
    // skip_bytes must be >= adj_content_bytes AND multiple of 4
    uint32_t skip_bytes = (adj_content_bytes + 3u) & ~3u;
    if (skip_bytes < 4u) skip_bytes = 4u;
    
    // Post-padding = skip_bytes - adj_content_bytes
    uint32_t post_pad = skip_bytes - adj_content_bytes;
    
    // Landing position (should be 4-byte aligned)
    uint32_t landing = adj_after_j + skip_bytes;
    
    JIT_LOGI(TAG, "[litpool] new=%u pre_j=%u literals=%u post_pad=%u skip=%u landing=%u (land%%4=%u)", 
             (unsigned)new_count, (unsigned)pre_j_pad, (unsigned)literals_bytes, 
             (unsigned)post_pad, (unsigned)skip_bytes, (unsigned)landing, (unsigned)(landing & 3u));

    // Emit pre-j padding (NOPs) to align j_pos so that (j_pos + 3) % 4 == 0
    // IMPORTANT: Must use real NOP instructions, not zero bytes (0x00 is illegal instruction on Xtensa)
    // We need adj_after_j = adj_j_pos + 3 to be 4-byte aligned.
    // Loop until we reach this condition.
    {
        uint32_t cur_pos = (uint32_t)ctx->offset;
        uint32_t after_j_if_emit_now = cur_pos + 3u;
        
        // Keep emitting NOPs until (cur_pos + 3) % 4 == 0
        while ((after_j_if_emit_now & 3u) != 0 && !ctx->error) {
            // Choose NOP size based on how many bytes we need
            uint32_t need = (4u - (after_j_if_emit_now & 3u)) & 3u;
            if (need == 0) break;
            
            if (need >= 3 || need == 1) {
                // For need=1, we can't emit 1-byte NOP. Emit 3-byte NOP which will overshoot.
                // For need=3, emit 3-byte NOP exactly.
                emit_nop3(ctx);
            } else if (need == 2) {
                emit_nop_n(ctx);  // 2-byte NOP
            }
            
            cur_pos = (uint32_t)ctx->offset;
            after_j_if_emit_now = cur_pos + 3u;
        }
        
        // Update adjusted values
        adj_j_pos = cur_pos;
        adj_after_j = after_j_if_emit_now;
        
        // Recalculate skip_bytes and landing with updated positions
        adj_content_bytes = literals_bytes;  // no pre_align needed since adj_after_j % 4 == 0
        skip_bytes = (adj_content_bytes + 3u) & ~3u;
        if (skip_bytes < 4u) skip_bytes = 4u;
        post_pad = skip_bytes - adj_content_bytes;
        landing = adj_after_j + skip_bytes;
        
        JIT_LOGI(TAG, "[litpool] FINAL: j_pos=%u after_j=%u skip=%u landing=%u",
                 (unsigned)adj_j_pos, (unsigned)adj_after_j, (unsigned)skip_bytes, (unsigned)landing);
    }

    // Emit j that skips skip_bytes
    emit_j_fwd_bytes(ctx, skip_bytes);
    
    // CRITICAL: Flush word buffer after j instruction!
    // Without this, the j bytes may not be written to memory before we start
    // writing literals, causing corruption.
    emit_flush_words(ctx);

    // No pre-align needed after j since adj_after_j % 4 == 0

    // Emit literals (each 4 bytes)
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].offset != 0xFFFFFFFFu) continue;
        pool->entries[i].offset = (uint32_t)ctx->offset;
        uint32_t v = pool->entries[i].value;
        emit_u8(ctx, (uint8_t)(v & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 8) & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 16) & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 24) & 0xFF));
    }
    
    // Flush after literals too
    emit_flush_words(ctx);

    // Emit post-padding to reach landing point.
    // IMPORTANT: Use NOP instructions instead of 0x00 bytes!
    // On Xtensa, 0x00 is an illegal instruction opcode. Even though this padding
    // is inside the literal pool (data) and should never be executed, using valid
    // NOP opcodes is safer for debugging and in case of control flow bugs.
    // 
    // We emit NOP.N (2 bytes: 0x3D 0xF0) or fill with 0xF0 0x20 0x00 (3-byte NOP)
    // as needed to reach the landing point.
    {
        uint32_t pad_remaining = post_pad;
        while (pad_remaining > 0) {
            if (pad_remaining >= 3) {
                // Emit 3-byte NOP: F0 20 00
                emit_u8(ctx, 0xF0);
                emit_u8(ctx, 0x20);
                emit_u8(ctx, 0x00);
                pad_remaining -= 3;
            } else if (pad_remaining >= 2) {
                // Emit 2-byte NOP.N: 3D F0
                emit_u8(ctx, 0x3D);
                emit_u8(ctx, 0xF0);
                pad_remaining -= 2;
            } else {
                // 1 byte remaining - can't emit a valid 1-byte instruction on Xtensa.
                // This should not happen if our calculations are correct.
                // Use 0x00 as a fallback (will crash if executed, but this is a bug).
                ESP_LOGE(TAG, "[litpool] BUG: 1-byte post_pad remaining!");
                emit_u8(ctx, 0x00);
                pad_remaining -= 1;
            }
        }
    }

    // Verify we're at landing
    if (ctx->offset != landing && !ctx->error) {
        ESP_LOGE(TAG, "[litpool] offset mismatch: expected %u, got %u", (unsigned)landing, (unsigned)ctx->offset);
        ctx->error = true;
    }

    // ИСПРАВЛЕНИЕ: НЕ обновляем bc_to_native здесь!
    // bc_map должен указывать на НАЧАЛО опкода, а не на середину.
    // Если обновлять bc_map при каждом flush, то переходы к этому опкоду
    // будут приземляться на середину кода, пропуская начальные инструкции.
    // 
    // Переходы (BR, BR_IF) патчатся в КОНЦЕ компиляции функции и используют
    // bc_map для определения целевого адреса. Если bc_map указывает на середину
    // опкода, то часть кода будет пропущена.
    //
    // Старый код (УДАЛЁН):
    // if (ctx->bc_to_native && ctx->current_bc_off <= ctx->code_size) {
    //     ctx->bc_to_native[ctx->current_bc_off] = (uint32_t)ctx->offset;
    // }

    pool->has_pool = true;
}

static inline void emit_load_u32_to_a8(XtensaJitContext* ctx, XtensaLiteralPool* pool, uint32_t value) {
    int idx = lit_find(pool, value);
    if (idx < 0) {
        idx = lit_add(pool, value);
        if (idx < 0) {
            // Literal pool overflow (XTENSA_LIT_MAX). Flush pending literals and start a fresh pool.
            // Multiple pools are supported because l32r is always used backward.
            JIT_LOGW(TAG, "[lit] pool full (count=%u). flushing and starting new pool", (unsigned)pool->count);
            flush_literal_pool(ctx, pool);

            // Reset pool state for the next batch of literals.
            // Keep has_pool=true so flush logic remains consistent.
            memset(pool->entries, 0, sizeof(pool->entries));
            pool->count = 0;
            pool->has_pool = true;

            idx = lit_add(pool, value);
        }

        JIT_LOGI(TAG, "[lit] Added new literal idx=%d value=0x%08X at pool->count=%u", 
                 idx, (unsigned)value, (unsigned)pool->count);
    }
    if (idx < 0) { ctx->error = true; return; }

    // Ensure this literal is emitted BEFORE we emit l32r (backward)
    if (pool->entries[idx].offset == 0xFFFFFFFFu) {
        JIT_LOGI(TAG, "[lit] Flushing pool for literal idx=%d value=0x%08X", idx, (unsigned)value);
        flush_literal_pool(ctx, pool);
        JIT_LOGI(TAG, "[lit] After flush: literal idx=%d offset=%u", idx, (unsigned)pool->entries[idx].offset);
    }

    uintptr_t pc_abs = (uintptr_t)(ctx->buffer + ctx->offset);
    uintptr_t lit_abs = (uintptr_t)(ctx->buffer + pool->entries[idx].offset);

    JIT_LOGI(TAG, "[L32R] idx=%d value=0x%08X pc_off=%u lit_off=%u pc_abs=0x%08X lit_abs=0x%08X", 
             idx, (unsigned)value, (unsigned)ctx->offset, (unsigned)pool->entries[idx].offset,
             (unsigned)pc_abs, (unsigned)lit_abs);
    
    emit_l32r_a8_back_to(ctx, pc_abs, lit_abs);
}

static inline void emit_jump_to_target(XtensaJitContext* ctx, XtensaLiteralPool* lp, uint32_t target_off, bool prefer_abs) {
    (void)lp;
    (void)prefer_abs;
    // With per-instruction alignment, target_off is 4B-aligned.
    emit_j_to_target(ctx, target_off);
}

// ===== High-level: Call C helper =====
// CALL8 rel (PC-relative)
// We will prefer call8 when the offset fits, to avoid callx8 issues.
static inline void emit_call8_rel(XtensaJitContext* ctx, uintptr_t pc_abs, uintptr_t target_abs) {
    /* CALL8 displacement is signed 18-bit words from PC+4. */
    const int64_t delta = (int64_t)target_abs - ((int64_t)pc_abs + 4);
    if ((delta & 3) != 0) { ctx->error = true; return; }
    const int64_t words = delta / 4;
    if (words < -131072LL || words > 131071LL) { ctx->error = true; return; }
    emit_call8(ctx, (int32_t)delta);
}

#if ESPB_JIT_TRACE_BACKEDGES
static inline void emit_call_helper(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* helper_func);

static inline void emit_trace_backedge(XtensaJitContext* ctx, XtensaLiteralPool* pool,
                                uint32_t source_bc, uint32_t target_bc, uint8_t opcode)
{
    emit_load_u32_to_a8(ctx, pool, source_bc);
    emit_mov_n(ctx, 10, 8);
    emit_load_u32_to_a8(ctx, pool, target_bc);
    emit_mov_n(ctx, 11, 8);
    emit_movi_n(ctx, 12, (int8_t)opcode);
    emit_call_helper(ctx, pool, (void*)&jit_xtensa_trace_backedge);
    // Restore the generated-code convention: a11 holds the v_regs pointer.
    emit_l32i(ctx, 11, 1, 8);
}
#endif

static inline void emit_call_direct_entry(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* entry) {
    const uintptr_t target = (uintptr_t)entry;
    const uint32_t rem = ctx->offset & 3u;
    const uint32_t pad = rem == 0u ? 0u : (rem == 1u ? 3u : (rem == 2u ? 2u : 5u));
    if ((target & 3u) == 0u) {
        const uintptr_t aligned_pc = (uintptr_t)(ctx->buffer + ctx->offset + pad);
        const int64_t delta = (int64_t)target - ((int64_t)aligned_pc + 4);
        const int64_t words = delta / 4;
        if ((delta & 3) == 0 && words >= -131072LL && words <= 131071LL) {
            if (pad) emit_align4_with_nops(ctx);
            const uintptr_t call_pc = (uintptr_t)(ctx->buffer + ctx->offset);
            emit_call8_rel(ctx, call_pc, target);
            if (!ctx->error) ESP_LOGI(TAG, "[XTENSA-DIRECT-CALL8] pc=%p target=%p delta=%ld",
                                      (void*)call_pc, entry, (long)(target - (call_pc + 4u)));
            return;
        }
    }
    emit_load_u32_to_a8(ctx, pool, (uint32_t)target);
    emit_callx8_a8(ctx);
}

static inline void emit_call_helper(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* helper_func) {
    uintptr_t pc_abs = (uintptr_t)(ctx->buffer + ctx->offset);
    uintptr_t tgt_abs = (uintptr_t)helper_func;
    emit_call8_rel(ctx, pc_abs, tgt_abs);
    if (!ctx->error) return;

    // Fallback: indirect callx8
    ctx->error = false;
    emit_load_u32_to_a8(ctx, pool, (uint32_t)(uintptr_t)helper_func);
    emit_callx8_a8(ctx);
}

// ===== Helper: Sync code cache =====
static inline void xtensa_sync_code(void* code, size_t size) {
    esp_cache_msync(code, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

// ===== High-level helpers =====

// Load 32-bit immediate (using L32R literal pool if needed)
static inline void emit_load_imm32(XtensaJitContext* ctx, XtensaLiteralPool* pool, uint8_t ar, uint32_t imm32) {
    if (imm32 <= 15) {
        emit_movi_n(ctx, ar, (int8_t)imm32);
        return;
    }
    if ((int32_t)imm32 >= -2048 && (int32_t)imm32 <= 2047) {
        emit_movi(ctx, ar, (int16_t)(int32_t)imm32);
        return;
    }

    // Load imm32 into a8 via literal pool, then mov.n to target reg.
    emit_load_u32_to_a8(ctx, pool, imm32);
    if (ar != 8) {
        emit_mov_n(ctx, ar, 8);
    }
}

// Load v_regs[rd] into register ar
static inline void emit_load_vreg(XtensaJitContext* ctx, uint8_t ar, uint8_t rd) {
    // a6 is the stable v_regs base for inline code. a11 is caller-saved and
    // may be overwritten by CALLX8 helpers (for example DIVU/REMU).
    uint16_t offset = rd * 8;
    emit_l32i(ctx, ar, 6, offset);
}

// Store register ar into v_regs[rd]
static inline void emit_store_vreg(XtensaJitContext* ctx, uint8_t ar, uint8_t rd) {
    // Keep the same stable base used by the other inline opcode emitters.
    uint16_t offset = rd * 8;
    emit_s32i(ctx, ar, 6, offset);
}

// ===== Debug helpers (opcode profiler) =====


// ===== SSA physical-register backend emitters =====
// All encodings verified against xtensa-esp32-elf-gas/objdump (memory byte order).

// Generic RST0 three-operand ALU: ar = as <op> at. op2hi = high nibble of byte 2.
//   add 0x0, and 0x1, or 0x2, xor 0x3, min 0x4, max 0x5, minu 0x6, maxu 0x7,
//   addx2 0x9, addx4 0xA, addx8 0xB, sub 0xC, mull 0x8, muluh 0xA<<0|... (see wrappers)
static inline void emit_rst0_3op(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at, uint8_t op2hi) {
    if ((ar | as | at) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, (uint8_t)(op2hi << 4));
}
static inline void emit_add3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x0); }
static inline void emit_and3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x1); }
static inline void emit_or3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x2); }
static inline void emit_xor3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x3); }
static inline void emit_min3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x4); }
static inline void emit_max3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x5); }
static inline void emit_minu3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x6); }
static inline void emit_maxu3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x7); }
static inline void emit_addx2(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0x9); }
static inline void emit_addx4(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0xA); }
static inline void emit_addx8(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0xB); }
static inline void emit_sub3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op(ctx, ar, as, at, 0xC); }
// MULUH/MULSH/QUOU/QUOS/REMU/REMS carry op1=1 in byte2 low nibble: byte2 = (op2<<4)|0x1.
/* MUL/DIV group: MULL/MULUH/MULSH/QUOU/QUOS/REMU/REMS all use op1=2
   (gas-verified: mull a4,a5,a6 => 60 45 82). */
static inline void emit_rst0_3op1(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at, uint8_t op2hi) {
    if ((ar | as | at) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, (uint8_t)((op2hi << 4) | 0x2u));
}
static inline void emit_mull3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0x8); }
static inline void emit_muluh3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xA); }
static inline void emit_mulsh3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xB); }
static inline void emit_quou3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xC); }
static inline void emit_quos3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xD); }
static inline void emit_remu3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xE); }
static inline void emit_rems3(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) { emit_rst0_3op1(ctx, ar, as, at, 0xF); }

// NEG ar, as  (ar = -as): t=as, s=0, op2=6.
static inline void emit_neg3(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    if ((ar | as) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((as & 0xF) << 4));
    emit_u8(ctx, (uint8_t)((ar & 0xF) << 4));
    emit_u8(ctx, 0x60);
}

// MOVEQZ/MOVNEZ/MOVLTZ/MOVGEZ ar, as, at (conditional move, op1 = 3/9/A/B).
static inline void emit_movz(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at, uint8_t op1) {
    if ((ar | as | at) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, (uint8_t)((0x8u << 4) | op1));
}

// SAR-based variable shifts. SAR must be loaded immediately before each use.
static inline void emit_ssl(XtensaJitContext* ctx, uint8_t as) {
    if (as & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, 0x00);
    emit_u8(ctx, (uint8_t)(0x10u | (as & 0xF)));
    emit_u8(ctx, 0x40);
}
static inline void emit_ssr(XtensaJitContext* ctx, uint8_t as) {
    if (as & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, 0x00);
    emit_u8(ctx, (uint8_t)(as & 0xF));
    emit_u8(ctx, 0x40);
}
// SLL ar, as: ar = as << SAR
static inline void emit_sll_sar(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    if ((ar | as) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, 0x00);
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, 0xA1);
}
// SRL ar, at: ar = at >> SAR (logical); source in t field.
static inline void emit_srl_sar(XtensaJitContext* ctx, uint8_t ar, uint8_t at) {
    if ((ar | at) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));
    emit_u8(ctx, (uint8_t)((ar & 0xF) << 4));
    emit_u8(ctx, 0x91);
}
// SRA ar, at: ar = at >> SAR (arithmetic); source in t field.
static inline void emit_sra_sar(XtensaJitContext* ctx, uint8_t ar, uint8_t at) {
    if ((ar | at) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));
    emit_u8(ctx, (uint8_t)((ar & 0xF) << 4));
    emit_u8(ctx, 0xB1);
}

// SEXT ar, as: sign-extend 8/16-bit (op2=2, op1=3, width-7 in the t field;
// gas-verified: sext a4,a5,8 => 10 45 23, sext a4,a5,16 => 90 45 23).
static inline void emit_sext8(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    if ((ar | as) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, 0x10);
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, 0x23);
}
static inline void emit_sext16(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    if ((ar | as) & 0xF0) { ctx->error = true; return; }
    emit_u8(ctx, 0x90);
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, 0x23);
}

// MEMW (memory barrier): bytes C0 20 00.
static inline void emit_memw(XtensaJitContext* ctx) {
    emit_u8(ctx, 0xC0);
    emit_u8(ctx, 0x20);
    emit_u8(ctx, 0x00);
}

// Register-register conditional branch, SIGNED 8-bit displacement (backward OK).
// byte0=(at<<4)|0x7, byte1=(cond<<4)|as, byte2=imm8; target = br_pos + 4 + imm8.
// cond op1 nibbles: BEQ=1, BNE=9, BLT=2, BGE=0xA, BLTU=3, BGEU=0xB.
static inline uint32_t emit_bcc_s(XtensaJitContext* ctx, uint8_t cond, uint8_t as, uint8_t at) {
    if ((as | at) & 0xF0 || cond > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4 | 0x7u));
    emit_u8(ctx, (uint8_t)((cond << 4) | (as & 0xF)));
    emit_u8(ctx, 0x00);
    return pos;
}
// BZ forms: byte0=(sel<<4)|0x6, byte1=(op1<<4)|as, byte2=imm8 signed.
//   BEQZ sel=1 op1=0x0, BNEZ sel=5 op1=0xD, BLTZ sel=9 op1=0xA, BGEZ sel=D op1=0x7.
static inline uint32_t emit_bz_s(XtensaJitContext* ctx, uint8_t sel, uint8_t op1, uint8_t as) {
    if (as & 0xF0) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)((sel << 4) | 0x6u));
    emit_u8(ctx, (uint8_t)((op1 << 4) | (as & 0xF)));
    emit_u8(ctx, 0x00);
    return pos;
}
// Signed 8-bit branch patch (both Bcc and BZ forms): target = br_pos + 4 + imm8.
static inline bool patch_bcc_signed_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    const int32_t imm = target - (int32_t)(br_pos + 4u);
    if (imm < -128 || imm > 127) return false;
    store_u8_exec(buf, br_pos + 2u, (uint8_t)(imm & 0xFFu));
    return true;
}

#endif /* ESPB_JIT_XTENSA_EMIT_H */
