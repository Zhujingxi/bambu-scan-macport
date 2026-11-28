import AppKit
import Foundation

/// Uses the icon embedded in the user-installed `Bambu Scan.exe`. The repo and DMG ship only a placeholder,
/// since Bambu Lab's icon is theirs to distribute; it is extracted locally into `Cache/AppIcon.ico`.
enum AppIcon {
    @MainActor
    static func applyFromInstalledApp() {
        let paths = AppPaths.shared
        let cached = paths.baseDir.appendingPathComponent("Cache/AppIcon.ico")
        let fm = FileManager.default
        var freshlyExtracted = false
        if !fm.fileExists(atPath: cached.path) {
            guard let exe = try? Data(contentsOf: paths.bambuScanExe, options: .mappedIfSafe),
                  let ico = icoFromPE(exe) else { return }
            try? fm.createDirectory(at: cached.deletingLastPathComponent(), withIntermediateDirectories: true)
            guard (try? ico.write(to: cached, options: .atomic)) != nil else { return }
            freshlyExtracted = true
        }
        guard let image = NSImage(contentsOf: cached) else { return }
        NSApp.applicationIconImage = image
        // Finder/Dock icon while not running; best effort (fails silently if the bundle is read-only).
        if freshlyExtracted { NSWorkspace.shared.setIcon(image, forFile: Bundle.main.bundlePath, options: []) }
    }

    /// Rebuilds a .ico file from a PE's first RT_GROUP_ICON and the RT_ICON entries it references.
    static func icoFromPE(_ d: Data) -> Data? {
        let b = [UInt8](d)
        func u16(_ o: Int) -> Int? { o >= 0 && o + 2 <= b.count ? Int(b[o]) | Int(b[o + 1]) << 8 : nil }
        func u32(_ o: Int) -> Int? {
            guard let lo = u16(o), let hi = u16(o + 2) else { return nil }
            return lo | hi << 16
        }
        guard let pe = u32(0x3C), u32(pe) == 0x4550, let nsec = u16(pe + 6), let optSize = u16(pe + 20),
              let magic = u16(pe + 24) else { return nil }
        let dirs = pe + 24 + (magic == 0x20B ? 112 : 96)
        guard let rsrcRVA = u32(dirs + 16), rsrcRVA != 0 else { return nil }
        let secTable = pe + 24 + optSize
        func fileOffset(_ rva: Int) -> Int? {
            for i in 0..<nsec {
                let s = secTable + i * 40
                guard let vsize = u32(s + 8), let va = u32(s + 12), let rawSize = u32(s + 16),
                      let raw = u32(s + 20) else { return nil }
                if rva >= va && rva < va + max(vsize, rawSize) { return raw + rva - va }
            }
            return nil
        }
        guard let root = fileOffset(rsrcRVA) else { return nil }
        // Entries of the resource directory at `dir` (offset from root): (id or -1 if named, child offset, isDir).
        func entries(_ dir: Int) -> [(id: Int, off: Int, isDir: Bool)] {
            guard let named = u16(root + dir + 12), let ids = u16(root + dir + 14) else { return [] }
            return (0..<(named + ids)).compactMap { i in
                let e = root + dir + 16 + i * 8
                guard let name = u32(e), let off = u32(e + 4) else { return nil }
                return (name & 0x8000_0000 != 0 ? -1 : name, off & 0x7FFF_FFFF, off & 0x8000_0000 != 0)
            }
        }
        // Follows the first name/id and first language under `type` (or a specific id) down to the raw bytes.
        func resource(type: Int, id: Int? = nil) -> ArraySlice<UInt8>? {
            guard let t = entries(0).first(where: { $0.id == type && $0.isDir }),
                  let n = entries(t.off).first(where: { $0.isDir && (id == nil || $0.id == id) }),
                  let lang = entries(n.off).first(where: { !$0.isDir }),
                  let rva = u32(root + lang.off), let size = u32(root + lang.off + 4),
                  let start = fileOffset(rva), start + size <= b.count else { return nil }
            return b[start..<(start + size)]
        }
        guard let group = resource(type: 14), group.count >= 6 else { return nil }
        let g = group.startIndex
        guard let count = u16(g + 4), count > 0, group.count >= 6 + count * 14 else { return nil }
        var header = Data(b[g..<(g + 6)])
        var images = Data()
        for i in 0..<count {
            let e = g + 6 + i * 14
            guard let iconID = u16(e + 12), let img = resource(type: 3, id: iconID) else { return nil }
            header.append(contentsOf: b[e..<(e + 8)])  // width, height, colors, reserved, planes, bitcount
            withUnsafeBytes(of: UInt32(img.count).littleEndian) { header.append(contentsOf: $0) }
            withUnsafeBytes(of: UInt32(6 + count * 16 + images.count).littleEndian) { header.append(contentsOf: $0) }
            images.append(contentsOf: img)
        }
        return header + images
    }
}
