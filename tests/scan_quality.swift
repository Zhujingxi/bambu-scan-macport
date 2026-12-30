// Adapted from TommyZihao/Bambu-Scan-for-Mac v1.2.0.
// Copyright (c) 2026 TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.
// From the repository root
// swiftc -swift-version 5 -O macos-app/ScanMetrics.swift macos-app/ScanQualityReport.swift tests/scan_quality.swift -o "$TMPDIR/scan-quality-tests"
// "$TMPDIR/scan-quality-tests"

import Foundation

private struct Failure: Error, CustomStringConvertible {
    let description: String
}

private func check(_ ok: @autoclosure () -> Bool, _ message: String, line: Int = #line) throws {
    if !ok() { throw Failure(description: "line \(line): \(message)") }
}

// Synthetic records. Offsets may be slightly negative to exercise lead times.
private func line(_ offset: Int, _ message: String) -> String {
    let ms = offset + 10_000
    let time = String(format: "2032-02-29 15:40:%02d.%03d", ms / 1000, ms % 1000)
    return "[427] [\(time)] [private-example] \(message)\r\n"
}

private func frame(_ ms: Int, _ id: Int) -> String {
    line(ms, "laser3d num(src) = 112233, frame id = \(id)")
}

private func marker(_ ms: Int, _ id: Int, _ count: Int = 6) -> String {
    line(ms, "mark_stitch num = \(count), frame id = \(id)")
}

private func message(_ ms: Int) -> String { line(ms, "mark match fail, code = -34") }
private func pause(_ ms: Int) -> String { line(ms, "Scan status changed from 7 to 8") }

private func speckle(_ ms: Int, _ index: String, result: String = "true") -> String {
    line(ms, "[plugin_match_speckle] save frame data with main thread, match result=\(result), " +
         "color_image_frame_id:184, alg_success_frame_index:\(index),save_color_image_index:-1")
}

private struct Logs {
    let root: URL
    let laser: URL
    let matches: URL
    let wine: URL
    let infrared: URL

    init(_ root: URL) throws {
        self.root = root
        let dir = root.appendingPathComponent("WinePrefix/drive_c/users")
            .appendingPathComponent(NSUserName())
            .appendingPathComponent("AppData/Local/BambuScan/Log/20320229_154000")
        laser = dir.appendingPathComponent("plugin_identify_reconstruct.log")
        matches = dir.appendingPathComponent("plugin_match.log")
        infrared = dir.appendingPathComponent("plugin_match_speckle.log")
        wine = root.appendingPathComponent("Logs/wine.log")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: wine.deletingLastPathComponent(), withIntermediateDirectories: true)
    }

    func write(_ content: String, to file: URL) throws {
        try Data(content.utf8).write(to: file)
    }

    func report() -> ScanQualityReport {
        ScanQualityReport.load(base: root)
    }
}

@main
private enum ScanQualityTests {
    private static func test(_ name: String, _ body: (Logs) throws -> Void) throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try body(Logs(root))
        print("PASS \(name)")
    }

    static func main() throws {
        try test("empty, unrelated and unfinished input") { logs in
            try check(logs.report().csv == nil, "empty report had an export")
            try logs.write(message(100), to: logs.matches)
            try logs.write(pause(100), to: logs.wine)
            try logs.write(line(1, "laser3d num(filter) = 2, frame id = 1") +
                           frame(10, 2).trimmingCharacters(in: .newlines), to: logs.laser)
            try check(logs.report().csv == nil, "created frames from other events or unfinished writes")
        }

        try test("unique markers follow frame time, failure messages follow event time") { logs in
            let times = [0, 500, 999, 1000, 1900, 2500]
            try logs.write(times.enumerated().map { frame($0.element, 884410 + $0.offset) }.joined(), to: logs.laser)
            let rows = [message(-76), message(-75), marker(1, 884410), marker(500, 884411),
                        marker(990, 884413), message(1001), marker(1050, 884412, 0), message(1300),
                        marker(1900, 884414), marker(2500, 884415), message(3100), message(3101)]
            try logs.write(rows.joined(), to: logs.matches)
            try logs.write(pause(3200) + line(3600, "[SlotUpdateScanPointCount:1704] count=490") +
                           line(3601, "[SlotUpdateScanPointCount:1704] count=560"), to: logs.wine)
            let report = logs.report()
            let expected = """
            relative_second,input_frames,matched_marker_frames,zero_marker_frames,observed_failure_messages,scan_complete
            0,3,3,1,1,1
            1,2,2,0,2,1
            2,1,1,0,0,1
            3,0,0,0,1,1

            """
            try check(report.csv == expected, "wrong CSV or failure window")
            try check(report.summary.contains("2.00 frames/s") && report.summary.contains("Peak markers 6") &&
                      report.summary.contains("Peak point count 490"), "input rate or peak calculation")
            try check(report.summary.contains("6/6") && report.summary.contains("failure messages 4"),
                      "report totals differ from export")
            let intervals = report.summary.split(separator: "\n").suffix(3)
            try check(intervals.map { String($0.prefix(3)) } == ["1–2", "0–1", "3–4"], "interval ranking")
            for value in ["private-example", "88441", "112233", "2032", "15:40:", "frame id", logs.root.path] {
                try check(!report.summary.contains(value) && report.csv?.contains(value) == false, "log detail leaked")
            }
        }

        try test("absent, ambiguous and failure-only tracking evidence") { logs in
            try logs.write(frame(0, 40) + frame(400, 42) + frame(700, 43), to: logs.laser)
            try logs.write(pause(800), to: logs.wine)
            let absent = logs.report()
            try check(absent.csv?.hasSuffix("0,3,-1,-1,-1,0\n") == true && absent.summary.contains("unknown"),
                      "missing tracking became a measured zero")
            let rows = [marker(0, 40, 0), marker(20, 40), marker(25, 40, 0), marker(300, 41, 0),
                        marker(420, 42), marker(701, 43, 0).trimmingCharacters(in: .newlines)]
            try logs.write(rows.joined(), to: logs.matches)
            let partial = logs.report()
            try check(partial.csv?.hasSuffix("0,3,1,0,0,0\n") == true && partial.summary.contains("1/3"),
                      "unverified marker results counted")
            try logs.write(message(5) + message(6), to: logs.matches)
            try check(logs.report().csv?.hasSuffix("0,3,0,0,2,0\n") == true, "messages counted as frames")
            try logs.write(marker(0, 40) + marker(400, 42) + marker(700, 43) +
                           String(repeating: message(701), count: 4), to: logs.matches)
            let excess = logs.report()
            try check(excess.csv?.hasSuffix("0,3,3,0,4,0\n") == true && excess.summary.contains("Provisional"),
                      "excess events dropped or treated as a verified result")
        }

        try test("rapid pause and resume, then a new active interval") { logs in
            try logs.write(frame(0, 1) + frame(90, 2) + frame(200, 3), to: logs.laser)
            try logs.write(marker(0, 1, 0) + message(20) + marker(90, 2) + marker(200, 3), to: logs.matches)
            let status = pause(40) + line(70, "Scan status changed from 8 to 7") + pause(240)
            try logs.write(status, to: logs.wine)
            try check(logs.report().csv?.hasSuffix("0,2,2,0,0,1\n") == true, "previous interval leaked")
            try logs.write(status + line(300, "Scan status changed from 8 to 7").trimmingCharacters(in: .newlines),
                           to: logs.wine)
            try check(logs.report().csv?.hasSuffix("0,2,2,0,0,0\n") == true, "unfinished transition ignored")
            try logs.write(status + line(300, "Scan status changed from 8 to 7"), to: logs.wine)
            try check(logs.report().csv?.hasSuffix("0,2,2,0,0,0\n") == true, "stale stop applied")
        }

        try test("worker reordering, duplicate input and sequence boundaries") { logs in
            let rows = [frame(3800, 0), frame(0, 1), frame(520, 3), frame(500, 2), frame(500, 2), frame(1010, 4)]
            try logs.write(rows.joined(), to: logs.laser)
            try logs.write(marker(0, 1) + marker(500, 2) + marker(520, 3) + marker(1010, 4), to: logs.matches)
            try logs.write(pause(1150), to: logs.wine)
            try check(logs.report().csv?.hasSuffix("0,3,3,0,0,1\n1,1,1,0,0,1\n") == true, "wrong boundary")
            try logs.write(frame(0, 60) + frame(1, 1) + frame(1001, 2), to: logs.laser)
            try check(logs.report().summary.contains("2 reconstruction input frames"), "reset merged scans")
            try logs.write(frame(0, 1) + frame(1001, 2), to: logs.laser)
            try check(logs.report().summary.contains("Rate unknown"), "gap merged scans")
        }

        try test("infrared only, stale, simultaneous and newer infrared") { logs in
            try logs.write(speckle(100, "0"), to: logs.infrared)
            let infrared = logs.report()
            try check(infrared.summary.contains("index 0") && infrared.csv == nil, "misread zero-based index")
            try logs.write(frame(0, 1) + frame(200, 2), to: logs.laser)
            let laser = logs.report()
            try check(!laser.summary.contains("infrared") && laser.csv != nil, "stale infrared displaced laser")
            try logs.write(speckle(200, "1"), to: logs.infrared)
            try check(logs.report().summary == laser.summary, "equal timestamp displaced laser")
            let records = [speckle(210, "72"), speckle(220, "7"), speckle(230, "9", result: "false"),
                           speckle(240, "-1"), speckle(250, "8bad"), speckle(260, "99", result: "trueish"),
                           speckle(270, "10").replacingOccurrences(of: "2032-02-29", with: "2032-02-30"),
                           speckle(280, "11").replacingOccurrences(of: "[plugin_match_speckle]", with: "[other]"),
                           speckle(290, "12").replacingOccurrences(of: "index:-1", with: "index:"),
                           speckle(300, "13").trimmingCharacters(in: .newlines)]
            try logs.write(records.joined(), to: logs.infrared)
            let newer = logs.report()
            try check(newer.summary.contains("index 7.") && newer.summary.contains("Historical") &&
                      newer.csv == laser.csv, "latest valid infrared or historical laser CSV lost")
            try logs.write(speckle(400, "25") + String(repeating: "padding\n", count: 4200), to: logs.infrared)
            try check(logs.report().summary == laser.summary, "read beyond infrared tail limit")
        }

        try test("newest readable session and linked files or directories") { logs in
            let manager = FileManager.default
            let parent = logs.laser.deletingLastPathComponent().deletingLastPathComponent()
            let newer = parent.appendingPathComponent("20320229_154100")
            let file = newer.appendingPathComponent(logs.laser.lastPathComponent)
            try manager.createDirectory(at: newer, withIntermediateDirectories: true)
            try logs.write(frame(200, 1), to: logs.laser)
            try logs.write("plugin header\n", to: file)
            let previous = logs.report()
            try check(previous.csv != nil, "empty session hid last scan")
            let target = logs.root.appendingPathComponent("fixture")
            try logs.write(frame(300, 2) + frame(400, 3), to: file)
            try check(logs.report().csv != previous.csv, "newer scan ignored")
            try manager.moveItem(at: file, to: target)
            try manager.createSymbolicLink(at: file, withDestinationURL: target)
            try check(logs.report().csv == previous.csv, "followed linked file")
            try manager.removeItem(at: newer)
            try manager.moveItem(at: target, to: logs.root.appendingPathComponent(file.lastPathComponent))
            try manager.createSymbolicLink(at: newer, withDestinationURL: logs.root)
            try check(logs.report().csv == previous.csv, "followed linked session")
        }

        try test("chunk boundaries, malformed bytes and truncated history") { logs in
            let frames = frame(0, 1) + frame(900, 2)
            var data = Data(frames.utf8)
            data.append(Data(repeating: 0xff, count: (256 << 10) - data.count + 12))
            data.append(10)
            try data.write(to: logs.laser)
            try logs.write(marker(0, 1) + marker(900, 2), to: logs.matches)
            try logs.write(pause(1000), to: logs.wine)
            try check(logs.report().csv?.hasSuffix("0,2,2,0,0,1\n") == true, "split input record lost")
            try logs.write("", to: logs.laser)
            let file = try FileHandle(forWritingTo: logs.laser)
            try file.seek(toOffset: 24 << 20)
            try file.write(contentsOf: Data(("\n" + frames).utf8))
            try file.close()
            let partial = logs.report()
            try check(partial.csv?.hasSuffix("0,2,2,0,0,0\n") == true && partial.summary.contains("Provisional"),
                      "truncated history treated as complete")
        }
    }
}
