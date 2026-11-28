#pragma once
#include <stddef.h>
#include <stdint.h>

// Pure predicates and parsers for the window before IOService::registerService().
// Kept free of IOKit so the host state-test can cover them deterministically.
namespace dhpolicy {

// Cold boot / first hotplug with an available I2C channel: publish a neutral
// brightness placeholder before AppleDisplay::registerService() without any
// blocking DDC I/O or IOSleep. DDC writes stay gated until the async prime
// confirms VCP 0x10 and reads the real brightness range.
inline bool shouldInjectBrightnessOptimistically(bool preRegister, bool hardwareReadOk,
                                                 bool hasOwnedBrightness, bool capSupportsBrightness,
                                                 bool framebufferHasI2C) {
    return preRegister && !hardwareReadOk && !hasOwnedBrightness &&
           !capSupportsBrightness && framebufferHasI2C;
}

// Attach the volume/mute controls before the audio engine is published, but
// only when the display advertises audio in its EDID. Values are neutral and
// no DDC write is allowed until the async prime has read the real range.
inline bool shouldInjectAudioOptimistically(bool preRegister, bool cacheValid,
                                            bool edidAdvertisesAudio,
                                            bool hasForeignControl) {
    return preRegister && !cacheValid && edidAdvertisesAudio && !hasForeignControl;
}

// CEA-861 EDID extension check for audio capability:
//   - Byte 3 bit 6 (0x40): Basic Audio support flag
//   - Data Block Collection tag 1: Audio Data Block (CEA-861 Table 43)
inline bool edidHasCeaAudio(const uint8_t *bytes, size_t length) {
    if (!bytes || length < 256) return false;
    for (size_t off = 128; off + 128 <= length; off += 128) {
        if (bytes[off] != 0x02) continue; // CEA-861 extension block
        if ((bytes[off + 3] & 0x40) != 0) return true; // Basic Audio flag
        const size_t dtd = bytes[off + 2];
        if (dtd <= 4) continue; // No Data Block Collection
        size_t pos = off + 4;
        size_t end = off + (dtd <= 127 ? dtd : 127);
        while (pos < end) {
            const uint8_t hdr = bytes[pos];
            const uint8_t tag = (hdr >> 5) & 0x07;
            const size_t len = hdr & 0x1f;
            if (tag == 1 && len > 0) return true; // Audio Data Block
            pos += len + 1;
        }
    }
    return false;
}

} // namespace dhpolicy
