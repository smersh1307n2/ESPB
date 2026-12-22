#include "aot_probe_cfg.h"

    .section .text.aot_stub, "ax"
    .align 4
    .global aot_stub_start
aot_stub_start:

    .align 4
    .global aot_stub_fn_helper
aot_stub_fn_helper:
    addi    sp, sp, -16
    sw      ra, 12(sp)
    lui     t0, %hi(ESPB_AOT_GOT_BASE)
    lw      t0, %lo(ESPB_AOT_GOT_BASE)(t0)      /* GOT[0] */
    jalr    ra, t0
    lw      ra, 12(sp)
    addi    sp, sp, 16
    ret

    .align 4
    .global aot_stub_fn_slot1
aot_stub_fn_slot1:
    addi    sp, sp, -16
    sw      ra, 12(sp)
    lui     t0, %hi(ESPB_AOT_GOT_BASE + 4)
    lw      t0, %lo(ESPB_AOT_GOT_BASE + 4)(t0)  /* GOT[1] */
    jalr    ra, t0
    lw      ra, 12(sp)
    addi    sp, sp, 16
    ret

    .align 4
    .global aot_stub_fn_nested
aot_stub_fn_nested:
    addi    sp, sp, -16
    sw      ra, 12(sp)
    jal     ra, aot_stub_fn_helper
    addi    a0, a0, 100
    lw      ra, 12(sp)
    addi    sp, sp, 16
    ret

    .align 4
    .global aot_stub_end
aot_stub_end:
