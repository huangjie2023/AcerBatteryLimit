#include "AcerBatteryLimit.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>

#define LOG(fmt, ...) IOLog("AcerBatteryLimit: " fmt "\n", ##__VA_ARGS__)

static uint64_t getCurrentMonotonicNs() {
    uint64_t absTime = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(absTime, &ns);
    return ns;
}

static void parseBEGBStatus(AcerBatteryStatusResponse &resp, IOReturn ret) {
    resp.acpiReturn = static_cast<uint32_t>(ret);
    resp.protocolVersion = ACER_BATTERY_PROTO_VER;
    if (ret == kIOReturnSuccess && resp.rawLen >= 5) {
        /*
         * Exact BEGB layout (8 bytes, verified from frederik-h/acer-wmi-battery
         * and live AN515-44 response):
         *   [0]    = uFunctionList      (0x01 = Health Mode, 0x02 = Calibration)
         *   [1..2] = uReturn[2]         (both 0 on success)
         *   [3]    = uFunctionStatus[0] (Health Mode 80%: 1=ON, 0=OFF)
         *   [4]    = uFunctionStatus[1] (Calibration Mode: 1=ON, 0=OFF)
         */
        resp.firmwareReturn = (resp.rawBytes[1] != 0) ? resp.rawBytes[1] : resp.rawBytes[2];
        if (resp.firmwareReturn == 0) {
            resp.supported          = ((resp.rawBytes[0] & 0x01) != 0) ? 1 : 0;
            resp.enabled            = (resp.rawBytes[3] != 0) ? 1 : 0;
            resp.calibrationEnabled = (resp.rawBytes[4] != 0) ? 1 : 0;
        }
    } else {
        resp.firmwareReturn = 0xFF;
    }
}

/* -------------------------------------------------------------------------- */
/* AcerBatteryLimit (IOService)                                               */
/* -------------------------------------------------------------------------- */

OSDefineMetaClassAndStructors(AcerBatteryLimit, IOService)

bool AcerBatteryLimit::init(OSDictionary *dictionary) {
    if (!IOService::init(dictionary)) {
        return false;
    }
    fWmid = nullptr;
    fLastSetTimeNs = 0;
    fLock = IOLockAlloc();
    if (!fLock) {
        return false;
    }
    return true;
}

IOACPIPlatformDevice *AcerBatteryLimit::findWMIDDevice() {
    OSDictionary *matching = IOService::serviceMatching("IOACPIPlatformDevice");
    if (!matching) {
        return nullptr;
    }

    OSIterator *iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) {
        return nullptr;
    }

    IOACPIPlatformDevice *found = nullptr;
    while (OSObject *obj = iter->getNextObject()) {
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, obj);
        if (!dev) {
            continue;
        }
        const char *name = dev->getName();
        if (name && strcmp(name, "WMID") == 0) {
            if (dev->validateObject("WMBE") == kIOReturnSuccess) {
                dev->retain();
                found = dev;
                break;
            }
        }
    }

    iter->release();
    return found;
}

IOACPIPlatformDevice *AcerBatteryLimit::ensureWMIDDeviceLocked() {
    if (!fWmid) {
        fWmid = findWMIDDevice();
        if (fWmid) {
            LOG("Bound to ACPI device WMID (WMBE validated)");
        }
    }
    return fWmid;
}

IOReturn AcerBatteryLimit::evaluateWMBE(uint32_t methodId,
                                        const void *inBuf, uint32_t inLen,
                                        uint8_t *outBuf, uint32_t outCap, uint8_t *outLen) {
    if (!fWmid) {
        return kIOReturnNotFound;
    }

    OSNumber *arg0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *arg1 = OSNumber::withNumber(static_cast<unsigned long long>(methodId), 32);
    OSData   *arg2 = OSData::withBytes(inBuf, inLen);

    if (!arg0 || !arg1 || !arg2) {
        OSSafeReleaseNULL(arg0);
        OSSafeReleaseNULL(arg1);
        OSSafeReleaseNULL(arg2);
        return kIOReturnNoMemory;
    }

    OSObject *params[3] = { arg0, arg1, arg2 };
    OSObject *result = nullptr;

    IOReturn ret = fWmid->evaluateObject("WMBE", &result, params, 3);

    arg0->release();
    arg1->release();
    arg2->release();

    if (outLen) {
        *outLen = 0;
    }

    if (ret == kIOReturnSuccess && result) {
        OSData *resData = OSDynamicCast(OSData, result);
        if (resData) {
            uint32_t len = resData->getLength();
            uint32_t copyLen = (len < outCap) ? len : outCap;
            if (copyLen > 0 && outBuf) {
                memcpy(outBuf, resData->getBytesNoCopy(), copyLen);
            }
            if (outLen) {
                *outLen = (len > 255) ? 255 : static_cast<uint8_t>(len);
            }
        } else {
            LOG("WMBE(0x%02x) returned unexpected non-OSData object", methodId);
            ret = kIOReturnInvalid;
        }
    }

    OSSafeReleaseNULL(result);
    return ret;
}

void AcerBatteryLimit::publishStatusPropertiesLocked(const AcerBatteryStatusResponse &resp) {
    setProperty("ProtocolVersion", static_cast<unsigned long long>(resp.protocolVersion), 16);
    setProperty("WMIDFound", resp.wmidFound != 0);
    setProperty("HealthModeSupported", resp.supported != 0);
    setProperty("HealthModeEnabled", resp.enabled != 0);
    setProperty("CalibrationModeEnabled", resp.calibrationEnabled != 0);
    setProperty("FirmwareReturn", static_cast<unsigned long long>(resp.firmwareReturn), 8);
    if (resp.rawLen > 0) {
        uint32_t len = (resp.rawLen <= sizeof(resp.rawBytes)) ? resp.rawLen : sizeof(resp.rawBytes);
        OSData *rawData = OSData::withBytes(resp.rawBytes, len);
        if (rawData) {
            setProperty("LastStatusRaw", rawData);
            rawData->release();
        }
    }
}

void AcerBatteryLimit::queryStatusLocked(AcerBatteryStatusResponse *outResp) {
    memset(outResp, 0, sizeof(*outResp));
    outResp->protocolVersion = ACER_BATTERY_PROTO_VER;

    IOACPIPlatformDevice *dev = ensureWMIDDeviceLocked();
    if (!dev) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnNotFound);
        outResp->firmwareReturn = 0xFF;
        return;
    }

    outResp->wmidFound = 1;
    uint8_t inBuf[4] = { ACER_BATTERY_NO_PRIMARY, ACER_HEALTH_FUNC_LIMIT_80, 0x00, 0x00 };
    IOReturn ret = evaluateWMBE(ACER_WMBE_METHOD_GET_HEALTH_STATUS,
                                inBuf, sizeof(inBuf),
                                outResp->rawBytes, sizeof(outResp->rawBytes), &outResp->rawLen);
    parseBEGBStatus(*outResp, ret);
    publishStatusPropertiesLocked(*outResp);
}

bool AcerBatteryLimit::start(IOService *provider) {
    if (!IOService::start(provider)) {
        return false;
    }

    /*
     * Safety-first boot: NEVER trigger SW SMI 0xD0 during early boot while
     * SMCBatteryManager / AppleACPIEC are still initializing. Only locate
     * and validate WMID/WMBE on demand.
     */
    LOG("Starting AcerBatteryLimit driver v1.1.0 (zero-SMI boot)");

    IOLockLock(fLock);
    IOACPIPlatformDevice *dev = ensureWMIDDeviceLocked();
    setProperty("ProtocolVersion", static_cast<unsigned long long>(ACER_BATTERY_PROTO_VER), 16);
    setProperty("WMIDFound", dev != nullptr);
    IOLockUnlock(fLock);

    setProperty("IOUserClientClass", "AcerBatteryLimitUserClient");
    registerService();
    return true;
}

void AcerBatteryLimit::stop(IOService *provider) {
    if (fLock) {
        IOLockLock(fLock);
        OSSafeReleaseNULL(fWmid);
        IOLockUnlock(fLock);
    }
    IOService::stop(provider);
}

void AcerBatteryLimit::free() {
    OSSafeReleaseNULL(fWmid);
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

IOReturn AcerBatteryLimit::queryHealthStatus(AcerBatteryStatusResponse *outResp) {
    if (!outResp) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    queryStatusLocked(outResp);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn AcerBatteryLimit::setHealthMode(bool enable, AcerBatterySetResponse *outResp) {
    if (!outResp) {
        return kIOReturnBadArgument;
    }
    memset(outResp, 0, sizeof(*outResp));

    IOLockLock(fLock);
    IOACPIPlatformDevice *dev = ensureWMIDDeviceLocked();
    if (!dev) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnNotFound);
        outResp->firmwareReturn = 0xFF;
        outResp->postStatus.protocolVersion = ACER_BATTERY_PROTO_VER;
        outResp->postStatus.acpiReturn = static_cast<uint32_t>(kIOReturnNotFound);
        outResp->postStatus.firmwareReturn = 0xFF;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    outResp->wmidFound = 1;

    /* 1. Anti-spam cooldown guard (3 seconds between hardware writes) */
    uint64_t nowNs = getCurrentMonotonicNs();
    if (fLastSetTimeNs != 0 && (nowNs - fLastSetTimeNs) < kMinSetCooldownNs) {
        outResp->cooldownBlocked = 1;
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnBusy);
        outResp->firmwareReturn = 0x00;
        queryStatusLocked(&outResp->postStatus);
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    /* 2. Read current EC state first: refuse if unsupported or calibration is active, skip if no-op */
    AcerBatteryStatusResponse preStatus;
    queryStatusLocked(&preStatus);
    if (preStatus.acpiReturn != static_cast<uint32_t>(kIOReturnSuccess) || preStatus.firmwareReturn != 0) {
        outResp->acpiReturn = preStatus.acpiReturn;
        outResp->firmwareReturn = preStatus.firmwareReturn;
        outResp->postStatus = preStatus;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    if (!preStatus.supported || preStatus.calibrationEnabled) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnUnsupported);
        outResp->firmwareReturn = 0xFE;
        outResp->postStatus = preStatus;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    if ((preStatus.enabled != 0) == enable) {
        /* Already in desired state: do NOT fire unnecessary SW SMI 0xD0 */
        outResp->skippedNoOp = 1;
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnSuccess);
        outResp->firmwareReturn = 0;
        outResp->postStatus = preStatus;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    /* 3. Pause 100ms after pre-check SMI, then execute single WMBE(0x15) write (uFunctionMask strictly 0x01) */
    IOSleep(100);
    uint8_t inBuf[8] = {
        ACER_BATTERY_NO_PRIMARY,
        ACER_HEALTH_FUNC_LIMIT_80,
        static_cast<uint8_t>(enable ? 0x01 : 0x00),
        0x00, 0x00, 0x00, 0x00, 0x00
    };

    fLastSetTimeNs = nowNs;
    IOReturn ret = evaluateWMBE(ACER_WMBE_METHOD_SET_HEALTH_MODE,
                                inBuf, sizeof(inBuf),
                                outResp->rawBytes, sizeof(outResp->rawBytes), &outResp->rawLen);
    outResp->acpiReturn = static_cast<uint32_t>(ret);

    if (ret == kIOReturnSuccess && outResp->rawLen >= 1) {
        outResp->firmwareReturn = outResp->rawBytes[0];
        LOG("SetHealthMode(%u): len=%u raw=%02x %02x %02x %02x (uReturn=%u)",
            enable ? 1 : 0, outResp->rawLen,
            outResp->rawBytes[0], outResp->rawBytes[1], outResp->rawBytes[2], outResp->rawBytes[3],
            outResp->firmwareReturn);
    } else {
        outResp->firmwareReturn = 0xFF;
        LOG("SetHealthMode(%u) failed: 0x%x (len=%u)", enable ? 1 : 0, ret, outResp->rawLen);
    }

    if (outResp->rawLen > 0) {
        uint32_t len = (outResp->rawLen <= sizeof(outResp->rawBytes)) ? outResp->rawLen : sizeof(outResp->rawBytes);
        OSData *rawData = OSData::withBytes(outResp->rawBytes, len);
        if (rawData) {
            setProperty("LastSetRaw", rawData);
            rawData->release();
        }
    }

    /* 4. Give EC/SMM 250ms to finish settling before single readback */
    IOSleep(kPostSetSettleMs);
    queryStatusLocked(&outResp->postStatus);

    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

/* -------------------------------------------------------------------------- */
/* Diagnostic force-set (bypasses the supported gate, keeps all safety rails)  */
/* -------------------------------------------------------------------------- */
IOReturn AcerBatteryLimit::forceSetHealthMode(uint32_t magic, bool enable,
                                              AcerBatterySetResponse *outResp) {
    if (!outResp) {
        return kIOReturnBadArgument;
    }
    memset(outResp, 0, sizeof(*outResp));

    /* Magic gate: refuse unless explicitly acknowledged by the diagnostic tool. */
    if (magic != ACER_FORCE_MAGIC) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnUnsupported);
        outResp->firmwareReturn = 0xFD;
        return kIOReturnSuccess;
    }

    IOLockLock(fLock);
    IOACPIPlatformDevice *dev = ensureWMIDDeviceLocked();
    if (!dev) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnNotFound);
        outResp->firmwareReturn = 0xFF;
        outResp->postStatus.protocolVersion = ACER_BATTERY_PROTO_VER;
        outResp->postStatus.acpiReturn = static_cast<uint32_t>(kIOReturnNotFound);
        outResp->postStatus.firmwareReturn = 0xFF;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    outResp->wmidFound = 1;

    /* Keep the 3s anti-spam cooldown. */
    uint64_t nowNs = getCurrentMonotonicNs();
    if (fLastSetTimeNs != 0 && (nowNs - fLastSetTimeNs) < kMinSetCooldownNs) {
        outResp->cooldownBlocked = 1;
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnBusy);
        outResp->firmwareReturn = 0x00;
        queryStatusLocked(&outResp->postStatus);
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    /*
     * Read pre-state. We deliberately IGNORE preStatus.supported here (that is
     * the whole point of this diagnostic). We STILL refuse if calibration is
     * active, because calibration runs a full charge/discharge cycle.
     */
    AcerBatteryStatusResponse preStatus;
    queryStatusLocked(&preStatus);
    if (preStatus.acpiReturn != static_cast<uint32_t>(kIOReturnSuccess)) {
        outResp->acpiReturn = preStatus.acpiReturn;
        outResp->firmwareReturn = preStatus.firmwareReturn;
        outResp->postStatus = preStatus;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    if (preStatus.calibrationEnabled) {
        outResp->acpiReturn = static_cast<uint32_t>(kIOReturnUnsupported);
        outResp->firmwareReturn = 0xFE;
        outResp->postStatus = preStatus;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    /* Skip no-op short-circuit too: we want to observe a real WMBE(0x15) write. */

    IOSleep(100);
    uint8_t inBuf[8] = {
        ACER_BATTERY_NO_PRIMARY,
        ACER_HEALTH_FUNC_LIMIT_80,
        static_cast<uint8_t>(enable ? 0x01 : 0x00),
        0x00, 0x00, 0x00, 0x00, 0x00
    };

    fLastSetTimeNs = nowNs;
    IOReturn ret = evaluateWMBE(ACER_WMBE_METHOD_SET_HEALTH_MODE,
                                inBuf, sizeof(inBuf),
                                outResp->rawBytes, sizeof(outResp->rawBytes), &outResp->rawLen);
    outResp->acpiReturn = static_cast<uint32_t>(ret);

    if (ret == kIOReturnSuccess && outResp->rawLen >= 1) {
        outResp->firmwareReturn = outResp->rawBytes[0];
        LOG("ForceSetHealthMode(%u): len=%u raw=%02x %02x %02x %02x (uReturn=%u)",
            enable ? 1 : 0, outResp->rawLen,
            outResp->rawBytes[0], outResp->rawBytes[1], outResp->rawBytes[2], outResp->rawBytes[3],
            outResp->firmwareReturn);
    } else {
        outResp->firmwareReturn = 0xFF;
        LOG("ForceSetHealthMode(%u) failed: 0x%x (len=%u)", enable ? 1 : 0, ret, outResp->rawLen);
    }

    if (outResp->rawLen > 0) {
        uint32_t len = (outResp->rawLen <= sizeof(outResp->rawBytes)) ? outResp->rawLen : sizeof(outResp->rawBytes);
        OSData *rawData = OSData::withBytes(outResp->rawBytes, len);
        if (rawData) {
            setProperty("LastForceSetRaw", rawData);
            rawData->release();
        }
    }

    IOSleep(kPostSetSettleMs);
    queryStatusLocked(&outResp->postStatus);

    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

/* -------------------------------------------------------------------------- */
/* AcerBatteryLimitUserClient (IOUserClient)                                  */
/* -------------------------------------------------------------------------- */

OSDefineMetaClassAndStructors(AcerBatteryLimitUserClient, IOUserClient)

const IOExternalMethodDispatch AcerBatteryLimitUserClient::sMethods[kAcerBatteryMethodCount] = {
    /* [0] kAcerBatteryMethodGetStatus */
    {
        reinterpret_cast<IOExternalMethodAction>(&AcerBatteryLimitUserClient::sGetStatus),
        0,
        0,
        0,
        sizeof(AcerBatteryStatusResponse)
    },
    /* [1] kAcerBatteryMethodSetHealthMode */
    {
        reinterpret_cast<IOExternalMethodAction>(&AcerBatteryLimitUserClient::sSetHealthMode),
        0,
        sizeof(AcerBatterySetRequest),
        0,
        sizeof(AcerBatterySetResponse)
    },
    /* [2] kAcerBatteryMethodForceSetHealth (diagnostic) */
    {
        reinterpret_cast<IOExternalMethodAction>(&AcerBatteryLimitUserClient::sForceSetHealth),
        0,
        sizeof(AcerBatteryForceRequest),
        0,
        sizeof(AcerBatterySetResponse)
    }
};

bool AcerBatteryLimitUserClient::initWithTask(task_t owningTask,
                                              void *securityToken,
                                              UInt32 type,
                                              OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
        return false;
    }
    fTask = owningTask;
    fOwner = nullptr;
    return true;
}

bool AcerBatteryLimitUserClient::start(IOService *provider) {
    if (!IOUserClient::start(provider)) {
        return false;
    }
    fOwner = OSDynamicCast(AcerBatteryLimit, provider);
    if (!fOwner) {
        return false;
    }
    return true;
}

void AcerBatteryLimitUserClient::stop(IOService *provider) {
    fOwner = nullptr;
    IOUserClient::stop(provider);
}

IOReturn AcerBatteryLimitUserClient::clientClose() {
    if (!isInactive()) {
        terminate();
    }
    return kIOReturnSuccess;
}

IOReturn AcerBatteryLimitUserClient::externalMethod(uint32_t selector,
                                                    IOExternalMethodArguments *arguments,
                                                    IOExternalMethodDispatch *dispatch,
                                                    OSObject *target,
                                                    void *reference) {
    if (isInactive() || !fOwner) {
        return kIOReturnNotAttached;
    }
    if (selector >= kAcerBatteryMethodCount) {
        return kIOReturnUnsupported;
    }

    dispatch = const_cast<IOExternalMethodDispatch *>(&sMethods[selector]);
    target = this;
    return IOUserClient::externalMethod(selector, arguments, dispatch, target, reference);
}

IOReturn AcerBatteryLimitUserClient::sGetStatus(AcerBatteryLimitUserClient *target,
                                                void *reference,
                                                IOExternalMethodArguments *args) {
    (void)reference;
    if (!target || !target->fOwner || !args || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->structureOutputSize < sizeof(AcerBatteryStatusResponse)) {
        return kIOReturnBadArgument;
    }

    AcerBatteryStatusResponse *out = static_cast<AcerBatteryStatusResponse *>(args->structureOutput);
    IOReturn ret = target->fOwner->queryHealthStatus(out);
    args->structureOutputSize = sizeof(AcerBatteryStatusResponse);
    return ret;
}

IOReturn AcerBatteryLimitUserClient::sSetHealthMode(AcerBatteryLimitUserClient *target,
                                                    void *reference,
                                                    IOExternalMethodArguments *args) {
    (void)reference;
    if (!target || !target->fOwner || !args || !args->structureInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->structureInputSize < sizeof(AcerBatterySetRequest) ||
        args->structureOutputSize < sizeof(AcerBatterySetResponse)) {
        return kIOReturnBadArgument;
    }

    const AcerBatterySetRequest *req = static_cast<const AcerBatterySetRequest *>(args->structureInput);
    AcerBatterySetResponse *out = static_cast<AcerBatterySetResponse *>(args->structureOutput);
    IOReturn ret = target->fOwner->setHealthMode(req->enable != 0, out);
    args->structureOutputSize = sizeof(AcerBatterySetResponse);
    return ret;
}

IOReturn AcerBatteryLimitUserClient::sForceSetHealth(AcerBatteryLimitUserClient *target,
                                                     void *reference,
                                                     IOExternalMethodArguments *args) {
    (void)reference;
    if (!target || !target->fOwner || !args || !args->structureInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->structureInputSize < sizeof(AcerBatteryForceRequest) ||
        args->structureOutputSize < sizeof(AcerBatterySetResponse)) {
        return kIOReturnBadArgument;
    }

    const AcerBatteryForceRequest *req = static_cast<const AcerBatteryForceRequest *>(args->structureInput);
    AcerBatterySetResponse *out = static_cast<AcerBatterySetResponse *>(args->structureOutput);
    IOReturn ret = target->fOwner->forceSetHealthMode(req->magic, req->enable != 0, out);
    args->structureOutputSize = sizeof(AcerBatterySetResponse);
    return ret;
}
