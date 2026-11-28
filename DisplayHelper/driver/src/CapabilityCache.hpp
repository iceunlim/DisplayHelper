#pragma once
#include <stddef.h>
#include <stdint.h>

#include "DDCProtocol.hpp"
#include "TopologyMatcher.hpp"

// Pure C++ cache of verified per-EDID DDC capabilities and last known values.
// Persists in kernel memory across hotplug / OSD input-switch cycles so
// returning displays can inject brightness parameters and audio controls
// synchronously BEFORE registerService() without blocking on I2C.
namespace dhcap {

struct Record {
    bool inUse = false;
    dhtopo::EdidFingerprint edid;

    bool supportsBrightness = false;
    unsigned brightnessMax = 100;
    unsigned lastBrightness = 50;

    bool supportsAudio = false;
    unsigned audioMax = 100;
    dhddc::MuteMode muteMode = dhddc::MuteMode::Unknown;
    unsigned lastVolume = 50;
    bool lastMute = false;
};

template <size_t Capacity = 16>
class Cache {
    Record records_[Capacity];
    size_t nextEvict_ = 0;

    static bool sameEdid(const dhtopo::EdidFingerprint &a, const dhtopo::EdidFingerprint &b) {
        return a.valid && b.valid &&
               a.vendor == b.vendor &&
               a.product == b.product &&
               a.serial == b.serial &&
               a.week == b.week &&
               a.year == b.year;
    }

    Record *findOrAlloc(const dhtopo::EdidFingerprint &edid) {
        if (!edid.valid) return nullptr;
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid)) {
                return &records_[i];
            }
        }
        for (size_t i = 0; i < Capacity; ++i) {
            if (!records_[i].inUse) {
                records_[i] = Record{};
                records_[i].inUse = true;
                records_[i].edid = edid;
                return &records_[i];
            }
        }
        Record &slot = records_[nextEvict_];
        nextEvict_ = (nextEvict_ + 1) % Capacity;
        slot = Record{};
        slot.inUse = true;
        slot.edid = edid;
        return &slot;
    }

public:
    bool lookup(const dhtopo::EdidFingerprint &edid, Record &out) const {
        if (!edid.valid) return false;
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid)) {
                out = records_[i];
                return true;
            }
        }
        return false;
    }

    void saveBrightness(const dhtopo::EdidFingerprint &edid, unsigned brightnessMax, unsigned lastBrightness) {
        Record *r = findOrAlloc(edid);
        if (!r || !brightnessMax) return;
        if (lastBrightness > 100) lastBrightness = 100;
        r->supportsBrightness = true;
        r->brightnessMax = brightnessMax;
        r->lastBrightness = lastBrightness;
    }

    void saveAudio(const dhtopo::EdidFingerprint &edid, unsigned audioMax,
                   dhddc::MuteMode muteMode, unsigned lastVolume, bool lastMute) {
        Record *r = findOrAlloc(edid);
        if (!r || !audioMax) return;
        if (lastVolume > 100) lastVolume = 100;
        r->supportsAudio = true;
        r->audioMax = audioMax;
        r->muteMode = muteMode;
        r->lastVolume = lastVolume;
        r->lastMute = lastMute;
    }
};

}
