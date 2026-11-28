#include "DriverState.hpp"
#include "PreRegisterPolicy.hpp"

namespace dhdrv {

namespace {

const char *kBrightness = "brightness";
const char *kOwned = "DisplayHelperBrightness";
const char *kRangeOwner = "DisplayHelperBrightnessRange";

bool ownedRange(OSDictionary *range) {
    return range && range->getObject(kOwned) == kOSBooleanTrue;
}

bool hasForeignBrightness(IOService *display) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *existing = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool foreign = existing && !ownedRange(existing);
    if (property) property->release();
    return foreign;
}

bool canManageBrightness(IOService *display) {
    return gBrightnessEnabled && display && !display->isInactive() && !hasForeignBrightness(display);
}

bool setNumber(OSDictionary *dict, const char *key, unsigned value) {
    OSNumber *number = OSNumber::withNumber(value, 32);
    if (!number) return false;
    const bool ok = dict->setObject(key, number);
    number->release();
    return ok;
}

bool displayOwnsBrightness(IOService *display, OSDictionary *range) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *current = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = current && current == range && ownedRange(current);
    if (property) property->release();
    return ours;
}

bool hasOwnedBrightness(IOService *display) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *range = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = ownedRange(range);
    if (property) property->release();
    return ours;
}

void notifyBrightness(IOService *display) {
    if (!display) return;
    char key[16] = "brightness";
    display->messageClients(kIOMessageServicePropertyChange, key, sizeof(key));
}

void publishEDMMarker(IOService *display) {
    if (!display) return;
    OSObject *existing = display->copyProperty("IODisplayCapabilityString");
    if (existing) { existing->release(); return; }
    static const char text[] = "model(EDM)";
    OSData *data = OSData::withBytes(text, sizeof(text) - 1);
    if (data) {
        display->setProperty("IODisplayCapabilityString", data);
        data->release();
    }
}

bool publishBrightness(DisplayContext *ctx, IOService *display, unsigned value) {
    if (!ctx || !canManageBrightness(display)) return false;
    if (value > 100) value = 100;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *old = OSDynamicCast(OSDictionary, property);
    auto *existing = old ? OSDynamicCast(OSDictionary, old->getObject(kBrightness)) : nullptr;
    if (existing && !ownedRange(existing)) {
        if (property) property->release();
        return false;
    }
    OSDictionary *parameters = old ? OSDictionary::withDictionary(old) : OSDictionary::withCapacity(4);
    OSDictionary *range = OSDictionary::withCapacity(5);
    bool ok = parameters && range && setNumber(range, "min", 0) && setNumber(range, "max", 100) &&
              setNumber(range, "value", value) && range->setObject(kOwned, kOSBooleanTrue) &&
              parameters->setObject(kBrightness, range);
    if (ok) ok = display->setProperty(kRangeOwner, range);
    if (ok) ok = display->setProperty("IODisplayParameters", parameters);
    if (ok) publishEDMMarker(display);
    if (ok) notifyBrightness(display);
    if (range) range->release();
    if (parameters) parameters->release();
    if (property) property->release();
    if (ok && ctx->stateLock) {
        IOLockLock(ctx->stateLock);
        ctx->lastBrightness = value;
        IOLockUnlock(ctx->stateLock);
    }
    if (ok && gTrace) IOLog("DisplayHelper: published brightness=%u\n", value);
    return ok;
}

void markBrightnessStage(IOService *display, const char *stage) {
    if (!display || !stage) return;
    if (IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane)) {
        if (OSString *s = OSString::withCString(stage)) {
            parent->setProperty("DisplayHelperBrightnessInjectStage", s);
            s->release();
        }
        parent->release();
    }
}

void revokeOptimisticBrightness(DisplayContext *ctx, IOService *display) {
    if (!ctx || !display || display->isInactive()) return;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *old = OSDynamicCast(OSDictionary, property);
    auto *existing = old ? OSDynamicCast(OSDictionary, old->getObject(kBrightness)) : nullptr;
    if (old && ownedRange(existing)) {
        if (OSDictionary *parameters = OSDictionary::withDictionary(old)) {
            parameters->removeObject(kBrightness);
            display->setProperty("IODisplayParameters", parameters);
            parameters->release();
        }
        display->removeProperty(kRangeOwner);
    }
    if (property) property->release();

    if (OSObject *capObj = display->copyProperty("IODisplayCapabilityString")) {
        auto *capData = OSDynamicCast(OSData, capObj);
        static const char kEdm[] = "model(EDM)";
        if (capData && capData->getLength() == sizeof(kEdm) - 1 &&
            memcmp(capData->getBytesNoCopy(), kEdm, sizeof(kEdm) - 1) == 0) {
            display->removeProperty("IODisplayCapabilityString");
        }
        capObj->release();
    }

    if (ctx->stateLock) {
        IOLockLock(ctx->stateLock);
        ctx->brightnessOptimistic = false;
        ctx->pendingBrightnessValid = false;
        ctx->brightnessBusy = false;
        IOLockUnlock(ctx->stateLock);
    }
    notifyBrightness(display);
    markBrightnessStage(display, "optimistic-dropped");
}

bool updateBrightnessValue(DisplayContext *ctx, IOService *display, unsigned value) {
    if (!ctx || !display) return false;
    if (value > 100) value = 100;
    OSObject *property = display->copyProperty(kRangeOwner);
    auto *range = OSDynamicCast(OSDictionary, property);
    auto *number = range ? OSDynamicCast(OSNumber, range->getObject("value")) : nullptr;
    bool updated = false;
    if (number && ownedRange(range)) {
        number->setValue(value);
        updated = true;
    }
    if (property) property->release();
    if (!updated) return publishBrightness(ctx, display, value);
    if (ctx->stateLock) {
        IOLockLock(ctx->stateLock);
        ctx->lastBrightness = value;
        ctx->brightnessValueValid = true;
        IOLockUnlock(ctx->stateLock);
    }
    notifyBrightness(display);
    return true;
}

void publishPrimeDiag(DisplayContext *ctx, IOService *display) {
    if (!gTrace || !ctx || !display || display->isInactive() || !ctx->stateLock) return;
    IOLockLock(ctx->stateLock);
    const unsigned stage = ctx->ddcStage;
    const IOReturn status = ctx->ddcStatus;
    const unsigned bytes = ctx->ddcReplyBytes;
    const unsigned attempts = ctx->primeAttempts;
    const unsigned lockUs = ctx->ddcLockMaxUs;
    const ReadMode mode = ctx->ddcReadMode;
    IOLockUnlock(ctx->stateLock);

    IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane);
    IORegistryEntry *target = parent ? parent : display;
    if (OSNumber *n = OSNumber::withNumber(stage, 32)) { target->setProperty("DisplayHelperDdcStage", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned>(status), 32)) { target->setProperty("DisplayHelperDdcStatus", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(bytes, 32)) { target->setProperty("DisplayHelperDdcReplyBytes", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(attempts, 32)) { target->setProperty("DisplayHelperPrimeAttempts", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(lockUs, 32)) { target->setProperty("DisplayHelperDdcLockUs", n); n->release(); }
    const char *modeStr = mode == ReadMode::Split ? "split" : (mode == ReadMode::Fallback ? "fallback" : "none");
    if (OSString *s = OSString::withCString(modeStr)) { target->setProperty("DisplayHelperDdcReadMode", s); s->release(); }
    if (parent) parent->release();
}

void queueBrightness(DisplayContext *ctx, unsigned value) {
    if (!ctx) return;
    if (value > 100) value = 100;
    bool enter = false;
    IOLockLock(ctx->stateLock);
    const bool ready = ctx->hardwareReadOk || ctx->brightnessValueValid;
    if (!ready && ctx->brightnessOptimistic && value == dhstate::kOptimisticDefaultBrightness) {
        // Ignore system echo of the neutral placeholder before async prime finishes.
        IOLockUnlock(ctx->stateLock);
        return;
    }
    ctx->pendingBrightness = value;
    ctx->pendingBrightnessValid = true;
    // Do not write DDC before the real 0x10 range is known; primeBrightnessWorker
    // dispatches this pending user write once hardwareReadOk becomes true.
    enter = !ctx->brightnessBusy && ready;
    IOLockUnlock(ctx->stateLock);
    if (enter) scheduleContextCall(ctx, ctx->writeCall);
}

bool readRateAllowed(DisplayContext *ctx, UInt64 intervalNs) {
    const UInt64 ns = nowNs();
    IOLockLock(ctx->stateLock);
    const bool allowed = !ctx->lastReadAttemptNs ||
                         (ns > ctx->lastReadAttemptNs && ns - ctx->lastReadAttemptNs > intervalNs);
    if (allowed) ctx->lastReadAttemptNs = ns;
    IOLockUnlock(ctx->stateLock);
    return allowed;
}

bool modeReadCooldownPassed(DisplayContext *ctx) {
    const UInt64 ns = nowNs();
    IOLockLock(ctx->stateLock);
    const bool allowed = !ctx->lastAttachReadNs ||
                         (ns > ctx->lastAttachReadNs && ns - ctx->lastAttachReadNs >= dhstate::kModeCooldownNs);
    IOLockUnlock(ctx->stateLock);
    return allowed;
}

void publishDoUpdateCount(DisplayContext *ctx, IOService *display, unsigned count) {
    const UInt64 ns = nowNs();
    IOLockLock(ctx->stateLock);
    const bool allowed = !ctx->lastDiagPublishNs ||
                         (ns > ctx->lastDiagPublishNs && ns - ctx->lastDiagPublishNs >= 1000000000ULL);
    if (allowed) ctx->lastDiagPublishNs = ns;
    IOLockUnlock(ctx->stateLock);
    if (!allowed) return;
    OSNumber *number = OSNumber::withNumber(count, 32);
    if (!number) return;
    IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane);
    if (parent) {
        parent->setProperty("DisplayHelperDoUpdateCount", number);
        parent->release();
    } else {
        display->setProperty("DisplayHelperDoUpdateCount", number);
    }
    number->release();
}

} // namespace

void brightnessWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    IOLockLock(ctx->stateLock);
    if (!ctx->hardwareReadOk && !ctx->brightnessValueValid) {
        // Real 0x10 range is not known yet; keep pending value for primeBrightnessWorker.
        ctx->brightnessBusy = false;
        IOLockUnlock(ctx->stateLock);
        releaseContextLease(ctx, display);
        return;
    }
    ctx->brightnessBusy = true;
    const bool haveRequest = ctx->pendingBrightnessValid;
    const unsigned requested = ctx->pendingBrightness;
    const unsigned maxRaw = ctx->brightnessMax;
    const bool hadValid = ctx->brightnessValueValid;
    const unsigned prevVal = ctx->lastBrightness;
    ctx->pendingBrightnessValid = false;
    IOLockUnlock(ctx->stateLock);

    if (haveRequest && isLeaseCurrent(ctx, gen)) {
        if (dhstate::isRedundantEcho(hadValid, prevVal, requested, hasOwnedBrightness(display))) {
            if (gTrace) {
                char line[48];
                snprintf(line, sizeof(line), "[%us]Wecho=%u; ",
                         static_cast<unsigned>(nowNs() / 1000000000ULL), requested);
                diagAppend(ctx, display, line);
            }
        } else {
            const unsigned target = dhddc::rawFromPercent(requested, maxRaw);
            const bool wrote = ddcWrite(ctx, display, 0x10, static_cast<uint16_t>(target));
            if (wrote && isLeaseCurrent(ctx, gen)) {
                IOLockLock(ctx->stateLock);
                ctx->lastUserWriteNs = nowNs();
                IOLockUnlock(ctx->stateLock);
                saveBrightnessCap(ctx, maxRaw, requested);
                if (!updateBrightnessValue(ctx, display, requested)) {
                    publishBrightness(ctx, display, requested);
                }
            } else if (!wrote && gTrace && isLeaseCurrent(ctx, gen)) {
                char line[64];
                snprintf(line, sizeof(line), "[%us]Wfail=%u; ",
                         static_cast<unsigned>(nowNs() / 1000000000ULL), requested);
                diagAppend(ctx, display, line);
            }
        }
    }

    const bool stillCurrent = isLeaseCurrent(ctx, gen);
    IOLockLock(ctx->stateLock);
    const bool more = stillCurrent && ctx->pendingBrightnessValid;
    if (!more) ctx->brightnessBusy = false;
    IOLockUnlock(ctx->stateLock);

    if (more) {
        IOSleep(45);
        if (isLeaseCurrent(ctx, gen)) {
            scheduleContextCall(ctx, ctx->writeCall);
        } else {
            IOLockLock(ctx->stateLock);
            ctx->brightnessBusy = false;
            IOLockUnlock(ctx->stateLock);
        }
    }
    releaseContextLease(ctx, display);
}

void primeBrightnessWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    IOLockLock(ctx->stateLock);
    const bool forced = ctx->primeForce;
    ctx->primeForce = false;
    const bool valValid = ctx->brightnessValueValid;
    const bool alreadyRead = ctx->hardwareReadOk;
    const unsigned prevBrightness = ctx->lastBrightness;
    const UInt64 lastWrite = ctx->lastUserWriteNs;
    IOLockUnlock(ctx->stateLock);

    if (gTrace) {
        char line[64];
        snprintf(line, sizeof(line), "[%us]P v=%d f=%d; ",
                 static_cast<unsigned>(nowNs() / 1000000000ULL),
                 valValid ? 1 : 0, forced ? 1 : 0);
        diagAppend(ctx, display, line);
    }
    if ((alreadyRead && !forced) || !canManageBrightness(display)) {
        releaseContextLease(ctx, display);
        return;
    }
    if (dhstate::shouldSkipForcedReadAfterWrite(forced, alreadyRead, lastWrite, nowNs())) {
        if (gTrace) {
            char line[48];
            snprintf(line, sizeof(line), "[%us]PskipW; ",
                     static_cast<unsigned>(nowNs() / 1000000000ULL));
            diagAppend(ctx, display, line);
        }
        releaseContextLease(ctx, display);
        return;
    }

    uint16_t current = 0, maximum = 0;
    const bool readOk = ddcRead(ctx, display, 0x10, current, maximum) && maximum;
    if (!isLeaseCurrent(ctx, gen)) {
        releaseContextLease(ctx, display);
        return;
    }

    if (gTrace) {
        IOLockLock(ctx->stateLock);
        const unsigned st = ctx->ddcStage;
        const unsigned statusU = static_cast<unsigned>(ctx->ddcStatus);
        const unsigned rb = ctx->ddcReplyBytes;
        const unsigned us = ctx->ddcLockMaxUs;
        const unsigned md = static_cast<unsigned>(ctx->ddcReadMode);
        IOLockUnlock(ctx->stateLock);
        char line[128];
        snprintf(line, sizeof(line), "[%us]R ok=%d md=%u us=%u st=%u rc=0x%x rb=%u cur=%u max=%u; ",
                 static_cast<unsigned>(nowNs() / 1000000000ULL),
                 readOk ? 1 : 0, md, us, st, statusU, rb,
                 static_cast<unsigned>(current), static_cast<unsigned>(maximum));
        diagAppend(ctx, display, line);
    }

    if (readOk) {
        const unsigned pct = dhddc::percent(current, maximum);
        bool hasPendingWrite = false;
        IOLockLock(ctx->stateLock);
        ctx->brightnessMax = maximum;
        ctx->lastBrightness = pct;
        ctx->hardwareReadOk = true;
        ctx->brightnessValueValid = true;
        ctx->brightnessOptimistic = false;
        if (forced && alreadyRead) ctx->lastAttachReadNs = nowNs();
        hasPendingWrite = ctx->pendingBrightnessValid && ctx->pendingBrightness != pct;
        if (!hasPendingWrite) ctx->pendingBrightnessValid = false;
        IOLockUnlock(ctx->stateLock);
        saveBrightnessCap(ctx, maximum, pct);
        if (hasPendingWrite) {
            scheduleContextCall(ctx, ctx->writeCall);
        } else if (!hasOwnedBrightness(display) || !valValid || prevBrightness != pct) {
            updateBrightnessValue(ctx, display, pct);
        }
        publishPrimeDiag(ctx, display);
        releaseContextLease(ctx, display);
        return;
    }

    publishPrimeDiag(ctx, display);

    bool retry = false;
    uint64_t retryDelayMs = 5000;
    unsigned fallbackVal = 50;
    bool hadValue = false;
    bool wasOptimistic = false;
    IOLockLock(ctx->stateLock);
    if (!ctx->hardwareReadOk && ++ctx->primeAttempts < 6) {
        retry = true;
        retryDelayMs = 5000;
    } else if (forced && ++ctx->primeAttempts < 3) {
        ctx->primeForce = true;
        retry = true;
        retryDelayMs = 2000;
    }
    hadValue = ctx->brightnessValueValid;
    wasOptimistic = ctx->brightnessOptimistic;
    fallbackVal = ctx->brightnessValueValid ? ctx->lastBrightness : 50;
    IOLockUnlock(ctx->stateLock);

    if (retry) {
        scheduleContextCall(ctx, ctx->primeCall, retryDelayMs);
        releaseContextLease(ctx, display);
        return;
    }
    if (hadValue) {
        publishBrightness(ctx, display, fallbackVal);
    } else if (wasOptimistic) {
        revokeOptimisticBrightness(ctx, display);
    } else if (gTrace) {
        diagAppend(ctx, display, "G giveup; ");
    }
    releaseContextLease(ctx, display);
}

bool updateHook(IOService *self) {
    bool result = gOrigUpdate ? gOrigUpdate(self) : false;
    if (!gBrightnessEnabled || !self || self->isInactive()) return result;
    DisplayContext *ctx = findOrCreateContext(self);
    if (!ctx) return result;
    if (hasForeignBrightness(self)) return result;

    const bool preRegister = !(self->getState() & kIOServiceRegisteredState);

    if (gTrace) {
        IOLockLock(ctx->stateLock);
        const unsigned count = ++ctx->doUpdateCount;
        IOLockUnlock(ctx->stateLock);
        publishDoUpdateCount(ctx, self, count);
    }

    dhstate::DoUpdateInput in{};
    in.preRegister = preRegister;
    IOLockLock(ctx->stateLock);
    in.hardwareReadOk = ctx->hardwareReadOk;
    in.fallbackBrightness = ctx->brightnessValueValid ? ctx->lastBrightness : 50;
    IOLockUnlock(ctx->stateLock);

    in.hasOwnedBrightness = hasOwnedBrightness(self);
    dhcap::Record cap;
    if (!in.hardwareReadOk && !in.hasOwnedBrightness && lookupCapCache(ctx, cap) && cap.supportsBrightness) {
        in.capSupportsBrightness = true;
        in.capLastBrightness = cap.lastBrightness;
        in.capBrightnessMax = cap.brightnessMax;
    }
    if (preRegister && !in.hardwareReadOk && !in.hasOwnedBrightness && !in.capSupportsBrightness) {
        in.framebufferHasI2C = displayFramebufferHasI2C(self);
    }
    if (!in.hardwareReadOk && !in.hasOwnedBrightness && !in.capSupportsBrightness && !in.framebufferHasI2C) {
        in.initialRateAllowed = readRateAllowed(ctx, 5000000000ULL);
    }
    if (in.hardwareReadOk) {
        in.modeCooldownPassed = modeReadCooldownPassed(ctx);
    }

    const dhstate::DoUpdateAction act = dhstate::onDoUpdate(in);
    if (act.seedFromCap) {
        IOLockLock(ctx->stateLock);
        ctx->brightnessMax = in.capBrightnessMax;
        ctx->lastBrightness = in.capLastBrightness;
        ctx->brightnessValueValid = true;
        ctx->brightnessOptimistic = false;
        IOLockUnlock(ctx->stateLock);
    } else if (act.markOptimistic) {
        IOLockLock(ctx->stateLock);
        ctx->brightnessOptimistic = true;
        IOLockUnlock(ctx->stateLock);
    }
    if (act.publishBrightness) {
        if (publishBrightness(ctx, self, act.publishValue) && act.markPreRegister) {
            markBrightnessStage(self, act.markOptimistic ? "optimistic-pre-register" : "pre-register");
        }
    }
    if (act.schedulePrime) {
        if (in.hardwareReadOk && gTrace) {
            char line[48];
            snprintf(line, sizeof(line), "[%us]U; ",
                     static_cast<unsigned>(nowNs() / 1000000000ULL));
            diagAppend(ctx, self, line);
        }
        IOLockLock(ctx->stateLock);
        ctx->primeAttempts = 0;
        if (act.forceRead) ctx->primeForce = true;
        IOLockUnlock(ctx->stateLock);
        scheduleContextCall(ctx, ctx->primeCall, act.delayMs);
    }
    return result;
}

bool integerSetHook(IOService *self, OSDictionary *parameters, const OSSymbol *key, UInt32 value) {
    if (!key || !key->isEqualTo(kBrightness)) return gOrigIntSet ? gOrigIntSet(self, parameters, key, value) : false;
    OSObject *property = self->copyProperty("IODisplayParameters");
    auto *current = OSDynamicCast(OSDictionary, property);
    auto *range = current ? OSDynamicCast(OSDictionary, current->getObject(kBrightness)) : nullptr;
    auto *supplied = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = ownedRange(range) || ownedRange(supplied) || displayOwnsBrightness(self, supplied);
    if (property) property->release();
    if (!ours) return gOrigIntSet ? gOrigIntSet(self, parameters, key, value) : false;
    if (DisplayContext *ctx = findOrCreateContext(self)) {
        queueBrightness(ctx, value);
    }
    return true;
}

IOReturn propsHook(IOService *self, OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    OSDictionary *parameters = dict;
    if (dict) {
        if (auto *nested = OSDynamicCast(OSDictionary, dict->getObject("IODisplayParameters"))) parameters = nested;
    }
    if (parameters && parameters->getObject(kBrightness)) {
        OSObject *property = self->copyProperty("IODisplayParameters");
        auto *current = OSDynamicCast(OSDictionary, property);
        auto *range = current ? OSDynamicCast(OSDictionary, current->getObject(kBrightness)) : nullptr;
        auto *supplied = OSDynamicCast(OSDictionary, parameters->getObject(kBrightness));
        const bool ours = ownedRange(range) || ownedRange(supplied);
        if (property) property->release();
        if (ours) {
            OSObject *value = supplied ? supplied->getObject("value") : nullptr;
            auto *number = OSDynamicCast(OSNumber, value);
            if (!number) number = OSDynamicCast(OSNumber, parameters->getObject(kBrightness));
            if (number) {
                if (DisplayContext *ctx = findOrCreateContext(self)) {
                    queueBrightness(ctx, number->unsigned32BitValue());
                }
            }
            return kIOReturnSuccess;
        }
    }
    return gOrigProps ? gOrigProps(self, properties) : kIOReturnUnsupported;
}

void primeAllDisplays() {
    discoverExternalDisplays();
    DisplayContext *snap[kMaxDisplays] = {};
    const size_t n = snapshotActiveContexts(snap, kMaxDisplays);
    for (size_t i = 0; i < n; ++i) {
        IOService *display = nullptr;
        uint32_t gen = 0;
        if (acquireContextLease(snap[i], display, gen)) {
            if (canManageBrightness(display)) {
                IOLockLock(snap[i]->stateLock);
                snap[i]->primeAttempts = 0;
                IOLockUnlock(snap[i]->stateLock);
                scheduleContextCall(snap[i], snap[i]->primeCall);
            }
            releaseContextLease(snap[i], display);
        }
    }
}

bool ddcInterfaceMatched(void *, void *, IOService *service, IONotifier *) {
    if (!gBrightnessEnabled || !service) return true;
    if (!hasClass(service, "IOFramebufferI2CInterface")) return true;
    discoverExternalDisplays();
    DisplayContext *snap[kMaxDisplays] = {};
    const size_t n = snapshotActiveContexts(snap, kMaxDisplays);
    for (size_t i = 0; i < n; ++i) {
        IOService *display = nullptr;
        uint32_t gen = 0;
        if (!acquireContextLease(snap[i], display, gen)) continue;
        IOLockLock(snap[i]->stateLock);
        const bool hwReady = snap[i]->hardwareReadOk;
        IOLockUnlock(snap[i]->stateLock);
        if (!hwReady && canManageBrightness(display) && readRateAllowed(snap[i], 1000000000ULL)) {
            IOLockLock(snap[i]->stateLock);
            snap[i]->primeAttempts = 0;
            IOLockUnlock(snap[i]->stateLock);
            scheduleContextCall(snap[i], snap[i]->primeCall);
        }
        releaseContextLease(snap[i], display);
    }
    return true;
}

}
