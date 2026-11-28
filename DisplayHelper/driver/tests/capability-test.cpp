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

static dhcap::PortTag makePort(uint32_t v) {
    dhcap::PortTag t;
    t.valid = true;
    t.value = v;
    return t;
}

int main() {
    dhcap::Cache<4> cache;

    auto rv = makeFp(0x4ACD, 0x2740, 0);
    auto portA = makePort(876703844u); // dpA4
    auto portB = makePort(876769380u); // dpB4
    auto portC = makePort(876834916u); // dpC4
    dhcap::Record rec;
    bool exactPort = false;

    assert(!cache.lookup(rv, portA, rec));

    // 1. Save brightness + audio on portA
    cache.saveBrightness(rv, portA, 100, 30);
    cache.saveAudio(rv, portA, 100, dhddc::MuteMode::Binary01, 20, false);
    assert(cache.lookup(rv, portA, rec, &exactPort) && exactPort);
    assert(rec.supportsBrightness && rec.lastBrightness == 30);
    assert(rec.supportsAudio && rec.lastVolume == 20 && !rec.lastMute);

    // 2. Second IDENTICAL zero-serial monitor on portB must NOT overwrite portA's values!
    cache.saveBrightness(rv, portB, 100, 80);
    cache.saveAudio(rv, portB, 100, dhddc::MuteMode::Binary01, 75, true);

    assert(cache.lookup(rv, portA, rec, &exactPort) && exactPort);
    assert(rec.lastBrightness == 30 && rec.lastVolume == 20 && !rec.lastMute);

    assert(cache.lookup(rv, portB, rec, &exactPort) && exactPort);
    assert(rec.lastBrightness == 80 && rec.lastVolume == 75 && rec.lastMute);

    // 3. Third identical monitor plugged into portC: inherits capabilities, uses neutral 50/unmuted
    assert(cache.lookup(rv, portC, rec, &exactPort) && !exactPort);
    assert(rec.supportsBrightness && rec.supportsAudio && rec.brightnessMax == 100);
    assert(rec.lastBrightness == 50 && rec.lastVolume == 50 && !rec.lastMute);

    // 4. Single monitor moved from port1 -> port2 preserves value when only 1 record exists for that EDID
    auto singleMon = makeFp(0x10AC, 0x4001, 0x9999);
    cache.saveBrightness(singleMon, portA, 255, 65);
    assert(cache.lookup(singleMon, portB, rec, &exactPort) && !exactPort);
    assert(rec.supportsBrightness && rec.brightnessMax == 255 && rec.lastBrightness == 65);

    // 5. Portless early save upgrades cleanly in-place once port becomes known
    dhcap::Cache<4> upgradeCache;
    dhcap::PortTag noPort;
    upgradeCache.saveBrightness(rv, noPort, 100, 42);
    upgradeCache.saveAudio(rv, portA, 100, dhddc::MuteMode::Mccs12, 60, false);
    assert(upgradeCache.lookup(rv, portA, rec, &exactPort) && exactPort);
    assert(rec.supportsBrightness && rec.lastBrightness == 42 && rec.supportsAudio && rec.lastVolume == 60);

    puts("PASS: DisplayHelper per-port hotplug capability cache");
}
