// Adapted from RuntimeTests.swift and DiagnosticsTests.swift in Bambu-Scan-for-Mac v1.2.0.
// Copyright (c) 2026 TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.

import Foundation

@main
struct ScannerDiagnosticsTest {
    typealias USB = ScannerDiagnostics.USB

    static func main() throws {
        let files = FileManager.default
        let scratch = files.temporaryDirectory.resolvingSymlinksInPath().appendingPathComponent(UUID().uuidString)
        try files.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? files.removeItem(at: scratch) }
        let file = scratch.appendingPathComponent("private-wine.log")
        let launch = DateComponents(calendar: Calendar(identifier: .gregorian), timeZone: .current,
                                    year: 2024, month: 2, day: 29, hour: 12, minute: 0,
                                    nanosecond: 500_000_000).date!
        let now = launch.addingTimeInterval(25)
        let stamp = "[2024-02-29 12:00:02.140] [info] [36] "
        let marker = "[DeviceHomeSync] toolbar device status changed: status=1, "
        let online = stamp + marker + "online=true, scan_status=0\r\n"
        let offline = stamp + marker + "online=false\r\n"
        let failure = stamp + "[Connect] GetLastError = 4295294992\n"
        let hex = stamp + "[Connect] failed 2E01-0001-0005-0010\n"
        let wifi = stamp + "[DeviceService.cpp:GetAllWifiList:2010] [WirelessDiscovery] GetAllWifiList total_wifi_count: 29, succeeded: true\r\n"
        let empty = stamp + "[WirelessDiscovery] nearby page updated, input_count: 0, delivered_count: 0, dialog_visible: true\r\n"
        let found = empty.replacingOccurrences(of: "count: 0", with: "count: 1")

        func check(_ contents: String, usb: USB = .absent, at date: Date? = nil,
                   includes: [String] = [], excludes: [String] = [], line: UInt = #line) throws {
            try Data(contents.utf8).write(to: file)
            let text = ScannerDiagnostics.report(logURL: file, since: launch, now: date ?? now, usb: usb)
            for expected in includes {
                precondition(text.contains(expected), "Line \(line) expected \(expected) in \(text)")
            }
            for unexpected in excludes {
                precondition(!text.contains(unexpected), "Line \(line) found \(unexpected) in \(text)")
            }
        }

        precondition(USB.supports(vendor: 0x39ed, product: 0x0004))
        precondition(USB.supports(vendor: 0x807c, product: 0x706d))
        precondition(!USB.supports(vendor: 0x39ed, product: 0x706d))
        precondition(!USB.supports(vendor: 0x807c, product: 0x0004))
        let slow = USB.attached(bitsPerSecond: 480_000_000)
        let fast = USB.attached(bitsPerSecond: 5_000_000_000)
        try check(online, usb: fast, includes: ["5 Gbps", "Handshake confirmed"], excludes: ["Low speed", "Wi-Fi"])
        try check(offline + failure, usb: slow, includes: ["480 Mbps", "USB 3", "offline", "2E01", "power"])
        try check(online, usb: .attached(bitsPerSecond: nil), includes: ["speed unavailable"], excludes: ["Low speed"])
        try check(online, usb: .unavailable, includes: ["USB status unavailable"], excludes: ["Wi-Fi"])
        try check(online, includes: ["Handshake confirmed", "Wi-Fi"])
        let idle = ScannerDiagnostics.report(logURL: file, since: nil)
        precondition(idle.contains("Start Bambu Scan") && !idle.contains("confirmed"))
        let running = ScannerDiagnostics.report(logURL: file, since: launch)
        precondition(running.contains("Handshake confirmed"))

        let fresh = online.replacingOccurrences(of: "02.140", with: "00.500")
        let stale = online.replacingOccurrences(of: "02.140", with: "00.499")
        let future = online.replacingOccurrences(of: "02.140", with: "26.000")
        try check("[123] " + fresh, includes: ["Handshake confirmed"])
        try check(stale + "new message\n", includes: ["Waiting"])
        try check(future, excludes: ["confirmed"])
        try check(online + offline + "online=true\n", includes: ["offline"])
        try check(offline + String(online.dropLast(2)), includes: ["offline"])
        try check(online + marker + "online=false\n", includes: ["unclear"])
        try check(online.replacingOccurrences(of: "02-29", with: "02-30"), includes: ["unclear"])
        for field in ["not_online=true", "note=online=true", "online=trueish", "online=1", "online=true, online=false"] {
            try check(online + stamp + marker + field + "\n", includes: ["unclear"])
        }
        try check(online + stamp + marker + "online=true," + String(repeating: "x", count: 4096) + "\n",
                  includes: ["unclear"])

        try check(failure, includes: ["2E01-0001-0005-0010", "hotspot"])
        try check(hex, includes: ["2E01"])
        try check(String(hex.dropLast()), excludes: ["2E01"])
        try check(stamp + "serial=4295294992\n" + stamp + "GetLastError 42952949920\n", excludes: ["2E01"])
        try check(wifi, includes: ["Wait for the device list"])
        try check(wifi + empty, includes: ["no S1 appeared", "wireless mode"])
        try check(wifi + found, includes: ["Select your S1"], excludes: ["confirmed"])
        try check(empty, excludes: ["no S1 appeared"])
        try check(wifi.replacingOccurrences(of: "29,", with: "0,") + empty,
                  includes: ["Turn on Wi-Fi", "Location Services", "Local Network"])
        try check(wifi.replacingOccurrences(of: "true", with: "false") + empty, includes: ["Turn on Wi-Fi"])
        for invalid in [empty.replacingOccurrences(of: "visible: true", with: "visible: false"),
                        empty.replacingOccurrences(of: "delivered_count: 0", with: "delivered_count: 1"),
                        empty.replacingOccurrences(of: "02.140", with: "08.140")] {
            try check(wifi + invalid, excludes: ["networks found", "Select your S1"])
        }
        try check(wifi + empty + failure + online, includes: ["confirmed"], excludes: ["2E01", "networks found"])
        try check(wifi + empty + failure + online + offline, includes: ["offline"], excludes: ["2E01", "networks found"])
        try check(wifi + failure, at: launch.addingTimeInterval(150), excludes: ["2E01", "networks found"])
        for time in ["00.499", "26.000"] {
            try check((wifi + failure).replacingOccurrences(of: "02.140", with: time), excludes: ["2E01", "networks found"])
        }
        let secret = stamp + "SSID=PRIVATE serial=SN123 /Users/Someone/model.bspr 192.168.1.2\n"
        try check(secret + wifi + empty + failure, includes: ["no S1 appeared", "2E01"],
                  excludes: ["PRIVATE", "SN123", "Users", "bspr", "192.168", "29", "2024", "private-wine"])

        let padding = String(repeating: "x", count: 256 << 10) + "\n"
        let atBoundary = String(repeating: "x", count: (256 << 10) - failure.utf8.count)
        try check(offline + failure + atBoundary, includes: ["offline", "2E01"])
        try check(offline + failure + atBoundary + "x", includes: ["offline"], excludes: ["2E01"])
        try check(offline + online + atBoundary, includes: ["confirmed"])
        try check(offline + wifi + failure + padding, includes: ["offline"], excludes: ["2E01", "networks found"])
        try check(online + String(repeating: padding, count: 16), excludes: ["confirmed"])
        try check(padding + online + String(repeating: padding, count: 15), includes: ["confirmed"])
        try check(online + String(repeating: "x", count: 300_000), includes: ["confirmed"])
        try files.removeItem(at: file)
        precondition(ScannerDiagnostics.report(logURL: file, since: launch).contains("Waiting"))
        let target = scratch.appendingPathComponent("other")
        try Data(online.utf8).write(to: target)
        try files.createSymbolicLink(at: file, withDestinationURL: target)
        precondition(ScannerDiagnostics.report(logURL: file, since: launch).contains("Waiting"))
        print("PASS scanner USB, session handshake, wireless discovery, recovery, privacy and bounded log reads")
    }
}
