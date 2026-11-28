#include "DriverState.hpp"
#include "PreRegisterPolicy.hpp"

namespace dhdrv {

namespace {

const char *kAudioOwner = "DisplayHelperAudioControls";

static const char *const kEngineClasses[] = {
    "AppleGFXHDAEngineOutputDP",
    "AppleGFXHDAEngineOutputHDMI",
    "AppleHDAEngineOutputDP",
    "AppleHDAEngineOutputHDMI",
};

using CreateVolumeFn = void *(*)(SInt32, SInt32, SInt32, IOFixed, IOFixed, UInt32, const char *, UInt32, UInt32);
using CreateMuteFn = void *(*)(bool, UInt32, const char *, UInt32, UInt32);
using AddControlFn = IOReturn (*)(void *, IOAudioControl *);
using RemoveControlFn = IOReturn (*)(void *, IOAudioControl *);
using SetHandlerFn = void (*)(IOAudioControl *, IOReturn (*)(OSObject *, IOAudioControl *, SInt32, SInt32), OSObject *);
using HardwareChangedFn = IOReturn (*)(IOAudioControl *, OSObject *);

CreateVolumeFn createVolumeControl = nullptr;
CreateMuteFn createMuteControl = nullptr;
AddControlFn addDefaultAudioControl = nullptr;
RemoveControlFn removeDefaultAudioControl = nullptr;
SetHandlerFn setValueChangeHandler = nullptr;
HardwareChangedFn hardwareValueChanged = nullptr;

bool isDisplayAudioEngine(IOService *service) {
    if (!service || service->isInactive()) return false;
    for (const char *cls : kEngineClasses) {
        if (hasClass(service, cls)) return true;
    }
    return false;
}

void audioCacheRead(DisplayContext *ctx, unsigned &volume, bool &mute, bool &valid) {
    IOLockLock(ctx->stateLock);
    volume = ctx->cachedVolume;
    mute = ctx->cachedMute;
    valid = ctx->cacheValid;
    IOLockUnlock(ctx->stateLock);
}

void audioCacheWrite(DisplayContext *ctx, unsigned volume, bool mute) {
    IOLockLock(ctx->stateLock);
    ctx->cachedVolume = volume;
    ctx->cachedMute = mute;
    ctx->cacheValid = true;
    IOLockUnlock(ctx->stateLock);
}

bool primeAudioState(DisplayContext *ctx, IOService *display, uint32_t gen) {
    if (!gAudioEnabled || !ctx || !display) return false;
    IOLockLock(ctx->stateLock);
    const bool unsupported = ctx->audioUnsupported;
    IOLockUnlock(ctx->stateLock);
    if (unsupported) return false;

    uint16_t volume = 0, volumeMax = 0, mute = 0, muteMax = 0;
    if (!ddcRead(ctx, display, 0x62, volume, volumeMax) || !volumeMax) {
        if (isLeaseCurrent(ctx, gen)) {
            IOLockLock(ctx->stateLock);
            // If DDC I2C is already proven healthy (brightness read succeeded), 3 failed
            // 0x62 probes confirm this monitor has no DDC audio; stop re-probing it.
            if (ctx->hardwareReadOk && ++ctx->audioUnsupportedCount >= 3) {
                ctx->audioUnsupported = true;
            }
            IOLockUnlock(ctx->stateLock);
        }
        return false;
    }
    if (!isLeaseCurrent(ctx, gen)) return false;

    IOSleep(45);
    const bool muteReadOk = ddcRead(ctx, display, 0x8D, mute, muteMax);
    if (!isLeaseCurrent(ctx, gen)) return false;

    const dhddc::MuteMode mode = dhddc::detectMuteMode(muteReadOk, muteMax);
    const bool muted = mode == dhddc::MuteMode::VolumeFallback
                           ? (volume == 0)
                           : dhddc::decodeMuted(mode, mute);
    const unsigned volPct = dhddc::percent(volume, volumeMax);
    IOLockLock(ctx->stateLock);
    ctx->audioMax = volumeMax;
    ctx->audioMuteMode = mode;
    ctx->cachedVolume = volPct;
    ctx->cachedMute = muted;
    ctx->cacheValid = true;
    ctx->audioUnsupported = false;
    ctx->audioUnsupportedCount = 0;
    IOLockUnlock(ctx->stateLock);
    saveAudioCap(ctx, volumeMax, mode, volPct, muted);
    return true;
}

void queueAudioVolume(DisplayContext *ctx, unsigned value) {
    if (!ctx) return;
    if (value > 100) value = 100;
    bool enter = false;
    IOLockLock(ctx->stateLock);
    if (ctx->cacheValid && ctx->cachedVolume == value) {
        IOLockUnlock(ctx->stateLock);
        return;
    }
    ctx->audioPendingVolume = value;
    ctx->audioPendingVolumeValid = true;
    // Do not touch DDC before the prime has read the real max/mute mode; the
    // prime worker schedules this pending write once cacheValid becomes true.
    enter = !ctx->audioBusy && ctx->cacheValid;
    IOLockUnlock(ctx->stateLock);
    if (enter) scheduleContextCall(ctx, ctx->audioWriteCall);
}

void queueAudioMute(DisplayContext *ctx, bool muted) {
    if (!ctx) return;
    bool enter = false;
    IOLockLock(ctx->stateLock);
    if (ctx->cacheValid && ctx->cachedMute == muted) {
        IOLockUnlock(ctx->stateLock);
        return;
    }
    ctx->audioPendingMute = muted;
    ctx->audioPendingMuteValid = true;
    enter = !ctx->audioBusy && ctx->cacheValid;
    IOLockUnlock(ctx->stateLock);
    if (enter) scheduleContextCall(ctx, ctx->audioWriteCall);
}

struct AudioSyncArgs {
    IOAudioControl *volCtrl;
    IOAudioControl *muteCtrl;
    unsigned volume;
    bool mute;
};

IOReturn audioWorkloopSync(OSObject *, void *arg0, void *, void *, void *) {
    auto *args = static_cast<AudioSyncArgs *>(arg0);
    if (!args || !hardwareValueChanged) return kIOReturnBadArgument;
    if (args->volCtrl) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->volume), 32);
        if (number) { hardwareValueChanged(args->volCtrl, number); number->release(); }
    }
    if (args->muteCtrl) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->mute ? 1 : 0), 32);
        if (number) { hardwareValueChanged(args->muteCtrl, number); number->release(); }
    }
    return kIOReturnSuccess;
}

void audioPushToSystem(DisplayContext *ctx, unsigned volume, bool mute) {
    if (!ctx || !hardwareValueChanged || !ctx->stateLock) return;
    IOService *engine = nullptr;
    IOAudioControl *volCtrl = nullptr;
    IOAudioControl *muteCtrl = nullptr;

    IOLockLock(ctx->stateLock);
    if (ctx->audioControlsReady && ctx->audioEngine && !ctx->audioEngine->isInactive()) {
        engine = ctx->audioEngine;
        engine->retain();
        if (ctx->audioVolumeControl) { volCtrl = ctx->audioVolumeControl; volCtrl->retain(); }
        if (ctx->audioMuteControl) { muteCtrl = ctx->audioMuteControl; muteCtrl->retain(); }
    }
    IOLockUnlock(ctx->stateLock);

    if (engine) {
        IOWorkLoop *workLoop = engine->getWorkLoop();
        if (workLoop) {
            AudioSyncArgs args = {volCtrl, muteCtrl, volume, mute};
            workLoop->runAction(audioWorkloopSync, engine, &args, nullptr, nullptr, nullptr);
        }
        engine->release();
    }
    if (volCtrl) volCtrl->release();
    if (muteCtrl) muteCtrl->release();
}

void setAudioDiag(IOService *service, const char *text) {
    if (!service || !text) return;
    if (OSString *s = OSString::withCString(text)) {
        service->setProperty("DisplayHelperAudioDiag", s);
        s->release();
    }
}

void setPreRegisterDiag(IOService *service, const char *text) {
    if (!service || !text) return;
    if (OSString *s = OSString::withCString(text)) {
        service->setProperty("DisplayHelperAudioPreSkip", s);
        s->release();
    }
}

bool hasForeignAudioControl(IOService *service) {
    if (!service) return false;
    OSIterator *iterator = service->getChildIterator(gIOServicePlane);
    if (!iterator) return false;
    bool found = false;
    while (auto *object = iterator->getNextObject()) {
        auto *child = OSDynamicCast(IOService, object);
        if (child && !child->isInactive() && hasClass(child, "IOAudioLevelControl")) {
            found = true;
            break;
        }
    }
    iterator->release();
    return found;
}

// EDID CEA-861 audio check (Basic Audio flag or Audio Data Block tag 1).
// This is a per-display hardware fact, not a model whitelist: it only decides
// whether optimistic pre-register audio is meaningful before VCP 0x62 is probed.
bool edidAdvertisesAudio(IOService *display) {
    if (!display || display->isInactive()) return false;
    OSObject *property = display->copyProperty("IODisplayEDID");
    OSData *data = OSDynamicCast(OSData, property);
    bool has = false;
    if (data) {
        has = dhpolicy::edidHasCeaAudio(
            static_cast<const uint8_t *>(data->getBytesNoCopy()),
            data->getLength());
    }
    if (property) property->release();
    return has;
}

dhtopo::AudioEngineIdentity readAudioEngineIdentity(IOService *engine) {
    dhtopo::AudioEngineIdentity id;
    if (!engine) return id;
    id.key = reinterpret_cast<uint64_t>(engine);

    if (OSObject *prop = engine->copyProperty("IOAudioEngineGlobalUniqueID")) {
        if (auto *str = OSDynamicCast(OSString, prop)) {
            dhtopo::parseGlobalUniqueId(str->getCStringNoCopy(), id);
        }
        prop->release();
    }
    if (!id.hasPortIndex) {
        if (OSObject *prop = engine->copyProperty("IOAudioEngineGlobalUniqueIDLegacy")) {
            if (auto *str = OSDynamicCast(OSString, prop)) {
                dhtopo::parseGlobalUniqueId(str->getCStringNoCopy(), id);
            }
            prop->release();
        }
    }

    if (OSIterator *it = engine->getChildIterator(gIOServicePlane)) {
        while (auto *obj = it->getNextObject()) {
            auto *child = OSDynamicCast(IOService, obj);
            if (child && !child->isInactive() && hasClassPrefix(child, "AppleGFXHDAAudioSelectorControl")) {
                if (OSObject *val = child->copyProperty("IOAudioControlValue")) {
                    if (auto *num = OSDynamicCast(OSNumber, val)) {
                        id.hasSelectorValue = true;
                        id.selectorValue = num->unsigned32BitValue();
                    }
                    val->release();
                }
                if (id.hasSelectorValue) break;
            }
        }
        it->release();
    }
    return id;
}

size_t countEligibleAudioEngines(IOService *includeUnregistered) {
    size_t eligible = includeUnregistered ? 1 : 0;
    for (const char *cls : kEngineClasses) {
        OSDictionary *matching = IOService::serviceMatching(cls);
        if (!matching) continue;
        OSIterator *it = IOService::getMatchingServices(matching);
        matching->release();
        if (!it) continue;
        while (auto *obj = it->getNextObject()) {
            auto *svc = OSDynamicCast(IOService, obj);
            if (svc && svc != includeUnregistered && isDisplayAudioEngine(svc) &&
                (!hasForeignAudioControl(svc) || svc->getProperty(kAudioOwner))) {
                eligible++;
            }
        }
        it->release();
    }
    return eligible;
}

bool installAudioControls(DisplayContext *ctx, IOService *display, uint32_t gen,
                          IOService *service, dhtopo::MatchTier tier, bool preRegister = false) {
    if (!gAudioEnabled || !ctx || !display || !isDisplayAudioEngine(service)) return false;
    if (service->getProperty(kAudioOwner)) return true;
    if (hasForeignAudioControl(service)) {
        setAudioDiag(service, "native-present");
        return true;
    }

    // Guard against binding a second engine onto a DisplayContext that already owns an active engine.
    IOLockLock(ctx->stateLock);
    const bool alreadyBoundOther = ctx->audioControlsReady && ctx->audioEngine &&
                                   !ctx->audioEngine->isInactive() && ctx->audioEngine != service;
    const bool knownUnsupported = ctx->audioUnsupported;
    IOLockUnlock(ctx->stateLock);
    if (alreadyBoundOther) {
        setAudioDiag(service, "context-already-bound");
        return true;
    }
    if (knownUnsupported) {
        setAudioDiag(service, "no-ddc-volume");
        return true;
    }

    if (!createVolumeControl || !createMuteControl || !addDefaultAudioControl ||
        !removeDefaultAudioControl || !setValueChangeHandler) {
        setAudioDiag(service, "symbols-missing");
        return false;
    }

    unsigned volume = 50;
    bool mute = false, valid = false;
    audioCacheRead(ctx, volume, mute, valid);
    if (!valid && !preRegister) {
        if (primeAudioState(ctx, display, gen)) {
            audioCacheRead(ctx, volume, mute, valid);
        }
    }
    if (!isLeaseCurrent(ctx, gen)) return false;
    bool optimistic = false;
    if (!valid) {
        if (!preRegister) {
            setAudioDiag(service, "no-ddc-volume");
            IOLockLock(ctx->stateLock);
            const bool giveUp = ctx->audioUnsupported;
            IOLockUnlock(ctx->stateLock);
            return giveUp;
        }
        // RegisterService happens before the display audio engine is published, and
        // CoreAudio enumerates controls only once at that point. Attach neutral
        // controls now, but never write DDC before audioPrimeWorker has read the
        // real 0x62 range; drop them if 0x62 turns out unsupported.
        if (!edidAdvertisesAudio(display)) {
            setAudioDiag(service, "no-edid-audio");
            return false;
        }
        volume = 50;
        mute = false;
        optimistic = true;
    }

    auto *level = static_cast<IOAudioControl *>(createVolumeControl(static_cast<SInt32>(volume), 0, 100,
                                                                   -60 * 65536, 0, kIOAudioControlChannelIDAll,
                                                                   "All Channels", 0, kIOAudioControlUsageOutput));
    if (!level) { setAudioDiag(service, "create-volume-failed"); return false; }
    setValueChangeHandler(level, [](OSObject *target, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        auto *eng = OSDynamicCast(IOService, target);
        if (DisplayContext *bound = findContextByAudioEngine(eng)) {
            unsigned requested = value < 0 ? 0 : (value > 100 ? 100 : static_cast<unsigned>(value));
            queueAudioVolume(bound, requested);
        }
        return kIOReturnSuccess;
    }, service);

    auto *toggle = static_cast<IOAudioControl *>(createMuteControl(mute, kIOAudioControlChannelIDAll, "All Channels", 0,
                                                                  kIOAudioControlUsageOutput));
    if (!toggle) { setAudioDiag(service, "create-mute-failed"); level->release(); return false; }
    setValueChangeHandler(toggle, [](OSObject *target, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        auto *eng = OSDynamicCast(IOService, target);
        if (DisplayContext *bound = findContextByAudioEngine(eng)) {
            queueAudioMute(bound, value != 0);
        }
        return kIOReturnSuccess;
    }, service);

    IOReturn lr = addDefaultAudioControl(service, level);
    IOReturn mr = addDefaultAudioControl(service, toggle);
    if (lr != kIOReturnSuccess || mr != kIOReturnSuccess) {
        if (lr == kIOReturnSuccess) removeDefaultAudioControl(service, level);
        if (mr == kIOReturnSuccess) removeDefaultAudioControl(service, toggle);
        level->release();
        toggle->release();
        setAudioDiag(service, "publish-failed");
        return false;
    }

    IOAudioControl *oldVol = nullptr;
    IOAudioControl *oldMute = nullptr;
    IOService *oldEngine = nullptr;
    IOLockLock(ctx->stateLock);
    oldVol = ctx->audioVolumeControl;
    oldMute = ctx->audioMuteControl;
    oldEngine = ctx->audioEngine;
    ctx->audioVolumeControl = level;
    ctx->audioMuteControl = toggle;
    ctx->audioEngine = service;
    ctx->audioEngine->retain();
    ctx->audioControlsReady = true;
    ctx->audioOptimistic = optimistic;
    const unsigned muteModeVal = static_cast<unsigned>(ctx->audioMuteMode);
    IOLockUnlock(ctx->stateLock);

    if (oldVol) oldVol->release();
    if (oldMute) oldMute->release();
    if (oldEngine) oldEngine->release();

    service->setProperty(kAudioOwner, kOSBooleanTrue);
    setAudioDiag(service, "ok");
    if (OSString *tierStr = OSString::withCString(dhtopo::matchTierName(tier))) {
        service->setProperty("DisplayHelperAudioMatchTier", tierStr);
        tierStr->release();
    }
    if (OSString *stageStr = OSString::withCString(preRegister ? "pre-register" : "post-match")) {
        service->setProperty("DisplayHelperAudioInjectStage", stageStr);
        stageStr->release();
    }
    if (gTrace) {
        char line[96];
        snprintf(line, sizeof(line), "[%us]A vol=%u mute=%d mm=%u tier=%s pre=%d; ",
                 static_cast<unsigned>(nowNs() / 1000000000ULL),
                 volume, mute ? 1 : 0, muteModeVal, dhtopo::matchTierName(tier), preRegister ? 1 : 0);
        diagAppend(ctx, display, line);
    }
    if (!preRegister) {
        audioPushToSystem(ctx, volume, mute);
    }
    IOLog("DisplayHelper: audio controls ready (tier=%s pre=%d)\n",
          dhtopo::matchTierName(tier), preRegister ? 1 : 0);
    return true;
}

// Fast in-memory pre-register audio injection: avoids global IORegistry scans on the
// common path when contexts[] is already populated and Tier 1/2 matches directly.
void tryPreRegisterAudio(IOService *engine) {
    if (!gAudioEnabled || !gManagerLock || !isDisplayAudioEngine(engine)) return;
    if (engine->getProperty(kAudioOwner) || hasForeignAudioControl(engine)) return;

    IOLockLock(gManagerLock);
    const bool ready = gAudioSymbolsReady;
    IOLockUnlock(gManagerLock);
    if (!ready) { setPreRegisterDiag(engine, "symbols-not-ready"); return; }

    DisplayContext *snap[kMaxDisplays] = {};
    size_t dispCount = snapshotActiveContexts(snap, kMaxDisplays);
    if (dispCount == 0) {
        discoverExternalDisplays();
        dispCount = snapshotActiveContexts(snap, kMaxDisplays);
        if (dispCount == 0) { setPreRegisterDiag(engine, "no-display-context"); return; }
    }

    IOService *dispObjs[kMaxDisplays] = {};
    uint32_t dispGens[kMaxDisplays] = {};
    DisplayContext *leasedCtx[kMaxDisplays] = {};
    dhtopo::DisplayIdentity dispIds[kMaxDisplays];
    size_t validDispCount = 0;

    for (size_t i = 0; i < dispCount; ++i) {
        IOService *d = nullptr;
        uint32_t g = 0;
        if (!acquireContextLease(snap[i], d, g)) continue;
        IOLockLock(snap[i]->stateLock);
        const bool needRefresh = !snap[i]->identity.hasAudioSelector;
        IOLockUnlock(snap[i]->stateLock);
        if (needRefresh) refreshFrameIdentityFromDisplay(snap[i], d);

        IOLockLock(snap[i]->stateLock);
        dispIds[validDispCount] = snap[i]->identity;
        IOLockUnlock(snap[i]->stateLock);
        leasedCtx[validDispCount] = snap[i];
        dispObjs[validDispCount] = d;
        dispGens[validDispCount] = g;
        validDispCount++;
    }

    if (validDispCount > 0) {
        dhtopo::AudioEngineIdentity engId = readAudioEngineIdentity(engine);
        // Only scan global IORegistry for total engine count if Tier 3 single-display
        // fallback could actually be needed (1 display, and neither selector nor EDID tag present).
        size_t eligibleCount = 2;
        if (validDispCount == 1 && !engId.hasSelectorValue && !engId.hasEdidTag) {
            eligibleCount = countEligibleAudioEngines(engine);
        }

        dhtopo::MatchResult match = dhtopo::matchAudioEngine(engId, dispIds, validDispCount, eligibleCount);
        if (match.displayIndex >= 0 && static_cast<size_t>(match.displayIndex) < validDispCount) {
            const size_t idx = static_cast<size_t>(match.displayIndex);
            DisplayContext *targetCtx = leasedCtx[idx];
            dhcap::Record cap;
            bool audioCapable = false;
            bool audioUnsupported = false;
            if (lookupCapCache(targetCtx, cap) && cap.supportsAudio) {
                audioCapable = true;
                IOLockLock(targetCtx->stateLock);
                targetCtx->audioMax = cap.audioMax;
                targetCtx->audioMuteMode = cap.muteMode;
                targetCtx->cachedVolume = cap.lastVolume;
                targetCtx->cachedMute = cap.lastMute;
                targetCtx->cacheValid = true;
                targetCtx->audioPrimeAttempts = 0;
                IOLockUnlock(targetCtx->stateLock);
            } else {
                IOLockLock(targetCtx->stateLock);
                audioUnsupported = targetCtx->audioUnsupported;
                audioCapable = targetCtx->cacheValid && !audioUnsupported;
                targetCtx->audioPrimeAttempts = 0;
                IOLockUnlock(targetCtx->stateLock);
            }

            // Attach the controls before registerService only when the display
            // actually advertises audio in its EDID. Values stay neutral and DDC
            // writes are deferred until audioPrimeWorker has read the real 0x62
            // range; unsupported 0x62 still removes the controls.
            if (audioUnsupported) {
                setPreRegisterDiag(engine, "no-ddc-volume");
            } else {
                const bool edidAudio = edidAdvertisesAudio(dispObjs[idx]);
                if (audioCapable ||
                    dhpolicy::shouldInjectAudioOptimistically(true, audioCapable, edidAudio, false)) {
                    if (installAudioControls(targetCtx, dispObjs[idx], dispGens[idx],
                                             engine, match.tier, /*preRegister=*/true)) {
                        scheduleContextCall(targetCtx, targetCtx->audioPrimeCall, dhstate::kModeSettleDelayMs);
                        if (!audioCapable) setPreRegisterDiag(engine, "optimistic-pre-register");
                    } else {
                        setPreRegisterDiag(engine, "install-failed");
                    }
                } else {
                    setPreRegisterDiag(engine, "no-edid-audio");
                }
            }
        } else {
            setPreRegisterDiag(engine, "topology-no-match");
        }
    }

    for (size_t i = 0; i < validDispCount; ++i) releaseContextLease(leasedCtx[i], dispObjs[i]);
}

void audioRegisterServiceHook(IOService *self, IOOptionBits options) {
    tryPreRegisterAudio(self);
    if (gOrigAudioRegisterService) gOrigAudioRegisterService(self, options);
}

bool scanAudioEngines() {
    IOLockLock(gManagerLock);
    const bool ready = gAudioSymbolsReady;
    IOLockUnlock(gManagerLock);
    if (!gAudioEnabled || !ready) return false;

    discoverExternalDisplays();

    DisplayContext *snap[kMaxDisplays] = {};
    const size_t dispCount = snapshotActiveContexts(snap, kMaxDisplays);
    if (dispCount == 0) return false;

    IOService *dispObjs[kMaxDisplays] = {};
    uint32_t dispGens[kMaxDisplays] = {};
    DisplayContext *leasedCtx[kMaxDisplays] = {};
    dhtopo::DisplayIdentity dispIds[kMaxDisplays];
    size_t validDispCount = 0;

    for (size_t i = 0; i < dispCount; ++i) {
        IOService *d = nullptr;
        uint32_t g = 0;
        if (!acquireContextLease(snap[i], d, g)) continue;
        IOLockLock(snap[i]->stateLock);
        const bool needRefresh = !snap[i]->identity.hasAudioSelector;
        IOLockUnlock(snap[i]->stateLock);
        if (needRefresh) refreshFrameIdentityFromDisplay(snap[i], d);

        IOLockLock(snap[i]->stateLock);
        dispIds[validDispCount] = snap[i]->identity;
        IOLockUnlock(snap[i]->stateLock);
        leasedCtx[validDispCount] = snap[i];
        dispObjs[validDispCount] = d;
        dispGens[validDispCount] = g;
        validDispCount++;
    }
    if (validDispCount == 0) return false;

    constexpr size_t kMaxEngines = 16;
    IOService *engines[kMaxEngines] = {};
    size_t engCount = 0;
    size_t eligibleEngCount = 0;
    for (const char *cls : kEngineClasses) {
        OSDictionary *matching = IOService::serviceMatching(cls);
        if (!matching) continue;
        OSIterator *it = IOService::getMatchingServices(matching);
        matching->release();
        if (!it) continue;
        while (auto *obj = it->getNextObject()) {
            auto *svc = OSDynamicCast(IOService, obj);
            if (!isDisplayAudioEngine(svc) || engCount >= kMaxEngines) continue;
            bool dup = false;
            for (size_t j = 0; j < engCount; ++j) {
                if (engines[j] == svc) { dup = true; break; }
            }
            if (!dup) {
                svc->retain();
                engines[engCount++] = svc;
                if (!hasForeignAudioControl(svc) || svc->getProperty(kAudioOwner)) {
                    eligibleEngCount++;
                }
            }
        }
        it->release();
    }

    bool allResolved = (engCount > 0);
    for (size_t e = 0; e < engCount; ++e) {
        IOService *eng = engines[e];
        if (eng->getProperty(kAudioOwner)) continue;
        if (hasForeignAudioControl(eng)) {
            setAudioDiag(eng, "native-present");
            continue;
        }
        dhtopo::AudioEngineIdentity engId = readAudioEngineIdentity(eng);
        dhtopo::MatchResult match = dhtopo::matchAudioEngine(engId, dispIds, validDispCount, eligibleEngCount);
        if (match.displayIndex >= 0 && static_cast<size_t>(match.displayIndex) < validDispCount) {
            const size_t idx = static_cast<size_t>(match.displayIndex);
            if (!installAudioControls(leasedCtx[idx], dispObjs[idx], dispGens[idx], eng, match.tier)) {
                allResolved = false;
            }
        } else if (match.tier == dhtopo::MatchTier::Ambiguous) {
            setAudioDiag(eng, "ambiguous-topology");
        } else {
            allResolved = false;
        }
    }

    for (size_t e = 0; e < engCount; ++e) engines[e]->release();
    for (size_t i = 0; i < validDispCount; ++i) releaseContextLease(leasedCtx[i], dispObjs[i]);
    return allResolved;
}

} // namespace

void resetAudioControls(DisplayContext *ctx) {
    if (!ctx || !ctx->stateLock) return;
    IOAudioControl *oldVol = nullptr;
    IOAudioControl *oldMute = nullptr;
    IOService *oldEngine = nullptr;

    IOLockLock(ctx->stateLock);
    oldVol = ctx->audioVolumeControl; ctx->audioVolumeControl = nullptr;
    oldMute = ctx->audioMuteControl; ctx->audioMuteControl = nullptr;
    oldEngine = ctx->audioEngine; ctx->audioEngine = nullptr;
    ctx->audioControlsReady = false;
    ctx->audioOptimistic = false;
    ctx->cacheValid = false;
    ctx->audioPendingVolumeValid = false;
    ctx->audioPendingMuteValid = false;
    ctx->audioBusy = false;
    IOLockUnlock(ctx->stateLock);

    if (oldVol) oldVol->release();
    if (oldMute) oldMute->release();
    if (oldEngine) oldEngine->release();
}

void audioPrimeWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    if (primeAudioState(ctx, display, gen) && isLeaseCurrent(ctx, gen)) {
        bool pending = false;
        IOLockLock(ctx->stateLock);
        ctx->audioOptimistic = false;
        pending = ctx->audioPendingVolumeValid || ctx->audioPendingMuteValid;
        IOLockUnlock(ctx->stateLock);
        if (pending) {
            // Preserve the user's drag (the control already shows it) and apply it
            // now that the real 0x62 range / 0x8D mute mode is known.
            scheduleContextCall(ctx, ctx->audioWriteCall);
        } else {
            unsigned vol = 50;
            bool mute = false, valid = false;
            audioCacheRead(ctx, vol, mute, valid);
            if (valid) audioPushToSystem(ctx, vol, mute);
        }
        releaseContextLease(ctx, display);
        return;
    }

    if (isLeaseCurrent(ctx, gen)) {
        bool retry = false;
        bool dropOptimistic = false;
        IOLockLock(ctx->stateLock);
        if (!ctx->audioUnsupported && ++ctx->audioPrimeAttempts < 3) {
            retry = true;
        } else {
            dropOptimistic = ctx->audioOptimistic;
        }
        IOLockUnlock(ctx->stateLock);
        if (retry) {
            scheduleContextCall(ctx, ctx->audioPrimeCall, 2000);
        } else if (dropOptimistic && removeDefaultAudioControl) {
            IOAudioControl *vol = nullptr;
            IOAudioControl *mute = nullptr;
            IOService *eng = nullptr;
            IOLockLock(ctx->stateLock);
            if (ctx->audioOptimistic) {
                vol = ctx->audioVolumeControl;
                mute = ctx->audioMuteControl;
                eng = ctx->audioEngine;
                ctx->audioVolumeControl = nullptr;
                ctx->audioMuteControl = nullptr;
                ctx->audioEngine = nullptr;
                ctx->audioControlsReady = false;
                ctx->audioOptimistic = false;
                ctx->audioPendingVolumeValid = false;
                ctx->audioPendingMuteValid = false;
                ctx->audioBusy = false;
            }
            IOLockUnlock(ctx->stateLock);
            if (eng) {
                if (vol) removeDefaultAudioControl(eng, vol);
                if (mute) removeDefaultAudioControl(eng, mute);
                eng->removeProperty(kAudioOwner);
                setAudioDiag(eng, "optimistic-dropped");
                eng->release();
            }
            if (vol) vol->release();
            if (mute) mute->release();
        }
    }
    releaseContextLease(ctx, display);
}

void audioWriteWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    IOLockLock(ctx->stateLock);
    if (!ctx->cacheValid) {
        // Range/mute semantics are not known yet; keep pending values for the
        // prime worker to apply instead of writing with a guessed max.
        ctx->audioBusy = false;
        IOLockUnlock(ctx->stateLock);
        releaseContextLease(ctx, display);
        return;
    }
    ctx->audioBusy = true;
    const unsigned volume = ctx->audioPendingVolume;
    const bool volumeValid = ctx->audioPendingVolumeValid;
    ctx->audioPendingVolumeValid = false;
    const bool mute = ctx->audioPendingMute;
    const bool muteValid = ctx->audioPendingMuteValid;
    ctx->audioPendingMuteValid = false;
    const unsigned maxRaw = ctx->audioMax;
    const dhddc::MuteMode mode = ctx->audioMuteMode;
    const unsigned prevVolume = ctx->cacheValid ? ctx->cachedVolume : 50;
    const bool prevMute = ctx->cacheValid ? ctx->cachedMute : false;
    IOLockUnlock(ctx->stateLock);

    bool wroteVolume = false;
    if (volumeValid && isLeaseCurrent(ctx, gen)) {
        wroteVolume = ddcWrite(ctx, display, 0x62, static_cast<uint16_t>(dhddc::rawFromPercent(volume, maxRaw)));
        if (wroteVolume && isLeaseCurrent(ctx, gen)) {
            audioCacheWrite(ctx, volume, prevMute);
            saveAudioCap(ctx, maxRaw, mode, volume, prevMute);
        }
    }

    if (muteValid && (!volumeValid || wroteVolume) && isLeaseCurrent(ctx, gen)) {
        if (volumeValid) IOSleep(45);
        if (isLeaseCurrent(ctx, gen)) {
            const unsigned baseVolume = volumeValid ? volume : prevVolume;
            if (mode == dhddc::MuteMode::Binary01 || mode == dhddc::MuteMode::Mccs12) {
                if (ddcWrite(ctx, display, 0x8D, dhddc::encodeMuteRaw(mode, mute)) && isLeaseCurrent(ctx, gen)) {
                    audioCacheWrite(ctx, baseVolume, mute);
                    saveAudioCap(ctx, maxRaw, mode, baseVolume, mute);
                }
            } else {
                const unsigned targetPercent = mute ? 0 : baseVolume;
                if (ddcWrite(ctx, display, 0x62, static_cast<uint16_t>(dhddc::rawFromPercent(targetPercent, maxRaw))) &&
                    isLeaseCurrent(ctx, gen)) {
                    audioCacheWrite(ctx, baseVolume, mute);
                    saveAudioCap(ctx, maxRaw, mode, baseVolume, mute);
                }
            }
        }
    }

    const bool stillCurrent = isLeaseCurrent(ctx, gen);
    IOLockLock(ctx->stateLock);
    const bool more = stillCurrent && (ctx->audioPendingVolumeValid || ctx->audioPendingMuteValid);
    if (!more) ctx->audioBusy = false;
    IOLockUnlock(ctx->stateLock);

    if (more) {
        IOSleep(45);
        if (isLeaseCurrent(ctx, gen)) {
            scheduleContextCall(ctx, ctx->audioWriteCall);
        } else {
            IOLockLock(ctx->stateLock);
            ctx->audioBusy = false;
            IOLockUnlock(ctx->stateLock);
        }
    }
    releaseContextLease(ctx, display);
}

bool audioEngineMatched(void *, void *, IOService *service, IONotifier *) {
    if (!gAudioEnabled || !isDisplayAudioEngine(service)) return true;
    if (service->getProperty(kAudioOwner)) return true;
    if (gAudioScanCall) {
        IOLockLock(gManagerLock);
        gAudioScanAttempts = 0;
        IOLockUnlock(gManagerLock);
        thread_call_enter(gAudioScanCall);
    }
    return true;
}

bool audioEngineTerminated(void *, void *, IOService *service, IONotifier *) {
    if (!service) return true;
    if (DisplayContext *ctx = findContextByAudioEngine(service)) {
        resetAudioControls(ctx);
    }
    return true;
}

void audioScanWorker(thread_call_param_t, thread_call_param_t) {
    if (!gAudioEnabled) return;
    const bool done = scanAudioEngines();
    if (done) return;

    IOLockLock(gManagerLock);
    const bool retry = (++gAudioScanAttempts < 10);
    IOLockUnlock(gManagerLock);

    if (retry && gAudioScanCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(gAudioScanCall, deadline);
    }
}

void ioAudioLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    createVolumeControl = reinterpret_cast<CreateVolumeFn>(patcher.solveSymbol(id,
        "__ZN19IOAudioLevelControl19createVolumeControlEiiiiijPKcjj", address, size));
    createMuteControl = reinterpret_cast<CreateMuteFn>(patcher.solveSymbol(id,
        "__ZN20IOAudioToggleControl17createMuteControlEbjPKcjj", address, size));
    addDefaultAudioControl = reinterpret_cast<AddControlFn>(patcher.solveSymbol(id,
        "__ZN13IOAudioEngine22addDefaultAudioControlEP14IOAudioControl", address, size));
    removeDefaultAudioControl = reinterpret_cast<RemoveControlFn>(patcher.solveSymbol(id,
        "__ZN13IOAudioEngine25removeDefaultAudioControlEP14IOAudioControl", address, size));
    setValueChangeHandler = reinterpret_cast<SetHandlerFn>(patcher.solveSymbol(id,
        "__ZN14IOAudioControl21setValueChangeHandlerEPFiP8OSObjectPS_iiES1_", address, size));
    hardwareValueChanged = reinterpret_cast<HardwareChangedFn>(patcher.solveSymbol(id,
        "__ZN14IOAudioControl20hardwareValueChangedEP8OSObject", address, size));
    if (!createVolumeControl || !createMuteControl || !addDefaultAudioControl ||
        !removeDefaultAudioControl || !setValueChangeHandler) {
        IOLockLock(gManagerLock);
        gAudioSymbolsReady = false;
        IOLockUnlock(gManagerLock);
        IOLog("DisplayHelper: IOAudio symbol resolution failed\n");
        patcher.clearError();
        return;
    }
    IOLockLock(gManagerLock);
    gAudioSymbolsReady = true;
    gAudioScanAttempts = 0;
    IOLockUnlock(gManagerLock);

    KernelPatcher::RouteRequest req = {
        "__ZN13IOAudioEngine15registerServiceEj",
        audioRegisterServiceHook,
        gOrigAudioRegisterService
    };
    if (!patcher.routeMultiple(id, &req, 1, address, size)) {
        IOLog("DisplayHelper: IOAudioEngine::registerService hook unavailable (error=%u), using post-match path\n",
              static_cast<unsigned>(patcher.getError()));
        patcher.clearError();
    } else {
        IOLog("DisplayHelper: IOAudioEngine::registerService hook ready\n");
    }

    IOLog("DisplayHelper: IOAudio symbols ready\n");
    if (gAudioScanCall) thread_call_enter(gAudioScanCall);
}

}
