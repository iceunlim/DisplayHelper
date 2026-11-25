#pragma once
#include <stddef.h>
#include <stdint.h>

namespace dhtarget {
constexpr unsigned short kVendor = 0x4ACD;
constexpr unsigned short kProduct = 0x2740;

inline bool matches(bool allowAll, const uint8_t *edid, size_t length) {
    if (allowAll) return true;
    if (!edid || length < 128) return false;
    const unsigned vendor = (static_cast<unsigned>(edid[8]) << 8) | edid[9];
    const unsigned product = static_cast<unsigned>(edid[10]) |
                             (static_cast<unsigned>(edid[11]) << 8);
    return vendor == kVendor && product == kProduct;
}
}
