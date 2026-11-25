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

#include "DDCProtocol.hpp"
#include "Safety.hpp"
#include "Target.hpp"

static_assert(sizeof(IOI2CRequest) == 124 && alignof(IOI2CRequest) == 4,
              "Unexpected IOI2CRequest layout");

namespace {

using StartIO = IOReturn (*)(IOService *, IOI2CRequest *);
using FrameGate = void (*)(IOService *);
using UpdateFn = bool (*)(IOService *);
using PropsFn = IOReturn (*)(IOService *, OSObject *);
using IntSetFn = bool (*)(IOService *, OSDictionary *, const OSSymbol *, UInt32);
using EngineStartFn = bool (*)(void *, IOService *);

StartIO startIO = nullptr;
FrameGate fbLock = nullptr;
FrameGate fbUnlock = nullptr;
UpdateFn origUpdate = nullptr;
PropsFn origProps = nullptr;
IntSetFn origIntSet = nullptr;
EngineStartFn origEngineStart = nullptr;

bool trace = false;
bool targetAll = false;
bool audioEnabled = true;
bool pollEnabled = true;
unsigned pollMs = 5000;

IOLock *stateLock = nullptr;
IOLock *ddcLock = nullptr;
thread_call_t refreshCall = nullptr;
thread_call_t writeCall = nullptr;
thread_call_t audioWriteCall = nullptr;
thread_call_t pollCall = nullptr;

IOService *gDisplay = nullptr;
IOService *gFrame = nullptr;
IOService *gIface = nullptr;
IOService *gRefreshDisplay = nullptr;

unsigned pendingBrightness = 0;
bool pendingBrightnessValid = false;
bool brightnessBusy = false;
UInt64 lastRefreshNs = 0;

unsigned cachedVolume = 50;
bool cachedMute = false;
bool cacheValid = false;

unsigned audioPendingVolume = 0;
bool audioPendingVolumeValid = false;
bool audioPendingMute = false;
bool audioPendingMuteValid = false;

IOService *audioEngineService = nullptr;
IOAudioControl *audioVolumeControl = nullptr;
IOAudioControl *audioMuteControl = nullptr;
bool audioControlsReady = false;
bool audioSymbolsReady = false;

// Resolve IOAudioFamily entry points at runtime. Keeping these as function
// pointers avoids undefined IOAudio symbols, which OpenCore's prelinked kext
// linker cannot resolve while injecting a third-party kext.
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

const char *audioPaths[] = {"/System/Library/Extensions/AppleGFXHDA.kext/AppleGFXHDA"};
KernelPatcher::KextInfo audioKext = {"com.apple.driver.AppleGFXHDA", audioPaths, 1, {true}, {}, 0};

const char *ioAudioPaths[] = {"/System/Library/Extensions/IOAudioFamily.kext/IOAudioFamily"};
KernelPatcher::KextInfo ioAudioKext = {"com.apple.iokit.IOAudioFamily", ioAudioPaths, 1, {true}, {}, 0};

const char *kBrightness = "brightness";
const char *kOwned = "DisplayHelperBrightness";
const char *kRangeOwner = "DisplayHelperBrightnessRange";
const char *kAudioOwner = "DisplayHelperAudioControls";

bool hasClass(IORegistryEntry *entry, const char *name) {
    if (!entry) return false;
    for (const OSMetaClass *meta = entry->getMetaClass(); meta; meta = meta->getSuperClass()) {
        if (!strcmp(meta->getClassName(), name)) return true;
    }
    return false;
}

bool validEdid(const uint8_t *edid, size_t length) {
    if (!edid || length < 128) return false;
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (memcmp(edid, header, sizeof(header))) return false;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; i++) sum = static_cast<uint8_t>(sum + edid[i]);
    if (sum) return false;
    const unsigned vendor = (static_cast<unsigned>(edid[8]) << 8) | edid[9];
    if (vendor & 0x8000) return false;
    for (unsigned shift = 0; shift <= 10; shift += 5) {
        const unsigned letter = (vendor >> shift) & 31;
        if (!letter || letter > 26) return false;
    }
    return true;
}

bool edidMatches(IOService *display) {
    if (!display || display->isInactive()) return false;
    OSObject *property = display->copyProperty("IODisplayEDID");
    OSData *data = OSDynamicCast(OSData, property);
    bool ok = data && validEdid(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength()) &&
              dhtarget::matches(targetAll, static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    if (property) property->release();
    return ok;
}

bool isTargetDisplay(IOService *service) {
    return service && !service->isInactive() &&
           !strcmp(service->getMetaClass()->getClassName(), "AppleDisplay") && edidMatches(service);
}

void releaseEndpoint() {
    if (gIface) { gIface->release(); gIface = nullptr; }
    if (gFrame) { gFrame->release(); gFrame = nullptr; }
    if (gDisplay) { gDisplay->release(); gDisplay = nullptr; }
}

IOService *findTargetDisplay() {
    OSDictionary *matching = IOService::serviceMatching("AppleDisplay");
    if (!matching) return nullptr;
    OSIterator *iterator = IOService::getMatchingServices(matching);
    matching->release();
    IOService *found = nullptr;
    if (iterator) {
        while (auto *object = iterator->getNextObject()) {
            auto *service = OSDynamicCast(IOService, object);
            if (isTargetDisplay(service)) {
                found = service;
                found->retain();
                break;
            }
        }
        iterator->release();
    }
    return found;
}

bool findInterface(IOService *frame, IOService *&result) {
    result = nullptr;
    unsigned count = 0;
    IOService *first = nullptr;
    OSIterator *iterator = frame ? frame->getChildIterator(gIOServicePlane) : nullptr;
    if (iterator) {
        while (auto *object = iterator->getNextObject()) {
            auto *candidate = OSDynamicCast(IOService, object);
            if (candidate && hasClass(candidate, "IOFramebufferI2CInterface")) {
                count++;
                if (!first) { first = candidate; first->retain(); }
            }
        }
        iterator->release();
    }
    if (count != 1 || !first) {
        if (first) first->release();
        return false;
    }
    result = first;
    return true;
}

bool refreshEndpoint() {
    if (gDisplay && !gDisplay->isInactive() && gFrame && gIface && !gIface->isInactive()) return true;
    releaseEndpoint();
    IOService *display = findTargetDisplay();
    if (!display) return false;
    IORegistryEntry *connection = display->copyParentEntry(gIOServicePlane);
    if (!connection || !hasClass(connection, "IODisplayConnect")) {
        if (connection) connection->release();
        display->release();
        return false;
    }
    IORegistryEntry *frame = connection->copyParentEntry(gIOServicePlane);
    connection->release();
    if (!frame || !hasClass(frame, "IOFramebuffer")) {
        if (frame) frame->release();
        display->release();
        return false;
    }
    IOService *frameService = OSDynamicCast(IOService, frame);
    IOService *iface = nullptr;
    if (!frameService || !findInterface(frameService, iface)) {
        frame->release();
        display->release();
        return false;
    }
    gDisplay = display;
    gFrame = frameService;
    gIface = iface;
    return true;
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

bool ddcRead(uint8_t code, uint16_t &current, uint16_t &maximum) {
    if (!startIO || !fbLock || !fbUnlock || !ddcLock) return false;
    IOLockLock(ddcLock);
    bool ok = false;
    if (refreshEndpoint()) {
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
        FrameGuard guard(gFrame);
        if (guard.valid()) {
            IOReturn status = startIO(gIface, &request);
            if (status == kIOReturnSuccess && request.result == kIOReturnSuccess) {
                auto value = dhddc::decode(reply, request.replyBytes, code);
                if (value.valid) {
                    current = value.current;
                    maximum = value.maximum;
                    ok = true;
                }
            }
        }
    }
    IOLockUnlock(ddcLock);
    if (trace) IOLog("DisplayHelper: ddc get 0x%02x ok=%d\n", code, ok);
    return ok;
}

bool ddcWrite(uint8_t code, uint16_t value) {
    if (!startIO || !fbLock || !fbUnlock || !ddcLock) return false;
    IOLockLock(ddcLock);
    bool ok = false;
    if (refreshEndpoint()) {
        uint8_t packet[7];
        dhddc::setPacket(code, value, packet);
        IOI2CRequest request = {};
        request.sendAddress = 0x6e;
        request.sendTransactionType = kIOI2CSimpleTransactionType;
        request.replyTransactionType = kIOI2CNoTransactionType;
        request.sendBuffer = reinterpret_cast<vm_address_t>(packet);
        request.sendBytes = sizeof(packet);
        FrameGuard guard(gFrame);
        if (guard.valid()) {
            IOReturn status = startIO(gIface, &request);
            ok = status == kIOReturnSuccess && request.result == kIOReturnSuccess;
        }
    }
    IOLockUnlock(ddcLock);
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

bool ownedRange(OSDictionary *range) {
    return range && range->getObject(kOwned) == kOSBooleanTrue;
}

bool displayOwnsBrightness(IOService *display, OSDictionary *range) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *current = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    bool ours = current && current == range && ownedRange(current);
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

bool publishBrightness(IOService *display, unsigned value) {
    if (!display || !isTargetDisplay(display)) return false;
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
    if (ok && trace) IOLog("DisplayHelper: published brightness=%u\n", value);
    return ok;
}

bool updateBrightnessValue(IOService *display, unsigned value) {
    if (!display) return false;
    if (value > 100) value = 100;
    // Keep the range dictionary itself immutable. Only the OSNumber value is
    // updated in place, matching AppleMCCS's producer behaviour; replacing the
    // whole dictionary leaves CoreBrightness showing a stale initial value.
    OSObject *property = display->copyProperty(kRangeOwner);
    auto *range = OSDynamicCast(OSDictionary, property);
    auto *number = range ? OSDynamicCast(OSNumber, range->getObject("value")) : nullptr;
    bool updated = false;
    if (number && ownedRange(range)) {
        number->setValue(value);
        updated = true;
    }
    if (property) property->release();
    if (!updated) return publishBrightness(display, value);
    notifyBrightness(display);
    return true;
}

unsigned currentBrightness(IOService *display) {
    if (!display) return ~0u;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *range = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    auto *number = range && ownedRange(range) ? OSDynamicCast(OSNumber, range->getObject("value")) : nullptr;
    unsigned value = number ? number->unsigned32BitValue() : ~0u;
    if (property) property->release();
    return value > 100 ? ~0u : value;
}

unsigned brightnessTarget(unsigned uiPercent, uint16_t maximum) {
    if (uiPercent > 100) uiPercent = 100;
    if (!maximum) return 0;
    return (static_cast<unsigned>(maximum) * uiPercent + 50) / 100;
}

void brightnessWorker(thread_call_param_t, thread_call_param_t) {
    IOLockLock(stateLock);
    brightnessBusy = true;
    const bool haveRequest = pendingBrightnessValid;
    const unsigned requested = pendingBrightness;
    pendingBrightnessValid = false;
    IOLockUnlock(stateLock);

    IOService *display = nullptr;
    IOLockLock(ddcLock);
    if (refreshEndpoint() && gDisplay) { display = gDisplay; display->retain(); }
    IOLockUnlock(ddcLock);

    if (display && haveRequest) {
        uint16_t current = 0, maximum = 0;
        if (ddcRead(0x10, current, maximum) && maximum) {
            const unsigned target = brightnessTarget(requested, maximum);
            if (current != target) ddcWrite(0x10, static_cast<uint16_t>(target));

            IOLockLock(stateLock);
            const bool more = pendingBrightnessValid;
            IOLockUnlock(stateLock);
            if (!more) {
                uint16_t after = 0, afterMax = 0;
                if (ddcRead(0x10, after, afterMax)) {
                    const unsigned percent = dhddc::percent(after, afterMax);
                    if (!updateBrightnessValue(display, percent)) publishBrightness(display, percent);
                }
            }
        }
    }

    IOLockLock(stateLock);
    const bool more = pendingBrightnessValid;
    if (!more) brightnessBusy = false;
    IOLockUnlock(stateLock);
    if (more) {
        // Coalesce rapid slider events without changing the boot-time path.
        IOSleep(45);
        if (writeCall) thread_call_enter(writeCall);
    }
    if (display) display->release();
}

void queueBrightness(unsigned value) {
    if (value > 100) value = 100;
    bool enter = false;
    IOLockLock(stateLock);
    pendingBrightness = value;
    pendingBrightnessValid = true;
    enter = !brightnessBusy;
    IOLockUnlock(stateLock);
    if (enter && writeCall) thread_call_enter(writeCall);
}

void queueRefresh(IOService *display) {
    if (!display || !refreshCall) return;
    UInt64 now = 0;
    clock_get_uptime(&now);
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    IOLockLock(stateLock);
    if (pendingBrightnessValid || brightnessBusy || (lastRefreshNs && ns > lastRefreshNs && ns - lastRefreshNs < 2000000000ULL)) {
        IOLockUnlock(stateLock);
        return;
    }
    lastRefreshNs = ns;
    if (gRefreshDisplay) gRefreshDisplay->release();
    gRefreshDisplay = display;
    gRefreshDisplay->retain();
    IOLockUnlock(stateLock);
    thread_call_enter(refreshCall);
}

void refreshWorker(thread_call_param_t, thread_call_param_t) {
    IOService *display = nullptr;
    IOLockLock(stateLock);
    display = gRefreshDisplay;
    gRefreshDisplay = nullptr;
    IOLockUnlock(stateLock);
    if (!display) return;
    if (isTargetDisplay(display)) {
        uint16_t current = 0, maximum = 0;
        if (ddcRead(0x10, current, maximum))
            updateBrightnessValue(display, dhddc::percent(current, maximum));
    }
    display->release();
}

bool updateHook(IOService *self) {
    bool result = origUpdate ? origUpdate(self) : false;
    if (isTargetDisplay(self)) queueRefresh(self);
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
    queueBrightness(value);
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
            if (number) queueBrightness(number->unsigned32BitValue());
            return kIOReturnSuccess;
        }
    }
    return origProps ? origProps(self, properties) : kIOReturnUnsupported;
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
    IOService *display = findTargetDisplay();
    if (display) { queueRefresh(display); display->release(); }
    IOLog("DisplayHelper: IOGraphics hooks ready\n");
}

void audioCacheRead(unsigned &volume, bool &mute, bool &valid) {
    IOLockLock(stateLock);
    volume = cachedVolume;
    mute = cachedMute;
    valid = cacheValid;
    IOLockUnlock(stateLock);
}

void audioCacheWrite(unsigned volume, bool mute) {
    IOLockLock(stateLock);
    cachedVolume = volume;
    cachedMute = mute;
    cacheValid = true;
    IOLockUnlock(stateLock);
}

struct AudioSyncArgs { unsigned volume; bool mute; };

IOReturn audioWorkloopSync(OSObject *, void *arg0, void *, void *, void *) {
    auto *args = static_cast<AudioSyncArgs *>(arg0);
    if (!args) return kIOReturnBadArgument;
    if (audioVolumeControl && hardwareValueChanged) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->volume), 32);
        if (number) { hardwareValueChanged(audioVolumeControl, number); number->release(); }
    }
    if (audioMuteControl && hardwareValueChanged) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->mute ? 1 : 0), 32);
        if (number) { hardwareValueChanged(audioMuteControl, number); number->release(); }
    }
    return kIOReturnSuccess;
}

void audioApplyHardwareState(unsigned volume, bool mute) {
    if (volume > 100) volume = 100;
    IOLockLock(stateLock);
    bool same = cacheValid && cachedVolume == volume && cachedMute == mute;
    if (!same) { cachedVolume = volume; cachedMute = mute; cacheValid = true; }
    IOLockUnlock(stateLock);
    if (same || !audioControlsReady || !audioEngineService || audioEngineService->isInactive()) return;
    IOWorkLoop *workLoop = audioEngineService ? audioEngineService->getWorkLoop() : nullptr;
    if (workLoop) {
        AudioSyncArgs args = {volume, mute};
        workLoop->runAction(audioWorkloopSync, audioEngineService, &args, nullptr, nullptr, nullptr);
    }
}

void audioWriteWorker(thread_call_param_t, thread_call_param_t) {
    unsigned volume = 0;
    bool volumeValid = false, mute = false, muteValid = false;
    IOLockLock(stateLock);
    volume = audioPendingVolume; volumeValid = audioPendingVolumeValid; audioPendingVolumeValid = false;
    mute = audioPendingMute; muteValid = audioPendingMuteValid; audioPendingMuteValid = false;
    IOLockUnlock(stateLock);
    bool wrote = false;
    if (volumeValid) {
        wrote = ddcWrite(0x62, static_cast<uint16_t>(volume));
        if (wrote) {
            const bool muted = volume == 0;
            ddcWrite(0x8D, muted ? 1 : 0);
            audioCacheWrite(volume, muted);
        }
    }
    if (muteValid && (!volumeValid || wrote)) {
        if (ddcWrite(0x8D, mute ? 1 : 0)) {
            unsigned currentVolume = 0;
            bool currentMute = false, known = false;
            audioCacheRead(currentVolume, currentMute, known);
            audioCacheWrite(known ? currentVolume : 50, mute);
        }
    }
}

bool installAudioControls(IOService *service);
void scanAudioEngines();

void audioPollWorker(thread_call_param_t, thread_call_param_t) {
    IOLockLock(stateLock);
    const bool skipBrightness = pendingBrightnessValid || brightnessBusy;
    const bool skipAudio = audioPendingVolumeValid || audioPendingMuteValid;
    IOLockUnlock(stateLock);

    uint16_t current = 0, maximum = 0;
    bool haveBrightness = !skipBrightness && ddcRead(0x10, current, maximum) && maximum;
    if (haveBrightness) {
        const unsigned percent = dhddc::percent(current, maximum);
        IOService *display = nullptr;
        IOLockLock(stateLock);
        display = gDisplay;
        if (display) display->retain();
        IOLockUnlock(stateLock);
        if (display) {
            if (currentBrightness(display) != percent)
                updateBrightnessValue(display, percent);
            display->release();
        }
    }
    if (audioEnabled) scanAudioEngines();
    if (audioEnabled && !skipAudio) {
        uint16_t volume = 0, volumeMax = 0, mute = 0, muteMax = 0;
        if (ddcRead(0x62, volume, volumeMax) && volumeMax) {
            const unsigned percent = dhddc::percent(volume, volumeMax);
            unsigned cached = 0;
            bool muted = false, known = false;
            audioCacheRead(cached, muted, known);
            if (ddcRead(0x8D, mute, muteMax) && muteMax) muted = mute != 0;
            audioApplyHardwareState(percent, muted);
        }
    }
    if (pollCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(pollMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(pollCall, deadline);
    }
}

bool audioTargetEngine(IOService *service) {
    if (!service) return false;
    auto *description = OSDynamicCast(OSString, service->getProperty("IOAudioEngineDescription"));
    const char *text = description ? description->getCStringNoCopy() : nullptr;
    if (!targetAll && text && strcmp(text, "RV300Pro Max")) return false;
    return true;
}

bool installAudioControls(IOService *service) {
    if (!audioEnabled || !service) return false;
    if (!hasClass(service, "AppleGFXHDAEngineOutputDP")) return false;
    if (service->getProperty(kAudioOwner)) return true;
    if (!audioTargetEngine(service)) return false;
    if (!createVolumeControl || !createMuteControl || !addDefaultAudioControl ||
        !removeDefaultAudioControl || !setValueChangeHandler || !hardwareValueChanged) {
        IOLog("DisplayHelper: IOAudio symbols unavailable\n");
        return false;
    }
    unsigned volume = 50;
    bool mute = false, valid = false;
    audioCacheRead(volume, mute, valid);
    if (!valid) { volume = 50; mute = false; }
    auto *level = static_cast<IOAudioControl *>(createVolumeControl(static_cast<SInt32>(volume), 0, 100,
                                                                   -60 * 65536, 0, kIOAudioControlChannelIDAll,
                                                                   "All Channels", 0, kIOAudioControlUsageOutput));
    if (!level) return false;
    setValueChangeHandler(level, [](OSObject *, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        unsigned cached = 0; bool muted = false, known = false;
        audioCacheRead(cached, muted, known);
        unsigned requested = value < 0 ? 0 : (value > 100 ? 100 : static_cast<unsigned>(value));
        if (known && cached == requested) return kIOReturnSuccess;
        IOLockLock(stateLock);
        audioPendingVolume = requested; audioPendingVolumeValid = true;
        IOLockUnlock(stateLock);
        if (audioWriteCall) thread_call_enter(audioWriteCall);
        return kIOReturnSuccess;
    }, service);
    auto *toggle = static_cast<IOAudioControl *>(createMuteControl(mute, kIOAudioControlChannelIDAll, "All Channels", 0,
                                                                  kIOAudioControlUsageOutput));
    if (!toggle) { level->release(); return false; }
    setValueChangeHandler(toggle, [](OSObject *, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        bool muted = false; unsigned cached = 0; bool known = false;
        audioCacheRead(cached, muted, known);
        bool requested = value != 0;
        if (known && muted == requested) return kIOReturnSuccess;
        IOLockLock(stateLock);
        audioPendingMute = requested; audioPendingMuteValid = true;
        IOLockUnlock(stateLock);
        if (audioWriteCall) thread_call_enter(audioWriteCall);
        return kIOReturnSuccess;
    }, service);
    level->retain();
    toggle->retain();
    IOReturn lr = addDefaultAudioControl(service, level);
    IOReturn mr = addDefaultAudioControl(service, toggle);
    if (lr != kIOReturnSuccess || mr != kIOReturnSuccess) {
        if (lr == kIOReturnSuccess) removeDefaultAudioControl(service, level);
        if (mr == kIOReturnSuccess) removeDefaultAudioControl(service, toggle);
        level->release(); toggle->release();
        IOLog("DisplayHelper: audio control publish failed 0x%x/0x%x\n", static_cast<unsigned>(lr), static_cast<unsigned>(mr));
        return false;
    }
    audioVolumeControl = level;
    audioMuteControl = toggle;
    audioControlsReady = true;
    if (audioEngineService) audioEngineService->release();
    audioEngineService = service;
    audioEngineService->retain();
    service->setProperty(kAudioOwner, kOSBooleanTrue);
    IOLog("DisplayHelper: audio controls ready\n");
    return true;
}

void resetAudioControls() {
    if (audioVolumeControl) { audioVolumeControl->release(); audioVolumeControl = nullptr; }
    if (audioMuteControl) { audioMuteControl->release(); audioMuteControl = nullptr; }
    if (audioEngineService) { audioEngineService->release(); audioEngineService = nullptr; }
    audioControlsReady = false;
    IOLockLock(stateLock);
    cacheValid = false;
    IOLockUnlock(stateLock);
}

void scanAudioEngines() {
    if (!audioEnabled || !audioSymbolsReady) return;
    OSDictionary *matching = IOService::serviceMatching("AppleGFXHDAEngineOutputDP");
    if (!matching) return;
    OSIterator *iterator = IOService::getMatchingServices(matching);
    matching->release();
    if (!iterator) return;
    OSObject *object = nullptr;
    while ((object = iterator->getNextObject())) {
        auto *service = OSDynamicCast(IOService, object);
        if (!service || !hasClass(service, "AppleGFXHDAEngineOutputDP")) continue;
        if (!audioTargetEngine(service)) continue;
        if (audioControlsReady && audioEngineService == service) break;
        if (audioControlsReady) resetAudioControls();
        if (installAudioControls(service)) break;
    }
    iterator->release();
}

bool audioStartHook(void *self, IOService *provider) {
    bool ok = origEngineStart ? origEngineStart(self, provider) : false;
    if (ok) installAudioControls(static_cast<IOService *>(self));
    return ok;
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
        !removeDefaultAudioControl || !setValueChangeHandler || !hardwareValueChanged) {
        audioSymbolsReady = false;
        IOLog("DisplayHelper: IOAudio symbol resolution failed\n");
        patcher.clearError();
        return;
    }
    audioSymbolsReady = true;
    IOLog("DisplayHelper: IOAudio symbols ready\n");
}

void audioLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    if (id != audioKext.loadIndex) return;
    mach_vm_address_t original = 0;
    KernelPatcher::RouteRequest request = {"__ZN17AppleGFXHDAEngine5startEP9IOService", audioStartHook, original};
    if (!patcher.routeMultiple(id, &request, 1, address, size)) {
        IOLog("DisplayHelper: AppleGFXHDA hook failed error=%u\n", static_cast<unsigned>(patcher.getError()));
        patcher.clearError();
        return;
    }
    origEngineStart = reinterpret_cast<EngineStartFn>(original);
    IOLog("DisplayHelper: AppleGFXHDA hook ready\n");
}

void releaseInitResources() {
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (ddcLock) { IOLockFree(ddcLock); ddcLock = nullptr; }
    if (refreshCall) { thread_call_free(refreshCall); refreshCall = nullptr; }
    if (writeCall) { thread_call_free(writeCall); writeCall = nullptr; }
    if (audioWriteCall) { thread_call_free(audioWriteCall); audioWriteCall = nullptr; }
    if (pollCall) { thread_call_free(pollCall); pollCall = nullptr; }
}

void begin() {
    trace = checkKernelArgument("-dhtrace");
    const bool safeMode = checkKernelArgument("-x");
    const bool featureEnabled = checkKernelArgument("-dhenable");
    const bool active = dhpolicy::active(safeMode, featureEnabled);
    // Fail-safe default: the kext is inert unless explicitly armed. Safe Mode
    // always wins, so a broken build can never be required to boot the system.
    if (!active) {
        IOLog("DisplayHelper: passive (safeMode=%d enabled=%d)\n", safeMode, featureEnabled);
        return;
    }
    targetAll = checkKernelArgument("-dhtargetall");
    audioEnabled = dhpolicy::audioEnabled(active, checkKernelArgument("-dhaudio"),
                                          checkKernelArgument("-dhnoaudio"));
    pollEnabled = !checkKernelArgument("-dhnopoll");
    uint64_t interval = 0;
    if (lilu_get_boot_args("dhpollms", &interval, sizeof(interval)) && interval >= 3000 && interval <= 10000)
        pollMs = static_cast<unsigned>(interval);
    stateLock = IOLockAlloc();
    ddcLock = IOLockAlloc();
    refreshCall = thread_call_allocate_with_priority(refreshWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    writeCall = thread_call_allocate_with_priority(brightnessWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    audioWriteCall = thread_call_allocate_with_priority(audioWriteWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    pollCall = thread_call_allocate_with_priority(audioPollWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    if (!stateLock || !ddcLock || !refreshCall || !writeCall || !audioWriteCall || !pollCall) {
        releaseInitResources();
        IOLog("DisplayHelper: allocation failed; staying passive\n");
        return;
    }
    auto igError = lilu.onKextLoad(&igKext, 1, igLoaded);
    if (igError != LiluAPI::Error::NoError) {
        releaseInitResources();
        IOLog("DisplayHelper: IOGraphics hook registration failed=%u; staying passive\n",
              static_cast<unsigned>(igError));
        return;
    }
    auto audioError = LiluAPI::Error::NoError;
    if (audioEnabled) {
        audioError = lilu.onKextLoad(&audioKext, 1, audioLoaded);
        if (audioError == LiluAPI::Error::NoError) lilu.onKextLoad(&ioAudioKext, 1, ioAudioLoaded);
    }
    IOLog("DisplayHelper: hooks ig=%u audio=%u enabled=1\n",
          static_cast<unsigned>(igError), static_cast<unsigned>(audioError));
    if (pollEnabled && pollCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(pollCall, deadline);
    }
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
