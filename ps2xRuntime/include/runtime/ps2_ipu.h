#pragma once

// The picture decoder of the console, the IPU. The chip itself is in src/lib/ipu (a copy of the one the native port
// uses, see README.md there); ps2_memory.cpp connects it to the guest's registers, memory and interrupt status.

namespace ps2x::ipu
{
    // What the chip has asked for and no handler has been called for yet, as bits of ::ipu::Interrupt
    // (src/lib/ipu/ipu.h). A request that comes twice before that is one request, as in the console's status registers.
    unsigned raisedInterrupts();
    void clearInterrupts(unsigned bits);
}
