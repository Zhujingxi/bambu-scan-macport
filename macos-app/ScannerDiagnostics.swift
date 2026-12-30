// Adapted from Device.swift and Diagnostics.swift in Bambu-Scan-for-Mac v1.2.0.
// Copyright (c) 2026 TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.

import Foundation
#if canImport(IOKit)
import Darwin
import IOKit
#endif

enum ScannerDiagnostics {
    /// Call on a background queue. A nil launch date means Bambu Scan is idle.
    static func report(logURL: URL, since launch: Date?) -> String {
        report(logURL: logURL, since: launch, now: nil, usb: USB.inspect())
    }

    enum USB {
        case unavailable, absent
        case attached(bitsPerSecond: Int64?)

        // Keep the pairs in sync with supported_ids in wine-dlls/wineusb/unixlib.c.
        static func supports(vendor: Int64, product: Int64) -> Bool {
            (vendor == 0x39ed && product == 0x0004) || (vendor == 0x807c && product == 0x706d)
        }

        // Only read registry properties. Opening the interface would compete with Wine.
        static func inspect() -> USB {
            #if canImport(IOKit)
            guard let matching = IOServiceMatching("IOUSBHostDevice") else { return .unavailable }
            var iterator: io_iterator_t = 0
            guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS
                else { return .unavailable }
            defer { IOObjectRelease(iterator) }
            while true {
                let device = IOIteratorNext(iterator)
                guard device != 0 else { return .absent }
                defer { IOObjectRelease(device) }
                func number(_ name: String) -> Int64? {
                    let value = IORegistryEntryCreateCFProperty(device, name as CFString, kCFAllocatorDefault, 0)
                    return (value?.takeRetainedValue() as? NSNumber)?.int64Value
                }
                guard let vendor = number("idVendor"), let product = number("idProduct"),
                      supports(vendor: vendor, product: product) else { continue }
                return .attached(bitsPerSecond: number("UsbLinkSpeed"))
            }
            #else
            return .unavailable
            #endif
        }

        var summary: String {
            switch self {
            case .unavailable: return "USB status unavailable."
            case .absent: return "No S1 detected over USB."
            case .attached(let rate):
                guard let rate, rate > 0 else { return "S1 connected over USB. Link speed unavailable." }
                let speed = rate >= 1_000_000_000
                    ? "\(rate / 1_000_000_000) Gbps"
                    : "\(rate / 1_000_000) Mbps"
                let status = "S1 connected over USB at \(speed)."
                if rate < 5_000_000_000 {
                    return status + " Low speed. Connect directly to a USB 3 port with the original cable."
                }
                return status
            }
        }
    }

    private enum Handshake: String {
        case waiting = "Waiting for the S1 handshake."
        case online = "S1 online. Handshake confirmed."
        case offline = "Bambu Scan reports the S1 is offline."
        case unknown = "Handshake status unclear. Check the device status in Bambu Scan."
    }

    private enum Discovery: String {
        case scanning = "Wi-Fi networks found. Wait for the device list to refresh."
        case unavailable = "Wi-Fi search failed or found no networks. Turn on Wi-Fi and check Location Services and Local Network access for Bambu Scan (macport)."
        case noScanner = "Wi-Fi networks found, but no S1 appeared. Enable wireless mode on the S1, move it closer and search again."
        case found = "Wireless device found. Select your S1 in Bambu Scan to connect."
    }

    // Only report fixed messages and the USB rate, never log contents or identifiers.
    static func report(logURL: URL, since launch: Date?, now: Date?, usb: USB) -> String {
        guard let launch else {
            return usb.summary + "\nStart Bambu Scan to check the S1 handshake."
        }
        let status = Session(logURL: logURL, launch: launch, now: now)
        var lines = [usb.summary, status.handshake.rawValue]
        if status.handshake == .online {
            if case .absent = usb { lines.append("The S1 may be connected over Wi-Fi.") }
            return lines.joined(separator: "\n")
        }
        if status.failed { lines.append("Recent connection error 2E01-0001-0005-0010.") }
        if let discovery = status.discovery {
            lines.append(discovery.rawValue)
        } else if case .attached = usb {
            if status.failed || status.handshake == .offline {
                lines.append("Check the S1 power and USB cable, then reconnect.")
            }
        } else {
            lines.append("For the S1 hotspot, check Wi-Fi, Location Services and Local Network access for Bambu Scan (macport).")
        }
        return lines.joined(separator: "\n")
    }

    private struct Session {
        var handshake: Handshake = .waiting
        var discovery: Discovery?
        var failed = false
        private var listDate: Date?
        private static let marker = "[DeviceHomeSync] toolbar device status changed:"

        init(logURL: URL, launch: Date, now: Date?) {
            guard let bytes = Self.tail(logURL), let end = bytes.lastIndex(of: 10) else { return }
            let now = now ?? Date()
            guard launch <= now else { return }
            let clock = DateFormatter()
            clock.locale = Locale(identifier: "en_US_POSIX")
            clock.timeZone = .current
            clock.dateFormat = "yyyy-MM-dd HH:mm:ss.SSS"
            clock.isLenient = false

            // Only the last complete status matters outside the 256 KiB hint window.
            let statusMarker = Data(Self.marker.utf8)
            var recent = max(bytes.startIndex, bytes.endIndex - (256 << 10))
            if recent > bytes.startIndex, bytes[recent - 1] != 10 {
                recent = bytes[recent...].firstIndex(of: 10).map { $0 + 1 } ?? end
            }
            let older = bytes[..<min(recent, end)]
            if let match = older.range(of: statusMarker, options: .backwards) {
                let start = older[..<match.lowerBound].lastIndex(of: 10).map { $0 + 1 } ?? older.startIndex
                let finish = older[match.upperBound...].firstIndex(of: 10) ?? older.endIndex
                handshake = Self.status(older[start..<finish], clock: clock, launch: launch, now: now)
            }
            guard recent < end else { return }
            let hints = ["[WirelessDiscovery] ", "2E01-0001-0005-0010", "4295294992"].map { Data($0.utf8) }
            for row in bytes[recent..<end].split(separator: 10) {
                if row.range(of: statusMarker) != nil {
                    handshake = Self.status(row, clock: clock, launch: launch, now: now)
                    if handshake == .online {
                        failed = false
                        discovery = nil
                        listDate = nil
                    }
                } else if row.count <= 4096, hints.contains(where: { row.range(of: $0) != nil }),
                          let text = String(data: row, encoding: .utf8),
                          let date = Self.timestamp(text, clock: clock), date >= launch,
                          (0...120).contains(now.timeIntervalSince(date)) {
                    readHint(text, date: date)
                }
            }
        }

        private static func timestamp(_ text: String, clock: DateFormatter) -> Date? {
            guard let match = text.prefix(512).firstMatch(of: #/\[([0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3})\]/#)
                else { return nil }
            return clock.date(from: String(match.1))
        }

        private static func status(_ row: Data, clock: DateFormatter, launch: Date, now: Date) -> Handshake {
            guard row.count <= 4096, let text = String(data: row, encoding: .utf8),
                  let marker = text.range(of: Self.marker),
                  let date = timestamp(String(text[..<marker.lowerBound]), clock: clock) else { return .unknown }
            guard date >= launch, date <= now else { return .waiting }
            let fields = text[marker.upperBound...].split(separator: ",")
                .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
                .filter { $0.hasPrefix("online=") }
            switch fields {
            case ["online=true"]: return .online
            case ["online=false"]: return .offline
            default: return .unknown
            }
        }

        private mutating func readHint(_ text: String, date: Date) {
            guard let marker = text.range(of: "[WirelessDiscovery] ") else {
                if text.contains(#/\bGetLastError\b[ ():=\t]+4295294992\b/#) ||
                    text.contains(#/(?i)(connect|error|failed).*\b2E01-0001-0005-0010\b/#) {
                    failed = true
                }
                return
            }
            let row = text[marker.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines)
            if row.hasPrefix("GetAllWifiList ") {
                discovery = nil
                listDate = nil
                guard let list = row.wholeMatch(of: #/GetAllWifiList total_wifi_count: ([0-9]{1,9}), succeeded: (true|false)/#)
                    else { return }
                listDate = date
                discovery = list.2 == "false" || Int(list.1) == 0 ? .unavailable : .scanning
            } else if row.hasPrefix("nearby page updated, ") {
                let scan = discovery
                discovery = nil
                guard let page = row.wholeMatch(of: #/nearby page updated, input_count: ([0-9]{1,9}), delivered_count: ([0-9]{1,9}), dialog_visible: true/#),
                      let input = Int(page.1), let delivered = Int(page.2), delivered <= input else { return }
                if delivered > 0 {
                    discovery = .found
                } else if let listDate, (0...5).contains(date.timeIntervalSince(listDate)) {
                    // An empty dialog alone says nothing about Wi-Fi availability.
                    if scan == .unavailable { discovery = .unavailable }
                    if scan == .scanning || scan == .noScanner { discovery = .noScanner }
                }
            }
        }

        // Read a bounded snapshot without following links or blocking on a FIFO.
        private static func tail(_ url: URL, retry: Bool = true) -> Data? {
            guard url.isFileURL, url.path == url.resolvingSymlinksInPath().path else { return nil }
            let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
            guard fd >= 0 else { return nil }
            defer { close(fd) }
            var info = stat()
            guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG, info.st_size > 0 else { return nil }
            let count = min(Int(info.st_size), 4 << 20)
            let offset = info.st_size - off_t(count)
            var bytes = Data(count: count)
            let read = bytes.withUnsafeMutableBytes { pread(fd, $0.baseAddress, count, offset) }
            var current = stat()
            guard read == count, lstat(url.path, &current) == 0, info.st_dev == current.st_dev,
                  info.st_ino == current.st_ino else { return nil }
            #if os(macOS)
            let before = info.st_ctimespec, after = current.st_ctimespec
            #else
            let before = info.st_ctim, after = current.st_ctim
            #endif
            // A disconnect may have arrived while we read. Retry once on a busy log.
            guard info.st_size == current.st_size, before.tv_sec == after.tv_sec, before.tv_nsec == after.tv_nsec
                else { return retry ? tail(url, retry: false) : nil }
            if offset == 0 { return bytes }
            guard let newline = bytes.firstIndex(of: 10) else { return nil }
            return bytes[(newline + 1)...]
        }
    }
}
