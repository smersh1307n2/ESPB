#include "espb_aot.h"

    /* Keep the byte template in DROM: Xtensa IROM is execute-only for data loads. */
    .section .rodata.aot_xip_stub, "a"
    .begin no-transform
    .balign 4
    .global aot_xip_stub_start
aot_xip_stub_start:
.Lgot_base:
    .long ESPB_AOT_GOT_BASE

    .balign 4
    .global aot_xip_fn_memcpy
aot_xip_fn_memcpy:
    /* void *fn(void *dst, const void *src, uint32_t n) -> calls GOT[MEMCPY] */
    entry   a1, 32
    mov     a10, a2
    mov     a11, a3
    mov     a12, a4
    l32r    a8, .Lgot_base
    l32i    a8, a8, (ESPB_AOT_GOT_SLOT_MEMCPY * 4)
    callx8  a8
    mov     a2, a10
    retw.n

    .balign 4
    .global aot_xip_stub_end
aot_xip_stub_end:
    .end no-transform
