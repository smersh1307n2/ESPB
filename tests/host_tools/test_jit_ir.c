#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "espb_jit_ir.h"

static bool has(const uint64_t *bits, uint16_t value)
{
    return (bits[value >> 6] & (UINT64_C(1) << (value & 63u))) != 0;
}

int main(void)
{
    /* Diamond: entry -> left/right -> merge, with one PHI at merge. */
    static const EspbJitIRBlock blocks[] = {
        {0, 0, 0, 0, 1, 2},
        {0, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK},
        {1, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK},
        {2, 1, 0, 1, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK},
    };
    static const EspbJitIRInsn insns[] = {
        {0, {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 0, 1, 0, 0},
        {1, {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 0, 1, 0, 0},
        {3, {2, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 2, 0, 0},
    };
    static const EspbJitIRPhi phis[] = {{2, 0, 2}};
    static const EspbJitIRPhiInput inputs[] = {{1, 0}, {2, 1}};
    static const EspbJitIRValue values[] = {
        {1, 0, 0, 0}, {2, 1, 0, 0}, {3, ESPB_JIT_IR_NO_VALUE, 0, 0}, {3, 2, 0, 0},
    };
    static const EspbJitIR ir = {
        blocks, insns, phis, inputs, values, 4, 3, 1, 2, 4
    };
    uint64_t scratch[3 * 4], live_in[4], live_out[4];

    assert(espb_jit_ir_validate(&ir));
    assert(espb_jit_ir_liveness(&ir, scratch, live_in, live_out));
    assert(has(live_out + 1, 0)); /* left edge carries left's PHI input */
    assert(!has(live_out + 1, 1));
    assert(has(live_out + 2, 1)); /* right edge carries right's PHI input */
    assert(!has(live_out + 2, 0));
    assert(!has(live_in + 3, 2)); /* PHI result is defined at block entry */
    assert(has(live_in + 3, 2) == false);

    /* A PHI input must correspond to a real incoming CFG edge. */
    {
        EspbJitIRPhiInput bad_inputs[] = {{0, 0}, {2, 1}};
        EspbJitIR bad = ir;
        bad.phi_inputs = bad_inputs;
        assert(!espb_jit_ir_validate(&bad));
    }
    puts("ESPB JIT IR liveness tests: PASS");
    return 0;
}
