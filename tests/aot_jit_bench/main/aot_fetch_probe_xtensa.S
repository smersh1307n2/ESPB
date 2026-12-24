/* Relocatable self-contained probes for IRAM vs Flash XIP (MMAP_INST) comparison. */
#include "espb_aot.h"

    .section .text.aot_fetch_diag, "ax"
    .begin no-transform
    .balign 4
    .global aot_diag_probe_start
aot_diag_probe_start:
    .balign 4
.Ldiag_got_base:
    .long ESPB_AOT_GOT_BASE
.Ldiag_pool:
    .long 0x10213847, 0x89abcdef, 0xdeadbeef, 0x55aa55aa
    .long 0x13579bdf, 0x2468ace0, 0x11223344, 0x55667788
    .long 0x9e3779b9, 0x7f4a7c15, 0x6c8e9cf5, 0x12345678
    .long 0x3c6ef372, 0x4f1bbcdc, 0x61c88647, 0x2f5e1a93

    .balign 4
    .global aot_diag_l32r_loop
aot_diag_l32r_loop:
    /* uint32_t fn(uint32_t iterations): 16 L32R + XOR per iteration. */
    entry   a1, 32
    mov     a3, a2
    movi    a4, 0
    beqz    a3, .Ll_done
.Ll_loop:
    l32r    a5, .Ldiag_pool
    l32r    a6, .Ldiag_pool + 4
    l32r    a7, .Ldiag_pool + 8
    l32r    a8, .Ldiag_pool + 12
    l32r    a9, .Ldiag_pool + 16
    l32r    a10, .Ldiag_pool + 20
    l32r    a11, .Ldiag_pool + 24
    l32r    a12, .Ldiag_pool + 28
    l32r    a13, .Ldiag_pool + 32
    l32r    a14, .Ldiag_pool + 36
    xor     a4, a4, a5
    xor     a4, a4, a6
    xor     a4, a4, a7
    xor     a4, a4, a8
    xor     a4, a4, a9
    xor     a4, a4, a10
    xor     a4, a4, a11
    xor     a4, a4, a12
    xor     a4, a4, a13
    xor     a4, a4, a14
    /* Remaining 6 words also fetched via L32R into scratch registers and folded. */
    l32r    a5, .Ldiag_pool + 40
    l32r    a6, .Ldiag_pool + 44
    l32r    a7, .Ldiag_pool + 48
    l32r    a8, .Ldiag_pool + 52
    l32r    a9, .Ldiag_pool + 56
    l32r    a10, .Ldiag_pool + 60
    xor     a4, a4, a5
    xor     a4, a4, a6
    xor     a4, a4, a7
    xor     a4, a4, a8
    xor     a4, a4, a9
    xor     a4, a4, a10
    addi    a3, a3, -1
    bnez    a3, .Ll_loop
.Ll_done:
    mov     a2, a4
    retw.n

    .balign 4
    .global aot_diag_call_loop
aot_diag_call_loop:
    /* uint32_t fn(uint32_t iterations): 9 local CALL8s per iteration. */
    entry   a1, 32
    mov     a3, a2
    movi    a4, 0
    beqz    a3, .Lc_done
.Lc_loop:
    movi    a10, 1
    call8   aot_diag_leaf0
    add     a4, a4, a10
    movi    a10, 2
    call8   aot_diag_leaf1
    add     a4, a4, a10
    movi    a10, 3
    call8   aot_diag_leaf2
    add     a4, a4, a10
    movi    a10, 4
    call8   aot_diag_leaf3
    add     a4, a4, a10
    movi    a10, 5
    call8   aot_diag_leaf4
    add     a4, a4, a10
    movi    a10, 6
    call8   aot_diag_leaf5
    add     a4, a4, a10
    movi    a10, 7
    call8   aot_diag_leaf6
    add     a4, a4, a10
    movi    a10, 8
    call8   aot_diag_leaf7
    add     a4, a4, a10
    movi    a10, 9
    call8   aot_diag_leaf8
    add     a4, a4, a10
    /* a3 is caller-window state; leaf functions only touch their a2/a3. */
    addi    a3, a3, -1
    bnez    a3, .Lc_loop
.Lc_done:
    mov     a2, a4
    retw.n

    .balign 4
aot_diag_leaf0:
    entry   a1, 16
    addi    a3, a2, 1
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf1:
    entry   a1, 16
    addi    a3, a2, 2
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf2:
    entry   a1, 16
    addi    a3, a2, 3
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf3:
    entry   a1, 16
    addi    a3, a2, 4
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf4:
    entry   a1, 16
    addi    a3, a2, 5
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf5:
    entry   a1, 16
    addi    a3, a2, 6
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf6:
    entry   a1, 16
    addi    a3, a2, 7
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf7:
    entry   a1, 16
    addi    a3, a2, 8
    slli    a2, a3, 1
    retw.n
    .balign 4
aot_diag_leaf8:
    entry   a1, 16
    addi    a3, a2, 9
    slli    a2, a3, 1
    retw.n

    .balign 4
    .global aot_diag_got_memset_loop
aot_diag_got_memset_loop:
    /* uint32_t fn(uint32_t iterations): iterations calls of GOT[memset] (slot 10). */
    entry   a1, 48
    s32i    a2, a1, 16
    movi    a4, 0
    beqz    a2, .Lg_done
.Lg_loop:
    addi    a10, a1, 32
    movi    a11, 0
    movi    a12, 8
    l32r    a8, .Ldiag_got_base
    l32i    a8, a8, 40        /* GOT[10] = memset */
    callx8  a8
    l32i    a3, a1, 16
    addi    a3, a3, -1
    s32i    a3, a1, 16
    bnez    a3, .Lg_loop
.Lg_done:
    mov     a2, a4
    retw.n

    .balign 4
    .global aot_diag_probe_end
aot_diag_probe_end:

    /* Tiny instruction templates must be in DROM: C++ copies them as data. */
    .section .rodata.aot_diag_icache_templates, "a"
    .balign 4
    .global aot_diag_sweep_prefix_start
aot_diag_sweep_prefix_start:
    entry   a1, 16
    movi    a2, 1
    .global aot_diag_sweep_prefix_end
aot_diag_sweep_prefix_end:
    .global aot_diag_sweep_nop_start
aot_diag_sweep_nop_start:
    nop.n
    .global aot_diag_sweep_nop_end
aot_diag_sweep_nop_end:
    .global aot_diag_sweep_suffix_start
aot_diag_sweep_suffix_start:
    retw.n
    .global aot_diag_sweep_suffix_end
aot_diag_sweep_suffix_end:
    .end no-transform
