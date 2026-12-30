// Adapted from TommyZihao/Bambu-Scan-for-Mac v1.2.0.
// Copyright (c) 2026 TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.
import Foundation

struct ScanQualityReport: Sendable {
    let summary: String
    let csv: String?

    /// Synchronous disk read for a background queue. Both outputs describe the same snapshot.
    static func load(base: URL) -> ScanQualityReport {
        let logs = ScanLogs(base: base)
        let laser = logs.latestLaser()
        var lines = [String]()
        if let infrared = logs.latestInfrared(), infrared.timeMS > (laser?.lastMS ?? 0) {
            lines.append("Latest successful infrared speckle match used algorithm index \(infrared.index).")
            lines.append("The index starts at zero. Saved frame count and scan quality are unknown.")
        }
        guard let laser else {
            lines.append("No readable blue laser input frames found.")
            return ScanQualityReport(summary: lines.joined(separator: "\n"), csv: nil)
        }
        if lines.isEmpty {
            lines.append("Latest blue laser scan")
        } else {
            lines.append("\nHistorical blue laser scan (CSV covers this scan only)")
        }
        lines.append(contentsOf: laser.summaryLines)
        return ScanQualityReport(summary: lines.joined(separator: "\n"), csv: laser.csv)
    }
}

private extension ScanMetrics {
    var summaryLines: [String] {
        let frames = segments.reduce(0) { $0 + $1.frames }
        var lines = [String]()
        if durationMS > 0 {
            let seconds = Double(durationMS) / 1000
            let rate = Double(frames - 1) / seconds
            lines.append(String(format: "%ld reconstruction input frames over %.3f s (%.2f frames/s)",
                                frames, seconds, rate))
        } else {
            lines.append("Reconstruction input frames \(frames) · Rate unknown")
        }
        let markers = markerPeak.map(String.init) ?? "unknown"
        let points = pointPeak.map(String.init) ?? "unknown"
        lines.append("Peak markers \(markers) · Peak point count \(points)")
        if complete {
            lines.append("Pause or stop recorded. Save status is unknown.")
        } else {
            lines.append("Provisional results. Scanning may be in progress or logs may be incomplete.")
        }
        guard hasTracking else {
            lines.append("Marker coverage and match failure messages are unknown (-1 in CSV).")
            return lines
        }

        let matched = segments.reduce(0) { $0 + $1.matched }
        let zero = segments.reduce(0) { $0 + $1.zero }
        let failures = segments.reduce(0) { $0 + $1.failures }
        var coverage = "Unique marker records for \(matched)/\(frames) frames"
        if matched > 0 { coverage += " · Zero markers in \(zero) of those frames" }
        lines.append(coverage)
        lines.append("Observed match failure messages \(failures) · Logged by time, frame IDs unknown")
        if matched < frames {
            lines.append("Missing or duplicate marker records leave those frames unverified.")
        }
        if zero > 0 {
            lines.append("Slow down around corners and keep several markers in view.")
        } else if failures > 0 {
            lines.append("If tracking drops, return to a scanned area and wait for tracking to stabilize.")
        }
        let intervals = segments.filter { $0.failures > 0 || $0.zero > 0 || $0.missing > 0 }
            .sorted { lhs, rhs in
                if lhs.failures != rhs.failures { return lhs.failures > rhs.failures }
                if lhs.zero != rhs.zero { return lhs.zero > rhs.zero }
                if lhs.missing != rhs.missing { return lhs.missing > rhs.missing }
                return lhs.second < rhs.second
            }
        if !intervals.isEmpty {
            lines.append("\nIntervals to review (seconds from first laser input)")
            for interval in intervals.prefix(3) {
                lines.append("\(interval.second)–\(interval.second + 1) s  ·  Failure messages \(interval.failures)" +
                             "  ·  Zero-marker frames \(interval.zero)  ·  Unverified frames \(interval.missing)")
            }
        }
        return lines
    }

    var csv: String {
        var rows = ["relative_second,input_frames,matched_marker_frames,zero_marker_frames,observed_failure_messages,scan_complete"]
        for segment in segments {
            let counts = hasTracking ? [segment.matched, segment.zero, segment.failures] : [-1, -1, -1]
            let fields = [segment.second, segment.frames] + counts + [complete ? 1 : 0]
            rows.append(fields.map(String.init).joined(separator: ","))
        }
        return rows.joined(separator: "\n") + "\n"
    }
}

private extension ScanMetrics.Segment {
    var missing: Int { frames - matched }
}
