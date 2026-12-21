import Foundation
import IOKit

/*
 * AcerBatteryForceTool - diagnostic utility for AcerBatteryLimit.kext v1.1.0-force
 *
 * Usage (run as root):
 *   sudo AcerBatteryForceTool status     # read-only WMBE(0x14) status dump
 *   sudo AcerBatteryForceTool enable     # force WMBE(0x15) health mode ON (80%)
 *   sudo AcerBatteryForceTool disable    # force WMBE(0x15) health mode OFF (100%)
 *
 * This tool calls the dedicated diagnostic selector (2), which bypasses the
 * firmware "supported" gate. Calibration mode (function 0x02) is never called.
 */

func hex(_ bytes: [UInt8]) -> String {
    bytes.map { String(format: "%02X", $0) }.joined(separator: " ")
}

func rawBytes<T>(_ value: inout T) -> [UInt8] {
    withUnsafeBytes(of: &value) { Array($0) }
}

func connect() -> io_connect_t? {
    guard let matching = IOServiceMatching(ACER_BATTERY_SERVICE_NAME) else {
        print("ERROR: IOServiceMatching failed")
        return nil
    }
    let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
    guard service != 0 else {
        print("ERROR: service 'AcerBatteryLimit' not found. Is the kext loaded?")
        return nil
    }
    defer { IOObjectRelease(service) }
    var conn: io_connect_t = 0
    let kr = IOServiceOpen(service, mach_task_self_, 0, &conn)
    guard kr == KERN_SUCCESS else {
        print(String(format: "ERROR: IOServiceOpen failed (0x%08x)", kr))
        return nil
    }
    return conn
}

func readStatus(_ conn: io_connect_t) {
    var response = AcerBatteryStatusResponse()
    var outSize = MemoryLayout<AcerBatteryStatusResponse>.size
    let kr = IOConnectCallStructMethod(
        conn,
        UInt32(kAcerBatteryMethodGetStatus.rawValue),
        nil, 0,
        &response, &outSize
    )
    guard kr == KERN_SUCCESS else {
        print(String(format: "ERROR: GetStatus failed (0x%08x)", kr))
        return
    }
    dumpStatus(response)
}

func dumpStatus(_ r: AcerBatteryStatusResponse) {
    let len = min(Int(r.rawLen), 8)
    let raw = Array(withUnsafeBytes(of: r.rawBytes) { Array($0) }.prefix(len))
    print("--- WMBE(0x14) status ---")
    print(String(format: "acpiReturn   = 0x%08X", r.acpiReturn))
    print("wmidFound    = \(r.wmidFound != 0)")
    print(String(format: "protocolVer  = 0x%04X", r.protocolVersion))
    print("rawLen       = \(r.rawLen)")
    print("raw BEGB     = \(raw.isEmpty ? "(empty)" : hex(raw))")
    print("functionList = \(len > 0 ? String(format: "0x%02X", raw[0]) : "n/a")  (bit0=health, bit1=calibration)")
    print("uReturn      = \(len >= 3 ? String(format: "%02X %02X", raw[1], raw[2]) : "n/a")")
    print("fwReturn     = \(r.firmwareReturn)")
    print("supported    = \(r.supported != 0)")
    print("enabled      = \(r.enabled != 0)")
    print("calibration  = \(r.calibrationEnabled != 0)")
}

func forceSet(_ conn: io_connect_t, enable: Bool) {
    var request = AcerBatteryForceRequest()
    request.magic = ACER_FORCE_MAGIC
    request.enable = enable ? 1 : 0
    var response = AcerBatterySetResponse()
    var outSize = MemoryLayout<AcerBatterySetResponse>.size

    print("Sending FORCE \(enable ? "ENABLE (80%)" : "DISABLE (100%)") via selector 2 ...")
    let kr = IOConnectCallStructMethod(
        conn,
        UInt32(kAcerBatteryMethodForceSetHealth.rawValue),
        &request, MemoryLayout<AcerBatteryForceRequest>.size,
        &response, &outSize
    )
    guard kr == KERN_SUCCESS else {
        print(String(format: "ERROR: ForceSetHealth failed (0x%08x)", kr))
        return
    }

    let len = min(Int(response.rawLen), 8)
    let raw = Array(withUnsafeBytes(of: response.rawBytes) { Array($0) }.prefix(len))
    print("--- WMBE(0x15) force write result ---")
    print(String(format: "acpiReturn      = 0x%08X", response.acpiReturn))
    print("wmidFound       = \(response.wmidFound != 0)")
    print("rawLen          = \(response.rawLen)")
    print("raw BESB        = \(raw.isEmpty ? "(empty)" : hex(raw))")
    print("firmwareReturn  = \(response.firmwareReturn)  (0 = accepted)")
    print("cooldownBlocked = \(response.cooldownBlocked != 0)")
    print("--- Post-write WMBE(0x14) readback ---")
    dumpStatus(response.postStatus)
    print("")
    print("NOTE: If functionList still reads 0x00 after a successful (uReturn=0) write,")
    print("      verify physically by plugging in AC and watching where charging stops.")
}

// ---- main ----
guard geteuid() == 0 else {
    print("Please run as root: sudo \(CommandLine.arguments[0]) <status|enable|disable>")
    exit(1)
}

let cmd = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "status"
guard let conn = connect() else { exit(2) }
defer { IOServiceClose(conn) }

switch cmd {
case "status":
    readStatus(conn)
case "enable":
    forceSet(conn, enable: true)
case "disable":
    forceSet(conn, enable: false)
default:
    print("Unknown command: \(cmd)")
    print("Usage: sudo \(CommandLine.arguments[0]) <status|enable|disable>")
    exit(1)
}
