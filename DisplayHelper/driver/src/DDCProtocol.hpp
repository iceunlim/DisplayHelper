#pragma once
#include <stddef.h>
#include <stdint.h>

// DDC/CI packet helpers and VCP quirks. No I/O and no kernel dependencies so
// they can be unit-tested on the host.
namespace dhddc {
struct Value {
    bool valid = false;
    uint16_t current = 0;
    uint16_t maximum = 0;
};

enum class MuteMode : uint8_t {
    Unknown = 0,
    Binary01 = 1,       // 1 = mute, 0 = unmute (e.g. max == 1)
    Mccs12 = 2,         // MCCS 2.2 standard: 1 = mute, 2 = unmute (max == 2)
    VolumeFallback = 3, // Monitor does not support VCP 0x8D; emulate via 0x62 = 0
};

inline void getPacket(uint8_t code, uint8_t (&packet)[5]) {
    packet[0] = 0x51;
    packet[1] = 0x82;
    packet[2] = 0x01;
    packet[3] = code;
    packet[4] = 0x6e;
    for (unsigned i = 0; i < 4; i++) packet[4] ^= packet[i];
}

inline bool setPacket(uint8_t code, uint16_t value, uint8_t (&packet)[7]) {
    packet[0] = 0x51;
    packet[1] = 0x84;
    packet[2] = 0x03;
    packet[3] = code;
    packet[4] = static_cast<uint8_t>(value >> 8);
    packet[5] = static_cast<uint8_t>(value);
    packet[6] = 0x6e;
    for (unsigned i = 0; i < 6; i++) packet[6] ^= packet[i];
    return true;
}

inline Value decode(const uint8_t *reply, size_t size, uint8_t code) {
    Value value;
    if (!reply || size < 11) return value;
    if (reply[0] != 0x6e || reply[1] != 0x88 || reply[2] != 0x02) return value;
    // reply[3]: Result code (0 = No Error, 1 = Unsupported VCP).
    // reply[5]: VCP type code (0 = Continuous, 1 = Non-continuous/Momentary).
    // Do not reject non-zero reply[5]; monitors commonly report 1 for 0x8D.
    if (reply[3] != 0 || reply[4] != code) return value;
    uint8_t sum = 0x50;
    for (size_t i = 0; i < 11; i++) sum ^= reply[i];
    if (sum) return value;
    const uint16_t maximum = static_cast<uint16_t>((reply[6] << 8) | reply[7]);
    const uint16_t current = static_cast<uint16_t>((reply[8] << 8) | reply[9]);
    if (!maximum || current > maximum) return value;
    value.valid = true;
    value.current = current;
    value.maximum = maximum;
    return value;
}

inline MuteMode detectMuteMode(bool readOk, uint16_t maximum) {
    if (!readOk || !maximum) return MuteMode::VolumeFallback;
    if (maximum == 2) return MuteMode::Mccs12;
    return MuteMode::Binary01;
}

inline bool decodeMuted(MuteMode mode, uint16_t rawCurrent) {
    switch (mode) {
    case MuteMode::Mccs12:
        return rawCurrent == 1;
    case MuteMode::Binary01:
        return rawCurrent != 0;
    case MuteMode::VolumeFallback:
    case MuteMode::Unknown:
        return false;
    }
    return false;
}

inline uint16_t encodeMuteRaw(MuteMode mode, bool muted) {
    switch (mode) {
    case MuteMode::Mccs12:
        return muted ? 1 : 2;
    case MuteMode::Binary01:
        return muted ? 1 : 0;
    case MuteMode::VolumeFallback:
    case MuteMode::Unknown:
        return 0;
    }
    return 0;
}

inline unsigned percent(uint16_t current, uint16_t maximum) {
    if (!maximum || current > maximum) return 0;
    return (static_cast<unsigned>(current) * 100 + maximum / 2) / maximum;
}

// 系统 UI 用 0–100 的百分比，显示器原始值以各自的 maximum 为准。
inline unsigned rawFromPercent(unsigned uiPercent, unsigned maximum) {
    if (uiPercent > 100) uiPercent = 100;
    if (!maximum) return 0;
    return (maximum * uiPercent + 50) / 100;
}
}
