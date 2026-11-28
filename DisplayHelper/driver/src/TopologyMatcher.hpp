#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Pure C++ multi-display identity & topology matcher (no kernel dependencies)
// so single-monitor, multi-different, and multi-identical pairing can be
// thoroughly unit-tested on the host.
namespace dhtopo {

struct EdidFingerprint {
    bool valid = false;
    uint16_t vendor = 0;   // Big-endian EDID[8..9] (matches IORegistry DisplayVendorID)
    uint16_t product = 0;  // Little-endian EDID[10..11] (matches IORegistry DisplayProductID)
    uint32_t serial = 0;   // Little-endian EDID[12..15] (matches IORegistry DisplaySerialNumber)
    uint8_t week = 0;
    uint8_t year = 0;
};

struct DisplayIdentity {
    uint64_t key = 0;
    bool hasAudioSelector = false;
    uint32_t audioSelector = 0;   // Little-endian 4-byte FourCC from IOFramebuffer "audio-selector"
    bool hasDependentIndex = false;
    uint32_t dependentIndex = 0;  // IOFramebuffer "IOFBDependentIndex"
    EdidFingerprint edid;
};

struct AudioEngineIdentity {
    uint64_t key = 0;
    bool hasSelectorValue = false;
    uint32_t selectorValue = 0;   // Child AppleGFXHDAAudioSelectorControl* "IOAudioControlValue"
    bool hasPortIndex = false;
    uint32_t portIndex = 0;       // Port index parsed from IOAudioEngineGlobalUniqueID
    bool hasEdidTag = false;
    uint16_t edidVendor = 0;      // Normalized to big-endian EDID[8..9]
    uint16_t edidProduct = 0;     // Little-endian EDID[10..11]
    uint32_t edidSerial = 0;      // Little-endian EDID[12..15]
};

enum class MatchTier : uint8_t {
    None = 0,
    AudioSelector = 1,
    EdidFingerprint = 2,
    SingleDisplayFallback = 3,
    Ambiguous = 4,
};

struct MatchResult {
    int displayIndex = -1;
    MatchTier tier = MatchTier::None;
};

inline EdidFingerprint parseEdid(const uint8_t *edid, size_t length) {
    EdidFingerprint fp;
    if (!edid || length < 128) return fp;
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (memcmp(edid, header, sizeof(header))) return fp;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + edid[i]);
    if (sum) return fp;
    const uint16_t vendor = static_cast<uint16_t>((static_cast<unsigned>(edid[8]) << 8) | edid[9]);
    if (vendor & 0x8000) return fp;
    for (unsigned shift = 0; shift <= 10; shift += 5) {
        const unsigned letter = (vendor >> shift) & 31;
        if (!letter || letter > 26) return fp;
    }
    fp.valid = true;
    fp.vendor = vendor;
    fp.product = static_cast<uint16_t>(static_cast<unsigned>(edid[10]) |
                                       (static_cast<unsigned>(edid[11]) << 8));
    fp.serial = static_cast<uint32_t>(edid[12]) |
                (static_cast<uint32_t>(edid[13]) << 8) |
                (static_cast<uint32_t>(edid[14]) << 16) |
                (static_cast<uint32_t>(edid[15]) << 24);
    fp.week = edid[16];
    fp.year = edid[17];
    return fp;
}

inline bool parseAudioSelectorBytes(const uint8_t *bytes, size_t length, uint32_t &out) {
    if (!bytes || length < 4) return false;
    out = static_cast<uint32_t>(bytes[0]) |
          (static_cast<uint32_t>(bytes[1]) << 8) |
          (static_cast<uint32_t>(bytes[2]) << 16) |
          (static_cast<uint32_t>(bytes[3]) << 24);
    return true;
}

inline bool parseHexU32(const char *s, size_t len, uint32_t &out) {
    if (!s || len == 0 || len > 8) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + (c - 'A'));
        else return false;
        v = (v << 4) | d;
    }
    out = v;
    return true;
}

inline bool parseDecU32(const char *s, size_t len, uint32_t &out) {
    if (!s || len == 0 || len > 10) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + static_cast<uint32_t>(s[i] - '0');
    }
    out = v;
    return true;
}

// Parses IOAudioEngineGlobalUniqueID, e.g.:
//   "AppleGFXHDAEngineOutputDP:30001:0:{CD4A-2740-00000000}"
//   "AppleGFXHDAEngineOutputDP:30001:0"
// Note: macOS formats the vendor field in "{CD4A-2740-00000000}" as the
// little-endian uint16 of EDID[8..9], so we byte-swap it to match EDID[8..9]
// big-endian (0x4ACD).
inline void parseGlobalUniqueId(const char *guid, AudioEngineIdentity &out) {
    if (!guid) return;
    // Find first ':' (after class name), then second ':' (after PCI address).
    const char *c1 = strchr(guid, ':');
    if (!c1) return;
    const char *c2 = strchr(c1 + 1, ':');
    if (!c2) return;
    const char *portStart = c2 + 1;
    const char *c3 = strchr(portStart, ':');
    size_t portLen = c3 ? static_cast<size_t>(c3 - portStart) : strlen(portStart);
    uint32_t port = 0;
    if (parseDecU32(portStart, portLen, port)) {
        out.hasPortIndex = true;
        out.portIndex = port;
    }
    if (!c3) return;
    const char *brace = strchr(c3 + 1, '{');
    if (!brace) return;
    const char *d1 = strchr(brace + 1, '-');
    if (!d1) return;
    const char *d2 = strchr(d1 + 1, '-');
    if (!d2) return;
    const char *end = strchr(d2 + 1, '}');
    if (!end) return;

    uint32_t rawVendor = 0, rawProduct = 0, rawSerial = 0;
    if (parseHexU32(brace + 1, static_cast<size_t>(d1 - (brace + 1)), rawVendor) &&
        parseHexU32(d1 + 1, static_cast<size_t>(d2 - (d1 + 1)), rawProduct) &&
        parseHexU32(d2 + 1, static_cast<size_t>(end - (d2 + 1)), rawSerial)) {
        out.hasEdidTag = true;
        // Byte-swap 16-bit vendor from LE (CD4A) to BE (4ACD).
        out.edidVendor = static_cast<uint16_t>(((rawVendor & 0x00FFu) << 8) | ((rawVendor & 0xFF00u) >> 8));
        out.edidProduct = static_cast<uint16_t>(rawProduct & 0xFFFFu);
        out.edidSerial = rawSerial;
    }
}

inline MatchResult matchAudioEngine(const AudioEngineIdentity &engine,
                                    const DisplayIdentity *displays,
                                    size_t count,
                                    size_t totalAudioEngines) {
    MatchResult result;
    if (!displays || count == 0) return result;

    // Tier 1: Exact hardware audio-selector match (e.g. IOFramebuffer "audio-selector"
    // == AppleGFXHDAAudioSelectorControl* "IOAudioControlValue").
    // Uniquely distinguishes identical monitors even when EDID serial == 0.
    if (engine.hasSelectorValue) {
        int matched = -1;
        size_t hits = 0;
        for (size_t i = 0; i < count; ++i) {
            if (displays[i].hasAudioSelector && displays[i].audioSelector == engine.selectorValue) {
                matched = static_cast<int>(i);
                hits++;
            }
        }
        if (hits == 1) {
            result.displayIndex = matched;
            result.tier = MatchTier::AudioSelector;
            return result;
        }
        if (hits > 1) {
            result.tier = MatchTier::Ambiguous;
            return result;
        }
    }

    // Tier 2: EDID {Vendor, Product, Serial} fingerprint match, with optional
    // portIndex == dependentIndex disambiguation for identical zero-serial monitors.
    if (engine.hasEdidTag) {
        int matched = -1;
        size_t hits = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto &e = displays[i].edid;
            if (e.valid && e.vendor == engine.edidVendor &&
                e.product == engine.edidProduct && e.serial == engine.edidSerial) {
                matched = static_cast<int>(i);
                hits++;
            }
        }
        if (hits == 1) {
            result.displayIndex = matched;
            result.tier = MatchTier::EdidFingerprint;
            return result;
        }
        if (hits > 1) {
            if (engine.hasPortIndex) {
                int portMatched = -1;
                size_t portHits = 0;
                for (size_t i = 0; i < count; ++i) {
                    const auto &e = displays[i].edid;
                    if (e.valid && e.vendor == engine.edidVendor &&
                        e.product == engine.edidProduct && e.serial == engine.edidSerial &&
                        displays[i].hasDependentIndex && displays[i].dependentIndex == engine.portIndex) {
                        portMatched = static_cast<int>(i);
                        portHits++;
                    }
                }
                if (portHits == 1) {
                    result.displayIndex = portMatched;
                    result.tier = MatchTier::EdidFingerprint;
                    return result;
                }
            }
            result.tier = MatchTier::Ambiguous;
            return result;
        }
    }

    // Tier 3: Safe single-display fallback (only when 1 external display and 1 display audio engine).
    if (count == 1 && totalAudioEngines == 1) {
        result.displayIndex = 0;
        result.tier = MatchTier::SingleDisplayFallback;
        return result;
    }

    result.tier = count > 1 ? MatchTier::Ambiguous : MatchTier::None;
    return result;
}

inline const char *matchTierName(MatchTier tier) {
    switch (tier) {
    case MatchTier::AudioSelector: return "selector";
    case MatchTier::EdidFingerprint: return "edid";
    case MatchTier::SingleDisplayFallback: return "single";
    case MatchTier::Ambiguous: return "ambiguous";
    case MatchTier::None:
    default: return "none";
    }
}

}
