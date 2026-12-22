#include "aot_probe_cfg.h"

    .section .text.aot_stub, "ax"
    .begin no-transform
    .balign 4
    .global aot_stub_start
aot_stub_start:
.Lgot_base:
    .long ESPB_AOT_GOT_BASE

    .balign 4
    .global aot_stub_fn_helper
aot_stub_fn_helper:
    entry   a1, 32
    mov     a10, a2
    l32r    a8, .Lgot_base
    l32i    a8, a8, 0       /* GOT[0] */
    callx8  a8
    mov     a2, a10
    retw.n

    .balign 4
    .global aot_stub_fn_slot1
aot_stub_fn_slot1:
    entry   a1, 32
    mov     a10, a2
    l32r    a8, .Lgot_base
    l32i    a8, a8, 4       /* GOT[1] */
    callx8  a8
    mov     a2, a10
    retw.n

    .balign 4
    .global aot_stub_fn_nested
aot_stub_fn_nested:
    entry   a1, 32
    mov     a10, a2
    call8   aot_stub_fn_helper
    addi    a2, a10, 100
    retw.n

    .balign 4
    .global aot_stub_end
aot_stub_end:
    .end no-transform
