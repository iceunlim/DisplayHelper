#pragma once
#include <stdint.h>
#include "PreRegisterPolicy.hpp"

// Pure C++ brightness lifecycle & timing state machine (no kernel dependencies)
// so regressions like CoreBrightness login echoes or hotplug pre-register timer
// overwrites are caught deterministically by host unit tests.
namespace dhstate {

constexpr uint64_t kModeSettleDelayMs = 2500;
constexpr uint64_t kModeCooldownNs = 5000000000ULL;
constexpr uint64_t kUserWriteGuardNs = 2000000000ULL;
constexpr unsigned kOptimisticDefaultBrightness = 50;

struct DoUpdateInput {
    bool preRegister = false;
    bool framebufferHasI2C = false;
    bool hardwareReadOk = false;
    bool hasOwnedBrightness = false;
    bool capSupportsBrightness = false;
    unsigned capLastBrightness = 50;
    unsigned capBrightnessMax = 100;
    unsigned fallbackBrightness = 50;
    bool initialRateAllowed = false;
    bool modeCooldownPassed = false;
};

struct DoUpdateAction {
    bool seedFromCap = false;
    bool publishBrightness = false;
    bool markPreRegister = false;
    bool markOptimistic = false;
    unsigned publishValue = 50;
    bool schedulePrime = false;
    bool forceRead = false;
    uint64_t delayMs = 0;
};

// Returns true when an incoming brightness write is merely an echo of the
// already-published value (e.g. CoreBrightness re-applying initial state on login).
inline bool isRedundantEcho(bool hadValidValue, unsigned lastBrightness,
                            unsigned requestedBrightness, bool hasOwnedBrightness) {
    return hadValidValue && hasOwnedBrightness && requestedBrightness == lastBrightness;
}

// Returns true if a forced post-mode-change read should yield to a recent genuine user write.
inline bool shouldSkipForcedReadAfterWrite(bool forced, bool alreadyRead,
                                           uint64_t lastUserWriteNs, uint64_t nowNs) {
    if (!forced || !alreadyRead || !lastUserWriteNs) return false;
    return nowNs > lastUserWriteNs && (nowNs - lastUserWriteNs) < kUserWriteGuardNs;
}

inline DoUpdateAction onDoUpdate(const DoUpdateInput &in) {
    DoUpdateAction act;
    if (!in.hardwareReadOk) {
        if (in.hasOwnedBrightness) {
            // Already pre-registered during this hotplug; keep debouncing 2.5s until
            // SDR->HDR settles instead of overwriting the timer with a 0ms read.
            act.schedulePrime = true;
            act.forceRead = true;
            act.delayMs = kModeSettleDelayMs;
            return act;
        }
        if (in.capSupportsBrightness) {
            // M4 hotplug pre-register path: synchronously publish cached brightness
            // before AppleDisplay::registerService(), then debounce hardware sync.
            act.seedFromCap = true;
            act.publishBrightness = true;
            act.markPreRegister = true;
            act.publishValue = in.capLastBrightness;
            act.schedulePrime = true;
            act.forceRead = true;
            act.delayMs = kModeSettleDelayMs;
            return act;
        }
        if (dhpolicy::shouldInjectBrightnessOptimistically(
                in.preRegister, in.hardwareReadOk, in.hasOwnedBrightness,
                in.capSupportsBrightness, in.framebufferHasI2C)) {
            // Cold boot / first hotplug pre-register path: non-blocking neutral
            // placeholder so DisplayServices snapshots brightness capability before
            // registerService(). DDC writes stay gated until async prime succeeds.
            act.publishBrightness = true;
            act.markPreRegister = true;
            act.markOptimistic = true;
            act.publishValue = kOptimisticDefaultBrightness;
            act.schedulePrime = true;
            act.forceRead = false;
            act.delayMs = 0;
            return act;
        }
        if (in.initialRateAllowed) {
            act.schedulePrime = true;
            act.forceRead = false;
            act.delayMs = 0;
        }
        return act;
    }

    // Hardware has been read at least once on this context.
    if (!in.hasOwnedBrightness) {
        act.publishBrightness = true;
        act.publishValue = in.fallbackBrightness;
    }
    if (in.modeCooldownPassed) {
        act.schedulePrime = true;
        act.forceRead = true;
        act.delayMs = kModeSettleDelayMs;
    }
    return act;
}

}
