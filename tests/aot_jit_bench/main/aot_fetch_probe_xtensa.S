/* Micro-probes for Flash XIP vs IRAM execution on Xtensa (ESP32).
 *
 * All three loops run identically whether placed in IRAM or copied verbatim
 * into a flash-mapped XIP page. Interrupts are masked by the C caller during
 * each short timed sample so OS tick window spills do not pollute results.
 */

    .section .text.aot_fetch_diag, "ax"
    .align  4
    .global aot_diag_probe_start
aot_diag_probe_start:

    .begin no-transform

    .align 4
.Ldiag_got_base:
    .long 0x3FFDFE00

    .align 4
.Ldiag_pool:
    .long 0x13572468, 0x2468ACE0, 0x9ABCDEF0, 0x55AA55AA
    .long 0x0F0F0F0F, 0xF0F0F0F0, 0x31415926, 0x5358C3D2
    .long 0x11112222, 0x33334444, 0x55556666, 0x77778888
    .long 0xCAFEBABE, 0xDEADBEEF, 0x12345678, 0x87654321

    .align 4
    .global aot_diag_l32r_loop
aot_diag_l32r_loop:
    entry   a1, 32
    /* a2 = iterations */
    movi    a4, 0
    movi    a5, 0
.Ll32r_outer:
    l32r    a6, .Ldiag_pool + 0
    l32r    a7, .Ldiag_pool + 4
    l32r    a8, .Ldiag_pool + 8
    l32r    a9, .Ldiag_pool + 12
    l32r    a10, .Ldiag_pool + 16
    l32r    a11, .Ldiag_pool + 20
    l32r    a12, .Ldiag_pool + 24
    l32r    a13, .Ldiag_pool + 28
    xor     a4, a4, a6
    l32r    a6, .Ldiag_pool + 32
    xor     a4, a4, a7
    l32r    a7, .Ldiag_pool + 36
    xor     a4, a4, a8
    l32r    a8, .Ldiag_pool + 40
    xor     a4, a4, a9
    l32r    a9, .Ldiag_pool + 44
    xor     a4, a4, a10
    l32r    a10, .Ldiag_pool + 48
    xor     a4, a4, a11
    l32r    a11, .Ldiag_pool + 52
    xor     a4, a4, a12
    l32r    a12, .Ldiag_pool + 56
    xor     a4, a4, a13
    xor     a4, a4, a6
    xor     a4, a4, a7
    xor     a4, a4, a8
    xor     a4, a4, a9
    xor     a4, a4, a10
    xor     a4, a4, a11
    xor     a4, a4, a12
    addi    a5, a5, 1
    bne     a5, a2, .Ll32r_outer
    mov     a2, a4
    retw.n

    .align 4
aot_diag_leaf0:
    entry   a1, 16
    addi    a2, a2, 1
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf1:
    entry   a1, 16
    addi    a2, a2, 2
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf2:
    entry   a1, 16
    addi    a2, a2, 3
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf3:
    entry   a1, 16
    addi    a2, a2, 4
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf4:
    entry   a1, 16
    addi    a2, a2, 5
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf5:
    entry   a1, 16
    addi    a2, a2, 6
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf6:
    entry   a1, 16
    addi    a2, a2, 7
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf7:
    entry   a1, 16
    addi    a2, a2, 8
    slli    a2, a2, 1
    retw.n

    .align 4
aot_diag_leaf8:
    entry   a1, 16
    addi    a2, a2, 9
    slli    a2, a2, 1
    retw.n

    .align 4
    .global aot_diag_call_loop
aot_diag_call_loop:
    entry   a1, 32
    s32i    a2, a1, 16          /* save remaining iterations on stack */
    movi    a4, 0               /* accumulator */
.Lcall_outer:
    movi    a2, 3
    call8   aot_diag_leaf0
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf1
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf2
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf3
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf4
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf5
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf6
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf7
    add     a4, a4, a10
    movi    a2, 3
    call8   aot_diag_leaf8
    add     a4, a4, a10
    l32i    a5, a1, 16
    addi    a5, a5, -1
    s32i    a5, a1, 16
    bnez    a5, .Lcall_outer
    mov     a2, a4
    retw.n

    .align 4
    .global aot_diag_got_memset_loop
aot_diag_got_memset_loop:
    entry   a1, 48
    s32i    a2, a1, 16
    addi    a3, a1, 32          /* dst buffer in own frame */
    l32r    a8, .Ldiag_got_base
.Lmemset_outer:
    movi    a4, 0
    l32i    a8, a8, 40          /* GOT slot 10 = memset */
    mov     a2, a3
    movi    a3, 0
    movi    a4, 8
    /* Args for callx8: a2=dst, a3=c, a4=n */
    mov     a3, a4              /* fix below */
    movi    a3, 0x5A
    movi    a4, 8
    callx8  a8
    l32i    a8, a8, 0           /* dummy self-reload avoided: restore GOT base */
    l32r    a8, .Ldiag_got_base
    l32i    a5, a1, 16
    addi    a5, a5, -1
    s32i    a5, a1, 16
    bnez    a5, .Lmemset_outer
    l32i    a2, a1, 32
    retw.n

    .end no-transform

    .align 4
    .global aot_diag_probe_end
aot_diag_probe_end:
    nop
