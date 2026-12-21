import Foundation
import IOKit
import IOKit.ps

struct DriverStatus: Equatable {
    var driverConnected: Bool = false
    var protocolVersion: UInt16 = 0
    var protocolMatched: Bool = false
    var wmidFound: Bool = false
    var supported: Bool = false
    var enabled: Bool = false
    var calibrationEnabled: Bool = false
    var acpiReturn: UInt32 = 0
    var firmwareReturn: UInt8 = 0
    var rawStatusHex: String = "—"
    var rawSetHex: String = "—"
    var skippedNoOp: Bool = false
    var cooldownBlocked: Bool = false
    var errorMessage: String? = nil
}

struct BatteryTelemetry: Equatable {
    var percentage: Int? = nil
    var currentCapacity: Int = 0
    var maxCapacity: Int = 0
    var designCapacity: Int = 0
    var voltageMv: Int = 0
    var amperageMa: Int = 0
    var isPluggedIn: Bool = false
    var isCharging: Bool = false
    var isCharged: Bool = false
    var batteryInstalled: Bool = false
    var timeRemainingMinutes: Int? = nil
    var statusText: String = "正在读取电池..."

    var hasCapacityAnomaly: Bool {
        batteryInstalled && maxCapacity == 0
    }
}

final class AcerBatteryDriverClient: @unchecked Sendable {
    private var connection: io_connect_t = 0
    private let lock = NSLock()

    deinit {
        disconnect()
    }

    @discardableResult
    private func connectLocked() -> Bool {
        if connection != 0 {
            return true
        }
        guard let matching = IOServiceMatching(ACER_BATTERY_SERVICE_NAME) else {
            return false
        }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        if service == 0 {
            return false
        }
        defer { IOObjectRelease(service) }

        var conn: io_connect_t = 0
        let kr = IOServiceOpen(service, mach_task_self_, 0, &conn)
        if kr != KERN_SUCCESS {
            return false
        }
        connection = conn
        return true
    }

    func disconnect() {
        lock.lock()
        defer { lock.unlock() }
        if connection != 0 {
            IOServiceClose(connection)
            connection = 0
        }
    }

    private func decodeStatus(_ response: AcerBatteryStatusResponse, previousSetHex: String) -> DriverStatus {
        var result = DriverStatus()
        result.driverConnected = true
        result.rawSetHex = previousSetHex
        result.protocolVersion = response.protocolVersion
        result.protocolMatched = (response.protocolVersion == UInt16(ACER_BATTERY_PROTO_VER))
        result.wmidFound = response.wmidFound != 0
        result.acpiReturn = response.acpiReturn

        let bytes = withUnsafeBytes(of: response.rawBytes) { Array($0) }
        let len = min(Int(response.rawLen), bytes.count)
        if len > 0 {
            result.rawStatusHex = bytes.prefix(len).map { String(format: "%02X", $0) }.joined(separator: " ")
        } else {
            result.rawStatusHex = "(空)"
        }

        if len >= 5 && response.acpiReturn == UInt32(bitPattern: KERN_SUCCESS) {
            let fwRet: UInt8 = (bytes[1] != 0) ? bytes[1] : bytes[2]
            result.firmwareReturn = fwRet
            if fwRet == 0 {
                result.supported = (bytes[0] & 0x01) != 0
                result.enabled = bytes[3] != 0
                result.calibrationEnabled = bytes[4] != 0
            }
        } else {
            result.firmwareReturn = response.firmwareReturn
            result.supported = response.supported != 0
            result.enabled = response.enabled != 0
            result.calibrationEnabled = response.calibrationEnabled != 0
        }

        if !result.protocolMatched {
            result.errorMessage = String(
                format: "Kext 版本不匹配（检测到 0x%04X，需要 0x%04X / v1.1.0）。请更新 EFI 中的 AcerBatteryLimit.kext 并重启。",
                result.protocolVersion,
                UInt16(ACER_BATTERY_PROTO_VER)
            )
        } else if !result.wmidFound {
            result.errorMessage = "未找到 ACPI WMID (WMBE) 设备。"
        } else if response.acpiReturn != UInt32(bitPattern: KERN_SUCCESS) {
            result.errorMessage = String(format: "ACPI WMBE(0x14) 求值失败：0x%08x", response.acpiReturn)
        } else if result.firmwareReturn != 0 {
            result.errorMessage = String(format: "固件返回错误 uReturn=0x%02X", result.firmwareReturn)
        } else if result.calibrationEnabled {
            result.errorMessage = "EC 校准模式激活中 — 为安全起见已锁定 80% 开关。"
        }

        return result
    }

    func getStatus(previousSetHex: String = "—") -> DriverStatus {
        lock.lock()
        defer { lock.unlock() }

        if !connectLocked() {
            var result = DriverStatus()
            result.driverConnected = false
            result.rawSetHex = previousSetHex
            result.errorMessage = "AcerBatteryLimit.kext v1.1.0 驱动未在系统中激活。"
            return result
        }

        var response = AcerBatteryStatusResponse()
        var outSize = MemoryLayout<AcerBatteryStatusResponse>.size
        let kr = IOConnectCallStructMethod(
            connection,
            UInt32(kAcerBatteryMethodGetStatus.rawValue),
            nil,
            0,
            &response,
            &outSize
        )

        if kr != KERN_SUCCESS {
            if connection != 0 {
                IOServiceClose(connection)
                connection = 0
            }
            var result = DriverStatus()
            result.driverConnected = false
            result.rawSetHex = previousSetHex
            result.errorMessage = String(format: "读取驱动状态失败 (0x%08x)。", kr)
            return result
        }

        return decodeStatus(response, previousSetHex: previousSetHex)
    }

    func setHealthMode(enable: Bool, previousSetHex: String = "—") -> (DriverStatus, Bool) {
        lock.lock()
        defer { lock.unlock() }

        if !connectLocked() {
            var st = DriverStatus()
            st.driverConnected = false
            st.rawSetHex = previousSetHex
            st.errorMessage = "AcerBatteryLimit.kext v1.1.0 驱动未在系统中激活。"
            return (st, false)
        }

        var request = AcerBatterySetRequest()
        request.enable = enable ? 1 : 0
        var response = AcerBatterySetResponse()
        var outSize = MemoryLayout<AcerBatterySetResponse>.size

        let kr = IOConnectCallStructMethod(
            connection,
            UInt32(kAcerBatteryMethodSetHealthMode.rawValue),
            &request,
            MemoryLayout<AcerBatterySetRequest>.size,
            &response,
            &outSize
        )

        if kr != KERN_SUCCESS {
            if connection != 0 {
                IOServiceClose(connection)
                connection = 0
            }
            var st = DriverStatus()
            st.driverConnected = false
            st.rawSetHex = previousSetHex
            st.errorMessage = String(format: "向驱动发送命令失败 (0x%08x)。请确认 kext 版本为 v1.1.0。", kr)
            return (st, false)
        }

        let setBytes = withUnsafeBytes(of: response.rawBytes) { Array($0) }
        let setLen = min(Int(response.rawLen), setBytes.count)
        let setHex: String
        if response.skippedNoOp != 0 {
            setHex = "(无操作 · 已是所需状态)"
        } else if response.cooldownBlocked != 0 {
            setHex = previousSetHex
        } else if setLen > 0 {
            setHex = setBytes.prefix(setLen).map { String(format: "%02X", $0) }.joined(separator: " ")
        } else {
            setHex = "(空)"
        }

        /* Use postStatus directly from kext (zero redundant WMBE 0x14 call) */
        var status = decodeStatus(response.postStatus, previousSetHex: setHex)
        status.skippedNoOp = response.skippedNoOp != 0
        status.cooldownBlocked = response.cooldownBlocked != 0

        let ok = (response.wmidFound != 0)
            && (response.cooldownBlocked == 0)
            && (response.acpiReturn == UInt32(bitPattern: KERN_SUCCESS))
            && (response.firmwareReturn == 0)

        if response.cooldownBlocked != 0 {
            status.errorMessage = "请等待 3 秒后再切换模式（EC 防刷写保护）。"
        } else if !ok && status.errorMessage == nil {
            status.errorMessage = String(
                format: "WMBE(0x15) 命令失败 (acpi=0x%08x, uReturn=0x%02X)。",
                response.acpiReturn,
                response.firmwareReturn
            )
        }

        return (status, ok)
    }

    /*
     * Force write via selector 2. This bypasses the firmware "supported" gate,
     * which this machine (SF514-54GT with an aftermarket battery) reports as a
     * false negative: functionList == 0 yet WMBE(0x15) is accepted and flips
     * the real health-mode status byte. The kext still enforces cooldown and
     * refuses calibration mode, so the hardware safety invariants are intact.
     */
    func forceSetHealthMode(enable: Bool, previousSetHex: String = "—") -> (DriverStatus, Bool) {
        lock.lock()
        defer { lock.unlock() }

        if !connectLocked() {
            var st = DriverStatus()
            st.driverConnected = false
            st.rawSetHex = previousSetHex
            st.errorMessage = "AcerBatteryLimit.kext v1.1.0 驱动未在系统中激活。"
            return (st, false)
        }

        var request = AcerBatteryForceRequest()
        request.magic = ACER_FORCE_MAGIC
        request.enable = enable ? 1 : 0
        var response = AcerBatterySetResponse()
        var outSize = MemoryLayout<AcerBatterySetResponse>.size

        let kr = IOConnectCallStructMethod(
            connection,
            UInt32(kAcerBatteryMethodForceSetHealth.rawValue),
            &request,
            MemoryLayout<AcerBatteryForceRequest>.size,
            &response,
            &outSize
        )

        if kr != KERN_SUCCESS {
            if connection != 0 {
                IOServiceClose(connection)
                connection = 0
            }
            var st = DriverStatus()
            st.driverConnected = false
            st.rawSetHex = previousSetHex
            st.errorMessage = String(format: "向驱动发送强制写入命令失败 (0x%08x)。请确认 kext 为 v1.1.0-force。", kr)
            return (st, false)
        }

        let setBytes = withUnsafeBytes(of: response.rawBytes) { Array($0) }
        let setLen = min(Int(response.rawLen), setBytes.count)
        let setHex: String
        if response.skippedNoOp != 0 {
            setHex = "(无操作 · 已是所需状态)"
        } else if response.cooldownBlocked != 0 {
            setHex = previousSetHex
        } else if setLen > 0 {
            setHex = setBytes.prefix(setLen).map { String(format: "%02X", $0) }.joined(separator: " ")
        } else {
            setHex = "(空)"
        }

        var status = decodeStatus(response.postStatus, previousSetHex: setHex)
        status.skippedNoOp = response.skippedNoOp != 0
        status.cooldownBlocked = response.cooldownBlocked != 0

        let ok = (response.wmidFound != 0)
            && (response.cooldownBlocked == 0)
            && (response.acpiReturn == UInt32(bitPattern: KERN_SUCCESS))
            && (response.firmwareReturn == 0)

        if response.cooldownBlocked != 0 {
            status.errorMessage = "请等待 3 秒后再切换模式（EC 防刷写保护）。"
        } else if !ok && status.errorMessage == nil {
            status.errorMessage = String(
                format: "WMBE(0x15) 强制写入失败 (acpi=0x%08x, uReturn=0x%02X)。",
                response.acpiReturn,
                response.firmwareReturn
            )
        }

        return (status, ok)
    }
}

enum BatteryReader {
    static func read() -> BatteryTelemetry {
        var info = BatteryTelemetry()

        // 1. Read rich live hardware telemetry from AppleSmartBattery IORegistry
        if let matching = IOServiceMatching("AppleSmartBattery") {
            let svc = IOServiceGetMatchingService(kIOMainPortDefault, matching)
            if svc != 0 {
                defer { IOObjectRelease(svc) }
                var propsRef: Unmanaged<CFMutableDictionary>?
                if IORegistryEntryCreateCFProperties(svc, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
                   let dict = propsRef?.takeRetainedValue() as? [String: Any] {
                    info.batteryInstalled = (dict["BatteryInstalled"] as? Bool) ?? false
                    info.currentCapacity  = (dict["AppleRawCurrentCapacity"] as? Int)
                        ?? (dict["CurrentCapacity"] as? Int) ?? 0
                    info.maxCapacity      = (dict["AppleRawMaxCapacity"] as? Int)
                        ?? (dict["MaxCapacity"] as? Int) ?? 0
                    info.designCapacity   = (dict["DesignCapacity"] as? Int) ?? 0
                    info.voltageMv        = (dict["Voltage"] as? Int) ?? 0
                    if let ampNum = dict["Amperage"] as? NSNumber {
                        info.amperageMa = Int(Int64(bitPattern: ampNum.uint64Value))
                    }
                    info.isPluggedIn      = (dict["ExternalConnected"] as? Bool) ?? false
                    info.isCharging       = (dict["IsCharging"] as? Bool) ?? false
                    info.isCharged        = (dict["FullyCharged"] as? Bool) ?? false
                }
            }
        }

        // 2. Supplement percentage & time estimate from IOPS
        if let blob = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
           let list = IOPSCopyPowerSourcesList(blob)?.takeRetainedValue() as? [CFTypeRef] {
            for ps in list {
                guard let desc = IOPSGetPowerSourceDescription(blob, ps)?.takeUnretainedValue() as? [String: Any] else {
                    continue
                }
                if let type = desc[kIOPSTypeKey as String] as? String, type != kIOPSInternalBatteryType as String {
                    continue
                }
                let psCur = desc[kIOPSCurrentCapacityKey as String] as? Int ?? 0
                let psMax = desc[kIOPSMaxCapacityKey as String] as? Int ?? 0
                if info.maxCapacity > 0 && psMax > 0 {
                    info.percentage = min(100, max(0, Int((Double(psCur) / Double(psMax) * 100.0).rounded())))
                } else if info.maxCapacity > 0 {
                    info.percentage = min(100, max(0, Int((Double(info.currentCapacity) / Double(info.maxCapacity) * 100.0).rounded())))
                } else {
                    info.percentage = nil
                }

                if info.isCharging {
                    if let t = desc[kIOPSTimeToFullChargeKey as String] as? Int, t > 0 {
                        info.timeRemainingMinutes = t
                    }
                } else if !info.isPluggedIn {
                    if let t = desc[kIOPSTimeToEmptyKey as String] as? Int, t > 0 {
                        info.timeRemainingMinutes = t
                    }
                }
                break
            }
        } else if info.maxCapacity > 0 {
            info.percentage = min(100, max(0, Int((Double(info.currentCapacity) / Double(info.maxCapacity) * 100.0).rounded())))
        }

        if info.hasCapacityAnomaly {
            info.statusText = "EC 容量读取为 0 mAh"
        } else if !info.batteryInstalled {
            info.statusText = "未检测到电池"
        } else if info.isCharging {
            info.statusText = "正在充电"
        } else if info.isPluggedIn {
            if info.isCharged || (info.percentage ?? 0) >= 99 {
                info.statusText = "已接电源 · 已充满"
            } else {
                info.statusText = "已接电源 · 未充电"
            }
        } else {
            info.statusText = "正在使用电池"
        }

        return info
    }
}
