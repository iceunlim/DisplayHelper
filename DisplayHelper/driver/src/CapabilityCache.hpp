#pragma once
#include <stddef.h>
#include <stdint.h>

#include "DDCProtocol.hpp"
#include "TopologyMatcher.hpp"

// Pure C++ cache of verified DDC capabilities and last known values.
// Keys records by (EdidFingerprint + optional hardware portKey) so two identical
// zero-serial monitors on different ports keep independent brightness/volume values,
// while still falling back to EDID-level capability metadata if moved across ports.
namespace dhcap {

struct PortTag {
    bool valid = false;
    uint32_t value = 0;

    static PortTag fromIdentity(const dhtopo::DisplayIdentity &id) {
        PortTag tag;
        if (id.hasAudioSelector) {
            tag.valid = true;
            tag.value = id.audioSelector;
        } else if (id.hasDependentIndex) {
            tag.valid = true;
            tag.value = 0x80000000u | (id.dependentIndex & 0x7FFFFFFFu);
        }
        return tag;
    }
};

struct Record {
    bool inUse = false;
    dhtopo::EdidFingerprint edid;
    PortTag port;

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

    static bool samePort(const PortTag &a, const PortTag &b) {
        if (!a.valid && !b.valid) return true;
        return a.valid && b.valid && a.value == b.value;
    }

    Record *findOrAlloc(const dhtopo::EdidFingerprint &edid, const PortTag &port) {
        if (!edid.valid) return nullptr;
        // 1. Exact (EDID + port) match.
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid) && samePort(records_[i].port, port)) {
                return &records_[i];
            }
        }
        // 2. Upgrade an existing portless record for the same EDID once port becomes known.
        if (port.valid) {
            for (size_t i = 0; i < Capacity; ++i) {
                if (records_[i].inUse && sameEdid(records_[i].edid, edid) && !records_[i].port.valid) {
                    records_[i].port = port;
                    return &records_[i];
                }
            }
        }
        // 3. Allocate empty slot, seeding hardware capability ranges from any sibling EDID record.
        const Record *sibling = nullptr;
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid)) {
                sibling = &records_[i];
                break;
            }
        }
        Record *slot = nullptr;
        for (size_t i = 0; i < Capacity; ++i) {
            if (!records_[i].inUse) {
                slot = &records_[i];
                break;
            }
        }
        if (!slot) {
            slot = &records_[nextEvict_];
            nextEvict_ = (nextEvict_ + 1) % Capacity;
        }
        *slot = Record{};
        slot->inUse = true;
        slot->edid = edid;
        slot->port = port;
        if (sibling) {
            slot->supportsBrightness = sibling->supportsBrightness;
            slot->brightnessMax = sibling->brightnessMax;
            slot->supportsAudio = sibling->supportsAudio;
            slot->audioMax = sibling->audioMax;
            slot->muteMode = sibling->muteMode;
        }
        return slot;
    }

public:
    bool lookup(const dhtopo::EdidFingerprint &edid, const PortTag &port,
                Record &out, bool *outExactPort = nullptr) const {
        if (!edid.valid) return false;
        // Tier 1: Exact (EDID + port) match -> safe to restore both capabilities and values.
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid) && samePort(records_[i].port, port)) {
                out = records_[i];
                if (outExactPort) *outExactPort = true;
                return true;
            }
        }
        // Tier 2: Same EDID on a different port (e.g. user moved cable to another port,
        // or plugged in a second identical monitor). Reuse hardware capability metadata;
        // if multiple ports exist for this EDID, reset values to neutral 50/unmuted so
        // Monitor B never flashes Monitor A's brightness/volume.
        const Record *first = nullptr;
        size_t edidHits = 0;
        for (size_t i = 0; i < Capacity; ++i) {
            if (records_[i].inUse && sameEdid(records_[i].edid, edid)) {
                if (!first) first = &records_[i];
                edidHits++;
            }
        }
        if (!first) return false;
        out = *first;
        if (edidHits > 1) {
            out.lastBrightness = 50;
            out.lastVolume = 50;
            out.lastMute = false;
        }
        if (outExactPort) *outExactPort = false;
        return true;
    }

    void saveBrightness(const dhtopo::EdidFingerprint &edid, const PortTag &port,
                        unsigned brightnessMax, unsigned lastBrightness) {
        Record *r = findOrAlloc(edid, port);
        if (!r || !brightnessMax) return;
        if (lastBrightness > 100) lastBrightness = 100;
        r->supportsBrightness = true;
        r->brightnessMax = brightnessMax;
        r->lastBrightness = lastBrightness;
    }

    void saveAudio(const dhtopo::EdidFingerprint &edid, const PortTag &port,
                   unsigned audioMax, dhddc::MuteMode muteMode,
                   unsigned lastVolume, bool lastMute) {
        Record *r = findOrAlloc(edid, port);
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
