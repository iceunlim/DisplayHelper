#include <Headers/plugin_start.hpp>
#include "DriverState.hpp"

namespace dhdrv {

StartIO gStartIO = nullptr;
FrameGate gFbLock = nullptr;
FrameGate gFbUnlock = nullptr;
UpdateFn gOrigUpdate = nullptr;
PropsFn gOrigProps = nullptr;
IntSetFn gOrigIntSet = nullptr;
RegisterServiceFn gOrigAudioRegisterService = nullptr;

bool gTrace = false;
bool gBrightnessEnabled = true;
bool gAudioEnabled = true;

IOLock *gManagerLock = nullptr;
DisplayContext *gContexts[kMaxDisplays] = {};
dhcap::Cache<16> gCapCache;
bool gAudioSymbolsReady = false;
unsigned gAudioScanAttempts = 0;
thread_call_t gAudioScanCall = nullptr;

namespace {

const char *igPaths[] = {"/System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily"};
KernelPatcher::KextInfo igKext = {"com.apple.iokit.IOGraphicsFamily", igPaths, 1, {true}, {}, 0};

const char *ioAudioPaths[] = {"/System/Library/Extensions/IOAudioFamily.kext/IOAudioFamily"};
KernelPatcher::KextInfo ioAudioKext = {"com.apple.iokit.IOAudioFamily", ioAudioPaths, 1, {true}, {}, 0};

IONotifier *i2cPublishNotifier = nullptr;
IONotifier *i2cMatchedNotifier = nullptr;
IONotifier *displayTerminatedNotifier = nullptr;
IONotifier *audioMatchedNotifier = nullptr;
IONotifier *audioTerminatedNotifier = nullptr;

void igLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    if (id != igKext.loadIndex) return;
    gStartIO = reinterpret_cast<StartIO>(patcher.solveSymbol(id, "__ZN25IOFramebufferI2CInterface7startIOEP12IOI2CRequest", address, size));
    gFbLock = reinterpret_cast<FrameGate>(patcher.solveSymbol(id, "__ZN13IOFramebuffer6fbLockEv", address, size));
    gFbUnlock = reinterpret_cast<FrameGate>(patcher.solveSymbol(id, "__ZN13IOFramebuffer8fbUnlockEv", address, size));
    if (!gStartIO || !gFbLock || !gFbUnlock) {
        IOLog("DisplayHelper: IOGraphics symbols unavailable\n");
        patcher.clearError();
        return;
    }
    if (!gBrightnessEnabled) {
        IOLog("DisplayHelper: IOGraphics DDC symbols ready (brightness disabled)\n");
        return;
    }
    KernelPatcher::RouteRequest requests[] = {
        {"__ZN9IODisplay12doIntegerSetEP12OSDictionaryPK8OSSymbolj", integerSetHook, gOrigIntSet},
        {"__ZN9IODisplay13setPropertiesEP8OSObject", propsHook, gOrigProps},
        {"__ZN9IODisplay8doUpdateEv", updateHook, gOrigUpdate},
    };
    if (!patcher.routeMultiple(id, requests, 3, address, size)) {
        IOLog("DisplayHelper: IODisplay routing failed error=%u\n", static_cast<unsigned>(patcher.getError()));
        patcher.clearError();
        return;
    }
    primeAllDisplays();
    IOLog("DisplayHelper: IOGraphics hooks ready\n");
}

void ioAudioLoadedWrapper(void *user, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
    if (id != ioAudioKext.loadIndex) return;
    ioAudioLoaded(user, patcher, id, address, size);
}

void releaseInitResources() {
    if (i2cPublishNotifier) { i2cPublishNotifier->remove(); i2cPublishNotifier = nullptr; }
    if (i2cMatchedNotifier) { i2cMatchedNotifier->remove(); i2cMatchedNotifier = nullptr; }
    if (displayTerminatedNotifier) { displayTerminatedNotifier->remove(); displayTerminatedNotifier = nullptr; }
    if (audioMatchedNotifier) { audioMatchedNotifier->remove(); audioMatchedNotifier = nullptr; }
    if (audioTerminatedNotifier) { audioTerminatedNotifier->remove(); audioTerminatedNotifier = nullptr; }
    if (gAudioScanCall) { thread_call_free(gAudioScanCall); gAudioScanCall = nullptr; }
    if (gManagerLock) { IOLockFree(gManagerLock); gManagerLock = nullptr; }
}

void begin() {
    gTrace = checkKernelArgument("-dhtrace");
    const bool safeMode = checkKernelArgument("-x");
    const bool disabled = checkKernelArgument("-dhoff");
    const bool active = dhpolicy::active(safeMode, disabled);
    if (!active) {
        IOLog("DisplayHelper: disabled (safeMode=%d dhoff=%d)\n", safeMode, disabled);
        return;
    }
    gBrightnessEnabled = dhpolicy::brightnessEnabled(active, checkKernelArgument("-dhnobrightness"));
    gAudioEnabled = dhpolicy::audioEnabled(active, checkKernelArgument("-dhnoaudio"));
    if (!gBrightnessEnabled && !gAudioEnabled) {
        IOLog("DisplayHelper: both brightness and audio disabled; staying passive\n");
        return;
    }

    gManagerLock = IOLockAlloc();
    if (!gManagerLock) {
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

    if (gBrightnessEnabled) {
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
    if (gAudioEnabled) {
        gAudioScanCall = thread_call_allocate_with_priority(audioScanWorker, nullptr, THREAD_CALL_PRIORITY_LOW);
        ioAudioError = lilu.onKextLoad(&ioAudioKext, 1, ioAudioLoadedWrapper);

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
        if (gAudioScanCall) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gAudioScanCall, deadline);
        }
    }
    IOLog("DisplayHelper: active ig=%u ioAudio=%u brightness=%d audioEnabled=%d\n",
          static_cast<unsigned>(igError), static_cast<unsigned>(ioAudioError),
          gBrightnessEnabled ? 1 : 0, gAudioEnabled ? 1 : 0);
}

const char *disableArgs[] = {"-dhoff"};
const char *debugArgs[] = {"-dhtrace"};
const char *betaArgs[] = {"-dhbeta"};

} // namespace
} // namespace dhdrv

PluginConfiguration ADDPR(config) = {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal,
    dhdrv::disableArgs,
    1,
    dhdrv::debugArgs,
    1,
    dhdrv::betaArgs,
    1,
    KernelVersion::Ventura,
    KernelVersion::Tahoe,
    dhdrv::begin
};
