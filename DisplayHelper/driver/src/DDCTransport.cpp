#include "DriverState.hpp"

static_assert(sizeof(IOI2CRequest) == 124 && alignof(IOI2CRequest) == 4,
              "Unexpected IOI2CRequest layout");

namespace dhdrv {

namespace {

class FrameGuard {
    IOService *frame_;
    bool locked_ = false;
public:
    explicit FrameGuard(IOService *f) : frame_(f) {
        if (frame_ && gFbLock && gFbUnlock) {
            gFbLock(frame_);
            locked_ = true;
        }
    }
    ~FrameGuard() {
        if (locked_) gFbUnlock(frame_);
    }
    bool valid() const { return locked_; }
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
        status1 = gStartIO(iface, &sendReq);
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
        status2 = gStartIO(iface, &recvReq);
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
        status = gStartIO(iface, &request);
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

bool refreshEndpointLocked(DisplayContext *ctx, IOService *display, uint8_t probeVcp) {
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
    } else if (gStartIO && gFbLock && gFbUnlock) {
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

} // namespace

bool ddcRead(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t &current, uint16_t &maximum) {
    if (!ctx || !display || !gStartIO || !gFbLock || !gFbUnlock || !ctx->ddcLock) {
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
    if (gTrace) IOLog("DisplayHelper: ddc get 0x%02x ok=%d mode=%u lockUs=%u\n",
                      code, ok, static_cast<unsigned>(mode), lockUs);
    return ok;
}

bool ddcWrite(DisplayContext *ctx, IOService *display, uint8_t code, uint16_t value) {
    if (!ctx || !display || !gStartIO || !gFbLock || !gFbUnlock || !ctx->ddcLock) return false;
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
            IOReturn status = gStartIO(ctx->iface, &request);
            ok = status == kIOReturnSuccess && request.result == kIOReturnSuccess;
            if (ok) ctx->ifaceVerified = true;
        }
    }
    IOLockUnlock(ctx->ddcLock);
    if (gTrace) IOLog("DisplayHelper: ddc set 0x%02x=%u ok=%d\n", code, value, ok);
    return ok;
}

}
