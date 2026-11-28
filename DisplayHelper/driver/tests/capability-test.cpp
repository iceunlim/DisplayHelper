#include "CapabilityCache.hpp"
#include <cassert>
#include <cstdio>

static dhtopo::EdidFingerprint makeFp(uint16_t v, uint16_t p, uint32_t s, uint8_t w = 1, uint8_t y = 34) {
    dhtopo::EdidFingerprint fp;
    fp.valid = true;
    fp.vendor = v;
    fp.product = p;
    fp.serial = s;
    fp.week = w;
    fp.year = y;
    return fp;
}

int main() {
    dhcap::Cache<4> cache;

    auto rv = makeFp(0x4ACD, 0x2740, 0);
    dhcap::Record rec;
    assert(!cache.lookup(rv, rec));

    // Save brightness, verify audio remains false
    cache.saveBrightness(rv, 100, 70);
    assert(cache.lookup(rv, rec));
    assert(rec.supportsBrightness && rec.brightnessMax == 100 && rec.lastBrightness == 70);
    assert(!rec.supportsAudio);

    // Save audio on same EDID, verify brightness preserved
    cache.saveAudio(rv, 100, dhddc::MuteMode::Binary01, 79, false);
    assert(cache.lookup(rv, rec));
    assert(rec.supportsBrightness && rec.lastBrightness == 70);
    assert(rec.supportsAudio && rec.audioMax == 100 &&
           rec.muteMode == dhddc::MuteMode::Binary01 && rec.lastVolume == 79 && !rec.lastMute);

    // Update brightness after user drag, verify audio still intact
    cache.saveBrightness(rv, 100, 55);
    assert(cache.lookup(rv, rec));
    assert(rec.lastBrightness == 55 && rec.lastVolume == 79);

    // Distinct serial numbers map to distinct records
    auto s1 = makeFp(0x05E3, 0x2703, 0x1111);
    auto s2 = makeFp(0x05E3, 0x2703, 0x2222);
    cache.saveBrightness(s1, 100, 30);
    cache.saveBrightness(s2, 255, 80);
    assert(cache.lookup(s1, rec) && rec.lastBrightness == 30 && rec.brightnessMax == 100);
    assert(cache.lookup(s2, rec) && rec.lastBrightness == 80 && rec.brightnessMax == 255);

    // Invalid EDID is never stored
    dhtopo::EdidFingerprint invalid;
    cache.saveBrightness(invalid, 100, 50);
    assert(!cache.lookup(invalid, rec));

    // Eviction when exceeding capacity (4)
    auto m3 = makeFp(0x10AC, 0x4001, 3);
    auto m4 = makeFp(0x10AC, 0x4002, 4);
    cache.saveBrightness(m3, 100, 60);
    cache.saveBrightness(m4, 100, 90); // Evicts slot 0 (rv)
    assert(!cache.lookup(rv, rec));
    assert(cache.lookup(m4, rec) && rec.lastBrightness == 90);

    puts("PASS: DisplayHelper hotplug capability cache");
}
