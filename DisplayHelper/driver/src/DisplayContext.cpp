#include "DriverState.hpp"

namespace dhdrv {

UInt64 nowNs() {
    UInt64 now = 0;
    clock_get_uptime(&now);
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

bool hasClass(IORegistryEntry *entry, const char *name) {
    if (!entry) return false;
    for (const OSMetaClass *meta = entry->getMetaClass(); meta; meta = meta->getSuperClass()) {
        if (!strcmp(meta->getClassName(), name)) return true;
    }
    return false;
}

bool hasClassPrefix(IORegistryEntry *entry, const char *prefix) {
    if (!entry || !prefix) return false;
    const size_t len = strlen(prefix);
    for (const OSMetaClass *meta = entry->getMetaClass(); meta; meta = meta->getSuperClass()) {
        if (!strncmp(meta->getClassName(), prefix, len)) return true;
    }
    return false;
}

namespace {

dhtopo::EdidFingerprint readEdidFingerprint(IOService *display) {
    dhtopo::EdidFingerprint fp;
    if (!display || display->isInactive()) return fp;
    OSObject *property = display->copyProperty("IODisplayEDID");
    OSData *data = OSDynamicCast(OSData, property);
    if (data) fp = dhtopo::parseEdid(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    if (property) property->release();
    return fp;
}

DisplayContext *allocateContextSlot() {
    auto *ctx = static_cast<DisplayContext *>(IOMalloc(sizeof(DisplayContext)));
    if (!ctx) return nullptr;
    memset(ctx, 0, sizeof(DisplayContext));
    ctx->stateLock = IOLockAlloc();
    ctx->ddcLock = IOLockAlloc();
    ctx->diagLock = IOLockAlloc();
    ctx->writeCall = thread_call_allocate_with_priority(brightnessWorker, ctx, THREAD_CALL_PRIORITY_LOW);
    ctx->primeCall = thread_call_allocate_with_priority(primeBrightnessWorker, ctx, THREAD_CALL_PRIORITY_LOW);
    ctx->audioWriteCall = thread_call_allocate_with_priority(audioWriteWorker, ctx, THREAD_CALL_PRIORITY_LOW);
    ctx->audioPrimeCall = thread_call_allocate_with_priority(audioPrimeWorker, ctx, THREAD_CALL_PRIORITY_LOW);
    if (!ctx->stateLock || !ctx->ddcLock || !ctx->diagLock ||
        !ctx->writeCall || !ctx->primeCall || !ctx->audioWriteCall || !ctx->audioPrimeCall) {
        if (ctx->writeCall) thread_call_free(ctx->writeCall);
        if (ctx->primeCall) thread_call_free(ctx->primeCall);
        if (ctx->audioWriteCall) thread_call_free(ctx->audioWriteCall);
        if (ctx->audioPrimeCall) thread_call_free(ctx->audioPrimeCall);
        if (ctx->diagLock) IOLockFree(ctx->diagLock);
        if (ctx->stateLock) IOLockFree(ctx->stateLock);
        if (ctx->ddcLock) IOLockFree(ctx->ddcLock);
        IOFree(ctx, sizeof(DisplayContext));
        return nullptr;
    }
    return ctx;
}

void freeUnusedContextSlot(DisplayContext *ctx) {
    if (!ctx) return;
    if (ctx->writeCall) thread_call_free(ctx->writeCall);
    if (ctx->primeCall) thread_call_free(ctx->primeCall);
    if (ctx->audioWriteCall) thread_call_free(ctx->audioWriteCall);
    if (ctx->audioPrimeCall) thread_call_free(ctx->audioPrimeCall);
    if (ctx->diagLock) IOLockFree(ctx->diagLock);
    if (ctx->stateLock) IOLockFree(ctx->stateLock);
    if (ctx->ddcLock) IOLockFree(ctx->ddcLock);
    IOFree(ctx, sizeof(DisplayContext));
}

void resetContextState(DisplayContext *ctx, IOService *display, const dhtopo::EdidFingerprint &fp) {
    IOLockLock(ctx->ddcLock);
    if (ctx->iface) { ctx->iface->release(); ctx->iface = nullptr; }
    if (ctx->frame) { ctx->frame->release(); ctx->frame = nullptr; }
    ctx->ifaceVerified = false;
    ctx->lastBusProbeNs = 0;
    ctx->splitReadDisabled = false;
    IOLockUnlock(ctx->ddcLock);

    IOAudioControl *oldVol = nullptr;
    IOAudioControl *oldMute = nullptr;
    IOService *oldEng = nullptr;
    IOLockLock(ctx->stateLock);
    oldVol = ctx->audioVolumeControl; ctx->audioVolumeControl = nullptr;
    oldMute = ctx->audioMuteControl; ctx->audioMuteControl = nullptr;
    oldEng = ctx->audioEngine; ctx->audioEngine = nullptr;
    ctx->audioControlsReady = false;

    ctx->identity = dhtopo::DisplayIdentity{};
    ctx->identity.key = reinterpret_cast<uint64_t>(display);
    ctx->identity.edid = fp;

    ctx->brightnessMax = 100;
    ctx->lastBrightness = 0;
    ctx->brightnessValueValid = false;
    ctx->hardwareReadOk = false;
    ctx->brightnessOptimistic = false;
    ctx->primeAttempts = 0;
    ctx->primeForce = false;
    ctx->lastAttachReadNs = 0;
    ctx->lastReadAttemptNs = 0;
    ctx->lastUserWriteNs = 0;
    ctx->pendingBrightness = 0;
    ctx->pendingBrightnessValid = false;
    ctx->brightnessBusy = false;

    ctx->audioMax = 100;
    ctx->audioMuteMode = dhddc::MuteMode::Unknown;
    ctx->cachedVolume = 50;
    ctx->cachedMute = false;
    ctx->cacheValid = false;
    ctx->audioUnsupported = false;
    ctx->audioUnsupportedCount = 0;
    ctx->audioPendingVolume = 0;
    ctx->audioPendingVolumeValid = false;
    ctx->audioPendingMute = false;
    ctx->audioPendingMuteValid = false;
    ctx->audioBusy = false;
    ctx->audioPrimeAttempts = 0;
    ctx->audioOptimistic = false;

    ctx->doUpdateCount = 0;
    ctx->ddcStage = 6;
    ctx->ddcStatus = 0;
    ctx->ddcReplyBytes = 0;
    ctx->ddcLockMaxUs = 0;
    ctx->ddcReadMode = ReadMode::None;
    ctx->lastDiagPublishNs = 0;
    IOLockUnlock(ctx->stateLock);

    if (oldVol) oldVol->release();
    if (oldMute) oldMute->release();
    if (oldEng) oldEng->release();

    IOLockLock(ctx->diagLock);
    ctx->diagLog[0] = 0;
    ctx->diagLogLen = 0;
    IOLockUnlock(ctx->diagLock);
}

void readContextCapKeys(DisplayContext *ctx, dhtopo::EdidFingerprint &edid, dhcap::PortTag &port) {
    IOLockLock(ctx->stateLock);
    edid = ctx->identity.edid;
    port = dhcap::PortTag::fromIdentity(ctx->identity);
    IOLockUnlock(ctx->stateLock);
}

} // namespace

bool acquireContextLease(DisplayContext *ctx, IOService *&outDisplay, uint32_t &outGen) {
    outDisplay = nullptr;
    outGen = 0;
    if (!ctx || !gManagerLock) return false;
    IOLockLock(gManagerLock);
    if (ctx->active && ctx->display && !ctx->display->isInactive()) {
        ctx->inFlight++;
        outDisplay = ctx->display;
        outDisplay->retain();
        outGen = ctx->generation;
        IOLockUnlock(gManagerLock);
        return true;
    }
    IOLockUnlock(gManagerLock);
    return false;
}

bool isLeaseCurrent(DisplayContext *ctx, uint32_t gen) {
    if (!ctx || !gManagerLock) return false;
    IOLockLock(gManagerLock);
    const bool ok = ctx->active && ctx->generation == gen && ctx->display && !ctx->display->isInactive();
    IOLockUnlock(gManagerLock);
    return ok;
}

void releaseContextLease(DisplayContext *ctx, IOService *display) {
    if (display) display->release();
    if (!ctx || !gManagerLock) return;
    IOLockLock(gManagerLock);
    if (ctx->inFlight > 0) ctx->inFlight--;
    IOLockUnlock(gManagerLock);
}

void scheduleContextCall(DisplayContext *ctx, thread_call_t call, uint64_t delayMs) {
    if (!ctx || !call || !gManagerLock) return;
    IOLockLock(gManagerLock);
    const bool isActive = ctx->active;
    IOLockUnlock(gManagerLock);
    if (!isActive) return;

    if (delayMs > 0) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(delayMs), kMillisecondScale, &deadline);
        thread_call_enter_delayed(call, deadline);
    } else {
        thread_call_enter(call);
    }
}

void populateFrameIdentity(DisplayContext *ctx, IOService *frame) {
    if (!ctx || !frame || !ctx->stateLock) return;
    bool hasSelector = false;
    uint32_t selector = 0;
    if (OSObject *prop = frame->copyProperty("audio-selector")) {
        if (auto *data = OSDynamicCast(OSData, prop)) {
            hasSelector = dhtopo::parseAudioSelectorBytes(
                static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), selector);
        } else if (auto *str = OSDynamicCast(OSString, prop)) {
            const char *s = str->getCStringNoCopy();
            if (s) hasSelector = dhtopo::parseAudioSelectorBytes(
                reinterpret_cast<const uint8_t *>(s), str->getLength(), selector);
        }
        prop->release();
    }
    bool hasDepIdx = false;
    uint32_t depIdx = 0;
    if (OSObject *prop = frame->copyProperty("IOFBDependentIndex")) {
        if (auto *num = OSDynamicCast(OSNumber, prop)) {
            hasDepIdx = true;
            depIdx = num->unsigned32BitValue();
        }
        prop->release();
    }
    IOLockLock(ctx->stateLock);
    if (hasSelector) { ctx->identity.hasAudioSelector = true; ctx->identity.audioSelector = selector; }
    if (hasDepIdx) { ctx->identity.hasDependentIndex = true; ctx->identity.dependentIndex = depIdx; }
    IOLockUnlock(ctx->stateLock);
}

void refreshFrameIdentityFromDisplay(DisplayContext *ctx, IOService *display) {
    if (!ctx || !display || display->isInactive()) return;
    if (IORegistryEntry *conn = display->copyParentEntry(gIOServicePlane)) {
        if (hasClass(conn, "IODisplayConnect")) {
            if (IORegistryEntry *fb = conn->copyParentEntry(gIOServicePlane)) {
                if (auto *fbSvc = OSDynamicCast(IOService, fb)) {
                    if (hasClass(fbSvc, "IOFramebuffer")) populateFrameIdentity(ctx, fbSvc);
                }
                fb->release();
            }
        }
        conn->release();
    }
}

// Static capability check used only to decide whether the cold-boot EDM marker
// is meaningful. No DDC I/O: just look for an I2C interface under the framebuffer.
bool displayFramebufferHasI2C(IOService *display) {
    if (!display || display->isInactive()) return false;
    bool found = false;
    if (IORegistryEntry *conn = display->copyParentEntry(gIOServicePlane)) {
        if (hasClass(conn, "IODisplayConnect")) {
            if (IORegistryEntry *fb = conn->copyParentEntry(gIOServicePlane)) {
                if (auto *fbSvc = OSDynamicCast(IOService, fb)) {
                    if (OSIterator *it = fbSvc->getChildIterator(gIOServicePlane)) {
                        while (auto *obj = it->getNextObject()) {
                            auto *child = OSDynamicCast(IOService, obj);
                            if (child && !child->isInactive() && hasClass(child, "IOFramebufferI2CInterface")) {
                                found = true;
                                break;
                            }
                        }
                        it->release();
                    }
                }
                fb->release();
            }
        }
        conn->release();
    }
    return found;
}

bool lookupCapCache(DisplayContext *ctx, dhcap::Record &out, bool *outExactPort) {
    if (!ctx || !ctx->stateLock || !gManagerLock) return false;
    dhtopo::EdidFingerprint edid;
    dhcap::PortTag port;
    readContextCapKeys(ctx, edid, port);
    if (!edid.valid) return false;
    IOLockLock(gManagerLock);
    const bool hit = gCapCache.lookup(edid, port, out, outExactPort);
    IOLockUnlock(gManagerLock);
    return hit;
}

void saveBrightnessCap(DisplayContext *ctx, unsigned brightnessMax, unsigned lastBrightness) {
    if (!ctx || !ctx->stateLock || !gManagerLock) return;
    dhtopo::EdidFingerprint edid;
    dhcap::PortTag port;
    readContextCapKeys(ctx, edid, port);
    if (!edid.valid) return;
    IOLockLock(gManagerLock);
    gCapCache.saveBrightness(edid, port, brightnessMax, lastBrightness);
    IOLockUnlock(gManagerLock);
}

void saveAudioCap(DisplayContext *ctx, unsigned audioMax, dhddc::MuteMode mode,
                  unsigned lastVolume, bool lastMute) {
    if (!ctx || !ctx->stateLock || !gManagerLock) return;
    dhtopo::EdidFingerprint edid;
    dhcap::PortTag port;
    readContextCapKeys(ctx, edid, port);
    if (!edid.valid) return;
    IOLockLock(gManagerLock);
    gCapCache.saveAudio(edid, port, audioMax, mode, lastVolume, lastMute);
    IOLockUnlock(gManagerLock);
}

DisplayContext *findContextByDisplay(IOService *display) {
    if (!display || !gManagerLock) return nullptr;
    DisplayContext *found = nullptr;
    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (gContexts[i] && gContexts[i]->active && gContexts[i]->displayKey == display) {
            found = gContexts[i];
            break;
        }
    }
    IOLockUnlock(gManagerLock);
    return found;
}

DisplayContext *findContextByAudioEngine(IOService *engine) {
    if (!engine || !gManagerLock) return nullptr;
    DisplayContext *found = nullptr;
    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        DisplayContext *ctx = gContexts[i];
        if (!ctx || !ctx->active) continue;
        IOLockLock(ctx->stateLock);
        const bool match = ctx->audioEngine == engine;
        IOLockUnlock(ctx->stateLock);
        if (match) { found = ctx; break; }
    }
    IOLockUnlock(gManagerLock);
    return found;
}

DisplayContext *findOrCreateContext(IOService *display) {
    if (!display || !gManagerLock || display->isInactive()) return nullptr;
    if (DisplayContext *existing = findContextByDisplay(display)) return existing;

    if (strcmp(display->getMetaClass()->getClassName(), "AppleDisplay") != 0) return nullptr;
    dhtopo::EdidFingerprint fp = readEdidFingerprint(display);
    if (!fp.valid) return nullptr;

    DisplayContext *chosen = nullptr;
    int emptyIndex = -1;
    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (gContexts[i] && gContexts[i]->active && gContexts[i]->displayKey == display) {
            DisplayContext *existing = gContexts[i];
            IOLockUnlock(gManagerLock);
            return existing;
        }
        if (gContexts[i] && !gContexts[i]->active && gContexts[i]->inFlight == 0 && !chosen) {
            chosen = gContexts[i];
        } else if (!gContexts[i] && emptyIndex < 0) {
            emptyIndex = static_cast<int>(i);
        }
    }
    IOLockUnlock(gManagerLock);

    DisplayContext *fresh = nullptr;
    if (!chosen && emptyIndex >= 0) {
        fresh = allocateContextSlot();
        if (!fresh) return nullptr;
    }

    DisplayContext *result = nullptr;
    bool needInit = false;
    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (gContexts[i] && gContexts[i]->active && gContexts[i]->displayKey == display) {
            result = gContexts[i];
            break;
        }
    }
    if (!result) {
        for (size_t i = 0; i < kMaxDisplays; ++i) {
            if (gContexts[i] && !gContexts[i]->active && gContexts[i]->inFlight == 0) {
                result = gContexts[i];
                break;
            }
        }
        if (!result && fresh) {
            for (size_t i = 0; i < kMaxDisplays; ++i) {
                if (!gContexts[i]) {
                    gContexts[i] = fresh;
                    result = fresh;
                    fresh = nullptr;
                    break;
                }
            }
        }
        if (result) {
            result->active = true;
            result->generation++;
            result->displayKey = display;
            result->display = display;
            result->display->retain();
            result->inFlight++;
            needInit = true;
        }
    }
    IOLockUnlock(gManagerLock);

    if (fresh) freeUnusedContextSlot(fresh);

    if (needInit) {
        resetContextState(result, display, fp);
        refreshFrameIdentityFromDisplay(result, display);
        releaseContextLease(result, nullptr);
    }
    return result;
}

void deactivateContextByDisplay(IOService *display) {
    if (!display || !gManagerLock) return;
    DisplayContext *ctx = nullptr;
    IOService *oldDisplay = nullptr;

    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (gContexts[i] && gContexts[i]->active && gContexts[i]->displayKey == display) {
            ctx = gContexts[i];
            ctx->active = false;
            ctx->generation++;
            ctx->displayKey = nullptr;
            oldDisplay = ctx->display;
            ctx->display = nullptr;
            break;
        }
    }
    IOLockUnlock(gManagerLock);
    if (!ctx) return;

    if (ctx->writeCall) thread_call_cancel(ctx->writeCall);
    if (ctx->primeCall) thread_call_cancel(ctx->primeCall);
    if (ctx->audioWriteCall) thread_call_cancel(ctx->audioWriteCall);
    if (ctx->audioPrimeCall) thread_call_cancel(ctx->audioPrimeCall);

    IOLockLock(ctx->ddcLock);
    if (ctx->iface) { ctx->iface->release(); ctx->iface = nullptr; }
    if (ctx->frame) { ctx->frame->release(); ctx->frame = nullptr; }
    ctx->ifaceVerified = false;
    IOLockUnlock(ctx->ddcLock);

    resetAudioControls(ctx);
    if (oldDisplay) oldDisplay->release();
}

size_t snapshotActiveContexts(DisplayContext **out, size_t maxOut) {
    if (!out || !maxOut || !gManagerLock) return 0;
    size_t count = 0;
    IOLockLock(gManagerLock);
    for (size_t i = 0; i < kMaxDisplays && count < maxOut; ++i) {
        if (gContexts[i] && gContexts[i]->active) {
            out[count++] = gContexts[i];
        }
    }
    IOLockUnlock(gManagerLock);
    return count;
}

void discoverExternalDisplays() {
    OSDictionary *matching = IOService::serviceMatching("AppleDisplay");
    if (!matching) return;
    OSIterator *iterator = IOService::getMatchingServices(matching);
    matching->release();
    if (!iterator) return;
    while (auto *object = iterator->getNextObject()) {
        auto *service = OSDynamicCast(IOService, object);
        if (service && !service->isInactive()) {
            (void)findOrCreateContext(service);
        }
    }
    iterator->release();
}

void diagAppend(DisplayContext *ctx, IOService *targetNode, const char *text) {
    if (!gTrace || !ctx || !text || !ctx->diagLock) return;
    const size_t cap = sizeof(ctx->diagLog) - 1;
    size_t addLen = strlen(text);
    if (addLen == 0) return;
    if (addLen > cap) {
        text += (addLen - cap);
        addLen = cap;
    }

    char snapshot[sizeof(ctx->diagLog)];
    IOLockLock(ctx->diagLock);
    if (ctx->diagLogLen + addLen > cap) {
        const size_t overflow = (ctx->diagLogLen + addLen) - cap;
        if (overflow < ctx->diagLogLen) {
            memmove(ctx->diagLog, ctx->diagLog + overflow, ctx->diagLogLen - overflow);
            ctx->diagLogLen -= static_cast<unsigned>(overflow);
        } else {
            ctx->diagLogLen = 0;
        }
    }
    memcpy(ctx->diagLog + ctx->diagLogLen, text, addLen);
    ctx->diagLogLen += static_cast<unsigned>(addLen);
    ctx->diagLog[ctx->diagLogLen] = 0;
    memcpy(snapshot, ctx->diagLog, ctx->diagLogLen + 1);
    IOLockUnlock(ctx->diagLock);

    if (!targetNode || targetNode->isInactive()) return;
    OSString *log = OSString::withCString(snapshot);
    if (!log) return;
    IORegistryEntry *parent = targetNode->copyParentEntry(gIOServicePlane);
    if (parent) { parent->setProperty("DisplayHelperDiagLog", log); parent->release(); }
    else targetNode->setProperty("DisplayHelperDiagLog", log);
    log->release();
}

bool displayTerminated(void *, void *, IOService *service, IONotifier *) {
    if (!service) return true;
    deactivateContextByDisplay(service);
    return true;
}

}
