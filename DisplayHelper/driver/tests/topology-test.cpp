#include "TopologyMatcher.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>

static void makeEdid(uint8_t (&edid)[128], uint16_t vendorBE, uint16_t productLE, uint32_t serialLE) {
    memset(edid, 0, sizeof(edid));
    static const uint8_t hdr[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    memcpy(edid, hdr, 8);
    edid[8] = static_cast<uint8_t>(vendorBE >> 8);
    edid[9] = static_cast<uint8_t>(vendorBE & 0xff);
    edid[10] = static_cast<uint8_t>(productLE & 0xff);
    edid[11] = static_cast<uint8_t>(productLE >> 8);
    edid[12] = static_cast<uint8_t>(serialLE & 0xff);
    edid[13] = static_cast<uint8_t>((serialLE >> 8) & 0xff);
    edid[14] = static_cast<uint8_t>((serialLE >> 16) & 0xff);
    edid[15] = static_cast<uint8_t>((serialLE >> 24) & 0xff);
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; ++i) sum = static_cast<uint8_t>(sum + edid[i]);
    edid[127] = static_cast<uint8_t>(0 - sum);
}

int main() {
    // 1. Real RV300 Pro Max EDID, audio-selector ("dpA4"), and GlobalUniqueID parsing
    uint8_t rvEdid[128];
    makeEdid(rvEdid, 0x4ACD, 0x2740, 0x00000000);
    auto rvFp = dhtopo::parseEdid(rvEdid, sizeof(rvEdid));
    assert(rvFp.valid && rvFp.vendor == 0x4ACD && rvFp.product == 0x2740 && rvFp.serial == 0);

    uint32_t dpA4 = 0;
    const uint8_t dpA4Bytes[4] = {'d', 'p', 'A', '4'};
    assert(dhtopo::parseAudioSelectorBytes(dpA4Bytes, 4, dpA4));
    assert(dpA4 == 876703844u); // Exact value observed in ioreg

    dhtopo::AudioEngineIdentity engRv;
    engRv.hasSelectorValue = true;
    engRv.selectorValue = 876703844u;
    dhtopo::parseGlobalUniqueId("AppleGFXHDAEngineOutputDP:30001:0:{CD4A-2740-00000000}", engRv);
    assert(engRv.hasPortIndex && engRv.portIndex == 0);
    assert(engRv.hasEdidTag && engRv.edidVendor == 0x4ACD && engRv.edidProduct == 0x2740 && engRv.edidSerial == 0);

    // 2. Two DIFFERENT monitors (Monitor A: RV300 Pro Max + synthetic Monitor B)
    uint8_t monBEdid[128];
    makeEdid(monBEdid, 0x05E3, 0x2703, 0x00001234); // Synthetic second display EDID
    auto monBFp = dhtopo::parseEdid(monBEdid, sizeof(monBEdid));
    assert(monBFp.valid && monBFp.vendor == 0x05E3 && monBFp.product == 0x2703 && monBFp.serial == 0x1234);

    dhtopo::DisplayIdentity diffDisplays[2];
    diffDisplays[0].key = 100;
    diffDisplays[0].edid = rvFp;
    diffDisplays[0].hasAudioSelector = true;
    diffDisplays[0].audioSelector = dpA4;
    diffDisplays[0].hasDependentIndex = true;
    diffDisplays[0].dependentIndex = 0;

    uint32_t hdmiB4 = 0;
    const uint8_t hdmiBytes[4] = {'h', 'd', 'B', '4'};
    assert(dhtopo::parseAudioSelectorBytes(hdmiBytes, 4, hdmiB4));
    diffDisplays[1].key = 200;
    diffDisplays[1].edid = monBFp;
    diffDisplays[1].hasAudioSelector = true;
    diffDisplays[1].audioSelector = hdmiB4;
    diffDisplays[1].hasDependentIndex = true;
    diffDisplays[1].dependentIndex = 1;

    auto mDiff0 = dhtopo::matchAudioEngine(engRv, diffDisplays, 2, 2);
    assert(mDiff0.displayIndex == 0 && mDiff0.tier == dhtopo::MatchTier::AudioSelector);

    dhtopo::AudioEngineIdentity engMonBNoSelector;
    dhtopo::parseGlobalUniqueId("AppleGFXHDAEngineOutputHDMI:30001:1:{E305-2703-00001234}", engMonBNoSelector);
    auto mDiff1 = dhtopo::matchAudioEngine(engMonBNoSelector, diffDisplays, 2, 2);
    assert(mDiff1.displayIndex == 1 && mDiff1.tier == dhtopo::MatchTier::EdidFingerprint);

    // 3. Two IDENTICAL monitors with serial == 0 (2x RV300 Pro Max!)
    // 3a. Disambiguated by audio-selector (dpA4 vs dpB4)
    uint32_t dpB4 = 0;
    const uint8_t dpB4Bytes[4] = {'d', 'p', 'B', '4'};
    assert(dhtopo::parseAudioSelectorBytes(dpB4Bytes, 4, dpB4));

    dhtopo::DisplayIdentity sameDisplays[2];
    sameDisplays[0].key = 1;
    sameDisplays[0].edid = rvFp;
    sameDisplays[0].hasAudioSelector = true;
    sameDisplays[0].audioSelector = dpA4;
    sameDisplays[0].hasDependentIndex = true;
    sameDisplays[0].dependentIndex = 0;

    sameDisplays[1].key = 2;
    sameDisplays[1].edid = rvFp; // Identical EDID & serial == 0
    sameDisplays[1].hasAudioSelector = true;
    sameDisplays[1].audioSelector = dpB4;
    sameDisplays[1].hasDependentIndex = true;
    sameDisplays[1].dependentIndex = 1;

    dhtopo::AudioEngineIdentity engSame1;
    engSame1.hasSelectorValue = true;
    engSame1.selectorValue = dpB4;
    dhtopo::parseGlobalUniqueId("AppleGFXHDAEngineOutputDP:30001:1:{CD4A-2740-00000000}", engSame1);

    auto mSame0 = dhtopo::matchAudioEngine(engRv, sameDisplays, 2, 2);
    auto mSame1 = dhtopo::matchAudioEngine(engSame1, sameDisplays, 2, 2);
    assert(mSame0.displayIndex == 0 && mSame0.tier == dhtopo::MatchTier::AudioSelector);
    assert(mSame1.displayIndex == 1 && mSame1.tier == dhtopo::MatchTier::AudioSelector);

    // 3b. Identical zero-serial monitors WITHOUT audio-selector -> disambiguated by portIndex == dependentIndex
    dhtopo::AudioEngineIdentity engSame1NoSel;
    dhtopo::parseGlobalUniqueId("AppleGFXHDAEngineOutputDP:30001:1:{CD4A-2740-00000000}", engSame1NoSel);
    auto mSamePort = dhtopo::matchAudioEngine(engSame1NoSel, sameDisplays, 2, 2);
    assert(mSamePort.displayIndex == 1 && mSamePort.tier == dhtopo::MatchTier::EdidFingerprint);

    // 3c. Identical zero-serial monitors WITHOUT audio-selector AND WITHOUT portIndex -> MUST safely degrade (Ambiguous)
    dhtopo::AudioEngineIdentity engAmbig;
    engAmbig.hasEdidTag = true;
    engAmbig.edidVendor = 0x4ACD;
    engAmbig.edidProduct = 0x2740;
    engAmbig.edidSerial = 0;
    auto mAmbig = dhtopo::matchAudioEngine(engAmbig, sameDisplays, 2, 2);
    assert(mAmbig.displayIndex == -1 && mAmbig.tier == dhtopo::MatchTier::Ambiguous);

    // 4. Two identical models WITH distinct EDID serial numbers (no selector, no port)
    uint8_t sEdid0[128], sEdid1[128];
    makeEdid(sEdid0, 0x05E3, 0x2703, 0x11111111);
    makeEdid(sEdid1, 0x05E3, 0x2703, 0x22222222);
    dhtopo::DisplayIdentity serialDisplays[2];
    serialDisplays[0].edid = dhtopo::parseEdid(sEdid0, sizeof(sEdid0));
    serialDisplays[1].edid = dhtopo::parseEdid(sEdid1, sizeof(sEdid1));

    dhtopo::AudioEngineIdentity engSer1;
    engSer1.hasEdidTag = true;
    engSer1.edidVendor = 0x05E3;
    engSer1.edidProduct = 0x2703;
    engSer1.edidSerial = 0x22222222;
    auto mSer1 = dhtopo::matchAudioEngine(engSer1, serialDisplays, 2, 2);
    assert(mSer1.displayIndex == 1 && mSer1.tier == dhtopo::MatchTier::EdidFingerprint);

    // 5. Single-display fallback ONLY applies when 1 display AND 1 audio engine
    dhtopo::AudioEngineIdentity engBare;
    auto mSingle = dhtopo::matchAudioEngine(engBare, diffDisplays, 1, 1);
    assert(mSingle.displayIndex == 0 && mSingle.tier == dhtopo::MatchTier::SingleDisplayFallback);

    // Must NOT fall back when 2 displays are present
    auto mNoFallback = dhtopo::matchAudioEngine(engBare, diffDisplays, 2, 1);
    assert(mNoFallback.displayIndex == -1 && mNoFallback.tier == dhtopo::MatchTier::Ambiguous);

    puts("PASS: DisplayHelper multi-display topology matcher (single/diff/identical/ambiguous)");
}
