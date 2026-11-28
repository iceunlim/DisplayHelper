#include "DDCProtocol.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>

static unsigned char makeChecksum(const unsigned char *buf, size_t n) {
    unsigned char sum = 0x50;
    for (size_t i = 0; i < n; i++) sum ^= buf[i];
    return sum;
}

int main() {
    // 1. Standard continuous VCP reply (reply[5] == 0)
    unsigned char reply[] = {0x6e, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x64, 0x00, 0x48, 0x88};
    auto value = dhddc::decode(reply, sizeof(reply), 0x10);
    assert(value.valid && value.current == 72 && value.maximum == 100);
    assert(dhddc::percent(value.current, value.maximum) == 72);

    // Mismatched VCP code must fail
    reply[4] = 0x62;
    assert(!dhddc::decode(reply, sizeof(reply), 0x10).valid);

    // 2. Non-continuous / Momentary VCP reply (reply[5] == 1, common for 0x8D)
    unsigned char muteReply[11] = {0x6e, 0x88, 0x02, 0x00, 0x8d, 0x01, 0x00, 0x02, 0x00, 0x02, 0x00};
    muteReply[10] = makeChecksum(muteReply, 10);
    auto muteVal = dhddc::decode(muteReply, sizeof(muteReply), 0x8d);
    assert(muteVal.valid && muteVal.maximum == 2 && muteVal.current == 2);

    // Unsupported result code (reply[3] == 1) must still fail
    unsigned char unsupportedReply[11] = {0x6e, 0x88, 0x02, 0x01, 0x8d, 0x01, 0x00, 0x02, 0x00, 0x02, 0x00};
    unsupportedReply[10] = makeChecksum(unsupportedReply, 10);
    assert(!dhddc::decode(unsupportedReply, sizeof(unsupportedReply), 0x8d).valid);

    // 3. Packet builders
    unsigned char get[5];
    dhddc::getPacket(0x62, get);
    const unsigned char expectedGet[] = {0x51, 0x82, 0x01, 0x62, 0xde};
    assert(!memcmp(get, expectedGet, sizeof(get)));

    unsigned char set[7];
    dhddc::setPacket(0x62, 30, set);
    const unsigned char expectedSet[] = {0x51, 0x84, 0x03, 0x62, 0x00, 0x1e, 0xc4};
    assert(!memcmp(set, expectedSet, sizeof(set)));

    // 4. MuteMode detection, decode, and encode across all 3 quirks
    assert(dhddc::detectMuteMode(true, 1) == dhddc::MuteMode::Binary01);
    assert(dhddc::decodeMuted(dhddc::MuteMode::Binary01, 0) == false);
    assert(dhddc::decodeMuted(dhddc::MuteMode::Binary01, 1) == true);
    assert(dhddc::encodeMuteRaw(dhddc::MuteMode::Binary01, true) == 1);
    assert(dhddc::encodeMuteRaw(dhddc::MuteMode::Binary01, false) == 0);

    assert(dhddc::detectMuteMode(true, 2) == dhddc::MuteMode::Mccs12);
    assert(dhddc::decodeMuted(dhddc::MuteMode::Mccs12, 1) == true);
    assert(dhddc::decodeMuted(dhddc::MuteMode::Mccs12, 2) == false);
    assert(dhddc::encodeMuteRaw(dhddc::MuteMode::Mccs12, true) == 1);
    assert(dhddc::encodeMuteRaw(dhddc::MuteMode::Mccs12, false) == 2);

    assert(dhddc::detectMuteMode(false, 0) == dhddc::MuteMode::VolumeFallback);
    assert(dhddc::detectMuteMode(true, 0) == dhddc::MuteMode::VolumeFallback);

    // 5. Percent <-> raw conversion and clamping
    assert(dhddc::rawFromPercent(0, 100) == 0);
    assert(dhddc::rawFromPercent(100, 100) == 100);
    assert(dhddc::rawFromPercent(50, 255) == 128);
    assert(dhddc::rawFromPercent(1, 255) == 3);
    assert(dhddc::rawFromPercent(150, 100) == 100);
    assert(dhddc::rawFromPercent(50, 0) == 0);

    puts("PASS: DisplayHelper DDC codec and VCP quirks");
}
