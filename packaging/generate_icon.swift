#!/usr/bin/env swift
import AppKit
import Foundation

func fail(_ message: String) -> Never {
    FileHandle.standardError.write(Data("generate_icon error: \(message)\n".utf8))
    exit(1)
}

let args = CommandLine.arguments
let svgPath = args.count > 1 ? args[1] : "assets/icon.svg"
let outIcnsPath = args.count > 2 ? args[2] : "build/AppIcon.icns"

let svgURL = URL(fileURLWithPath: svgPath)
guard FileManager.default.fileExists(atPath: svgURL.path) else {
    fail("SVG file not found at \(svgURL.path)")
}

guard let svgImage = NSImage(contentsOf: svgURL) else {
    fail("Failed to load SVG via NSImage: \(svgURL.path)")
}

let tempDir = FileManager.default.temporaryDirectory
    .appendingPathComponent("bambuscan-icon-\(ProcessInfo.processInfo.processIdentifier)", isDirectory: true)
let iconsetDir = tempDir.appendingPathComponent("AppIcon.iconset", isDirectory: true)

defer {
    try? FileManager.default.removeItem(at: tempDir)
}

do {
    try FileManager.default.createDirectory(at: iconsetDir, withIntermediateDirectories: true)
} catch {
    fail("Could not create temporary iconset directory: \(error)")
}

let specs: [(name: String, pixels: Int)] = [
    ("icon_16x16.png", 16),
    ("icon_16x16@2x.png", 32),
    ("icon_32x32.png", 32),
    ("icon_32x32@2x.png", 64),
    ("icon_128x128.png", 128),
    ("icon_128x128@2x.png", 256),
    ("icon_256x256.png", 256),
    ("icon_256x256@2x.png", 512),
    ("icon_512x512.png", 512),
    ("icon_512x512@2x.png", 1024),
]

for spec in specs {
    let px = spec.pixels
    guard let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil,
        pixelsWide: px,
        pixelsHigh: px,
        bitsPerSample: 8,
        samplesPerPixel: 4,
        hasAlpha: true,
        isPlanar: false,
        colorSpaceName: .deviceRGB,
        bytesPerRow: 0,
        bitsPerPixel: 0
    ) else {
        fail("Failed to allocate bitmap rep for \(spec.name)")
    }
    rep.size = NSSize(width: px, height: px)

    NSGraphicsContext.saveGraphicsState()
    guard let ctx = NSGraphicsContext(bitmapImageRep: rep) else {
        fail("Failed to create NSGraphicsContext for \(spec.name)")
    }
    NSGraphicsContext.current = ctx
    ctx.imageInterpolation = .high

    NSColor.clear.setFill()
    NSRect(x: 0, y: 0, width: px, height: px).fill()

    // Apply macOS Big Sur+ squircle/icon margin (~10% padding around full bleed square)
    // Wait: assets/icon.svg already has rx="14" on a 64x64 viewBox (21.9% corner radius, matching macOS icon).
    // Inset slightly (~8%) at 1024px scale so it aligns cleanly with macOS Dock icon grid,
    // while keeping 16px/32px crisp.
    let inset = px >= 64 ? CGFloat(px) * 0.08 : 0.0
    let targetRect = NSRect(x: inset, y: inset, width: CGFloat(px) - 2.0 * inset, height: CGFloat(px) - 2.0 * inset)
    svgImage.draw(
        in: targetRect,
        from: .zero,
        operation: .sourceOver,
        fraction: 1.0,
        respectFlipped: false,
        hints: [.interpolation: NSImageInterpolation.high]
    )

    ctx.flushGraphics()
    NSGraphicsContext.restoreGraphicsState()

    guard let pngData = rep.representation(using: .png, properties: [:]) else {
        fail("Failed to encode PNG for \(spec.name)")
    }
    let outPng = iconsetDir.appendingPathComponent(spec.name)
    do {
        try pngData.write(to: outPng)
    } catch {
        fail("Failed to write \(outPng.path): \(error)")
    }
}

let outURL = URL(fileURLWithPath: outIcnsPath)
try? FileManager.default.createDirectory(at: outURL.deletingLastPathComponent(), withIntermediateDirectories: true)
if FileManager.default.fileExists(atPath: outURL.path) {
    try? FileManager.default.removeItem(at: outURL)
}

let proc = Process()
proc.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
proc.arguments = ["-c", "icns", iconsetDir.path, "-o", outURL.path]
let errPipe = Pipe()
proc.standardError = errPipe
do {
    try proc.run()
    proc.waitUntilExit()
} catch {
    fail("Failed to launch iconutil: \(error)")
}

if proc.terminationStatus != 0 {
    let msg = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
    fail("iconutil failed with exit code \(proc.terminationStatus): \(msg)")
}

print("Generated \(outURL.path)")
