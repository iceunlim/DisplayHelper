#include "BrightnessStateMachine.hpp"
#include "PreRegisterPolicy.hpp"
#include <cassert>
#include <cstdio>

int main() {
    // 1. CoreBrightness login echo detection (prevents clobbering HDR or cancelling re-read)
    assert(dhstate::isRedundantEcho(true, 40, 40, true) == true);
    assert(dhstate::isRedundantEcho(true, 40, 41, true) == false);
    assert(dhstate::isRedundantEcho(false, 40, 40, true) == false);
    assert(dhstate::isRedundantEcho(true, 40, 40, false) == false);

    // 2. Genuine user write guard window (2s)
    const uint64_t tWrite = 10ULL * 1000000000ULL;
    assert(dhstate::shouldSkipForcedReadAfterWrite(true, true, tWrite, tWrite + 500000000ULL) == true);
    assert(dhstate::shouldSkipForcedReadAfterWrite(true, true, tWrite, tWrite + 2500000000ULL) == false);
    // Initial (!alreadyRead) hotplug read must NEVER be skipped by prior writes
    assert(dhstate::shouldSkipForcedReadAfterWrite(true, false, tWrite, tWrite + 100000000ULL) == false);

    // 3. Cold boot unknown display: immediate 0ms read when rate-allowed
    dhstate::DoUpdateInput cold{};
    cold.initialRateAllowed = true;
    auto aCold = dhstate::onDoUpdate(cold);
    assert(!aCold.publishBrightness && aCold.schedulePrime && !aCold.forceRead && aCold.delayMs == 0);

    // 4. M4 Hotplug returning display (first doUpdate): synchronous pre-register + 2.5s debounce
    dhstate::DoUpdateInput hot1{};
    hot1.capSupportsBrightness = true;
    hot1.capLastBrightness = 70;
    hot1.capBrightnessMax = 100;
    auto aHot1 = dhstate::onDoUpdate(hot1);
    assert(aHot1.seedFromCap && aHot1.publishBrightness && aHot1.markPreRegister);
    assert(aHot1.publishValue == 70);
    assert(aHot1.schedulePrime && aHot1.forceRead && aHot1.delayMs == dhstate::kModeSettleDelayMs);

    // 5. M4 Hotplug burst (second doUpdate 200ms later while !hardwareReadOk && hasOwnedBrightness):
    // Regression test: MUST keep 2.5s debounce, MUST NOT schedule a 0ms read!
    dhstate::DoUpdateInput hot2{};
    hot2.hardwareReadOk = false;
    hot2.hasOwnedBrightness = true;
    hot2.initialRateAllowed = true;
    auto aHot2 = dhstate::onDoUpdate(hot2);
    assert(!aHot2.publishBrightness && aHot2.schedulePrime && aHot2.forceRead);
    assert(aHot2.delayMs == dhstate::kModeSettleDelayMs);

    // 6. Steady-state SDR -> HDR login transition (hardwareReadOk && hasOwnedBrightness):
    // Debounces 2.5s forced re-read when cooldown passed
    dhstate::DoUpdateInput hdrSwitch{};
    hdrSwitch.hardwareReadOk = true;
    hdrSwitch.hasOwnedBrightness = true;
    hdrSwitch.modeCooldownPassed = true;
    auto aHdr = dhstate::onDoUpdate(hdrSwitch);
    assert(!aHdr.publishBrightness && aHdr.schedulePrime && aHdr.forceRead);
    assert(aHdr.delayMs == dhstate::kModeSettleDelayMs);

    // 7. Parameter wiped on wake (hardwareReadOk && !hasOwnedBrightness):
    // Immediately republishes cached fallback and schedules debounced re-read
    dhstate::DoUpdateInput wiped{};
    wiped.hardwareReadOk = true;
    wiped.hasOwnedBrightness = false;
    wiped.fallbackBrightness = 65;
    wiped.modeCooldownPassed = true;
    auto aWiped = dhstate::onDoUpdate(wiped);
    assert(aWiped.publishBrightness && aWiped.publishValue == 65);
    assert(aWiped.schedulePrime && aWiped.forceRead && aWiped.delayMs == dhstate::kModeSettleDelayMs);

    // 8. Cold-boot pre-register optimistic brightness policy: non-blocking neutral
    // placeholder before registerService(), with immediate async 0ms DDC prime.
    assert(dhpolicy::shouldInjectBrightnessOptimistically(true, false, false, false, true) == true);
    assert(dhpolicy::shouldInjectBrightnessOptimistically(false, false, false, false, true) == false);
    assert(dhpolicy::shouldInjectBrightnessOptimistically(true, true, false, false, true) == false);
    assert(dhpolicy::shouldInjectBrightnessOptimistically(true, false, true, false, true) == false);
    assert(dhpolicy::shouldInjectBrightnessOptimistically(true, false, false, true, true) == false);
    assert(dhpolicy::shouldInjectBrightnessOptimistically(true, false, false, false, false) == false);

    dhstate::DoUpdateInput coldPre{};
    coldPre.preRegister = true;
    coldPre.framebufferHasI2C = true;
    auto aColdPre = dhstate::onDoUpdate(coldPre);
    assert(!aColdPre.seedFromCap && aColdPre.publishBrightness && aColdPre.markPreRegister && aColdPre.markOptimistic);
    assert(aColdPre.publishValue == dhstate::kOptimisticDefaultBrightness);
    assert(aColdPre.schedulePrime && !aColdPre.forceRead && aColdPre.delayMs == 0);

    // 9. Optimistic audio pre-register policy: only when the EDID advertises
    // audio, the cache is cold, and no native control exists.
    assert(dhpolicy::shouldInjectAudioOptimistically(true, false, true, false) == true);
    assert(dhpolicy::shouldInjectAudioOptimistically(true, false, false, false) == false);
    assert(dhpolicy::shouldInjectAudioOptimistically(true, true, true, false) == false);
    assert(dhpolicy::shouldInjectAudioOptimistically(false, false, true, false) == false);
    assert(dhpolicy::shouldInjectAudioOptimistically(true, false, true, true) == false);

    // 10. CEA-861 EDID audio parsing (regression test: Tag 1 is Audio, Tag 7 is Extended)
    uint8_t edidHdrNoAudio[256] = {};
    edidHdrNoAudio[128] = 0x02; // CEA-861 extension
    edidHdrNoAudio[129] = 0x03; // rev 3
    edidHdrNoAudio[130] = 10;   // dtd offset
    edidHdrNoAudio[131] = 0x00; // Basic Audio bit (0x40) = 0
    edidHdrNoAudio[132] = 0xe3; // Tag 7 (Extended), len 3 (e.g. Colorimetry / HDR)
    assert(dhpolicy::edidHasCeaAudio(edidHdrNoAudio, sizeof(edidHdrNoAudio)) == false);

    uint8_t edidAudioBlock[256] = {};
    edidAudioBlock[128] = 0x02;
    edidAudioBlock[129] = 0x03;
    edidAudioBlock[130] = 10;
    edidAudioBlock[131] = 0x00;
    edidAudioBlock[132] = 0x23; // Tag 1 (Audio Data Block), len 3
    assert(dhpolicy::edidHasCeaAudio(edidAudioBlock, sizeof(edidAudioBlock)) == true);

    uint8_t edidBasicAudioFlag[256] = {};
    edidBasicAudioFlag[128] = 0x02;
    edidBasicAudioFlag[129] = 0x03;
    edidBasicAudioFlag[130] = 4;    // no data block collection
    edidBasicAudioFlag[131] = 0x40; // Basic Audio flag set
    assert(dhpolicy::edidHasCeaAudio(edidBasicAudioFlag, sizeof(edidBasicAudioFlag)) == true);

    assert(dhpolicy::edidHasCeaAudio(edidAudioBlock, 128) == false);

    puts("PASS: DisplayHelper brightness lifecycle & debounce state machine");
}
