#ifndef ACER_BATTERY_LIMIT_HPP
#define ACER_BATTERY_LIMIT_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>

#include "../shared/AcerBatteryProtocol.h"

class AcerBatteryLimit : public IOService {
    OSDeclareDefaultStructors(AcerBatteryLimit)

private:
    IOACPIPlatformDevice *fWmid;
    IOLock *fLock;
    uint64_t fLastSetTimeNs;

    static constexpr uint64_t kMinSetCooldownNs = 3000000000ULL; /* 3 seconds */
    static constexpr uint32_t kPostSetSettleMs  = 250U;          /* 250 ms */

    IOACPIPlatformDevice *findWMIDDevice();
    IOACPIPlatformDevice *ensureWMIDDeviceLocked();
    IOReturn evaluateWMBE(uint32_t methodId,
                          const void *inBuf, uint32_t inLen,
                          uint8_t *outBuf, uint32_t outCap, uint8_t *outLen);
    void queryStatusLocked(AcerBatteryStatusResponse *outResp);
    void publishStatusPropertiesLocked(const AcerBatteryStatusResponse &resp);

public:
    virtual bool init(OSDictionary *dictionary = nullptr) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual void free() override;

    IOReturn queryHealthStatus(AcerBatteryStatusResponse *outResp);
    IOReturn setHealthMode(bool enable, AcerBatterySetResponse *outResp);
    IOReturn forceSetHealthMode(uint32_t magic, bool enable, AcerBatterySetResponse *outResp);
};

class AcerBatteryLimitUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AcerBatteryLimitUserClient)

private:
    AcerBatteryLimit *fOwner;
    task_t fTask;

    static const IOExternalMethodDispatch sMethods[kAcerBatteryMethodCount];

    static IOReturn sGetStatus(AcerBatteryLimitUserClient *target,
                               void *reference,
                               IOExternalMethodArguments *args);
    static IOReturn sSetHealthMode(AcerBatteryLimitUserClient *target,
                                   void *reference,
                                   IOExternalMethodArguments *args);
    static IOReturn sForceSetHealth(AcerBatteryLimitUserClient *target,
                                    void *reference,
                                    IOExternalMethodArguments *args);

public:
    virtual bool initWithTask(task_t owningTask,
                              void *securityToken,
                              UInt32 type,
                              OSDictionary *properties) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual IOReturn clientClose() override;
    virtual IOReturn externalMethod(uint32_t selector,
                                    IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch = nullptr,
                                    OSObject *target = nullptr,
                                    void *reference = nullptr) override;
};

#endif /* ACER_BATTERY_LIMIT_HPP */
