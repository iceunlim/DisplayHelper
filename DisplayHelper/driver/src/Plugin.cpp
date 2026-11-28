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

static_assert(sizeof(IOI2CRequest) == 124 && alignof(IOI2CRequest) == 4,
              "Unexpected IOI2CRequest layout");

namespace {

using StartIO = IOReturn (*)(IOService *, IOI2CRequest *);
using FrameGate = void (*)(IOService *);
using UpdateFn = bool (*)(IOService *);
using PropsFn = IOReturn (*)(IOService *, OSObject *);
using IntSetFn = bool (*)(IOService *, OSDictionary *, const OSSymbol *, UInt32);
using EngineStartFn = bool (*)(void *, IOService *);

enum class ReadMode : uint8_t {
    None = 0,
    Split = 1,
    Fallback = 2,
};

StartIO startIO = nullptr;
FrameGate fbLock = nullptr;
FrameGate fbUnlock = nullptr;
UpdateFn origUpdate = nullptr;
PropsFn origProps = nullptr;
IntSetFn origIntSet = nullptr;
EngineStartFn origEngineStart = nullptr;

bool trace = false;
bool brightnessEnabled = true;
bool audioEnabled = true;

// Strict lock order: never hold stateLock or diagLock while acquiring ddcLock,
// calling IOSleep, invoking startIO, or running IOWorkLoop::runAction.
IOLock *stateLock = nullptr;
IOLock *ddcLock = nullptr;
IOLock *diagLock = nullptr;

thread_call_t writeCall = nullptr;
thread_call_t audioWriteCall = nullptr;
thread_call_t primeCall = nullptr;
thread_call_t audioScanCall = nullptr;

IONotifier *i2cPublishNotifier = nullptr;
IONotifier *i2cMatchedNotifier = nullptr;
IONotifier *audioNotifier = nullptr;

// Protected by ddcLock.
IOService *gDisplay = nullptr;
IOService *gFrame = nullptr;
IOService *gIface = nullptr;
bool splitReadDisabled = false;

// Protected by stateLock.
unsigned brightnessMax = 100;
unsigned audioMax = 100;
dhddc::MuteMode audioMuteMode = dhddc::MuteMode::Unknown;
unsigned lastBrightness = 0;
bool brightnessValueValid = false;
bool hardwareReadOk = false;
unsigned primeAttempts = 0;
bool primeForce = false;
UInt64 lastAttachReadNs = 0;
UInt64 lastReadAttemptNs = 0;

unsigned pendingBrightness = 0;
bool pendingBrightnessValid = false;
bool brightnessBusy = false;

unsigned cachedVolume = 50;
bool cachedMute = false;
bool cacheValid = false;

unsigned audioPendingVolume = 0;
bool audioPendingVolumeValid = false;
bool audioPendingMute = false;
bool audioPendingMuteValid = false;
bool audioBusy = false;

unsigned audioScanAttempts = 0;
IOService *audioEngineService = nullptr;
IOAudioControl *audioVolumeControl = nullptr;
IOAudioControl *audioMuteControl = nullptr;
bool audioControlsReady = false;
bool audioSymbolsReady = false;

// Diagnostics: ddc* fields protected by stateLock; diagLog/diagService protected by diagLock.
unsigned doUpdateCount = 0;
// DDC 读失败阶段：0=成功 1=符号缺失 2=端点发现失败 3=startIO 失败 4=事务失败 5=回复解码失败 6=未尝试 7=持锁前失败
unsigned ddcStage = 6;
IOReturn ddcStatus = 0;
unsigned ddcReplyBytes = 0;
unsigned ddcLockMaxUs = 0;
ReadMode ddcReadMode = ReadMode::None;
UInt64 lastDiagPublishNs = 0;

IOService *diagService = nullptr;
char diagLog[1024] = {};
unsigned diagLogLen = 0;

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

bool isDisplayAudioEngine(IOService *service) {
    if (!service || service->isInactive()) return false;
    return hasClass(service, "AppleGFXHDAEngineOutputDP") ||
           hasClass(service, "AppleGFXHDAEngineOutputHDMI") ||
           hasClass(service, "AppleHDAEngineOutputDP") ||
           hasClass(service, "AppleHDAEngineOutputHDMI");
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

bool hasValidEdid(IOService *display) {
    if (!display || display->isInactive()) return false;
    OSObject *property = display->copyProperty("IODisplayEDID");
    OSData *data = OSDynamicCast(OSData, property);
    const bool ok = data && validEdid(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    if (property) property->release();
    return ok;
}

// 通用外接屏识别：匹配所有外接 AppleDisplay（排除内屏 AppleBacklightDisplay）。
// 用于发现 DDC I2C 端点（亮度与音频共用），不受原生亮度存在或 -dhnobrightness 影响。
bool isExternalDisplay(IOService *service) {
    return service && !service->isInactive() &&
           !strcmp(service->getMetaClass()->getClassName(), "AppleDisplay") &&
           hasValidEdid(service);
}

// 亮度接管条件：未关闭亮度且该外接屏当前没有系统/厂商原生亮度（例如某些屏仅在 HDR 开启时
// 具有原生亮度，关闭 HDR 后原生参数消失，此处会自动接管，重新开 HDR 时自动让位）。
bool canManageBrightness(IOService *service) {
    return brightnessEnabled && isExternalDisplay(service) && !hasForeignBrightness(service);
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
            if (isExternalDisplay(service)) {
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
    IOService *first = nullptr;
    OSIterator *iterator = frame ? frame->getChildIterator(gIOServicePlane) : nullptr;
    if (iterator) {
        while (auto *object = iterator->getNextObject()) {
            auto *candidate = OSDynamicCast(IOService, object);
            if (candidate && !candidate->isInactive() && hasClass(candidate, "IOFramebufferI2CInterface")) {
                first = candidate;
                first->retain();
                break;
            }
        }
        iterator->release();
    }
    if (!first) return false;
    result = first;
    return true;
}

// Caller must hold ddcLock.
bool refreshEndpointLocked() {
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

void recordDdcDiag(unsigned stage, IOReturn status, unsigned replyBytes, unsigned lockUs, ReadMode mode) {
    if (!stateLock) return;
    IOLockLock(stateLock);
    ddcStage = stage;
    ddcStatus = status;
    ddcReplyBytes = replyBytes;
    if (lockUs > 0) ddcLockMaxUs = lockUs;
    if (mode != ReadMode::None) ddcReadMode = mode;
    IOLockUnlock(stateLock);
}

// 两阶段拆分读：把 40ms 显示器回复等待移出 fbLock，将单次持 fbLock 时间从 ~47ms 降到 ~2-3ms。
// Caller must hold ddcLock and have a valid endpoint.
bool ddcReadSplitLocked(uint8_t code, uint16_t &current, uint16_t &maximum,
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
    UInt64 t0 = nowNs();
    {
        FrameGuard guard(gFrame);
        if (!guard.valid()) { outStage = 7; return false; }
        status1 = startIO(gIface, &sendReq);
    }
    unsigned lockUs1 = static_cast<unsigned>((nowNs() - t0) / 1000ULL);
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

    // 关键：在完全不持 fbLock 的状态下等待显示器准备 DDC 回复。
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
    UInt64 t2 = nowNs();
    {
        FrameGuard guard(gFrame);
        if (!guard.valid()) { outStage = 7; return false; }
        status2 = startIO(gIface, &recvReq);
    }
    unsigned lockUs2 = static_cast<unsigned>((nowNs() - t2) / 1000ULL);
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

// 单事务兜底读：仅在显卡驱动或显示器不支持两阶段纯读事务时回退使用。
bool ddcReadCombinedLocked(uint8_t code, uint16_t &current, uint16_t &maximum,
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
    UInt64 t0 = nowNs();
    {
        FrameGuard guard(gFrame);
        if (!guard.valid()) { outStage = 7; return false; }
        status = startIO(gIface, &request);
    }
    outLockUs = static_cast<unsigned>((nowNs() - t0) / 1000ULL);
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

bool ddcRead(uint8_t code, uint16_t &current, uint16_t &maximum) {
    if (!startIO || !fbLock || !fbUnlock || !ddcLock) {
        recordDdcDiag(1, kIOReturnNotReady, 0, 0, ReadMode::None);
        return false;
    }
    IOLockLock(ddcLock);
    bool ok = false;
    unsigned stage = 2;
    IOReturn status = kIOReturnSuccess;
    unsigned replyBytes = 0;
    unsigned lockUs = 0;
    ReadMode mode = ReadMode::None;

    if (refreshEndpointLocked()) {
        bool tryFallback = splitReadDisabled;
        if (!splitReadDisabled) {
            bool unsupported = false;
            ok = ddcReadSplitLocked(code, current, maximum, stage, status, replyBytes, lockUs, unsupported);
            if (ok) {
                mode = ReadMode::Split;
            } else {
                if (unsupported) splitReadDisabled = true;
                tryFallback = true;
                IOSleep(45);
            }
        }
        if (!ok && tryFallback) {
            ok = ddcReadCombinedLocked(code, current, maximum, stage, status, replyBytes, lockUs);
            if (ok) mode = ReadMode::Fallback;
        }
    }
    IOLockUnlock(ddcLock);
    recordDdcDiag(stage, status, replyBytes, lockUs, mode);
    if (trace) IOLog("DisplayHelper: ddc get 0x%02x ok=%d mode=%u lockUs=%u\n",
                     code, ok, static_cast<unsigned>(mode), lockUs);
    return ok;
}

bool ddcWrite(uint8_t code, uint16_t value) {
    if (!startIO || !fbLock || !fbUnlock || !ddcLock) return false;
    IOLockLock(ddcLock);
    bool ok = false;
    if (refreshEndpointLocked()) {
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

bool publishBrightness(IOService *display, unsigned value) {
    if (!display || !canManageBrightness(display)) return false;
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
    if (ok && stateLock) {
        IOLockLock(stateLock);
        lastBrightness = value;
        IOLockUnlock(stateLock);
    }
    if (ok && trace) IOLog("DisplayHelper: published brightness=%u\n", value);
    return ok;
}

bool updateBrightnessValue(IOService *display, unsigned value) {
    if (!display) return false;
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
    if (!updated) return publishBrightness(display, value);
    if (stateLock) {
        IOLockLock(stateLock);
        lastBrightness = value;
        brightnessValueValid = true;
        IOLockUnlock(stateLock);
    }
    notifyBrightness(display);
    return true;
}

void diagAppend(IOService *display, const char *text);

bool hasOwnedBrightness(IOService *display) {
    if (!display) return false;
    OSObject *property = display->copyProperty("IODisplayParameters");
    auto *parameters = OSDynamicCast(OSDictionary, property);
    auto *range = parameters ? OSDynamicCast(OSDictionary, parameters->getObject(kBrightness)) : nullptr;
    const bool ours = ownedRange(range);
    if (property) property->release();
    return ours;
}

void brightnessWorker(thread_call_param_t, thread_call_param_t) {
    IOLockLock(stateLock);
    brightnessBusy = true;
    const bool haveRequest = pendingBrightnessValid;
    const unsigned requested = pendingBrightness;
    const unsigned maxRaw = brightnessMax;
    pendingBrightnessValid = false;
    IOLockUnlock(stateLock);

    IOService *display = nullptr;
    IOLockLock(ddcLock);
    if (refreshEndpointLocked() && gDisplay) { display = gDisplay; display->retain(); }
    IOLockUnlock(ddcLock);

    if (display && haveRequest) {
        const unsigned target = dhddc::rawFromPercent(requested, maxRaw);
        const bool wrote = ddcWrite(0x10, static_cast<uint16_t>(target));
        char line[64];
        snprintf(line, sizeof(line), "W req=%u raw=%u ok=%d; ", requested, target, wrote ? 1 : 0);
        diagAppend(display, line);
        if (wrote)
            if (!updateBrightnessValue(display, requested)) publishBrightness(display, requested);
    }

    IOLockLock(stateLock);
    const bool more = pendingBrightnessValid;
    if (!more) brightnessBusy = false;
    IOLockUnlock(stateLock);
    if (more) {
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

bool readRateAllowed(UInt64 intervalNs) {
    const UInt64 ns = nowNs();
    IOLockLock(stateLock);
    const bool allowed = !lastReadAttemptNs ||
                         (ns > lastReadAttemptNs && ns - lastReadAttemptNs > intervalNs);
    if (allowed) lastReadAttemptNs = ns;
    IOLockUnlock(stateLock);
    return allowed;
}

bool attachReadAllowed() {
    const UInt64 ns = nowNs();
    IOLockLock(stateLock);
    const bool allowed = !lastAttachReadNs ||
                         (ns > lastAttachReadNs && ns - lastAttachReadNs > 30000000000ULL);
    if (allowed) lastAttachReadNs = ns;
    IOLockUnlock(stateLock);
    return allowed;
}

void publishDoUpdateCount(IOService *display, unsigned count) {
    const UInt64 ns = nowNs();
    IOLockLock(stateLock);
    const bool allowed = !lastDiagPublishNs ||
                         (ns > lastDiagPublishNs && ns - lastDiagPublishNs >= 1000000000ULL);
    if (allowed) lastDiagPublishNs = ns;
    IOLockUnlock(stateLock);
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

bool updateHook(IOService *self) {
    bool result = origUpdate ? origUpdate(self) : false;
    if (!canManageBrightness(self)) return result;
    if (trace) {
        IOLockLock(stateLock);
        const unsigned count = ++doUpdateCount;
        IOLockUnlock(stateLock);
        publishDoUpdateCount(self, count);
    }
    IOLockLock(stateLock);
    const bool hwReady = hardwareReadOk;
    const unsigned fallbackVal = brightnessValueValid ? lastBrightness : 50;
    IOLockUnlock(stateLock);

    if (!hwReady) {
        if (primeCall && readRateAllowed(5000000000ULL)) {
            IOLockLock(stateLock);
            primeAttempts = 0;
            IOLockUnlock(stateLock);
            thread_call_enter(primeCall);
        }
        return result;
    }
    if (hasOwnedBrightness(self)) return result;
    publishBrightness(self, fallbackVal);
    if (primeCall && attachReadAllowed()) {
        IOLockLock(stateLock);
        primeAttempts = 0;
        primeForce = true;
        IOLockUnlock(stateLock);
        thread_call_enter(primeCall);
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

void primeBrightnessWorker(thread_call_param_t, thread_call_param_t);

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
    IOLockLock(stateLock);
    primeAttempts = 0;
    IOLockUnlock(stateLock);
    if (primeCall) thread_call_enter(primeCall);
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

void diagAppend(IOService *display, const char *text) {
    if (!trace || !text || !diagLock) return;
    char snapshot[sizeof(diagLog)];
    IOService *svc = nullptr;

    IOLockLock(diagLock);
    for (const char *p = text; *p && diagLogLen + 1 < sizeof(diagLog); ++p) diagLog[diagLogLen++] = *p;
    diagLog[diagLogLen] = 0;
    memcpy(snapshot, diagLog, diagLogLen + 1);
    if (diagService) { svc = diagService; svc->retain(); }
    IOLockUnlock(diagLock);

    if (!svc) {
        OSDictionary *matching = IOService::serviceMatching("DisplayHelper");
        if (matching) {
            OSIterator *iterator = IOService::getMatchingServices(matching);
            matching->release();
            if (iterator) {
                if (auto *object = iterator->getNextObject()) {
                    auto *found = OSDynamicCast(IOService, object);
                    if (found) {
                        IOLockLock(diagLock);
                        if (!diagService) { diagService = found; diagService->retain(); }
                        svc = diagService;
                        svc->retain();
                        IOLockUnlock(diagLock);
                    }
                }
                iterator->release();
            }
        }
    }

    OSString *log = OSString::withCString(snapshot);
    if (log) {
        if (svc) svc->setProperty("DisplayHelperDiagLog", log);
        if (display) {
            IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane);
            if (parent) { parent->setProperty("DisplayHelperDiagLog", log); parent->release(); }
            else display->setProperty("DisplayHelperDiagLog", log);
        }
        log->release();
    }
    if (svc) svc->release();
}

void publishPrimeDiag(IOService *display) {
    if (!trace || !display || !stateLock) return;
    IOLockLock(stateLock);
    const unsigned stage = ddcStage;
    const IOReturn status = ddcStatus;
    const unsigned bytes = ddcReplyBytes;
    const unsigned attempts = primeAttempts;
    const unsigned lockUs = ddcLockMaxUs;
    const ReadMode mode = ddcReadMode;
    IOLockUnlock(stateLock);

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

void primeBrightnessWorker(thread_call_param_t, thread_call_param_t) {
    IOLockLock(stateLock);
    const bool forced = primeForce;
    primeForce = false;
    const bool valValid = brightnessValueValid;
    const bool alreadyRead = hardwareReadOk;
    IOLockUnlock(stateLock);

    if (trace) {
        char line[64];
        snprintf(line, sizeof(line), "P valid=%d forced=%d; ", valValid ? 1 : 0, forced ? 1 : 0);
        IOService *probe = findTargetDisplay();
        diagAppend(probe, line);
        if (probe) probe->release();
    }
    if (alreadyRead && !forced) return;

    uint16_t current = 0, maximum = 0;
    const bool readOk = ddcRead(0x10, current, maximum) && maximum;
    IOService *display = findTargetDisplay();

    if (display && trace) {
        IOLockLock(stateLock);
        const unsigned st = ddcStage;
        const unsigned statusU = static_cast<unsigned>(ddcStatus);
        const unsigned rb = ddcReplyBytes;
        const unsigned us = ddcLockMaxUs;
        const unsigned md = static_cast<unsigned>(ddcReadMode);
        IOLockUnlock(stateLock);
        char line[128];
        snprintf(line, sizeof(line), "R ok=%d md=%u us=%u st=%u rc=0x%x rb=%u cur=%u max=%u; ",
                 readOk ? 1 : 0, md, us, st, statusU, rb,
                 static_cast<unsigned>(current), static_cast<unsigned>(maximum));
        diagAppend(display, line);
    }

    if (readOk) {
        IOLockLock(stateLock);
        brightnessMax = maximum;
        hardwareReadOk = true;
        brightnessValueValid = true;
        IOLockUnlock(stateLock);
        if (display) {
            publishBrightness(display, dhddc::percent(current, maximum));
            publishPrimeDiag(display);
            display->release();
        }
        return;
    }

    if (display) publishPrimeDiag(display);

    bool retry = false;
    unsigned fallbackVal = 50;
    IOLockLock(stateLock);
    if (!hardwareReadOk && ++primeAttempts < 6) retry = true;
    fallbackVal = brightnessValueValid ? lastBrightness : 50;
    IOLockUnlock(stateLock);

    if (retry && primeCall) {
        if (display) display->release();
        uint64_t deadline = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(primeCall, deadline);
        return;
    }
    if (display) {
        diagAppend(display, "G giveup; ");
        publishBrightness(display, fallbackVal);
        display->release();
    }
    if (trace) IOLog("DisplayHelper: brightness prime failed; keeping cached value\n");
}

void primeAudioState() {
    if (!audioEnabled) return;
    uint16_t volume = 0, volumeMax = 0, mute = 0, muteMax = 0;
    if (!ddcRead(0x62, volume, volumeMax) || !volumeMax) return;
    IOSleep(45);
    const bool muteReadOk = ddcRead(0x8D, mute, muteMax);
    const dhddc::MuteMode mode = dhddc::detectMuteMode(muteReadOk, muteMax);
    const bool muted = mode == dhddc::MuteMode::VolumeFallback
                           ? (volume == 0)
                           : dhddc::decodeMuted(mode, mute);
    IOLockLock(stateLock);
    audioMax = volumeMax;
    audioMuteMode = mode;
    cachedVolume = dhddc::percent(volume, volumeMax);
    cachedMute = muted;
    cacheValid = true;
    IOLockUnlock(stateLock);
}

void audioWriteWorker(thread_call_param_t, thread_call_param_t) {
    IOLockLock(stateLock);
    audioBusy = true;
    const unsigned volume = audioPendingVolume;
    const bool volumeValid = audioPendingVolumeValid;
    audioPendingVolumeValid = false;
    const bool mute = audioPendingMute;
    const bool muteValid = audioPendingMuteValid;
    audioPendingMuteValid = false;
    const unsigned maxRaw = audioMax;
    const dhddc::MuteMode mode = audioMuteMode;
    const unsigned prevVolume = cacheValid ? cachedVolume : 50;
    IOLockUnlock(stateLock);

    bool wroteVolume = false;
    if (volumeValid) {
        wroteVolume = ddcWrite(0x62, static_cast<uint16_t>(dhddc::rawFromPercent(volume, maxRaw)));
        if (wroteVolume) {
            const bool muted = (volume == 0);
            if (mode == dhddc::MuteMode::Binary01 || mode == dhddc::MuteMode::Mccs12) {
                IOSleep(45);
                ddcWrite(0x8D, dhddc::encodeMuteRaw(mode, muted));
            }
            audioCacheWrite(volume, muted);
        }
    }

    if (muteValid && (!volumeValid || wroteVolume)) {
        if (volumeValid) IOSleep(45);
        const unsigned baseVolume = volumeValid ? volume : prevVolume;
        if (mode == dhddc::MuteMode::Binary01 || mode == dhddc::MuteMode::Mccs12) {
            if (ddcWrite(0x8D, dhddc::encodeMuteRaw(mode, mute))) {
                audioCacheWrite(baseVolume, mute);
            }
        } else {
            // VolumeFallback: emulate mute via VCP 0x62 = 0 while preserving cachedVolume.
            const unsigned targetPercent = mute ? 0 : baseVolume;
            if (ddcWrite(0x62, static_cast<uint16_t>(dhddc::rawFromPercent(targetPercent, maxRaw)))) {
                audioCacheWrite(baseVolume, mute);
            }
        }
    }

    IOLockLock(stateLock);
    const bool more = audioPendingVolumeValid || audioPendingMuteValid;
    if (!more) audioBusy = false;
    IOLockUnlock(stateLock);

    if (more) {
        IOSleep(45);
        if (audioWriteCall) thread_call_enter(audioWriteCall);
    }
}

void queueAudioVolume(unsigned value) {
    if (value > 100) value = 100;
    bool enter = false;
    IOLockLock(stateLock);
    if (cacheValid && cachedVolume == value) {
        IOLockUnlock(stateLock);
        return;
    }
    audioPendingVolume = value;
    audioPendingVolumeValid = true;
    enter = !audioBusy;
    IOLockUnlock(stateLock);
    if (enter && audioWriteCall) thread_call_enter(audioWriteCall);
}

void queueAudioMute(bool muted) {
    bool enter = false;
    IOLockLock(stateLock);
    if (cacheValid && cachedMute == muted) {
        IOLockUnlock(stateLock);
        return;
    }
    audioPendingMute = muted;
    audioPendingMuteValid = true;
    enter = !audioBusy;
    IOLockUnlock(stateLock);
    if (enter && audioWriteCall) thread_call_enter(audioWriteCall);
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

void audioPushToSystem(unsigned volume, bool mute) {
    if (!hardwareValueChanged || !stateLock) return;
    IOService *engine = nullptr;
    IOAudioControl *volCtrl = nullptr;
    IOAudioControl *muteCtrl = nullptr;

    IOLockLock(stateLock);
    if (audioControlsReady && audioEngineService && !audioEngineService->isInactive()) {
        engine = audioEngineService;
        engine->retain();
        if (audioVolumeControl) { volCtrl = audioVolumeControl; volCtrl->retain(); }
        if (audioMuteControl) { muteCtrl = audioMuteControl; muteCtrl->retain(); }
    }
    IOLockUnlock(stateLock);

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
    if (!service) return;
    OSString *reason = OSString::withCString(text);
    if (reason) { service->setProperty("DisplayHelperAudioDiag", reason); reason->release(); }
}

void resetAudioControls() {
    IOAudioControl *oldVol = nullptr;
    IOAudioControl *oldMute = nullptr;
    IOService *oldEngine = nullptr;

    IOLockLock(stateLock);
    oldVol = audioVolumeControl; audioVolumeControl = nullptr;
    oldMute = audioMuteControl; audioMuteControl = nullptr;
    oldEngine = audioEngineService; audioEngineService = nullptr;
    audioControlsReady = false;
    cacheValid = false;
    IOLockUnlock(stateLock);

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

bool installAudioControls(IOService *service) {
    if (!audioEnabled || !isDisplayAudioEngine(service)) return false;
    if (service->getProperty(kAudioOwner)) return true;
    if (hasForeignAudioControl(service)) {
        setAudioDiag(service, "native-present");
        return false;
    }
    if (!createVolumeControl || !createMuteControl || !addDefaultAudioControl ||
        !removeDefaultAudioControl || !setValueChangeHandler) {
        setAudioDiag(service, "symbols-missing");
        IOLog("DisplayHelper: IOAudio symbols unavailable\n");
        return false;
    }

    unsigned volume = 50;
    bool mute = false, valid = false;
    audioCacheRead(volume, mute, valid);
    if (!valid) { volume = 50; mute = false; }

    // createVolumeControl / createMuteControl return objects with retain count = 1.
    // addDefaultAudioControl retains them internally; we keep the initial +1 as our own ref.
    auto *level = static_cast<IOAudioControl *>(createVolumeControl(static_cast<SInt32>(volume), 0, 100,
                                                                   -60 * 65536, 0, kIOAudioControlChannelIDAll,
                                                                   "All Channels", 0, kIOAudioControlUsageOutput));
    if (!level) { setAudioDiag(service, "create-volume-failed"); return false; }
    setValueChangeHandler(level, [](OSObject *, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        unsigned requested = value < 0 ? 0 : (value > 100 ? 100 : static_cast<unsigned>(value));
        queueAudioVolume(requested);
        return kIOReturnSuccess;
    }, service);

    auto *toggle = static_cast<IOAudioControl *>(createMuteControl(mute, kIOAudioControlChannelIDAll, "All Channels", 0,
                                                                  kIOAudioControlUsageOutput));
    if (!toggle) { setAudioDiag(service, "create-mute-failed"); level->release(); return false; }
    setValueChangeHandler(toggle, [](OSObject *, IOAudioControl *, SInt32, SInt32 value) -> IOReturn {
        queueAudioMute(value != 0);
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
        IOLog("DisplayHelper: audio control publish failed 0x%x/0x%x\n", static_cast<unsigned>(lr), static_cast<unsigned>(mr));
        return false;
    }

    IOAudioControl *oldVol = nullptr;
    IOAudioControl *oldMute = nullptr;
    IOService *oldEngine = nullptr;
    IOLockLock(stateLock);
    oldVol = audioVolumeControl;
    oldMute = audioMuteControl;
    oldEngine = audioEngineService;
    audioVolumeControl = level;
    audioMuteControl = toggle;
    audioEngineService = service;
    audioEngineService->retain();
    audioControlsReady = true;
    const unsigned muteModeVal = static_cast<unsigned>(audioMuteMode);
    IOLockUnlock(stateLock);

    if (oldVol) oldVol->release();
    if (oldMute) oldMute->release();
    if (oldEngine) oldEngine->release();

    service->setProperty(kAudioOwner, kOSBooleanTrue);
    setAudioDiag(service, "ok");
    if (trace) {
        char line[64];
        snprintf(line, sizeof(line), "A vol=%u mute=%d mm=%u; ", volume, mute ? 1 : 0, muteModeVal);
        diagAppend(service, line);
    }
    audioPushToSystem(volume, mute);
    IOLog("DisplayHelper: audio controls ready\n");
    return true;
}

void scanAudioEngines() {
    IOLockLock(stateLock);
    const bool ready = audioSymbolsReady;
    IOLockUnlock(stateLock);
    if (!audioEnabled || !ready) return;

    static const char *const kEngineClasses[] = {
        "AppleGFXHDAEngineOutputDP",
        "AppleGFXHDAEngineOutputHDMI",
        "AppleHDAEngineOutputDP",
        "AppleHDAEngineOutputHDMI",
    };

    for (const char *cls : kEngineClasses) {
        OSDictionary *matching = IOService::serviceMatching(cls);
        if (!matching) continue;
        OSIterator *iterator = IOService::getMatchingServices(matching);
        matching->release();
        if (!iterator) continue;

        bool installed = false;
        while (auto *object = iterator->getNextObject()) {
            auto *service = OSDynamicCast(IOService, object);
            if (!isDisplayAudioEngine(service)) continue;

            IOLockLock(stateLock);
            const bool sameEngine = audioControlsReady && audioEngineService == service;
            const bool hadOther = audioControlsReady && audioEngineService != service;
            IOLockUnlock(stateLock);

            if (sameEngine) { installed = true; break; }
            if (hadOther) resetAudioControls();
            if (installAudioControls(service)) { installed = true; break; }
        }
        iterator->release();
        if (installed) break;
    }
}

bool audioTargetPresent() {
    static const char *const kEngineClasses[] = {
        "AppleGFXHDAEngineOutputDP",
        "AppleGFXHDAEngineOutputHDMI",
        "AppleHDAEngineOutputDP",
        "AppleHDAEngineOutputHDMI",
    };
    for (const char *cls : kEngineClasses) {
        OSDictionary *matching = IOService::serviceMatching(cls);
        if (!matching) continue;
        OSIterator *iterator = IOService::getMatchingServices(matching);
        matching->release();
        if (!iterator) continue;
        bool found = false;
        while (auto *object = iterator->getNextObject()) {
            auto *service = OSDynamicCast(IOService, object);
            if (isDisplayAudioEngine(service)) { found = true; break; }
        }
        iterator->release();
        if (found) return true;
    }
    return false;
}

bool ddcInterfaceMatched(void *, void *, IOService *service, IONotifier *) {
    if (!primeCall || !service) return true;
    IOLockLock(stateLock);
    const bool hwReady = hardwareReadOk;
    IOLockUnlock(stateLock);
    if (hwReady) return true;
    if (!hasClass(service, "IOFramebufferI2CInterface")) return true;
    if (!readRateAllowed(1000000000ULL)) return true;
    IOLockLock(stateLock);
    primeAttempts = 0;
    IOLockUnlock(stateLock);
    thread_call_enter(primeCall);
    IOLog("DisplayHelper: I2C interface appeared, retrying brightness read\n");
    return true;
}

bool audioEngineMatched(void *, void *, IOService *service, IONotifier *) {
    if (!audioEnabled || !isDisplayAudioEngine(service)) return true;
    if (service->getProperty(kAudioOwner)) return true;
    if (audioScanCall) {
        IOLockLock(stateLock);
        audioScanAttempts = 0;
        IOLockUnlock(stateLock);
        thread_call_enter(audioScanCall);
    }
    return true;
}

void audioScanWorker(thread_call_param_t, thread_call_param_t) {
    if (!audioEnabled) return;
    IOLockLock(stateLock);
    const bool controlsReady = audioControlsReady;
    IOLockUnlock(stateLock);
    if (controlsReady) return;

    if (audioTargetPresent()) {
        unsigned knownVolume = 0;
        bool knownMuted = false, known = false;
        audioCacheRead(knownVolume, knownMuted, known);
        if (!known) primeAudioState();
        scanAudioEngines();
    }

    IOLockLock(stateLock);
    const bool done = audioControlsReady;
    const bool retry = !done && (++audioScanAttempts < 10);
    IOLockUnlock(stateLock);

    if (retry && audioScanCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(audioScanCall, deadline);
    }
}

bool audioStartHook(void *self, IOService *provider) {
    bool ok = origEngineStart ? origEngineStart(self, provider) : false;
    if (ok && audioScanCall && isDisplayAudioEngine(static_cast<IOService *>(self))) {
        IOLockLock(stateLock);
        audioScanAttempts = 0;
        IOLockUnlock(stateLock);
        thread_call_enter(audioScanCall);
    }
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
        !removeDefaultAudioControl || !setValueChangeHandler) {
        IOLockLock(stateLock);
        audioSymbolsReady = false;
        IOLockUnlock(stateLock);
        IOLog("DisplayHelper: IOAudio symbol resolution failed\n");
        patcher.clearError();
        return;
    }
    IOLockLock(stateLock);
    audioSymbolsReady = true;
    audioScanAttempts = 0;
    IOLockUnlock(stateLock);
    IOLog("DisplayHelper: IOAudio symbols ready\n");
    if (audioScanCall) thread_call_enter(audioScanCall);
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
    // 不在 Lilu 回调线程里同步做 DDC 读，统一交给异步 worker。
    if (audioScanCall) {
        IOLockLock(stateLock);
        audioScanAttempts = 0;
        IOLockUnlock(stateLock);
        thread_call_enter(audioScanCall);
    }
    IOLog("DisplayHelper: AppleGFXHDA hook ready\n");
}

void releaseInitResources() {
    if (i2cPublishNotifier) { i2cPublishNotifier->remove(); i2cPublishNotifier = nullptr; }
    if (i2cMatchedNotifier) { i2cMatchedNotifier->remove(); i2cMatchedNotifier = nullptr; }
    if (audioNotifier) { audioNotifier->remove(); audioNotifier = nullptr; }
    if (writeCall) { thread_call_free(writeCall); writeCall = nullptr; }
    if (audioWriteCall) { thread_call_free(audioWriteCall); audioWriteCall = nullptr; }
    if (primeCall) { thread_call_free(primeCall); primeCall = nullptr; }
    if (audioScanCall) { thread_call_free(audioScanCall); audioScanCall = nullptr; }
    if (diagLock) { IOLockFree(diagLock); diagLock = nullptr; }
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (ddcLock) { IOLockFree(ddcLock); ddcLock = nullptr; }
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

    stateLock = IOLockAlloc();
    ddcLock = IOLockAlloc();
    diagLock = IOLockAlloc();
    writeCall = thread_call_allocate_with_priority(brightnessWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    audioWriteCall = thread_call_allocate_with_priority(audioWriteWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    primeCall = thread_call_allocate_with_priority(primeBrightnessWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    if (!stateLock || !ddcLock || !diagLock || !writeCall || !audioWriteCall || !primeCall) {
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

    auto audioError = LiluAPI::Error::NoError;
    if (audioEnabled) {
        audioScanCall = thread_call_allocate_with_priority(audioScanWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
        audioError = lilu.onKextLoad(&audioKext, 1, audioLoaded);
        if (audioError == LiluAPI::Error::NoError) lilu.onKextLoad(&ioAudioKext, 1, ioAudioLoaded);

        if (OSDictionary *engineMatching = IOService::serviceMatching("IOAudioEngine")) {
            audioNotifier = IOService::addMatchingNotification(gIOMatchedNotification, engineMatching,
                                                              audioEngineMatched, nullptr);
            engineMatching->release();
        }
        if (audioScanCall) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
            thread_call_enter_delayed(audioScanCall, deadline);
        }
    }
    IOLog("DisplayHelper: active ig=%u audio=%u brightness=%d audioEnabled=%d\n",
          static_cast<unsigned>(igError), static_cast<unsigned>(audioError),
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
