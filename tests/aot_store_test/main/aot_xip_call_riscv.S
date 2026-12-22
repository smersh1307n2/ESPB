#include "espb_aot.h"

    .section .text.aot_xip_stub, "ax"
    .balign 4
    .global aot_xip_stub_start
aot_xip_stub_start:
    .global aot_xip_fn_memcpy
aot_xip_fn_memcpy:
    /* void *fn(void *dst, const void *src, uint32_t n) -> calls GOT[MEMCPY] */
    addi    sp, sp, -16
    sw      ra, 12(sp)
    lui     t0, %hi(ESPB_AOT_GOT_BASE)
    lw      t0, %lo(ESPB_AOT_GOT_BASE + (ESPB_AOT_GOT_SLOT_MEMCPY * 4))(t0)
    jalr    ra, t0
    lw      ra, 12(sp)
    addi    sp, sp, 16
    ret

    .balign 4
    .global aot_xip_stub_end
aot_xip_stub_end:
