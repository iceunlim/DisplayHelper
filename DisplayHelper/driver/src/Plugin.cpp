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

IOLock *stateLock = nullptr;
IOLock *ddcLock = nullptr;
thread_call_t writeCall = nullptr;
thread_call_t audioWriteCall = nullptr;
thread_call_t primeCall = nullptr;

IOService *gDisplay = nullptr;
IOService *gFrame = nullptr;
IOService *gIface = nullptr;

// DDC 读必须等显示器回复（Get VCP 的 minReplyDelay），整个事务占住显示管线锁：
// 实测本机单次读约 47ms，写（无回复事务）约 3ms。占锁期间光标和画面更新被阻塞，
// 表现为可见的卡顿。因此运行期不做任何轮询读，量程只在开机早期读一次并缓存。
unsigned brightnessMax = 100;
unsigned audioMax = 100;
unsigned lastBrightness = 0;
bool brightnessValueValid = false;
// 是否已经从显示器读回过真实值。写入（包括 CoreBrightness 登录时推过来的值）
// 不能代表硬件状态，只有成功读一次才算；否则读重试会被提前终止。
bool hardwareReadOk = false;
unsigned primeAttempts = 0;
// 重新枚举时强制读一次（即使已有缓存值）；开机自动重试则在拿到可信值后停止。
bool primeForce = false;
UInt64 lastAttachReadNs = 0;

IOService *diagService = nullptr;
char diagLog[1024] = {};
unsigned diagLogLen = 0;
unsigned doUpdateCount = 0;
// DDC 读失败阶段：0=成功 1=符号缺失 2=端点发现失败 3=startIO 失败 4=事务失败 5=回复解码失败
unsigned ddcStage = 6;
IOReturn ddcStatus = 0;
unsigned ddcReplyBytes = 0;
UInt64 lastDiagPublishNs = 0;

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

IONotifier *audioNotifier = nullptr;
thread_call_t audioScanCall = nullptr;
unsigned audioScanAttempts = 0;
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
    if (!startIO || !fbLock || !fbUnlock || !ddcLock) { ddcStage = 1; return false; }
    IOLockLock(ddcLock);
    bool ok = false;
    ddcStage = 2;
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
        ddcStage = 7;
        if (guard.valid()) {
            IOReturn status = startIO(gIface, &request);
            ddcStatus = status;
            ddcReplyBytes = request.replyBytes;
            if (status != kIOReturnSuccess) {
                ddcStage = 3;
            } else if (request.result != kIOReturnSuccess) {
                ddcStage = 4;
            } else {
                auto value = dhddc::decode(reply, request.replyBytes, code);
                if (value.valid) {
                    current = value.current;
                    maximum = value.maximum;
                    ok = true;
                    ddcStage = 0;
                } else {
                    ddcStage = 5;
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
    if (ok) lastBrightness = value;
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
    lastBrightness = value;
    brightnessValueValid = true;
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

// 0–100 的 UI 百分比换算成显示器原始值见 dhddc::rawFromPercent。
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
        // 只写不读：Set VCP 不需要回复事务，一次约 3ms；读回一次约 47ms，
        // 且会占住显示管线锁造成可见卡顿，所以 UI 直接采用请求值。
        const unsigned target = dhddc::rawFromPercent(requested, brightnessMax);
        char line[64];
        const bool wrote = ddcWrite(0x10, static_cast<uint16_t>(target));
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

// Windows / Linux 在"发现自己挂上了显示器"时会读一次当前值（开机、热插拔、
// 重新枚举都算），之后只写不读。这里用同样的模型：重枚举时补一次读，
// 30 秒限流，避免参数反复丢失时退化成轮询。
UInt64 lastReadAttemptNs = 0;

// 读取限流：事件可能成串到来（接口注册、doUpdate 连发），用时间窗合并。
bool readRateAllowed(UInt64 intervalNs) {
    UInt64 now = 0;
    clock_get_uptime(&now);
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    IOLockLock(stateLock);
    const bool allowed = !lastReadAttemptNs ||
                         (ns > lastReadAttemptNs && ns - lastReadAttemptNs > intervalNs);
    if (allowed) lastReadAttemptNs = ns;
    IOLockUnlock(stateLock);
    return allowed;
}

bool attachReadAllowed() {
    UInt64 now = 0;
    clock_get_uptime(&now);
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    IOLockLock(stateLock);
    const bool allowed = !lastAttachReadNs ||
                         (ns > lastAttachReadNs && ns - lastAttachReadNs > 30000000000ULL);
    if (allowed) lastAttachReadNs = ns;
    IOLockUnlock(stateLock);
    return allowed;
}

// -dhtrace 下的诊断：日志在本机读不到，改为把 doUpdate 次数写进 registry，
// 用 ioreg 就能判断"打开控制中心/显示器设置是否触发 doUpdate"。1 秒限频，
// 避免属性写入本身引起额外调用。
void publishDoUpdateCount(IOService *display) {
    UInt64 now = 0;
    clock_get_uptime(&now);
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    if (lastDiagPublishNs && ns > lastDiagPublishNs && ns - lastDiagPublishNs < 1000000000ULL) return;
    lastDiagPublishNs = ns;
    OSNumber *number = OSNumber::withNumber(doUpdateCount, 32);
    if (!number) return;
    // 写到父节点（IODisplayConnect）而不是 IODisplay 自己，避免属性变更反过来
    // 影响 display 的更新流程，污染计数。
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
    if (trace && isTargetDisplay(self)) {
        doUpdateCount++;
        publishDoUpdateCount(self);
    }
    if (!isTargetDisplay(self)) return result;
    // 还没有从硬件读到过真实值：把 doUpdate 当成事件，异步补读一次（5 秒限流）。
    // 读放在 worker 线程，不在 IODisplay 的调用线程上等 47ms。
    if (!hardwareReadOk) {
        if (primeCall && readRateAllowed(5000000000ULL)) {
            primeAttempts = 0;
            thread_call_enter(primeCall);
        }
        return result;
    }
    if (hasOwnedBrightness(self)) return result;
    // 参数被系统清掉（HDR 切换、唤醒、热插拔、daemon 重启）：先立即用缓存值把滑条补回来，
    // 再由 worker 异步读一次显示器真实值。
    publishBrightness(self, brightnessValueValid ? lastBrightness : 50);
    if (primeCall && attachReadAllowed()) {
        primeAttempts = 0;
        primeForce = true;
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
    // 开机第一次挂上显示器：读一次当前值；失败会继续重试直到成功或有界窗口用完。
    primeAttempts = 0;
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

// 开机早期的 DDC 读：WindowServer 接管画面之前完成，用户看不到这一帧延迟。
// 读失败说明显示器 DDC 还没就绪，开机路径有限次重试（最多 5 次、间隔 2s）；
// 重枚举路径不重试。最终仍失败就保留缓存值（没有缓存时用 50），保证滑条存在。
// 开机阶段的事件日志。IOLog 在本机读不到（dmesg 环形缓冲几秒就被冲掉），
// 所以把关键事件追加到 registry 字符串里，重启后任意时刻都能用 ioreg 读取。
// 我们的 IOService 实例（IOResources 下的 DisplayHelper）是稳定的日志落点，
// 不依赖能否找到目标显示器；找到显示器时同时挂到它的父节点便于就地查看。
void diagPublish(const char *text) {
    if (!diagService) {
        OSDictionary *matching = IOService::serviceMatching("DisplayHelper");
        if (matching) {
            OSIterator *iterator = IOService::getMatchingServices(matching);
            matching->release();
            if (iterator) {
                if (auto *object = iterator->getNextObject()) {
                    auto *service = OSDynamicCast(IOService, object);
                    if (service) { diagService = service; diagService->retain(); }
                }
                iterator->release();
            }
        }
    }
    if (!diagService) return;
    OSString *log = OSString::withCString(text);
    if (log) { diagService->setProperty("DisplayHelperDiagLog", log); log->release(); }
}

void diagAppend(IOService *display, const char *text) {
    if (!trace || !text) return;
    for (const char *p = text; *p && diagLogLen + 1 < sizeof(diagLog); ++p) diagLog[diagLogLen++] = *p;
    diagLog[diagLogLen] = 0;
    diagPublish(diagLog);
    if (!display) return;
    OSString *log = OSString::withCString(diagLog);
    if (!log) return;
    IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane);
    if (parent) { parent->setProperty("DisplayHelperDiagLog", log); parent->release(); }
    else display->setProperty("DisplayHelperDiagLog", log);
    log->release();
}

// 把最近一次 DDC 读的失败阶段与 IOReturn 写进 registry，便于用 ioreg 定位
// （本机 IOLog 读不到）。只挂在父节点上，不影响 display 自身更新流程。
void publishPrimeDiag(IOService *display) {
    if (!trace || !display) return;
    IORegistryEntry *parent = display->copyParentEntry(gIOServicePlane);
    IORegistryEntry *target = parent ? parent : display;
    OSNumber *stage = OSNumber::withNumber(ddcStage, 32);
    if (stage) { target->setProperty("DisplayHelperDdcStage", stage); stage->release(); }
    OSNumber *status = OSNumber::withNumber(static_cast<unsigned>(ddcStatus), 32);
    if (status) { target->setProperty("DisplayHelperDdcStatus", status); status->release(); }
    OSNumber *bytes = OSNumber::withNumber(ddcReplyBytes, 32);
    if (bytes) { target->setProperty("DisplayHelperDdcReplyBytes", bytes); bytes->release(); }
    OSNumber *attempts = OSNumber::withNumber(primeAttempts, 32);
    if (attempts) { target->setProperty("DisplayHelperPrimeAttempts", attempts); attempts->release(); }
    if (parent) parent->release();
}

void primeBrightnessWorker(thread_call_param_t, thread_call_param_t) {
    const bool forced = primeForce;
    primeForce = false;
    {
        char line[64];
        snprintf(line, sizeof(line), "P valid=%d forced=%d; ", brightnessValueValid ? 1 : 0, forced ? 1 : 0);
        IOService *probe = findTargetDisplay();
        diagAppend(probe, line);
        if (probe) probe->release();
    }
    if (hardwareReadOk && !forced) return;
    uint16_t current = 0, maximum = 0;
    const bool readOk = ddcRead(0x10, current, maximum) && maximum;
    IOService *display = findTargetDisplay();
    if (display) {
        char line[96];
        snprintf(line, sizeof(line), "R ok=%d stage=%u st=0x%x rb=%u cur=%u max=%u; ",
                 readOk ? 1 : 0, ddcStage, static_cast<unsigned>(ddcStatus), ddcReplyBytes,
                 static_cast<unsigned>(current), static_cast<unsigned>(maximum));
        diagAppend(display, line);
    }
    if (readOk) {
        brightnessMax = maximum;
        hardwareReadOk = true;
        brightnessValueValid = true;
        if (display) {
            publishBrightness(display, dhddc::percent(current, maximum));
            publishPrimeDiag(display);
            display->release();
        }
        return;
    }
    if (display) publishPrimeDiag(display);
    // 接口/doUpdate 事件是主触发源；只有它们都没来时，才走这里的兜底重试
    // （最多 6 次 × 5s）。放弃后保留兜底值，用户第一次调节会用真实写入覆盖。
    if (!hardwareReadOk && ++primeAttempts < 6 && primeCall) {
        if (display) display->release();
        uint64_t deadline = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(primeCall, deadline);
        return;
    }
    if (!hardwareReadOk && display) diagAppend(display, "G giveup; ");
    if (display) {
        publishBrightness(display, brightnessValueValid ? lastBrightness : 50);
        display->release();
    }
    if (trace) IOLog("DisplayHelper: brightness prime failed; keeping cached value\n");
}

void primeAudioState() {
    if (!audioEnabled) return;
    uint16_t volume = 0, volumeMax = 0, mute = 0, muteMax = 0;
    if (!ddcRead(0x62, volume, volumeMax) || !volumeMax) return;
    audioMax = volumeMax;
    bool muted = false;
    if (ddcRead(0x8D, mute, muteMax) && muteMax) muted = mute != 0;
    audioCacheWrite(dhddc::percent(volume, volumeMax), muted);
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
        wrote = ddcWrite(0x62, static_cast<uint16_t>(dhddc::rawFromPercent(volume, audioMax)));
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

bool audioTargetEngine(IOService *service) {
    if (!service) return false;
    auto *description = OSDynamicCast(OSString, service->getProperty("IOAudioEngineDescription"));
    const char *text = description ? description->getCStringNoCopy() : nullptr;
    if (!targetAll && text && strcmp(text, "RV300Pro Max")) return false;
    return true;
}

// 把硬件侧读到的音量/静音推回系统，让 coreaudiod 记住的是显示器实际状态，
// 而不是它上次会话的旧值。必须在音频引擎的 workloop 上执行。
struct AudioSyncArgs { unsigned volume; bool mute; };

IOReturn audioWorkloopSync(OSObject *, void *arg0, void *, void *, void *) {
    auto *args = static_cast<AudioSyncArgs *>(arg0);
    if (!args || !hardwareValueChanged) return kIOReturnBadArgument;
    if (audioVolumeControl) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->volume), 32);
        if (number) { hardwareValueChanged(audioVolumeControl, number); number->release(); }
    }
    if (audioMuteControl) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(args->mute ? 1 : 0), 32);
        if (number) { hardwareValueChanged(audioMuteControl, number); number->release(); }
    }
    return kIOReturnSuccess;
}

void audioPushToSystem(unsigned volume, bool mute) {
    if (!hardwareValueChanged || !audioControlsReady) return;
    if (!audioEngineService || audioEngineService->isInactive()) return;
    IOWorkLoop *workLoop = audioEngineService->getWorkLoop();
    if (!workLoop) return;
    AudioSyncArgs args = {volume, mute};
    workLoop->runAction(audioWorkloopSync, audioEngineService, &args, nullptr, nullptr, nullptr);
}

// 日志在部分系统上读不到，把安装结果写到 registry 便于用 ioreg 诊断。
void setAudioDiag(IOService *service, const char *text) {
    if (!service) return;
    OSString *reason = OSString::withCString(text);
    if (reason) { service->setProperty("DisplayHelperAudioDiag", reason); reason->release(); }
}

bool installAudioControls(IOService *service) {
    if (!audioEnabled || !service) return false;
    if (!hasClass(service, "AppleGFXHDAEngineOutputDP")) return false;
    if (service->getProperty(kAudioOwner)) return true;
    if (!audioTargetEngine(service)) return false;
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
    auto *level = static_cast<IOAudioControl *>(createVolumeControl(static_cast<SInt32>(volume), 0, 100,
                                                                   -60 * 65536, 0, kIOAudioControlChannelIDAll,
                                                                   "All Channels", 0, kIOAudioControlUsageOutput));
    if (!level) { setAudioDiag(service, "create-volume-failed"); return false; }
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
    if (!toggle) { setAudioDiag(service, "create-mute-failed"); level->release(); return false; }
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
        setAudioDiag(service, "publish-failed");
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
    setAudioDiag(service, "ok");
    {
        char line[64];
        snprintf(line, sizeof(line), "A vol=%u mute=%d; ", volume, mute ? 1 : 0);
        diagAppend(service, line);
    }
    audioPushToSystem(volume, mute);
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

// 引擎完成匹配后由 IOKit 回调这里。子类覆盖了 start，patch 基类 start 不可靠，
// 所以安装以这条通知为主路径；失败（符号未就绪等）交给有界的补扫。
// 真正的"就绪"事件：DDC 读失败阶段 stage=2 就是因为 IOFramebufferI2CInterface
// 还没被创建。接口一出现就补读一次，而不是靠定时轮询。
bool ddcInterfaceMatched(void *, void *, IOService *service, IONotifier *) {
    if (hardwareReadOk || !primeCall || !service) return true;
    if (!hasClass(service, "IOFramebufferI2CInterface")) return true;
    if (!readRateAllowed(1000000000ULL)) return true;
    primeAttempts = 0;
    thread_call_enter(primeCall);
    IOLog("DisplayHelper: I2C interface appeared, retrying brightness read\n");
    return true;
}

bool audioEngineMatched(void *, void *, IOService *service, IONotifier *) {
    if (!audioEnabled || !service) return true;
    if (!hasClass(service, "AppleGFXHDAEngineOutputDP")) return true;
    if (service->getProperty(kAudioOwner)) return true;
    // 引擎匹配 = 显示器的音频路径已经就绪（等价于"显示器上电完成"）。
    // 交给 worker：先补读一次真实音量/静音，再注入 control，避免把 DDC 读
    // 放在 IOKit 的通知线程上。
    if (audioScanCall) {
        audioScanAttempts = 0;
        thread_call_enter(audioScanCall);
        return true;
    }
    installAudioControls(service);
    return true;
}

bool audioTargetPresent() {
    OSDictionary *matching = IOService::serviceMatching("AppleGFXHDAEngineOutputDP");
    if (!matching) return false;
    OSIterator *iterator = IOService::getMatchingServices(matching);
    matching->release();
    if (!iterator) return false;
    bool found = false;
    while (auto *object = iterator->getNextObject()) {
        auto *service = OSDynamicCast(IOService, object);
        if (service && hasClass(service, "AppleGFXHDAEngineOutputDP") && audioTargetEngine(service)) {
            found = true;
            break;
        }
    }
    iterator->release();
    return found;
}

void audioScanWorker(thread_call_param_t, thread_call_param_t) {
    if (!audioEnabled) return;
    if (audioControlsReady) return;
    // 只有在目标引擎已经出现时才读 DDC：没有引擎时读出来的值也无处可用，
    // 白白多一次 47ms 的开机事务。
    if (audioTargetPresent()) {
        unsigned knownVolume = 0;
        bool knownMuted = false, known = false;
        audioCacheRead(knownVolume, knownMuted, known);
        if (!known) primeAudioState();
        scanAudioEngines();
    }
    if (audioControlsReady) return;
    // 有界补扫：只做 registry 扫描与 control 注入，不读 DDC；最多 10 次、间隔 3s，
    // 覆盖开机阶段引擎启动较慢的情况；此后的热插拔由 matched 通知负责。
    if (++audioScanAttempts < 10 && audioScanCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(audioScanCall, deadline);
    }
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
    // 用于把硬件读到的电压值推回系统，避免 coreaudiod 的旧记忆覆盖显示器状态。
    hardwareValueChanged = reinterpret_cast<HardwareChangedFn>(patcher.solveSymbol(id,
        "__ZN14IOAudioControl20hardwareValueChangedEP8OSObject", address, size));
    if (!createVolumeControl || !createMuteControl || !addDefaultAudioControl ||
        !removeDefaultAudioControl || !setValueChangeHandler) {
        audioSymbolsReady = false;
        IOLog("DisplayHelper: IOAudio symbol resolution failed\n");
        patcher.clearError();
        return;
    }
    audioSymbolsReady = true;
    IOLog("DisplayHelper: IOAudio symbols ready\n");
    // 若 IOAudioFamily 晚于 AppleGFXHDA 加载，已有引擎不会被 start hook 覆盖，
    // 这里补扫一次（只做 registry 扫描与 control 注入，不读 DDC）。
    scanAudioEngines();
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
    // 缓存显示器真实音量/静音，再补一次扫描：如果引擎在本 hook 安装前就已经
    // start 过，靠这次补上 control。之后新起的引擎由 audioStartHook 处理。
    primeAudioState();
    scanAudioEngines();
    IOLog("DisplayHelper: AppleGFXHDA hook ready\n");
}

void releaseInitResources() {
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (ddcLock) { IOLockFree(ddcLock); ddcLock = nullptr; }
    if (writeCall) { thread_call_free(writeCall); writeCall = nullptr; }
    if (audioWriteCall) { thread_call_free(audioWriteCall); audioWriteCall = nullptr; }
    if (primeCall) { thread_call_free(primeCall); primeCall = nullptr; }
    if (audioScanCall) { thread_call_free(audioScanCall); audioScanCall = nullptr; }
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
    stateLock = IOLockAlloc();
    ddcLock = IOLockAlloc();
    writeCall = thread_call_allocate_with_priority(brightnessWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    audioWriteCall = thread_call_allocate_with_priority(audioWriteWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    primeCall = thread_call_allocate_with_priority(primeBrightnessWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
    if (!stateLock || !ddcLock || !writeCall || !audioWriteCall || !primeCall) {
        releaseInitResources();
        IOLog("DisplayHelper: allocation failed; staying passive\n");
        return;
    }
    // 接口"注册"和"匹配完成"各监听一次：前者早、后者晚，任一时刻可用即可。
    OSDictionary *i2cPublish = IOService::serviceMatching("IOFramebufferI2CInterface");
    if (i2cPublish) {
        IOService::addMatchingNotification(gIOPublishNotification, i2cPublish, ddcInterfaceMatched, nullptr);
        i2cPublish->release();
    }
    OSDictionary *i2cMatched = IOService::serviceMatching("IOFramebufferI2CInterface");
    if (i2cMatched) {
        IOService::addMatchingNotification(gIOMatchedNotification, i2cMatched, ddcInterfaceMatched, nullptr);
        i2cMatched->release();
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
        audioScanCall = thread_call_allocate_with_priority(audioScanWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
        // 主路径：引擎匹配完成时由 IOKit 通知我们装 control（含注册前已存在的引擎）。
        OSDictionary *engineMatching = IOService::serviceMatching("AppleGFXHDAEngineOutputDP");
        if (engineMatching) {
            audioNotifier = IOService::addMatchingNotification(gIOMatchedNotification, engineMatching,
                                                              audioEngineMatched, nullptr);
            engineMatching->release();
        }
        // 兜底：符号或引擎出现较晚时做有限次扫描，只扫 registry，不读 DDC。
        if (audioScanCall) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
            thread_call_enter_delayed(audioScanCall, deadline);
        }
    }
    IOLog("DisplayHelper: hooks ig=%u audio=%u enabled=1\n",
          static_cast<unsigned>(igError), static_cast<unsigned>(audioError));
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
