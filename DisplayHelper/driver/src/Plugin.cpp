#include <Headers/kern_api.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/audio/IOAudioControl.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioTypes.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "CapabilityCache.hpp"
#include "DDCProtocol.hpp"
#include "Safety.hpp"
#include "TopologyMatcher.hpp"

static_assert(sizeof(IOI2CRequest) == 124 && alignof(IOI2CRequest) == 4,
              "Unexpected IOI2CRequest layout");

namespace {

constexpr size_t kMaxDisplays = 8;

using StartIO = IOReturn (*)(IOService *, IOI2CRequest *);
using FrameGate = void (*)(IOService *);
using UpdateFn = bool (*)(IOService *);
using PropsFn = IOReturn (*)(IOService *, OSObject *);
using IntSetFn = bool (*)(IOService *, OSDictionary *, const OSSymbol *, UInt32);
using RegisterServiceFn = void (*)(IOService *, IOOptionBits);

enum class ReadMode : uint8_t {
    None = 0,
    Split = 1,
    Fallback = 2,
};

// DisplayContext slots are allocated once and reused across hotplug cycles
// rather than freed while a thread_call worker might still be unwinding.
struct DisplayContext {
    // Lifecycle managed under managerLock.
    bool active = false;
    uint32_t generation = 0;
    uint32_t inFlight = 0;
    IOService *displayKey = nullptr;
    IOService *display = nullptr; // Retained while active (protected by managerLock)

    // Per-display locks (strict order: managerLock -> stateLock; never hold
    // managerLock/stateLock/diagLock while acquiring ddcLock, sleeping, or doing I/O).
    IOLock *stateLock = nullptr;
    IOLock *ddcLock = nullptr;
    IOLock *diagLock = nullptr;

    thread_call_t writeCall = nullptr;
    thread_call_t primeCall = nullptr;
    thread_call_t audioWriteCall = nullptr;
    thread_call_t audioPrimeCall = nullptr;

    // Endpoints (protected by ddcLock).
    IOService *frame = nullptr;
    IOService *iface = nullptr;
    bool ifaceVerified = false;
    UInt64 lastBusProbeNs = 0;
    bool splitReadDisabled = false;

    // Topology identity (protected by stateLock).
    dhtopo::DisplayIdentity identity;

    // Brightness state (protected by stateLock).
    unsigned brightnessMax = 100;
    unsigned lastBrightness = 0;
    bool brightnessValueValid = false;
    bool hardwareReadOk = false;
    unsigned primeAttempts = 0;
    bool primeForce = false;
    UInt64 lastAttachReadNs = 0;
    UInt64 lastReadAttemptNs = 0;
    UInt64 lastUserWriteNs = 0;

    unsigned pendingBrightness = 0;
    bool pendingBrightnessValid = false;
    bool brightnessBusy = false;

    // Audio state (protected by stateLock).
    unsigned audioMax = 100;
    dhddc::MuteMode audioMuteMode = dhddc::MuteMode::Unknown;
    unsigned cachedVolume = 50;
    bool cachedMute = false;
    bool cacheValid = false;

    unsigned audioPendingVolume = 0;
    bool audioPendingVolumeValid = false;
    bool audioPendingMute = false;
    bool audioPendingMuteValid = false;
    bool audioBusy = false;
    unsigned audioPrimeAttempts = 0;

    IOService *audioEngine = nullptr;
    IOAudioControl *audioVolumeControl = nullptr;
    IOAudioControl *audioMuteControl = nullptr;
    bool audioControlsReady = false;

    // Diagnostics (ddc* protected by stateLock; diagLog protected by diagLock).
    unsigned doUpdateCount = 0;
    unsigned ddcStage = 6;
    IOReturn ddcStatus = 0;
    unsigned ddcReplyBytes = 0;
    unsigned ddcLockMaxUs = 0;
    ReadMode ddcReadMode = ReadMode::None;
    UInt64 lastDiagPublishNs = 0;

    char diagLog[1024] = {};
    unsigned diagLogLen = 0;
};

StartIO startIO = nullptr;
FrameGate fbLock = nullptr;
FrameGate fbUnlock = nullptr;
UpdateFn origUpdate = nullptr;
PropsFn origProps = nullptr;
IntSetFn origIntSet = nullptr;
RegisterServiceFn origAudioRegisterService = nullptr;

bool trace = false;
bool brightnessEnabled = true;
bool audioEnabled = true;

IOLock *managerLock = nullptr;
DisplayContext *contexts[kMaxDisplays] = {};
dhcap::Cache<16> capCache;
bool audioSymbolsReady = false;
unsigned audioScanAttempts = 0;

thread_call_t audioScanCall = nullptr;
IONotifier *i2cPublishNotifier = nullptr;
IONotifier *i2cMatchedNotifier = nullptr;
IONotifier *displayTerminatedNotifier = nullptr;
IONotifier *audioMatchedNotifier = nullptr;
IONotifier *audioTerminatedNotifier = nullptr;

// Resolve IOAudioFamily entry points at runtime.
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

const char *igPaths[] = {"/System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily"};
KernelPatcher::KextInfo igKext = {"com.apple.iokit.IOGraphicsFamily", igPaths, 1, {true}, {}, 0};

const char *ioAudioPaths[] = {"/System/Library/Extensions/IOAudioFamily.kext/IOAudioFamily"};
KernelPatcher::KextInfo ioAudioKext = {"com.apple.iokit.IOAudioFamily", ioAudioPaths, 1, {true}, {}, 0};

const char *kBrightness = "brightness";
const char *kOwned = "DisplayHelperBrightness";
const char *kRangeOwner = "DisplayHelperBrightnessRange";
const char *kAudioOwner = "DisplayHelperAudioControls";

static const char *const kEngineClasses[] = {
    "AppleGFXHDAEngineOutputDP",
    "AppleGFXHDAEngineOutputHDMI",
    "AppleHDAEngineOutputDP",
    "AppleHDAEngineOutputHDMI",
};

// Forward declarations.
void brightnessWorker(thread_call_param_t param0, thread_call_param_t);
void primeBrightnessWorker(thread_call_param_t param0, thread_call_param_t);
void audioWriteWorker(thread_call_param_t param0, thread_call_param_t);
void audioPrimeWorker(thread_call_param_t param0, thread_call_param_t);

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

bool isDisplayAudioEngine(IOService *service) {
    if (!service || service->isInactive()) return false;
    for (const char *cls : kEngineClasses) {
        if (hasClass(service, cls)) return true;
    }
    return false;
}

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

dhtopo::EdidFingerprint readEdidFingerprint(IOService *display) {
    dhtopo::EdidFingerprint fp;
    if (!display || display->isInactive()) return fp;
    OSObject *property = display->copyProperty("IODisplayEDID");
    OSData *data = OSDynamicCast(OSData, property);
    if (data) fp = dhtopo::parseEdid(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    if (property) property->release();
    return fp;
}

bool canManageBrightnessForKnownDisplay(IOService *display) {
    return brightnessEnabled && display && !display->isInactive() && !hasForeignBrightness(display);
}

// Acquire an in-flight lease on ctx along with a retained IOService* display and generation.
bool acquireContextLease(DisplayContext *ctx, IOService *&outDisplay, uint32_t &outGen) {
    outDisplay = nullptr;
    outGen = 0;
    if (!ctx || !managerLock) return false;
    IOLockLock(managerLock);
    if (ctx->active && ctx->display && !ctx->display->isInactive()) {
        ctx->inFlight++;
        outDisplay = ctx->display;
        outDisplay->retain();
        outGen = ctx->generation;
        IOLockUnlock(managerLock);
        return true;
    }
    IOLockUnlock(managerLock);
    return false;
}

void releaseContextLease(DisplayContext *ctx, IOService *display) {
    if (display) display->release();
    if (!ctx || !managerLock) return;
    IOLockLock(managerLock);
    if (ctx->inFlight > 0) ctx->inFlight--;
    IOLockUnlock(managerLock);
}

void scheduleContextCall(DisplayContext *ctx, thread_call_t call, uint64_t delayMs = 0) {
    if (!ctx || !call || !managerLock) return;
    IOLockLock(managerLock);
    const bool isActive = ctx->active;
    IOLockUnlock(managerLock);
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
    ctx->audioPendingVolume = 0;
    ctx->audioPendingVolumeValid = false;
    ctx->audioPendingMute = false;
    ctx->audioPendingMuteValid = false;
    ctx->audioBusy = false;
    ctx->audioPrimeAttempts = 0;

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

bool lookupCapCache(const dhtopo::EdidFingerprint &edid, dhcap::Record &out) {
    if (!managerLock || !edid.valid) return false;
    IOLockLock(managerLock);
    const bool hit = capCache.lookup(edid, out);
    IOLockUnlock(managerLock);
    return hit;
}

void saveBrightnessCap(DisplayContext *ctx, unsigned brightnessMax, unsigned lastBrightness) {
    if (!ctx || !ctx->stateLock || !managerLock) return;
    IOLockLock(ctx->stateLock);
    const dhtopo::EdidFingerprint edid = ctx->identity.edid;
    IOLockUnlock(ctx->stateLock);
    if (!edid.valid) return;
    IOLockLock(managerLock);
    capCache.saveBrightness(edid, brightnessMax, lastBrightness);
    IOLockUnlock(managerLock);
}

void saveAudioCap(DisplayContext *ctx, unsigned audioMax, dhddc::MuteMode mode,
                  unsigned lastVolume, bool lastMute) {
    if (!ctx || !ctx->stateLock || !managerLock) return;
    IOLockLock(ctx->stateLock);
    const dhtopo::EdidFingerprint edid = ctx->identity.edid;
    IOLockUnlock(ctx->stateLock);
    if (!edid.valid) return;
    IOLockLock(managerLock);
    capCache.saveAudio(edid, audioMax, mode, lastVolume, lastMute);
    IOLockUnlock(managerLock);
}

DisplayContext *findContextByDisplay(IOService *display) {
    if (!display || !managerLock) return nullptr;
    DisplayContext *found = nullptr;
    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (contexts[i] && contexts[i]->active && contexts[i]->displayKey == display) {
            found = contexts[i];
            break;
        }
    }
    IOLockUnlock(managerLock);
    return found;
}

DisplayContext *findContextByAudioEngine(IOService *engine) {
    if (!engine || !managerLock) return nullptr;
    DisplayContext *found = nullptr;
    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        DisplayContext *ctx = contexts[i];
        if (!ctx || !ctx->active) continue;
        IOLockLock(ctx->stateLock);
        const bool match = ctx->audioEngine == engine;
        IOLockUnlock(ctx->stateLock);
        if (match) { found = ctx; break; }
    }
    IOLockUnlock(managerLock);
    return found;
}

DisplayContext *findOrCreateContext(IOService *display) {
    if (!display || !managerLock || display->isInactive()) return nullptr;
    // Fast path: already tracked -> skip EDID re-copy and checksum.
    if (DisplayContext *existing = findContextByDisplay(display)) return existing;

    if (strcmp(display->getMetaClass()->getClassName(), "AppleDisplay") != 0) return nullptr;
    dhtopo::EdidFingerprint fp = readEdidFingerprint(display);
    if (!fp.valid) return nullptr;

    // Look for an idle inactive slot to reuse, or allocate a fresh slot.
    DisplayContext *chosen = nullptr;
    int emptyIndex = -1;
    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (contexts[i] && contexts[i]->active && contexts[i]->displayKey == display) {
            DisplayContext *existing = contexts[i];
            IOLockUnlock(managerLock);
            return existing;
        }
        if (contexts[i] && !contexts[i]->active && contexts[i]->inFlight == 0 && !chosen) {
            chosen = contexts[i];
        } else if (!contexts[i] && emptyIndex < 0) {
            emptyIndex = static_cast<int>(i);
        }
    }
    IOLockUnlock(managerLock);

    DisplayContext *fresh = nullptr;
    if (!chosen && emptyIndex >= 0) {
        fresh = allocateContextSlot();
        if (!fresh) return nullptr;
    }

    DisplayContext *result = nullptr;
    bool needInit = false;
    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (contexts[i] && contexts[i]->active && contexts[i]->displayKey == display) {
            result = contexts[i];
            break;
        }
    }
    if (!result) {
        // Re-check for an idle reusable slot first.
        for (size_t i = 0; i < kMaxDisplays; ++i) {
            if (contexts[i] && !contexts[i]->active && contexts[i]->inFlight == 0) {
                result = contexts[i];
                break;
            }
        }
        if (!result && fresh) {
            for (size_t i = 0; i < kMaxDisplays; ++i) {
                if (!contexts[i]) {
                    contexts[i] = fresh;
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
            // Reserve an in-flight lease while initializing state so no concurrent
            // termination/reuse races with resetContextState.
            result->inFlight++;
            needInit = true;
        }
    }
    IOLockUnlock(managerLock);

    if (fresh) {
        thread_call_free(fresh->writeCall);
        thread_call_free(fresh->primeCall);
        thread_call_free(fresh->audioWriteCall);
        thread_call_free(fresh->audioPrimeCall);
        IOLockFree(fresh->diagLock);
        IOLockFree(fresh->stateLock);
        IOLockFree(fresh->ddcLock);
        IOFree(fresh, sizeof(DisplayContext));
    }

    if (needInit) {
        resetContextState(result, display, fp);
        refreshFrameIdentityFromDisplay(result, display);
        releaseContextLease(result, nullptr);
    }
    return result;
}

void resetAudioControls(DisplayContext *ctx);
void diagAppend(DisplayContext *ctx, IOService *targetNode, const char *text);

void deactivateContextByDisplay(IOService *display) {
    if (!display || !managerLock) return;
    DisplayContext *ctx = nullptr;
    IOService *oldDisplay = nullptr;

    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays; ++i) {
        if (contexts[i] && contexts[i]->active && contexts[i]->displayKey == display) {
            ctx = contexts[i];
            ctx->active = false;
            ctx->generation++;
            ctx->displayKey = nullptr;
            oldDisplay = ctx->display;
            ctx->display = nullptr;
            break;
        }
    }
    IOLockUnlock(managerLock);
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
    if (!out || !maxOut || !managerLock) return 0;
    size_t count = 0;
    IOLockLock(managerLock);
    for (size_t i = 0; i < kMaxDisplays && count < maxOut; ++i) {
        if (contexts[i] && contexts[i]->active) {
            out[count++] = contexts[i];
        }
    }
    IOLockUnlock(managerLock);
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

class FrameGuard {
    IOService *frame;
    bool locked = false;
public:
    explicit FrameGuard(IOService *f) : frame(f) {
        if (frame && fbLock && fbUnlock) {
            fbLock(frame);
            locked = true;
        }
    }
    ~FrameGuard() {
        if (locked) fbUnlock(frame);
    }
    bool valid() const { return locked; }
};

void recordDdcDiag(DisplayContext *ctx, unsigned stage, IOReturn status,
                   unsigned replyBytes, unsigned lockUs, ReadMode mode) {
    if (!ctx || !ctx->stateLock) return;
    IOLockLock(ctx->stateLock);
    ctx->ddcStage = stage;
    ctx->ddcStatus = status;
    ctx->ddcReplyBytes = replyBytes;
    if (lockUs > 0) ctx->ddcLockMaxUs = lockUs;
    if (mode != ReadMode::None) ctx->ddcReadMode = mode;
    IOLockUnlock(ctx->stateLock);
}

bool ddcReadSplitOnIfaceLocked(IOService *frame, IOService *iface, uint8_t code,
                               uint16_t &current, uint16_t &maximum,
                               unsigned &outStage, IOReturn &outStatus, unsigned &outReplyBytes,
                               unsigned &outMaxLockUs, bool &unsupported) {
    unsupported = false;
    uint8_t send[5];
    dhddc::getPacket(code, send);

    IOI2CRequest sendReq = {};
    sendReq.sendAddress = 0x6e;
    sendReq.sendTransactionType = kIOI2CSimpleTransactionType;
    sendReq.replyTransactionType = kIOI2CNoTransactionType;
    sendReq.sendBuffer = reinterpret_cast<vm_address_t>(send);
    sendReq.sendBytes = sizeof(send);

    IOReturn status1 = kIOReturnError;
    unsigned lockUs1 = 0;
    {
        FrameGuard guard(frame);
        if (!guard.valid()) { outStage = 7; return false; }
        const UInt64 t0 = nowNs();
        status1 = startIO(iface, &sendReq);
        lockUs1 = static_cast<unsigned>((nowNs() - t0) / 1000ULL);
    }
    outMaxLockUs = lockUs1;
    outStatus = status1;
    outReplyBytes = 0;

    if (status1 == kIOReturnUnsupported || sendReq.result == kIOReturnUnsupported) {
        unsupported = true;
        outStage = 3;
        return false;
    }
    if (status1 != kIOReturnSuccess) { outStage = 3; return false; }
    if (sendReq.result != kIOReturnSuccess) { outStatus = sendReq.result; outStage = 4; return false; }

    // Wait 40ms for monitor DDC reply WITHOUT holding fbLock.
    IOSleep(40);

    uint8_t reply[11] = {0};
    IOI2CRequest recvReq = {};
    recvReq.sendTransactionType = kIOI2CNoTransactionType;
    recvReq.replyAddress = 0x6f;
    recvReq.replySubAddress = 0x51;
    recvReq.replyTransactionType = kIOI2CSimpleTransactionType;
    recvReq.replyBuffer = reinterpret_cast<vm_address_t>(reply);
    recvReq.replyBytes = sizeof(reply);
    recvReq.minReplyDelay = 0;

    IOReturn status2 = kIOReturnError;
    unsigned lockUs2 = 0;
    {
        FrameGuard guard(frame);
        if (!guard.valid()) { outStage = 7; return false; }
        const UInt64 t2 = nowNs();
        status2 = startIO(iface, &recvReq);
        lockUs2 = static_cast<unsigned>((nowNs() - t2) / 1000ULL);
    }
    if (lockUs2 > outMaxLockUs) outMaxLockUs = lockUs2;
    outStatus = status2;
    outReplyBytes = recvReq.replyBytes;

    if (status2 == kIOReturnUnsupported || recvReq.result == kIOReturnUnsupported) {
        unsupported = true;
        outStage = 3;
        return false;
    }
    if (status2 != kIOReturnSuccess) { outStage = 3; return false; }
    if (recvReq.result != kIOReturnSuccess) { outStatus = recvReq.result; outStage = 4; return false; }

    auto value = dhddc::decode(reply, recvReq.replyBytes, code);
    if (!value.valid) { outStage = 5; return false; }
    current = value.current;
    maximum = value.maximum;
    outStage = 0;
    return true;
}

bool ddcReadCombinedOnIfaceLocked(IOService *frame, IOService *iface, uint8_t code,
                                  uint16_t &current, uint16_t &maximum,
                                  unsigned &outStage, IOReturn &outStatus, unsigned &outReplyBytes,
                                  unsigned &outLockUs) {
    uint8_t send[5];
    uint8_t reply[11] = {0};
    dhddc::getPacket(code, send);
    IOI2CRequest request = {};
    request.sendAddress = 0x6e;
    request.replyAddress = 0x6f;
    request.replySubAddress = 0x51;
    request.sendTransactionType = kIOI2CSimpleTransactionType;
    request.replyTransactionType = kIOI2CSimpleTransactionType;
    request.sendBuffer = reinterpret_cast<vm_address_t>(send);
    request.sendBytes = sizeof(send);
    request.replyBuffer = reinterpret_cast<vm_address_t>(reply);
    request.replyBytes = sizeof(reply);
    clock_interval_to_absolutetime_interval(40, 1000000, &request.minReplyDelay);

    IOReturn status = kIOReturnError;
    {
        FrameGuard guard(frame);
        if (!guard.valid()) { outStage = 7; return false; }
        const UInt64 t0 = nowNs();
        status = startIO(iface, &request);
        outLockUs = static_cast<unsigned>((nowNs() - t0) / 1000ULL);
    }
    outStatus = status;
    outReplyBytes = request.replyBytes;

    if (status != kIOReturnSuccess) { outStage = 3; return false; }
    if (request.result != kIOReturnSuccess) { outStatus = request.result; outStage = 4; return false; }

    auto value = dhddc::decode(reply, request.replyBytes, code);
    if (!value.valid) { outStage = 5; return false; }
    current = value.current;
    maximum = value.maximum;
    outStage = 0;
    return true;
}

// Only fall back to the 46ms combined transaction when startIO explicitly reports
// kIOReturnUnsupported for split transactions; transient decode/NACK errors fail fast.
bool ddcReadOnIfaceLocked(DisplayContext *ctx, IOService *frame, IOService *iface, uint8_t code,
                          uint16_t &current, uint16_t &maximum,
                          unsigned &stage, IOReturn &status, unsigned &replyBytes,
                          unsigned &lockUs, ReadMode &mode) {
    if (!ctx->splitReadDisabled) {
        bool unsupported = false;
        if (ddcReadSplitOnIfaceLocked(frame, iface, code, current, maximum,
                                      stage, status, replyBytes, lockUs, unsupported)) {
            mode = ReadMode::Split;
            return true;
        }
        if (!unsupported) return false;
        ctx->splitReadDisabled = true;
        IOSleep(45);
    }
    if (ddcReadCombinedOnIfaceLocked(frame, iface, code, current, maximum,
                                     stage, status, replyBytes, lockUs)) {
        mode = ReadMode::Fallback;
        return true;
    }
    return false;
}

// Caller must hold ctx->ddcLock and pass a retained active display.
// Rate-limits multi-bus probing to once per 30s so slider drags never re-probe all buses.
bool refreshEndpointLocked(DisplayContext *ctx, IOService *display, uint8_t probeVcp = 0x10) {
    if (!ctx || !display || display->isInactive()) return false;
    if (ctx->frame && !ctx->frame->isInactive() && ctx->iface && !ctx->iface->isInactive() && ctx->ifaceVerified) {
        return true;
    }

    if (!ctx->frame || ctx->frame->isInactive()) {
        if (ctx->iface) { ctx->iface->release(); ctx->iface = nullptr; }
        if (ctx->frame) { ctx->frame->release(); ctx->frame = nullptr; }
        ctx->ifaceVerified = false;
        ctx->lastBusProbeNs = 0;

        IORegistryEntry *connection = display->copyParentEntry(gIOServicePlane);
        if (!connection || !hasClass(connection, "IODisplayConnect")) {
            if (connection) connection->release();
            return false;
        }
        IORegistryEntry *frameEntry = connection->copyParentEntry(gIOServicePlane);
        connection->release();
        if (!frameEntry || !hasClass(frameEntry, "IOFramebuffer")) {
            if (frameEntry) frameEntry->release();
            return false;
        }
        auto *frameSvc = OSDynamicCast(IOService, frameEntry);
        if (!frameSvc) { frameEntry->release(); return false; }
        ctx->frame = frameSvc;
        populateFrameIdentity(ctx, frameSvc);
    }

    const UInt64 ns = nowNs();
    if (ctx->iface && !ctx->iface->isInactive()) {
        if (ctx->ifaceVerified) return true;
        if (ctx->lastBusProbeNs && ns > ctx->lastBusProbeNs &&
            ns - ctx->lastBusProbeNs < 30000000000ULL) {
            return true;
        }
    }

    constexpr size_t kMaxI2C = 8;
    IOService *candidates[kMaxI2C] = {};
    size_t count = 0;
    if (OSIterator *it = ctx->frame->getChildIterator(gIOServicePlane)) {
        while (auto *obj = it->getNextObject()) {
            auto *cand = OSDynamicCast(IOService, obj);
            if (cand && !cand->isInactive() && hasClass(cand, "IOFramebufferI2CInterface") && count < kMaxI2C) {
                cand->retain();
                candidates[count++] = cand;
            }
        }
        it->release();
    }
    if (count == 0) return false;

    IOService *chosen = nullptr;
    bool verified = false;
    if (count == 1) {
        chosen = candidates[0];
        chosen->retain();
        verified = true;
    } else if (startIO && fbLock && fbUnlock) {
        ctx->lastBusProbeNs = ns;
        for (size_t i = 0; i < count; ++i) {
            uint16_t cur = 0, maxVal = 0;
            unsigned st = 0, rb = 0, us = 0;
            IOReturn rc = kIOReturnSuccess;
            ReadMode md = ReadMode::None;
            if (ddcReadOnIfaceLocked(ctx, ctx->frame, candidates[i], probeVcp,
                                     cur, maxVal, st, rc, rb, us, md) && maxVal > 0) {
                chosen = candidates[i];
                chosen->retain();
                verified = true;
                break;
            }
            if (i + 1 < count) IOSleep(20);
        }
        if (!chosen) {
            chosen = candidates[0];
            chosen->retain();
            verified = false;
        }
    }

    for (size_t i = 0; i < count; ++i) candidates[i]->release();
    if (!chosen) return false;

    if (ctx->iface) ctx->iface->release();
    ctx->iface = chosen;
    ctx->ifaceVerified = verified;
    return true;
}

bool ddcRead(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t &current, uint16_t &maximum) {
    if (!ctx || !display || !startIO || !fbLock || !fbUnlock || !ctx->ddcLock) {
        recordDdcDiag(ctx, 1, kIOReturnNotReady, 0, 0, ReadMode::None);
        return false;
    }
    IOLockLock(ctx->ddcLock);
    bool ok = false;
    unsigned stage = 2;
    IOReturn status = kIOReturnSuccess;
    unsigned replyBytes = 0;
    unsigned lockUs = 0;
    ReadMode mode = ReadMode::None;

    if (refreshEndpointLocked(ctx, display, code)) {
        ok = ddcReadOnIfaceLocked(ctx, ctx->frame, ctx->iface, code, current, maximum,
                                  stage, status, replyBytes, lockUs, mode);
        if (ok) ctx->ifaceVerified = true;
    }
    IOLockUnlock(ctx->ddcLock);
    recordDdcDiag(ctx, stage, status, replyBytes, lockUs, mode);
    if (trace) IOLog("DisplayHelper: ddc get 0x%02x ok=%d mode=%u lockUs=%u\n",
                     code, ok, static_cast<unsigned>(mode), lockUs);
    return ok;
}

bool ddcWrite(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t value) {
    if (!ctx || !display || !startIO || !fbLock || !fbUnlock || !ctx->ddcLock) return false;
    IOLockLock(ctx->ddcLock);
    bool ok = false;
    if (refreshEndpointLocked(ctx, display, code)) {
        uint8_t packet[7];
        dhddc::setPacket(code, value, packet);
        IOI2CRequest request = {};
        request.sendAddress = 0x6e;
        request.sendTransactionType = kIOI2CSimpleTransactionType;
        request.replyTransactionType = kIOI2CNoTransactionType;
        request.sendBuffer = reinterpret_cast<vm_address_t>(packet);
        request.sendBytes = sizeof(packet);
        FrameGuard guard(ctx->frame);
        if (guard.valid()) {
            IOReturn status = startIO(ctx->iface, &request);
            ok = status == kIOReturnSuccess && request.result == kIOReturnSuccess;
            if (ok) ctx->ifaceVerified = true;
        }
    }
    IOLockUnlock(ctx->ddcLock);
    if (trace) IOLog("DisplayHelper: ddc set 0x%02x=%u ok=%d\n", code, value, ok);
    return ok;
}

bool setNumber(OSDictionary *dict, const char *key, unsigned value) {
    OSNumber *number = OSNumber::withNumber(value, 32);
    if (!number) return false;
    bool ok = dict->setObject(key, number);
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
    if (!ctx || !canManageBrightnessForKnownDisplay(display)) return false;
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
    if (ok && trace) IOLog("DisplayHelper: published brightness=%u\n", value);
    return ok;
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

bool hasOwnedBrightness(IOService *display) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *range = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = ownedRange(range);
    if (property) property->release();
    return ours;
}

// Sliding-window diagnostic log: keeps the most recent 1023 bytes so hotplug and
// re-read events are never lost even in long-running sessions.
void diagAppend(DisplayContext *ctx, IOService *targetNode, const char *text) {
    if (!trace || !ctx || !text || !ctx->diagLock) return;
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

void publishPrimeDiag(DisplayContext *ctx, IOService *display) {
    if (!trace || !ctx || !display || display->isInactive() || !ctx->stateLock) return;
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

void brightnessWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    IOLockLock(ctx->stateLock);
    ctx->brightnessBusy = true;
    const bool haveRequest = ctx->pendingBrightnessValid;
    const unsigned requested = ctx->pendingBrightness;
    const unsigned maxRaw = ctx->brightnessMax;
    const bool hadValid = ctx->brightnessValueValid;
    const unsigned prevVal = ctx->lastBrightness;
    ctx->pendingBrightnessValid = false;
    IOLockUnlock(ctx->stateLock);

    if (haveRequest) {
        // Ignore redundant echoes (e.g. CoreBrightness re-sending the initial value
        // on login) so they neither clobber a freshly switched HDR profile nor cancel
        // the debounced post-mode-change hardware re-read.
        if (hadValid && requested == prevVal && hasOwnedBrightness(display)) {
            if (trace) {
                char line[48];
                snprintf(line, sizeof(line), "[%us]Wecho=%u; ",
                         static_cast<unsigned>(nowNs() / 1000000000ULL), requested);
                diagAppend(ctx, display, line);
            }
        } else {
            const unsigned target = dhddc::rawFromPercent(requested, maxRaw);
            const bool wrote = ddcWrite(ctx, display, 0x10, static_cast<uint16_t>(target));
            if (wrote) {
                IOLockLock(ctx->stateLock);
                ctx->lastUserWriteNs = nowNs();
                IOLockUnlock(ctx->stateLock);
                saveBrightnessCap(ctx, maxRaw, requested);
                if (!updateBrightnessValue(ctx, display, requested)) {
                    publishBrightness(ctx, display, requested);
                }
            } else if (trace) {
                char line[64];
                snprintf(line, sizeof(line), "[%us]Wfail=%u; ",
                         static_cast<unsigned>(nowNs() / 1000000000ULL), requested);
                diagAppend(ctx, display, line);
            }
        }
    }

    IOLockLock(ctx->stateLock);
    const bool more = ctx->pendingBrightnessValid;
    if (!more) ctx->brightnessBusy = false;
    IOLockUnlock(ctx->stateLock);

    if (more) {
        IOSleep(45);
        scheduleContextCall(ctx, ctx->writeCall);
    }
    releaseContextLease(ctx, display);
}

void queueBrightness(DisplayContext *ctx, unsigned value) {
    if (!ctx) return;
    if (value > 100) value = 100;
    bool enter = false;
    IOLockLock(ctx->stateLock);
    ctx->pendingBrightness = value;
    ctx->pendingBrightnessValid = true;
    enter = !ctx->brightnessBusy;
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
                         (ns > ctx->lastAttachReadNs && ns - ctx->lastAttachReadNs >= 5000000000ULL);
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

    if (trace) {
        char line[64];
        snprintf(line, sizeof(line), "[%us]P v=%d f=%d; ",
                 static_cast<unsigned>(nowNs() / 1000000000ULL),
                 valValid ? 1 : 0, forced ? 1 : 0);
        diagAppend(ctx, display, line);
    }
    if ((alreadyRead && !forced) || !canManageBrightnessForKnownDisplay(display)) {
        releaseContextLease(ctx, display);
        return;
    }
    // If the user just dragged the slider while a debounced mode-change read was
    // pending, don't clobber the user's fresh brightness write.
    if (forced && alreadyRead && lastWrite) {
        const UInt64 ns = nowNs();
        if (ns > lastWrite && ns - lastWrite < 2000000000ULL) {
            if (trace) {
                char line[48];
                snprintf(line, sizeof(line), "[%us]PskipW; ",
                         static_cast<unsigned>(nowNs() / 1000000000ULL));
                diagAppend(ctx, display, line);
            }
            releaseContextLease(ctx, display);
            return;
        }
    }

    uint16_t current = 0, maximum = 0;
    const bool readOk = ddcRead(ctx, display, 0x10, current, maximum) && maximum;

    if (trace) {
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
        IOLockLock(ctx->stateLock);
        ctx->brightnessMax = maximum;
        ctx->hardwareReadOk = true;
        ctx->brightnessValueValid = true;
        if (forced && alreadyRead) ctx->lastAttachReadNs = nowNs();
        IOLockUnlock(ctx->stateLock);
        saveBrightnessCap(ctx, maximum, pct);
        // Update OSNumber in-place (falling back to publishBrightness on first attach)
        // so CoreBrightness refreshes live slider values after SDR<->HDR or wake changes.
        if (!hasOwnedBrightness(display) || !valValid || prevBrightness != pct) {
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
    IOLockLock(ctx->stateLock);
    if (!ctx->hardwareReadOk && ++ctx->primeAttempts < 6) {
        retry = true;
        retryDelayMs = 5000;
    } else if (forced && ++ctx->primeAttempts < 3) {
        // Slower monitors may still be switching SDR<->HDR profiles at 2.5s;
        // retry up to 2 more times (at +2s, +4s) and stop immediately on success.
        ctx->primeForce = true;
        retry = true;
        retryDelayMs = 2000;
    }
    hadValue = ctx->brightnessValueValid;
    fallbackVal = ctx->brightnessValueValid ? ctx->lastBrightness : 50;
    IOLockUnlock(ctx->stateLock);

    if (retry) {
        scheduleContextCall(ctx, ctx->primeCall, retryDelayMs);
        releaseContextLease(ctx, display);
        return;
    }
    if (hadValue) {
        publishBrightness(ctx, display, fallbackVal);
    } else if (trace) {
        diagAppend(ctx, display, "G giveup; ");
    }
    releaseContextLease(ctx, display);
}

bool updateHook(IOService *self) {
    bool result = origUpdate ? origUpdate(self) : false;
    if (!brightnessEnabled || !self || self->isInactive()) return result;
    DisplayContext *ctx = findOrCreateContext(self);
    if (!ctx) return result;
    if (hasForeignBrightness(self)) return result;

    if (trace) {
        IOLockLock(ctx->stateLock);
        const unsigned count = ++ctx->doUpdateCount;
        IOLockUnlock(ctx->stateLock);
        publishDoUpdateCount(ctx, self, count);
    }

    IOLockLock(ctx->stateLock);
    const bool hwReady = ctx->hardwareReadOk;
    const unsigned fallbackVal = ctx->brightnessValueValid ? ctx->lastBrightness : 50;
    const dhtopo::EdidFingerprint edid = ctx->identity.edid;
    IOLockUnlock(ctx->stateLock);

    if (!hwReady) {
        // M4 hotplug fast path: if this display's EDID previously proved DDC brightness
        // support, synchronously publish brightness + model(EDM) inside doUpdate() BEFORE
        // AppleDisplay::start() calls registerService() so corebrightnessd sees it on first scan.
        if (hasOwnedBrightness(self)) {
            // Already pre-registered during this hotplug; keep debouncing 2.5s until
            // the display finishes switching SDR -> HDR instead of reading immediately at 0ms.
            IOLockLock(ctx->stateLock);
            ctx->primeAttempts = 0;
            ctx->primeForce = true;
            IOLockUnlock(ctx->stateLock);
            scheduleContextCall(ctx, ctx->primeCall, 2500);
            return result;
        }
        dhcap::Record cap;
        if (lookupCapCache(edid, cap) && cap.supportsBrightness) {
            IOLockLock(ctx->stateLock);
            ctx->brightnessMax = cap.brightnessMax;
            ctx->lastBrightness = cap.lastBrightness;
            ctx->brightnessValueValid = true;
            ctx->primeAttempts = 0;
            ctx->primeForce = true;
            IOLockUnlock(ctx->stateLock);
            if (publishBrightness(ctx, self, cap.lastBrightness)) {
                if (IORegistryEntry *parent = self->copyParentEntry(gIOServicePlane)) {
                    if (OSString *s = OSString::withCString("pre-register")) {
                        parent->setProperty("DisplayHelperBrightnessInjectStage", s);
                        s->release();
                    }
                    parent->release();
                }
            }
            scheduleContextCall(ctx, ctx->primeCall, 2500);
            return result;
        }
        if (readRateAllowed(ctx, 5000000000ULL)) {
            IOLockLock(ctx->stateLock);
            ctx->primeAttempts = 0;
            IOLockUnlock(ctx->stateLock);
            scheduleContextCall(ctx, ctx->primeCall);
        }
        return result;
    }
    if (!hasOwnedBrightness(self)) {
        publishBrightness(ctx, self, fallbackVal);
    }
    // doUpdate fires on display mode / SDR<->HDR transitions and wake.
    // Debounce 2.5s after the last doUpdate (with 5s post-read cooldown) so the
    // monitor finishes switching profiles (e.g. SDR 40 -> HDR 70) before we re-read.
    if (modeReadCooldownPassed(ctx)) {
        if (trace) {
            char line[48];
            snprintf(line, sizeof(line), "[%us]U; ",
                     static_cast<unsigned>(nowNs() / 1000000000ULL));
            diagAppend(ctx, self, line);
        }
        IOLockLock(ctx->stateLock);
        ctx->primeAttempts = 0;
        ctx->primeForce = true;
        IOLockUnlock(ctx->stateLock);
        scheduleContextCall(ctx, ctx->primeCall, 2500);
    }
    return result;
}

bool integerSetHook(IOService *self, OSDictionary *parameters, const OSSymbol *key, UInt32 value) {
    if (!key || !key->isEqualTo(kBrightness)) return origIntSet ? origIntSet(self, parameters, key, value) : false;
    OSObject *property = self->copyProperty("IODisplayParameters");
    auto *current = OSDynamicCast(OSDictionary, property);
    auto *range = current ? OSDynamicCast(OSDictionary, current->getObject(kBrightness)) : nullptr;
    auto *supplied = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = ownedRange(range) || ownedRange(supplied) || displayOwnsBrightness(self, supplied);
    if (property) property->release();
    if (!ours) return origIntSet ? origIntSet(self, parameters, key, value) : false;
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
    return origProps ? origProps(self, properties) : kIOReturnUnsupported;
}

void primeAllDisplays() {
    discoverExternalDisplays();
    DisplayContext *snap[kMaxDisplays] = {};
    const size_t n = snapshotActiveContexts(snap, kMaxDisplays);
    for (size_t i = 0; i < n; ++i) {
        IOService *display = nullptr;
        uint32_t gen = 0;
        if (acquireContextLease(snap[i], display, gen)) {
            if (canManageBrightnessForKnownDisplay(display)) {
                IOLockLock(snap[i]->stateLock);
                snap[i]->primeAttempts = 0;
                IOLockUnlock(snap[i]->stateLock);
                scheduleContextCall(snap[i], snap[i]->primeCall);
            }
            releaseContextLease(snap[i], display);
        }
    }
}

void igLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    if (id != igKext.loadIndex) return;
    startIO = reinterpret_cast<StartIO>(patcher.solveSymbol(id, "__ZN25IOFramebufferI2CInterface7startIOEP12IOI2CRequest", address, size));
    fbLock = reinterpret_cast<FrameGate>(patcher.solveSymbol(id, "__ZN13IOFramebuffer6fbLockEv", address, size));
    fbUnlock = reinterpret_cast<FrameGate>(patcher.solveSymbol(id, "__ZN13IOFramebuffer8fbUnlockEv", address, size));
    if (!startIO || !fbLock || !fbUnlock) {
        IOLog("DisplayHelper: IOGraphics symbols unavailable\n");
        patcher.clearError();
        return;
    }
    if (!brightnessEnabled) {
        IOLog("DisplayHelper: IOGraphics DDC symbols ready (brightness disabled)\n");
        return;
    }
    KernelPatcher::RouteRequest requests[] = {
        {"__ZN9IODisplay12doIntegerSetEP12OSDictionaryPK8OSSymbolj", integerSetHook, origIntSet},
        {"__ZN9IODisplay13setPropertiesEP8OSObject", propsHook, origProps},
        {"__ZN9IODisplay8doUpdateEv", updateHook, origUpdate},
    };
    if (!patcher.routeMultiple(id, requests, 3, address, size)) {
        IOLog("DisplayHelper: IODisplay routing failed error=%u\n", static_cast<unsigned>(patcher.getError()));
        patcher.clearError();
        return;
    }
    primeAllDisplays();
    IOLog("DisplayHelper: IOGraphics hooks ready\n");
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

bool primeAudioState(DisplayContext *ctx, IOService *display) {
    if (!audioEnabled || !ctx || !display) return false;
    uint16_t volume = 0, volumeMax = 0, mute = 0, muteMax = 0;
    if (!ddcRead(ctx, display, 0x62, volume, volumeMax) || !volumeMax) return false;
    IOSleep(45);
    const bool muteReadOk = ddcRead(ctx, display, 0x8D, mute, muteMax);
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
    IOLockUnlock(ctx->stateLock);
    saveAudioCap(ctx, volumeMax, mode, volPct, muted);
    return true;
}

void audioPushToSystem(DisplayContext *ctx, unsigned volume, bool mute);

void audioPrimeWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    if (primeAudioState(ctx, display)) {
        unsigned vol = 50;
        bool mute = false, valid = false;
        audioCacheRead(ctx, vol, mute, valid);
        if (valid) audioPushToSystem(ctx, vol, mute);
        releaseContextLease(ctx, display);
        return;
    }

    bool retry = false;
    IOLockLock(ctx->stateLock);
    if (++ctx->audioPrimeAttempts < 3) retry = true;
    IOLockUnlock(ctx->stateLock);
    if (retry) {
        scheduleContextCall(ctx, ctx->audioPrimeCall, 2000);
    }
    releaseContextLease(ctx, display);
}

void audioWriteWorker(thread_call_param_t param0, thread_call_param_t) {
    auto *ctx = static_cast<DisplayContext *>(param0);
    IOService *display = nullptr;
    uint32_t gen = 0;
    if (!acquireContextLease(ctx, display, gen)) return;

    IOLockLock(ctx->stateLock);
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
    if (volumeValid) {
        // Keep volume (0x62) and mute (0x8D) decoupled 1:1 with CoreAudio's two
        // independent controls so hardware mute never diverges from OS mute toggle.
        wroteVolume = ddcWrite(ctx, display, 0x62, static_cast<uint16_t>(dhddc::rawFromPercent(volume, maxRaw)));
        if (wroteVolume) {
            audioCacheWrite(ctx, volume, prevMute);
            saveAudioCap(ctx, maxRaw, mode, volume, prevMute);
        }
    }

    if (muteValid && (!volumeValid || wroteVolume)) {
        if (volumeValid) IOSleep(45);
        const unsigned baseVolume = volumeValid ? volume : prevVolume;
        if (mode == dhddc::MuteMode::Binary01 || mode == dhddc::MuteMode::Mccs12) {
            if (ddcWrite(ctx, display, 0x8D, dhddc::encodeMuteRaw(mode, mute))) {
                audioCacheWrite(ctx, baseVolume, mute);
                saveAudioCap(ctx, maxRaw, mode, baseVolume, mute);
            }
        } else {
            const unsigned targetPercent = mute ? 0 : baseVolume;
            if (ddcWrite(ctx, display, 0x62, static_cast<uint16_t>(dhddc::rawFromPercent(targetPercent, maxRaw)))) {
                audioCacheWrite(ctx, baseVolume, mute);
                saveAudioCap(ctx, maxRaw, mode, baseVolume, mute);
            }
        }
    }

    IOLockLock(ctx->stateLock);
    const bool more = ctx->audioPendingVolumeValid || ctx->audioPendingMuteValid;
    if (!more) ctx->audioBusy = false;
    IOLockUnlock(ctx->stateLock);

    if (more) {
        IOSleep(45);
        scheduleContextCall(ctx, ctx->audioWriteCall);
    }
    releaseContextLease(ctx, display);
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
    enter = !ctx->audioBusy;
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
    enter = !ctx->audioBusy;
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
    ctx->cacheValid = false;
    IOLockUnlock(ctx->stateLock);

    if (oldVol) oldVol->release();
    if (oldMute) oldMute->release();
    if (oldEngine) oldEngine->release();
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

bool installAudioControls(DisplayContext *ctx, IOService *display, IOService *service,
                          dhtopo::MatchTier tier, bool preRegister = false) {
    if (!audioEnabled || !ctx || !display || !isDisplayAudioEngine(service)) return false;
    if (service->getProperty(kAudioOwner)) return true;
    if (hasForeignAudioControl(service)) {
        setAudioDiag(service, "native-present");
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
        if (primeAudioState(ctx, display)) {
            audioCacheRead(ctx, volume, mute, valid);
        }
    }
    // FR-1.4: Only inject audio controls when the display proves VCP 0x62 support.
    // Never create a dead volume slider on displays without DDC volume capability.
    if (!valid) {
        if (!preRegister) setAudioDiag(service, "no-ddc-volume");
        return false;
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
    if (trace) {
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

// M4 hotplug fast path: runs synchronously inside IOAudioEngine::registerService()
// BEFORE super::registerService() notifies coreaudiod. Does zero I2C and zero fbLock.
void tryPreRegisterAudio(IOService *engine) {
    if (!audioEnabled || !managerLock || !isDisplayAudioEngine(engine)) return;
    if (engine->getProperty(kAudioOwner) || hasForeignAudioControl(engine)) return;

    IOLockLock(managerLock);
    const bool ready = audioSymbolsReady;
    IOLockUnlock(managerLock);
    if (!ready) return;

    discoverExternalDisplays();

    DisplayContext *snap[kMaxDisplays] = {};
    const size_t dispCount = snapshotActiveContexts(snap, kMaxDisplays);
    if (dispCount == 0) return;

    IOService *dispObjs[kMaxDisplays] = {};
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
        validDispCount++;
    }

    if (validDispCount > 0) {
        dhtopo::AudioEngineIdentity engId = readAudioEngineIdentity(engine);
        // Count at least 1 eligible engine (this engine itself, not yet registered).
        size_t eligibleCount = 1;
        for (const char *cls : kEngineClasses) {
            OSDictionary *matching = IOService::serviceMatching(cls);
            if (!matching) continue;
            OSIterator *it = IOService::getMatchingServices(matching);
            matching->release();
            if (!it) continue;
            while (auto *obj = it->getNextObject()) {
                auto *svc = OSDynamicCast(IOService, obj);
                if (svc && svc != engine && isDisplayAudioEngine(svc) &&
                    (!hasForeignAudioControl(svc) || svc->getProperty(kAudioOwner))) {
                    eligibleCount++;
                }
            }
            it->release();
        }

        dhtopo::MatchResult match = dhtopo::matchAudioEngine(engId, dispIds, validDispCount, eligibleCount);
        if (match.displayIndex >= 0 && static_cast<size_t>(match.displayIndex) < validDispCount) {
            const size_t idx = static_cast<size_t>(match.displayIndex);
            DisplayContext *targetCtx = leasedCtx[idx];
            dhcap::Record cap;
            if (lookupCapCache(dispIds[idx].edid, cap) && cap.supportsAudio) {
                IOLockLock(targetCtx->stateLock);
                targetCtx->audioMax = cap.audioMax;
                targetCtx->audioMuteMode = cap.muteMode;
                targetCtx->cachedVolume = cap.lastVolume;
                targetCtx->cachedMute = cap.lastMute;
                targetCtx->cacheValid = true;
                targetCtx->audioPrimeAttempts = 0;
                IOLockUnlock(targetCtx->stateLock);

                if (installAudioControls(targetCtx, dispObjs[idx], engine, match.tier, /*preRegister=*/true)) {
                    // Asynchronously split-read real hardware volume/mute after monitor wakes.
                    scheduleContextCall(targetCtx, targetCtx->audioPrimeCall, 2500);
                }
            }
        }
    }

    for (size_t i = 0; i < validDispCount; ++i) releaseContextLease(leasedCtx[i], dispObjs[i]);
}

void audioRegisterServiceHook(IOService *self, IOOptionBits options) {
    tryPreRegisterAudio(self);
    if (origAudioRegisterService) origAudioRegisterService(self, options);
}

bool scanAudioEngines() {
    IOLockLock(managerLock);
    const bool ready = audioSymbolsReady;
    IOLockUnlock(managerLock);
    if (!audioEnabled || !ready) return false;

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
            if (!installAudioControls(leasedCtx[idx], dispObjs[idx], eng, match.tier)) allResolved = false;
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

bool ddcInterfaceMatched(void *, void *, IOService *service, IONotifier *) {
    if (!brightnessEnabled || !service) return true;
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
        if (!hwReady && canManageBrightnessForKnownDisplay(display) && readRateAllowed(snap[i], 1000000000ULL)) {
            IOLockLock(snap[i]->stateLock);
            snap[i]->primeAttempts = 0;
            IOLockUnlock(snap[i]->stateLock);
            scheduleContextCall(snap[i], snap[i]->primeCall);
        }
        releaseContextLease(snap[i], display);
    }
    return true;
}

bool displayTerminated(void *, void *, IOService *service, IONotifier *) {
    if (!service) return true;
    deactivateContextByDisplay(service);
    return true;
}

bool audioEngineMatched(void *, void *, IOService *service, IONotifier *) {
    if (!audioEnabled || !isDisplayAudioEngine(service)) return true;
    if (service->getProperty(kAudioOwner)) return true;
    if (audioScanCall) {
        IOLockLock(managerLock);
        audioScanAttempts = 0;
        IOLockUnlock(managerLock);
        thread_call_enter(audioScanCall);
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
    if (!audioEnabled) return;
    const bool done = scanAudioEngines();
    if (done) return;

    IOLockLock(managerLock);
    const bool retry = (++audioScanAttempts < 10);
    IOLockUnlock(managerLock);

    if (retry && audioScanCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(audioScanCall, deadline);
    }
}

void ioAudioLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    if (id != ioAudioKext.loadIndex) return;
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
        IOLockLock(managerLock);
        audioSymbolsReady = false;
        IOLockUnlock(managerLock);
        IOLog("DisplayHelper: IOAudio symbol resolution failed\n");
        patcher.clearError();
        return;
    }
    IOLockLock(managerLock);
    audioSymbolsReady = true;
    audioScanAttempts = 0;
    IOLockUnlock(managerLock);

    // M4: Route IOAudioEngine::registerService to inject cached controls before coreaudiod
    // enumerates a hotplugged engine. Fail-safe: falls back cleanly to matched notification.
    KernelPatcher::RouteRequest req = {
        "__ZN13IOAudioEngine15registerServiceEj",
        audioRegisterServiceHook,
        origAudioRegisterService
    };
    if (!patcher.routeMultiple(id, &req, 1, address, size)) {
        IOLog("DisplayHelper: IOAudioEngine::registerService hook unavailable (error=%u), using post-match path\n",
              static_cast<unsigned>(patcher.getError()));
        patcher.clearError();
    } else {
        IOLog("DisplayHelper: IOAudioEngine::registerService hook ready\n");
    }

    IOLog("DisplayHelper: IOAudio symbols ready\n");
    if (audioScanCall) thread_call_enter(audioScanCall);
}

void releaseInitResources() {
    if (i2cPublishNotifier) { i2cPublishNotifier->remove(); i2cPublishNotifier = nullptr; }
    if (i2cMatchedNotifier) { i2cMatchedNotifier->remove(); i2cMatchedNotifier = nullptr; }
    if (displayTerminatedNotifier) { displayTerminatedNotifier->remove(); displayTerminatedNotifier = nullptr; }
    if (audioMatchedNotifier) { audioMatchedNotifier->remove(); audioMatchedNotifier = nullptr; }
    if (audioTerminatedNotifier) { audioTerminatedNotifier->remove(); audioTerminatedNotifier = nullptr; }
    if (audioScanCall) { thread_call_free(audioScanCall); audioScanCall = nullptr; }
    if (managerLock) { IOLockFree(managerLock); managerLock = nullptr; }
}

void begin() {
    trace = checkKernelArgument("-dhtrace");
    const bool safeMode = checkKernelArgument("-x");
    const bool disabled = checkKernelArgument("-dhoff");
    const bool active = dhpolicy::active(safeMode, disabled);
    if (!active) {
        IOLog("DisplayHelper: disabled (safeMode=%d dhoff=%d)\n", safeMode, disabled);
        return;
    }
    brightnessEnabled = dhpolicy::brightnessEnabled(active, checkKernelArgument("-dhnobrightness"));
    audioEnabled = dhpolicy::audioEnabled(active, checkKernelArgument("-dhnoaudio"));
    if (!brightnessEnabled && !audioEnabled) {
        IOLog("DisplayHelper: both brightness and audio disabled; staying passive\n");
        return;
    }

    managerLock = IOLockAlloc();
    if (!managerLock) {
        IOLog("DisplayHelper: lock allocation failed; staying passive\n");
        return;
    }

    auto igError = lilu.onKextLoad(&igKext, 1, igLoaded);
    if (igError != LiluAPI::Error::NoError) {
        releaseInitResources();
        IOLog("DisplayHelper: IOGraphics hook registration failed=%u; staying passive\n",
              static_cast<unsigned>(igError));
        return;
    }

    if (OSDictionary *dispTerm = IOService::serviceMatching("AppleDisplay")) {
        displayTerminatedNotifier = IOService::addMatchingNotification(gIOTerminatedNotification, dispTerm,
                                                                       displayTerminated, nullptr);
        dispTerm->release();
    }

    if (brightnessEnabled) {
        if (OSDictionary *i2cPublish = IOService::serviceMatching("IOFramebufferI2CInterface")) {
            i2cPublishNotifier = IOService::addMatchingNotification(gIOPublishNotification, i2cPublish,
                                                                    ddcInterfaceMatched, nullptr);
            i2cPublish->release();
        }
        if (OSDictionary *i2cMatched = IOService::serviceMatching("IOFramebufferI2CInterface")) {
            i2cMatchedNotifier = IOService::addMatchingNotification(gIOMatchedNotification, i2cMatched,
                                                                    ddcInterfaceMatched, nullptr);
            i2cMatched->release();
        }
    }

    auto ioAudioError = LiluAPI::Error::NoError;
    if (audioEnabled) {
        audioScanCall = thread_call_allocate_with_priority(audioScanWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
        ioAudioError = lilu.onKextLoad(&ioAudioKext, 1, ioAudioLoaded);

        if (OSDictionary *engineMatch = IOService::serviceMatching("IOAudioEngine")) {
            audioMatchedNotifier = IOService::addMatchingNotification(gIOMatchedNotification, engineMatch,
                                                                      audioEngineMatched, nullptr);
            engineMatch->release();
        }
        if (OSDictionary *engineTerm = IOService::serviceMatching("IOAudioEngine")) {
            audioTerminatedNotifier = IOService::addMatchingNotification(gIOTerminatedNotification, engineTerm,
                                                                         audioEngineTerminated, nullptr);
            engineTerm->release();
        }
        if (audioScanCall) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
            thread_call_enter_delayed(audioScanCall, deadline);
        }
    }
    IOLog("DisplayHelper: active ig=%u ioAudio=%u brightness=%d audioEnabled=%d\n",
          static_cast<unsigned>(igError), static_cast<unsigned>(ioAudioError),
          brightnessEnabled ? 1 : 0, audioEnabled ? 1 : 0);
}

const char *disableArgs[] = {"-dhoff"};

}

PluginConfiguration ADDPR(config) = {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal,
    disableArgs,
    1,
    nullptr,
    0,
    nullptr,
    0,
    KernelVersion::Ventura,
    KernelVersion::Tahoe,
    begin
};
