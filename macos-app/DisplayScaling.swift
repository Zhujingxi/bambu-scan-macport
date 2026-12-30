import CoreGraphics
import Foundation

/// Wine's Mac driver renders at the display's backing scale only with `RetinaMode=y`, and Windows UI scaling
/// (`LogPixels`) must follow it. On a non-Retina display (scale 1) that setting makes Bambu Scan report a
/// device pixel ratio of 2 and render a 2560x1300 point window as 5120x2600 pixels, which macOS then downsamples:
/// blurry and 4x the pixels to draw. `BAMBUSCAN_RETINA=auto|on|off` (default `auto`) picks the mode.
struct DisplayScaling {
    struct Registry {
        let retinaMode: String
        let logPixels: Int
        var logPixelsRegValue: String { String(format: "dword:%08x", logPixels) }
    }

    /// `nil`: the display scale is unknown (no window server, display ID 0, no display mode). RetinaMode and
    /// LogPixels are then neither checked nor written, so a value detected earlier stays in the prefix.
    let retina: Bool?
    let reason: String

    var registry: Registry? {
        retina.map { Registry(retinaMode: $0 ? "y" : "n", logPixels: $0 ? 192 : 96) }
    }

    /// Pixels per point of a display mode: `CGDisplayModeGetPixelWidth` is the frame buffer width in pixels,
    /// `CGDisplayModeGetWidth` the width in points. 1 on a non-Retina display (and on a Retina panel in a 1x mode),
    /// 2 in every HiDPI mode, including scaled ones that render at 2x and downsample to the panel.
    static func scaleFactor(pixelWidth: Int, width: Int) -> Double? {
        guard pixelWidth > 0, width > 0 else { return nil }
        return Double(pixelWidth) / Double(width)
    }

    /// Scale of the main display (the one with the menu bar, global origin 0,0), or nil if unknown.
    /// CoreGraphics display queries are thread-safe and, unlike `NSScreen.main` (the screen with keyboard focus),
    /// give the same answer on every start.
    static func mainDisplayScaleFactor() -> Double? {
        let id = CGMainDisplayID()
        guard id != 0, let mode = CGDisplayCopyDisplayMode(id) else { return nil }
        return scaleFactor(pixelWidth: mode.pixelWidth, width: mode.width)
    }

    /// `setting` is the raw `BAMBUSCAN_RETINA` value, `detectedScale` the main display scale if known.
    /// On the very first start (no prefix yet) an unknown scale falls back to Retina, the previous fixed default.
    static func resolve(setting: String?, detectedScale: Double?, firstStart: Bool) -> DisplayScaling {
        let setting = setting?.lowercased() ?? ""
        switch setting {
        case "on": return DisplayScaling(retina: true, reason: "BAMBUSCAN_RETINA=on")
        case "off": return DisplayScaling(retina: false, reason: "BAMBUSCAN_RETINA=off")
        default: break
        }
        let note = setting.isEmpty || setting == "auto" ? "auto" : "auto, ignoring unknown BAMBUSCAN_RETINA=\(setting)"
        guard let scale = detectedScale else {
            if firstStart {
                return DisplayScaling(retina: true, reason: "\(note): main display scale unknown on first start, using default")
            }
            return DisplayScaling(retina: nil, reason: "\(note): main display scale unknown, leaving existing values unchanged")
        }
        return DisplayScaling(retina: scale >= 2.0, reason: "\(note): main display scale factor \(scale)")
    }

    static func current(firstStart: Bool) -> DisplayScaling {
        resolve(setting: ProcessInfo.processInfo.environment["BAMBUSCAN_RETINA"],
                detectedScale: mainDisplayScaleFactor(), firstStart: firstStart)
    }
}
