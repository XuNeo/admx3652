#include "dvm_wire.h"

uint16_t dvm_wire_fcs16_update(uint16_t fcs, const void* buf, size_t len)
{
    /* Reflected polynomial 0x8408, four bits per lookup (32 B in flash). */

    static const uint16_t table[16] = {
        0x0000, 0x1081, 0x2102, 0x3183, 0x4204, 0x5285, 0x6306, 0x7387,
        0x8408, 0x9489, 0xa50a, 0xb58b, 0xc60c, 0xd68d, 0xe70e, 0xf78f
    };
    const uint8_t* p = buf;

    while (len-- != 0) {
        fcs ^= *p++;
        fcs = (fcs >> 4) ^ table[fcs & 15u];
        fcs = (fcs >> 4) ^ table[fcs & 15u];
    }

    return fcs;
}

uint16_t dvm_wire_fcs16(const void* buf, size_t len)
{
    return dvm_wire_fcs16_update(DVM_FCS_INIT, buf, len) ^ DVM_FCS_XOR;
}
