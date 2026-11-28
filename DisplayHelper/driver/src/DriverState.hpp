#pragma once
#include <Headers/kern_api.hpp>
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

#include "BrightnessStateMachine.hpp"
#include "CapabilityCache.hpp"
#include "DDCProtocol.hpp"
#include "Safety.hpp"
#include "TopologyMatcher.hpp"

namespace dhdrv {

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

struct DisplayContext {
    // Lifecycle managed under gManagerLock.
    bool active = false;
    uint32_t generation = 0;
    uint32_t inFlight = 0;
    IOService *displayKey = nullptr;
    IOService *display = nullptr; // Retained while active

    // Per-display locks (strict order: gManagerLock -> stateLock; never hold
    // gManagerLock/stateLock/diagLock while acquiring ddcLock, sleeping, or doing I/O).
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
    // Brightness was published optimistically at registerService time before
    // a DDC 0x10 probe confirmed the monitor; gate writes and drop if unsupported.
    bool brightnessOptimistic = false;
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
    bool audioUnsupported = false;
    unsigned audioUnsupportedCount = 0;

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
    // Controls were injected at registerService time with neutral defaults before
    // a DDC 0x62 probe confirmed the monitor; drop them if the probe never succeeds.
    bool audioOptimistic = false;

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

// Shared globals (defined in Plugin.cpp).
extern StartIO gStartIO;
extern FrameGate gFbLock;
extern FrameGate gFbUnlock;
extern UpdateFn gOrigUpdate;
extern PropsFn gOrigProps;
extern IntSetFn gOrigIntSet;
extern RegisterServiceFn gOrigAudioRegisterService;

extern bool gTrace;
extern bool gBrightnessEnabled;
extern bool gAudioEnabled;

extern IOLock *gManagerLock;
extern DisplayContext *gContexts[kMaxDisplays];
extern dhcap::Cache<16> gCapCache;
extern bool gAudioSymbolsReady;
extern unsigned gAudioScanAttempts;
extern thread_call_t gAudioScanCall;

// Common utilities & context management (DisplayContext.cpp).
UInt64 nowNs();
bool hasClass(IORegistryEntry *entry, const char *name);
bool hasClassPrefix(IORegistryEntry *entry, const char *prefix);

bool acquireContextLease(DisplayContext *ctx, IOService *&outDisplay, uint32_t &outGen);
bool isLeaseCurrent(DisplayContext *ctx, uint32_t gen);
void releaseContextLease(DisplayContext *ctx, IOService *display);
void scheduleContextCall(DisplayContext *ctx, thread_call_t call, uint64_t delayMs = 0);

void populateFrameIdentity(DisplayContext *ctx, IOService *frame);
void refreshFrameIdentityFromDisplay(DisplayContext *ctx, IOService *display);
bool displayFramebufferHasI2C(IOService *display);
DisplayContext *findContextByDisplay(IOService *display);
DisplayContext *findContextByAudioEngine(IOService *engine);
DisplayContext *findOrCreateContext(IOService *display);
void deactivateContextByDisplay(IOService *display);
size_t snapshotActiveContexts(DisplayContext **out, size_t maxOut);
void discoverExternalDisplays();

bool lookupCapCache(DisplayContext *ctx, dhcap::Record &out, bool *outExactPort = nullptr);
void saveBrightnessCap(DisplayContext *ctx, unsigned brightnessMax, unsigned lastBrightness);
void saveAudioCap(DisplayContext *ctx, unsigned audioMax, dhddc::MuteMode mode,
                  unsigned lastVolume, bool lastMute);

void diagAppend(DisplayContext *ctx, IOService *targetNode, const char *text);
bool displayTerminated(void *, void *, IOService *service, IONotifier *);

// DDC I2C transport (DDCTransport.cpp).
bool ddcRead(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t &current, uint16_t &maximum);
bool ddcWrite(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t value);

// Brightness subsystem (BrightnessController.cpp).
void brightnessWorker(thread_call_param_t param0, thread_call_param_t);
void primeBrightnessWorker(thread_call_param_t param0, thread_call_param_t);
bool updateHook(IOService *self);
bool integerSetHook(IOService *self, OSDictionary *parameters, const OSSymbol *key, UInt32 value);
IOReturn propsHook(IOService *self, OSObject *properties);
void primeAllDisplays();
bool ddcInterfaceMatched(void *, void *, IOService *service, IONotifier *);

// Audio subsystem (AudioController.cpp).
void audioWriteWorker(thread_call_param_t param0, thread_call_param_t);
void audioPrimeWorker(thread_call_param_t param0, thread_call_param_t);
void resetAudioControls(DisplayContext *ctx);
void audioScanWorker(thread_call_param_t, thread_call_param_t);
bool audioEngineMatched(void *, void *, IOService *service, IONotifier *);
bool audioEngineTerminated(void *, void *, IOService *service, IONotifier *);
void ioAudioLoaded(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size);

}
