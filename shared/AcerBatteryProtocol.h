#ifndef ACER_BATTERY_PROTOCOL_H
#define ACER_BATTERY_PROTOCOL_H

#include <stdint.h>

#define ACER_BATTERY_SERVICE_NAME "AcerBatteryLimit"
#define ACER_BATTERY_BUNDLE_ID    "com.tomisaputra.driver.AcerBatteryLimit"
#define ACER_BATTERY_PROTO_VER    0x0101U /* v1.1.0 */

/* IOUserClient external method selectors */
enum AcerBatteryUserClientMethod {
    kAcerBatteryMethodGetStatus      = 0,
    kAcerBatteryMethodSetHealthMode  = 1,
    kAcerBatteryMethodForceSetHealth = 2, /* diagnostic: bypass supported gate */
    kAcerBatteryMethodCount          = 3
};

/*
 * Acer WMI Battery Health Control (GUID 79772EC5-04B1-4BFD-843C-61E7F77B6CC9)
 * Verified from AN515-44 native SSDT-4 (\_SB.PCI0.WMID.WMBE) and
 * frederik-h/acer-wmi-battery (acer-wmi-battery.c):
 *   Arg0 = 0 (instance)
 *   Arg1 = 0x14 (20: GetBatteryHealthControlStatus) -> BEGB (8 bytes)
 *          0x15 (21: SetBatteryHealthControl)       -> BESB (4 bytes)
 *   Arg2 = input Buffer
 *
 * BEGB (8 bytes):
 *   [0]    = uFunctionList      (0x01 = Health Mode, 0x02 = Calibration)
 *   [1..2] = uReturn[2]         (both 0 on success)
 *   [3]    = uFunctionStatus[0] (Health Mode 80%: 1=ON, 0=OFF)
 *   [4]    = uFunctionStatus[1] (Calibration Mode: 1=ON, 0=OFF)
 *   [5..7] = uFunctionStatus[2..4]
 *
 * Safety invariant: uFunctionMask is hardcoded to 0x01 (Health Mode only);
 * Calibration Mode (0x02) is never exposed or callable.
 */
#define ACER_WMBE_METHOD_GET_HEALTH_STATUS 0x14U
#define ACER_WMBE_METHOD_SET_HEALTH_MODE   0x15U

#define ACER_BATTERY_NO_PRIMARY            0x01U
#define ACER_HEALTH_FUNC_LIMIT_80          0x01U

typedef struct __attribute__((packed)) {
    uint32_t acpiReturn;         /* IOReturn from evaluateObject("WMBE") */
    uint8_t  wmidFound;          /* 1 if \_SB.PCI0.WMID with WMBE was found */
    uint8_t  rawLen;             /* actual length of returned OSData (expected 8) */
    uint8_t  rawBytes[8];        /* raw BEGB bytes from firmware */
    uint8_t  supported;          /* 1 if uReturn == 0 and (rawBytes[0] & 0x01) != 0 */
    uint8_t  enabled;            /* 1 if uReturn == 0 and rawBytes[3] != 0 */
    uint8_t  firmwareReturn;     /* non-zero if rawBytes[1] or rawBytes[2] is non-zero */
    uint8_t  calibrationEnabled; /* 1 if uReturn == 0 and rawBytes[4] != 0 */
    uint16_t protocolVersion;    /* ACER_BATTERY_PROTO_VER */
} AcerBatteryStatusResponse;

typedef struct __attribute__((packed)) {
    uint8_t enable;              /* 1 = enable 80% limit, 0 = disable (100%) */
    uint8_t reserved[3];
} AcerBatterySetRequest;

/*
 * Diagnostic force-set request. The magic must equal ACER_FORCE_MAGIC or the
 * kext refuses without touching hardware. This exists solely to determine
 * whether a firmware reporting functionList==0 actually rejects WMBE(0x15).
 * Calibration mode (function 0x02) is NEVER called.
 */
#define ACER_FORCE_MAGIC 0xAC5EF0CEU
typedef struct __attribute__((packed)) {
    uint32_t magic;              /* must be ACER_FORCE_MAGIC */
    uint8_t  enable;             /* 1 = enable 80% limit, 0 = disable */
    uint8_t  reserved[3];
} AcerBatteryForceRequest;

typedef struct __attribute__((packed)) {
    uint32_t acpiReturn;         /* IOReturn from WMBE(0x15) */
    uint8_t  wmidFound;          /* 1 if \_SB.PCI0.WMID with WMBE was found */
    uint8_t  rawLen;             /* actual length of returned BESB (expected 4) */
    uint8_t  rawBytes[4];        /* raw BESB bytes from firmware */
    uint8_t  firmwareReturn;     /* rawBytes[0] (BESB[0] = uReturn) */
    uint8_t  skippedNoOp;        /* 1 if EC was already in desired state (no SMI written) */
    uint8_t  cooldownBlocked;    /* 1 if rejected due to 3s anti-spam cooldown */
    uint8_t  reserved[3];
    AcerBatteryStatusResponse postStatus; /* Single verified readback after 250ms settle */
} AcerBatterySetResponse;

#endif /* ACER_BATTERY_PROTOCOL_H */
