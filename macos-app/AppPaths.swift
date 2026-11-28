import Foundation

/// Centralizes all mutable and bundled filesystem paths for Bambu Scan.
/// All user/runtime mutable state is strictly confined to `~/Library/Application Support/BambuScan/`.
struct AppPaths: Sendable {
    static let shared = AppPaths()

    static let isolatedUserFolders: [String] = [
        "Desktop",
        "Documents",
        "Downloads",
        "Pictures",
        "Music",
        "Videos",
    ]

    let baseDir: URL
    let winePrefixDir: URL
    let extractedAppDir: URL
    let programDataBambuScanDir: URL
    let bambuScanExe: URL
    let userFilesDir: URL
    let sharedExportsDir: URL
    let restrictedRootDir: URL
    let metalCacheDir: URL
    let wlanProfilesDir: URL
    let logsDir: URL
    let runDir: URL
    let engineSocketURL: URL
    let wlanSocketURL: URL
    let enginePidFile: URL
    let downloadsStagingDir: URL

    var engineSocketPath: String { engineSocketURL.path }
    var wlanSocketPath: String { wlanSocketURL.path }

    private init() {
        let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSHomeDirectory(), isDirectory: true).appendingPathComponent("Library/Application Support", isDirectory: true)

        baseDir = appSupport.appendingPathComponent("BambuScan", isDirectory: true)
        winePrefixDir = baseDir.appendingPathComponent("WinePrefix", isDirectory: true)
        extractedAppDir = winePrefixDir
            .appendingPathComponent("drive_c", isDirectory: true)
            .appendingPathComponent("BambuScan", isDirectory: true)
        programDataBambuScanDir = winePrefixDir
            .appendingPathComponent("drive_c", isDirectory: true)
            .appendingPathComponent("ProgramData", isDirectory: true)
            .appendingPathComponent("BambuScan", isDirectory: true)
        bambuScanExe = extractedAppDir.appendingPathComponent("Bambu Scan.exe")
        userFilesDir = baseDir.appendingPathComponent("UserFiles", isDirectory: true)
        sharedExportsDir = baseDir.appendingPathComponent("SharedExports", isDirectory: true)
        restrictedRootDir = baseDir.appendingPathComponent("RestrictedRoot", isDirectory: true)
        metalCacheDir = baseDir
            .appendingPathComponent("Cache", isDirectory: true)
            .appendingPathComponent("Metal", isDirectory: true)
        wlanProfilesDir = baseDir.appendingPathComponent("WlanProfiles", isDirectory: true)
        logsDir = baseDir.appendingPathComponent("Logs", isDirectory: true)
        runDir = baseDir.appendingPathComponent("Run", isDirectory: true)
        engineSocketURL = runDir.appendingPathComponent("engine.sock")
        wlanSocketURL = runDir.appendingPathComponent("wlan.sock")
        enginePidFile = runDir.appendingPathComponent("engine.pid")
        downloadsStagingDir = baseDir
            .appendingPathComponent("Cache", isDirectory: true)
            .appendingPathComponent("Downloads", isDirectory: true)
    }

    var isAppInstalled: Bool {
        FileManager.default.isExecutableFile(atPath: bambuScanExe.path) ||
            FileManager.default.fileExists(atPath: bambuScanExe.path)
    }

    /// Creates all confined runtime directories inside `~/Library/Application Support/BambuScan/`.
    func ensureBaseDirectories() throws {
        let fm = FileManager.default
        let dirs = [
            baseDir,
            winePrefixDir,
            extractedAppDir,
            programDataBambuScanDir,
            userFilesDir,
            sharedExportsDir,
            restrictedRootDir,
            metalCacheDir,
            wlanProfilesDir,
            logsDir,
            runDir,
            downloadsStagingDir,
        ]
        for dir in dirs {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        }
        for folder in Self.isolatedUserFolders {
            try fm.createDirectory(at: userFilesDir.appendingPathComponent(folder, isDirectory: true), withIntermediateDirectories: true)
        }
        keepRestrictedRootEmpty()
    }

    /// Ensures `RestrictedRoot/` mapped to `Z:\` remains strictly empty.
    func keepRestrictedRootEmpty() {
        let fm = FileManager.default
        guard let items = try? fm.contentsOfDirectory(at: restrictedRootDir, includingPropertiesForKeys: nil) else {
            return
        }
        for item in items {
            try? fm.removeItem(at: item)
        }
    }

    func bundledEngineURL() -> URL? {
        if let env = ProcessInfo.processInfo.environment["BAMBUSCAN_ENGINE_BIN"], !env.isEmpty {
            let url = URL(fileURLWithPath: env)
            if FileManager.default.isExecutableFile(atPath: url.path) {
                return url
            }
        }
        var candidates: [URL] = []
        candidates.append(
            Bundle.main.bundleURL
                .appendingPathComponent("Contents", isDirectory: true)
                .appendingPathComponent("MacOS", isDirectory: true)
                .appendingPathComponent("bambuscan-engine")
        )
        if let execDir = Bundle.main.executableURL?.deletingLastPathComponent() {
            candidates.append(execDir.appendingPathComponent("bambuscan-engine"))
        }
        candidates.append(baseDir.appendingPathComponent("Bin/bambuscan-engine"))
        return candidates.first { FileManager.default.isExecutableFile(atPath: $0.path) }
    }

    func bundledPtxCompileURL() -> URL? {
        var candidates: [URL] = []
        candidates.append(
            Bundle.main.bundleURL
                .appendingPathComponent("Contents", isDirectory: true)
                .appendingPathComponent("MacOS", isDirectory: true)
                .appendingPathComponent("bambuscan-ptx-compile")
        )
        if let execDir = Bundle.main.executableURL?.deletingLastPathComponent() {
            candidates.append(execDir.appendingPathComponent("bambuscan-ptx-compile"))
        }
        candidates.append(baseDir.appendingPathComponent("Bin/bambuscan-ptx-compile"))
        return candidates.first { FileManager.default.isExecutableFile(atPath: $0.path) }
    }

    func bundledWineRootURL() -> URL? {
        if let env = ProcessInfo.processInfo.environment["BAMBUSCAN_WINE_ROOT"], !env.isEmpty {
            let url = URL(fileURLWithPath: env, isDirectory: true)
            if hasWineBinary(in: url) {
                return url
            }
        }
        var candidates: [URL] = []
        if let resURL = Bundle.main.resourceURL {
            candidates.append(resURL.appendingPathComponent("wine", isDirectory: true))
        }
        candidates.append(
            Bundle.main.bundleURL
                .appendingPathComponent("Contents", isDirectory: true)
                .appendingPathComponent("Resources", isDirectory: true)
                .appendingPathComponent("wine", isDirectory: true)
        )
        candidates.append(
            baseDir
                .appendingPathComponent("BuildCache", isDirectory: true)
                .appendingPathComponent("Wine", isDirectory: true)
                .appendingPathComponent("Wine Stable.app", isDirectory: true)
                .appendingPathComponent("Contents", isDirectory: true)
                .appendingPathComponent("Resources", isDirectory: true)
                .appendingPathComponent("wine", isDirectory: true)
        )
        candidates.append(URL(fileURLWithPath: "/Applications/Wine Stable.app/Contents/Resources/wine", isDirectory: true))
        return candidates.first { hasWineBinary(in: $0) }
    }

    func wineBinaryURL() -> URL? {
        guard let root = bundledWineRootURL() else { return nil }
        let bin = root.appendingPathComponent("bin", isDirectory: true)
        let wine = bin.appendingPathComponent("wine")
        if FileManager.default.isExecutableFile(atPath: wine.path) {
            return wine
        }
        let wine64 = bin.appendingPathComponent("wine64")
        if FileManager.default.isExecutableFile(atPath: wine64.path) {
            return wine64
        }
        return nil
    }

    func wineserverBinaryURL() -> URL? {
        guard let root = bundledWineRootURL() else { return nil }
        let server = root.appendingPathComponent("bin/wineserver")
        return FileManager.default.isExecutableFile(atPath: server.path) ? server : nil
    }

    private func hasWineBinary(in root: URL) -> Bool {
        let bin = root.appendingPathComponent("bin", isDirectory: true)
        return FileManager.default.isExecutableFile(atPath: bin.appendingPathComponent("wine").path)
            || FileManager.default.isExecutableFile(atPath: bin.appendingPathComponent("wine64").path)
    }
}
