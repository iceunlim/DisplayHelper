#include "BrightnessStateMachine.hpp"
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

    puts("PASS: DisplayHelper brightness lifecycle & debounce state machine");
}
