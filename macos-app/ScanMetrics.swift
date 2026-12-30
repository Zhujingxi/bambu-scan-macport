// Adapted from TommyZihao/Bambu-Scan-for-Mac v1.2.0.
// Copyright (c) 2026 TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.
import Foundation

/// Local log timestamps are used only to select the scan and join its records.
struct ScanMetrics {
    struct Segment {
        let second: Int
        var frames = 0
        var matched = 0
        var zero = 0
        var failures = 0
    }

    let lastMS: Int
    let durationMS: Int
    let markerPeak: Int?
    let pointPeak: Int?
    let hasTracking: Bool
    let complete: Bool
    let segments: [Segment]
}

struct ScanLogs {
    private let root: URL
    private let sessions: [URL]

    init(base: URL) {
        root = base.resolvingSymlinksInPath()
        let logs = root.appendingPathComponent("WinePrefix/drive_c/users")
            .appendingPathComponent(NSUserName())
            .appendingPathComponent("AppData/Local/BambuScan/Log")
        guard logs.resolvingSymlinksInPath().path == logs.path,
              let names = try? FileManager.default.contentsOfDirectory(atPath: logs.path) else {
            sessions = []
            return
        }
        // A new session can contain plugin headers while the last scan is in an older one.
        sessions = names.filter { name in
            name.utf8.count == 15 && name.utf8.enumerated().allSatisfy { index, byte in
                index == 8 ? byte == 95 : (48...57).contains(byte)
            }
        }.sorted(by: >).prefix(32).map { logs.appendingPathComponent($0, isDirectory: true) }
    }

    func latestInfrared() -> (timeMS: Int, index: Int)? {
        for session in sessions {
            var success: (Int, Int)?
            let file = session.appendingPathComponent("plugin_match_speckle.log")
            readTail(file, limit: 32 << 10) { line in
                guard let index = line.infraredIndex, let time = line.timeMS else { return true }
                success = (time, index)
                return false
            }
            if let success { return success }
        }
        return nil
    }

    func latestLaser() -> ScanMetrics? {
        for session in sessions {
            let file = session.appendingPathComponent("plugin_identify_reconstruct.log")
            var frames = [Int: Int]()
            var previousID: Int?
            var first = Int.max
            var last = 0
            let covered = readTail(file, limit: 24 << 20) { line in
                guard line.integer(after: "laser3d num(src) = ") != nil,
                      let id = line.integer(after: "frame id = "),
                      let time = line.timeMS else { return true }
                if let previousID {
                    if frames[id] == time { return true }
                    // Neighboring workers can finish out of order at almost the same time.
                    let reordered = id > previousID && id - previousID <= 8 && abs(first - time) <= 100
                    guard frames[id] == nil, id < previousID || reordered,
                          (first - 1000...first + 100).contains(time) else { return false }
                }
                first = min(first, time)
                last = max(last, time)
                frames[id] = time
                previousID = id
                return true
            }
            guard !frames.isEmpty else { continue }
            let status = scanStatus(first: first, last: last)
            // A quick pause and resume may preserve both frame numbering and cadence.
            if status.resumed > first {
                frames = frames.filter { $0.value >= status.resumed }
                guard let start = frames.values.min() else { continue }
                first = start
            }
            return tracking(in: session, frames: frames, first: first, last: last,
                            status: status, covered: covered)
        }
        return nil
    }

    private struct Status {
        var resumed = 0
        var stopped = false
        var pointPeak: Int?
    }

    private func scanStatus(first: Int, last: Int) -> Status {
        var status = Status()
        var sawTransition = false
        let covered = readTail(root.appendingPathComponent("Logs/wine.log"), limit: 12 << 20) { line in
            let points = line.has("SlotUpdateScanPointCount:1704]")
            let transition = line.scanStatus
            guard points || transition != nil, let time = line.timeMS else { return true }
            if time < first - 1200 { return false }
            if let transition {
                // Exiting an already paused project preserves the preceding stop.
                if !sawTransition && !(transition.from == 8 && transition.to == 0) {
                    sawTransition = true
                    status.stopped = transition.from == 7 && transition.to != 7 &&
                        (last...last + 5000).contains(time)
                }
                if transition.to == 7 && transition.from != 7 && time <= last {
                    status.resumed = time
                    return false
                }
            }
            if points, time <= last + 1100, let count = line.integer(after: " count="),
               time >= first - 100 || count == 0 {
                status.pointPeak = max(status.pointPeak ?? 0, count)
            }
            return true
        }
        if !covered {
            status.stopped = false
            status.pointPeak = nil
        }
        return status
    }

    private func tracking(in session: URL, frames: [Int: Int], first: Int, last: Int,
                          status: Status, covered: Bool) -> ScanMetrics {
        var segments = [Int: ScanMetrics.Segment]()
        var markers = [Int: Int]()
        var duplicates = Set<Int>()
        var peak: Int?
        var failures = 0
        let file = session.appendingPathComponent("plugin_match.log")
        let matchCoverage = readTail(file, limit: 32 << 20) { line in
            let count = line.integer(after: "mark_stitch num = ")
            let failed = line.has("mark match fail, code =")
            guard count != nil || failed, let time = line.timeMS else { return true }
            if time < max(first - 75, status.resumed) { return false }
            if time > last + 600 { return true }
            if let count, let id = line.integer(after: "frame id = "), frames[id] != nil {
                peak = max(peak ?? 0, count)
                if markers.updateValue(count, forKey: id) != nil { duplicates.insert(id) }
            }
            if failed {
                // Messages carry no reliable frame ID. A late event can occupy its own second.
                let second = max(0, time - first) / 1000
                segments[second, default: .init(second: second)].failures += 1
                failures += 1
            }
            return true
        }
        for id in duplicates { markers[id] = nil }
        for (id, time) in frames {
            let second = (time - first) / 1000
            var segment = segments[second] ?? .init(second: second)
            segment.frames += 1
            if let count = markers[id] {
                segment.matched += 1
                if count == 0 { segment.zero += 1 }
            }
            segments[second] = segment
        }
        let aligned = markers.count == frames.count && failures <= frames.count
        return ScanMetrics(lastMS: last, durationMS: last - first,
                           markerPeak: matchCoverage ? peak : nil, pointPeak: status.pointPeak,
                           hasTracking: peak != nil || failures > 0,
                           complete: covered && status.stopped && matchCoverage && aligned,
                           segments: segments.values.sorted { $0.second < $1.second })
    }

    /// Visit complete lines newest first. Return true on reaching the scan boundary
    /// or the start of the file with a complete final line. An interrupted write,
    /// a short read or an exhausted byte budget leaves
    /// any observations already collected available for a provisional report.
    @discardableResult
    private func readTail(_ file: URL, limit: Int, consume: (ScanLogLine) -> Bool) -> Bool {
        guard file.path.hasPrefix(root.path + "/"),
              file.resolvingSymlinksInPath().path == file.path,
              (try? file.resourceValues(forKeys: [.isRegularFileKey]))?.isRegularFile == true,
              let reader = try? FileHandle(forReadingFrom: file) else { return false }
        defer { try? reader.close() }
        do {
            let size = try reader.seekToEnd()
            var offset = size
            let floor = size > UInt64(limit) ? size - UInt64(limit) : 0
            var completeTail = true
            let maxLine = 4096
            // nil skips an unterminated final record or the remainder of an oversized line.
            var suffix: Data?
            while offset > floor {
                let count = Int(min(256 * 1024, offset - floor))
                offset -= UInt64(count)
                try reader.seek(toOffset: offset)
                guard var data = try reader.read(upToCount: count), data.count == count else { return false }
                if offset + UInt64(count) == size { completeTail = data.last == 10 }
                if let suffix { data.append(suffix) }
                let keepReading = data.withUnsafeBytes { (bytes: UnsafeRawBufferPointer) -> Bool in
                    var terminated = suffix != nil
                    var end = bytes.count
                    var cursor = count
                    while let lf = bytes[..<cursor].lastIndex(of: 10) {
                        if terminated, lf + 1 < end, end - lf - 1 <= maxLine,
                           !consume(ScanLogLine(bytes: .init(rebasing: bytes[(lf + 1)..<end]))) {
                            return false
                        }
                        terminated = true
                        end = lf
                        cursor = lf
                    }
                    guard terminated, end <= maxLine else {
                        suffix = nil
                        return true
                    }
                    if offset == 0 {
                        if end > 0 { _ = consume(ScanLogLine(bytes: .init(rebasing: bytes[..<end]))) }
                    } else {
                        suffix = Data(bytes[..<end])
                    }
                    return true
                }
                if !keepReading { return completeTail }
            }
            return floor == 0 && completeTail
        } catch {
            return false
        }
    }
}

private struct ScanLogLine {
    let bytes: UnsafeRawBufferPointer

    var infraredIndex: Int? {
        guard let start = after("save frame data with main thread, match result=true,"),
              has("[plugin_match_speckle]") else { return nil }
        let fields = String(decoding: bytes[start...], as: UTF8.self)
            .split(separator: ",", omittingEmptySubsequences: false)
        func number(_ field: Substring, prefix: String) -> Int? {
            let trimmed = field.trimmingCharacters(in: .whitespacesAndNewlines)
            guard trimmed.hasPrefix(prefix) else { return nil }
            let digits = trimmed.dropFirst(prefix.count).trimmingCharacters(in: .whitespaces)
            guard let n = Int(digits), String(n) == digits else { return nil }
            return n
        }
        guard fields.count == 3,
              number(fields[0], prefix: "color_image_frame_id:") != nil,
              let index = number(fields[1], prefix: "alg_success_frame_index:"), index >= 0,
              number(fields[2], prefix: "save_color_image_index:") != nil else { return nil }
        return index
    }

    private func after(_ key: StaticString) -> Int? {
        let n = key.utf8CodeUnitCount
        guard n > 0, let start = bytes.baseAddress, bytes.count >= n else { return nil }
        let needle = key.utf8Start
        // Numeric keys end in "=" or "= ". Check that sparse byte first
        // and compare the complete key only at a possible match.
        let anchor = needle[n - 1] == 61 ? n - 1 : (n >= 2 && needle[n - 2] == 61 ? n - 2 : 0)
        var cursor = anchor
        let limit = bytes.count - n + anchor + 1
        while cursor < limit,
              let p = memchr(start + cursor, Int32(needle[anchor]), limit - cursor) {
            let i = start.distance(to: UnsafeRawPointer(p)) - anchor
            if memcmp(start + i, needle, n) == 0 { return i + n }
            cursor = i + anchor + 1
        }
        return nil
    }

    func has(_ key: StaticString) -> Bool { after(key) != nil }

    var scanStatus: (from: Int, to: Int)? {
        guard let index = after("Scan status changed from ") else { return nil }
        let fields = String(decoding: bytes[index...], as: UTF8.self).split(whereSeparator: { $0.isWhitespace })
        guard fields.count == 3, fields[1] == "to", let from = Int(fields[0]), let to = Int(fields[2]),
              String(from) == fields[0], String(to) == fields[2], from >= 0, to >= 0 else { return nil }
        return (from, to)
    }

    func integer(after key: StaticString) -> Int? {
        guard let i = after(key) else { return nil }
        var n = 0, j = i
        while j < bytes.count && (48...57).contains(bytes[j]) {
            if j - i >= 15 { return nil }
            n = n * 10 + Int(bytes[j] - 48)
            j += 1
        }
        // A truncated or malformed numeric token is not a valid counter.
        guard j > i else { return nil }
        if j < bytes.count && ![9, 13, 32, 44].contains(bytes[j]) { return nil }
        return n
    }

    var timeMS: Int? {
        // A Wine message can have a libusb prefix. A plugin can also prefix
        // its clock with a numeric worker id, e.g. [2024] [2026-...].
        guard bytes.count >= 25 else { return nil }
        for i in 1...(bytes.count - 24) where bytes[i-1] == 91 && bytes[i] == 50 &&
            bytes[i+4] == 45 && bytes[i+7] == 45 && bytes[i+10] == 32 &&
            bytes[i+13] == 58 && bytes[i+16] == 58 && bytes[i+19] == 46 && bytes[i+23] == 93 {
            func digits(_ pos: Int, _ length: Int) -> Int {
                var n = 0
                for p in (i + pos)..<(i + pos + length) {
                    guard (48...57).contains(bytes[p]) else { return -1 }
                    n = n * 10 + Int(bytes[p] - 48)
                }
                return n
            }
            let y = digits(0, 4), m = digits(5, 2), d = digits(8, 2)
            let h = digits(11, 2), min = digits(14, 2), sec = digits(17, 2), ms = digits(20, 3)
            guard y >= 2000, (1...12).contains(m), (1...31).contains(d), (0...23).contains(h),
                  (0...59).contains(min), (0...59).contains(sec), ms >= 0 else { continue }
            let leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)
            if (m == 2 && d > (leap ? 29 : 28)) || (d == 31 && [4, 6, 9, 11].contains(m)) { continue }
            // Gregorian day ordinal, independent of the reader's current time zone.
            let year = m <= 2 ? y - 1 : y
            let month = m <= 2 ? m + 9 : m - 3
            let days = 365 * year + year / 4 - year / 100 + year / 400 + (153 * month + 2) / 5 + d
            return ((days * 24 + h) * 3600 + min * 60 + sec) * 1000 + ms
        }
        return nil
    }
}
