#include "ps2x/iop/card_resident.h"

namespace ps2x::iop
{
    std::vector<uint8_t> cardResident()
    {
        return {
#include "../guest/resident.inc"
        };
    }
}
