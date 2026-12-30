import AppKit
import Darwin
import Foundation
import Metal

@_silgen_name("bs_wlan_server_start")
private func bs_wlan_server_start(_ path: UnsafePointer<CChar>) -> Int32

@_silgen_name("bs_wlan_server_stop")
private func bs_wlan_server_stop()

enum WineManagerError: LocalizedError {
    case appNotInstalled(String)
    case wineMissing(String)
    case engineMissing(String)
    case engineFailedToStart(String)
    case wlanServerFailedToStart(String)
    case wineBootFailed(Int32, String)
    case registrySetupFailed(Int32, String)
    case launchFailed(String)
    case resetFailed

    var errorDescription: String? {
        switch self {
        case .appNotInstalled(let path):
            return "Bambu Scan.exe is not installed at \(path)."
        case .wineMissing(let msg):
            return "Bundled Wine runtime not found: \(msg)"
        case .engineMissing(let msg):
            return "Native Metal engine (bambuscan-engine) not found: \(msg)"
        case .engineFailedToStart(let msg):
            return "Native Metal engine failed to become ready: \(msg)"
        case .wlanServerFailedToStart(let msg):
            return "In-process CoreWLAN server failed to start: \(msg)"
        case .wineBootFailed(let code, let log):
            return "wineboot -u failed with exit code \(code). Log: \(log)"
        case .registrySetupFailed(let code, let log):
            return "Wine registry override setup failed with exit code \(code). Log: \(log)"
        case .launchFailed(let msg):
            return "Failed to launch Bambu Scan under Wine: \(msg)"
        case .resetFailed:
            return "Could not confirm that Wine stopped. App data was kept. Close Bambu Scan and try again."
        }
    }
}

/// Manages `bambuscan-engine`, Wine prefix initialization, Z:/UserFiles/D: hygiene, and launching Bambu Scan.exe.
final class WineManager: @unchecked Sendable {
    static let shared = WineManager()

    private let paths = AppPaths.shared
    private let lock = NSLock()
    // Serializes startup through process registration with teardown. The short-lived
    // lock above also lets shutdown signal cancellation before waiting for startup.
    private let lifecycleLock = NSLock()
    private var shutdownRequested = false
    private var engineProcess: Process?
    private var wineProcess: Process?

    private var isStopping: Bool { lock.withLock { shutdownRequested } }

    var runningWinePID: Int32? {
        lock.lock()
        defer { lock.unlock() }
        guard let proc = wineProcess, proc.isRunning else { return nil }
        return proc.processIdentifier
    }

    private init() {}

    func buildWineEnvironment(dllOverrides: String? = nil) -> [String: String] {
        var env = ProcessInfo.processInfo.environment
        env["WINEPREFIX"] = paths.winePrefixDir.path
        env["WINEARCH"] = "win64"
        env["WINEDLLOVERRIDES"] = dllOverrides
            ?? "winemenubuilder.exe=d;mscoree=d;mshtml=d;cudart64_12=b;rc_super_resolution=b;wlanapi=b;nvinfer_10=b;nvml=b;gpu_info=b;vcruntime140_threads=b;vcomp140=n,b;opengl32=n,b"
        if let customDebug = env["BAMBUSCAN_WINEDEBUG"], !customDebug.isEmpty {
            env["WINEDEBUG"] = customDebug
        } else {
            env["WINEDEBUG"] = "-all"
        }
        env["DXMT_ENABLE_NVEXT"] = "0"
        env["MTL_SHADER_VALIDATION"] = "0"
        env["BAMBUSCAN_ENGINE_SOCK"] = paths.engineSocketPath
        env["BAMBUSCAN_WLAN_SOCK"] = paths.wlanSocketPath
        env["BAMBUSCAN_SR_MODE"] = "metal"
        env["BAMBUSCAN_METAL_CACHE"] = paths.metalCacheDir.path
        env["BAMBUSCAN_WLAN_PROFILES"] = paths.wlanProfilesDir.path
        env["BAMBUSCAN_WLAN_PROFILES_DIR"] = paths.wlanProfilesDir.path
        if let engineURL = paths.bundledEngineURL() {
            env["BAMBUSCAN_ENGINE_BIN"] = engineURL.path
        }
        // Wine's DXGI reports a 1280 MiB fake card; Bambu Scan stops scans when GPU usage nears that, so report
        // the unified memory Metal actually lets the GPU use
        if env["WINE_D3D_CONFIG"] == nil, let gpu = MTLCreateSystemDefaultDevice() {
            env["WINE_D3D_CONFIG"] = "VideoMemorySize=\(gpu.recommendedMaxWorkingSetSize >> 20)"
        }
        return env
    }

    /// Initializes the Wine prefix with `wineboot -u`, injects DLL overrides, and enforces strict Z:/UserFiles/D: symlink hygiene.
    func preparePrefix() throws {
        try paths.ensureBaseDirectories()

        guard let wineURL = paths.wineBinaryURL() else {
            throw WineManagerError.wineMissing("Expected Contents/Resources/wine/bin/wine")
        }

        // Enforce hygiene pre-boot as well as post-boot.
        try applyFilesystemHygiene()

        let initMarker = paths.winePrefixDir.appendingPathComponent(".bambuscan_prefix_initialized")
        let systemReg = paths.winePrefixDir.appendingPathComponent("system.reg")
        let userReg = paths.winePrefixDir.appendingPathComponent("user.reg")
        let needsBoot = !FileManager.default.fileExists(atPath: initMarker.path)
            || !FileManager.default.fileExists(atPath: systemReg.path)
            || !FileManager.default.fileExists(atPath: userReg.path)

        let scaling = DisplayScaling.current(firstStart: needsBoot)
        let scalingValues = scaling.registry.map { "RetinaMode=\($0.retinaMode), LogPixels=\($0.logPixels)" } ?? "RetinaMode and LogPixels left as they are"
        fputs("[BambuScanLauncher] Display scaling: \(scalingValues) (\(scaling.reason))\n", stderr)

        let initLogURL = paths.logsDir.appendingPathComponent("wine-init.log")
        if needsBoot {
            let bootEnv = buildWineEnvironment(dllOverrides: "winemenubuilder.exe=d;mscoree=d;mshtml=d")
            let (rc, out) = try runAndCapture(
                executable: wineURL,
                arguments: ["wineboot", "-u"],
                environment: bootEnv,
                workingDirectory: paths.winePrefixDir
            )
            try? out.write(to: initLogURL, atomically: true, encoding: .utf8)
            guard rc == 0 else {
                throw WineManagerError.wineBootFailed(rc, out)
            }
            // Wait briefly for initial wineserver flush
            if let wineserver = paths.wineserverBinaryURL() {
                _ = try? runAndCapture(executable: wineserver, arguments: ["-w"], environment: bootEnv, workingDirectory: paths.winePrefixDir)
            }
            // wineusb.sys must be in place before applyRegistryOverrides starts its service
            try syncBundledBuiltinDLLs()
            try applyRegistryOverrides(wineURL: wineURL, scaling: scaling)
            try Data("initialized\n".utf8).write(to: initMarker, options: .atomic)
        } else {
            try syncBundledBuiltinDLLs()
            // Ensure registry overrides remain intact if user.reg / system.reg lack our entries
            let systemText = (try? String(contentsOf: systemReg, encoding: .utf8)) ?? ""
            if let regText = try? String(contentsOf: userReg, encoding: .utf8),
               (scaling.registry.map { !Self.registryValue(in: regText, section: "Software\\\\Wine\\\\Mac Driver", name: "RetinaMode", equals: "\"\($0.retinaMode)\"")
                    || !Self.registryValue(in: regText, section: "Control Panel\\\\Desktop", name: "LogPixels", equals: $0.logPixelsRegValue) } ?? false
                || !regText.contains("\"cudart64_12\"=\"builtin\"")
                || !regText.contains("\"gpu_info\"=\"builtin\"")
                || !regText.contains("\"nvml\"=\"builtin\"")
                || !regText.contains("\"Personal\"=\"E:\\\\\"")
                || !systemText.contains("[System\\\\ControlSet001\\\\Services\\\\wineusb]")) {
                try applyRegistryOverrides(wineURL: wineURL, scaling: scaling)
            }
        }

        try applyFilesystemHygiene()
        try syncStudioHelper()
    }

    private func syncStudioHelper() throws {
        guard let helper = Bundle.main.url(forResource: "bambu-scan-open-studio", withExtension: nil) else { return }
        let fm = FileManager.default
        let folder = paths.winePrefixDir.appendingPathComponent("drive_c/Program Files/Bambu Studio")
        let executable = folder.appendingPathComponent("bambu-studio.exe")
        let installed = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.bambulab.bambu-studio") != nil
        if let link = try? fm.destinationOfSymbolicLink(atPath: executable.path) {
            guard link.hasSuffix("/Contents/Resources/bambu-scan-open-studio") else { return }
            if installed && link == helper.path { return }
            try fm.removeItem(at: executable)
        }
        guard installed, !fm.fileExists(atPath: executable.path) else { return }
        try fm.createDirectory(at: folder, withIntermediateDirectories: true)
        try fm.createSymbolicLink(at: executable, withDestinationURL: helper)
    }

    /// Ensures:
    /// 1. `dosdevices/z:` points to `RestrictedRoot/` (NOT `/`)
    /// 2. `dosdevices/d:` points to `SharedExports/` and `dosdevices/e:` points to `UserFiles/Documents/`
    /// 3. `drive_c/users/<user>/{Desktop,Documents,Downloads,Pictures,Music,Videos}` are real local dirs inside `drive_c` (not symlinks to `$HOME/*` and not Wine reparse points that break `GetVolumeInformationW`)
    func applyFilesystemHygiene() throws {
        try paths.ensureBaseDirectories()
        let fm = FileManager.default

        let dosdevices = paths.winePrefixDir.appendingPathComponent("dosdevices", isDirectory: true)
        try fm.createDirectory(at: dosdevices, withIntermediateDirectories: true)

        let driveC = paths.winePrefixDir.appendingPathComponent("drive_c", isDirectory: true)
        try fm.createDirectory(at: driveC, withIntermediateDirectories: true)

        try replaceSymlink(at: dosdevices.appendingPathComponent("c:"), destinationPath: "../drive_c")
        try replaceSymlink(at: dosdevices.appendingPathComponent("d:"), destinationPath: paths.sharedExportsDir.path)
        try replaceSymlink(
            at: dosdevices.appendingPathComponent("e:"),
            destinationPath: paths.userFilesDir.appendingPathComponent("Documents", isDirectory: true).path
        )
        try replaceSymlink(at: dosdevices.appendingPathComponent("z:"), destinationPath: paths.restrictedRootDir.path)

        let usersDir = driveC.appendingPathComponent("users", isDirectory: true)
        try fm.createDirectory(at: usersDir, withIntermediateDirectories: true)

        var userDirs: Set<String> = [NSUserName(), ProcessInfo.processInfo.userName, "Public"]
        if let existingUsers = try? fm.contentsOfDirectory(atPath: usersDir.path) {
            for name in existingUsers where !name.hasPrefix(".") {
                userDirs.insert(name)
            }
        }

        for user in userDirs where !user.isEmpty {
            let userRoot = usersDir.appendingPathComponent(user, isDirectory: true)
            try fm.createDirectory(at: userRoot, withIntermediateDirectories: true)
            for folder in AppPaths.isolatedUserFolders {
                let dirURL = userRoot.appendingPathComponent(folder, isDirectory: true)
                if let attrs = try? fm.attributesOfItem(atPath: dirURL.path),
                   let type = attrs[.type] as? FileAttributeType,
                   type == .typeSymbolicLink {
                    try fm.removeItem(at: dirURL)
                }
                try fm.createDirectory(at: dirURL, withIntermediateDirectories: true)
            }
            // Bambu Scan's DefaultProjectSaveDir; the SDK's SetCachePath fails ("unknown error") if it is missing.
            // Best effort: a failure here (e.g. Documents/BambuScan is a dangling symlink) must not abort the app start.
            if user != "Public" {
                let projectsDir = userRoot.appendingPathComponent("Documents/BambuScan/Projects", isDirectory: true)
                do {
                    try fm.createDirectory(at: projectsDir, withIntermediateDirectories: true)
                } catch {
                    fputs("[BambuScanLauncher] Could not create \(projectsDir.path): \(error.localizedDescription)\n", stderr)
                }
            }
        }
        paths.keepRestrictedRootEmpty()
    }

    /// True if `section` of a Wine `.reg` text holds `name=<expected>`.
    private static func registryValue(in text: String, section: String, name: String, equals expected: String) -> Bool {
        var inSection = false
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.hasPrefix("[") {
                inSection = line.hasPrefix("[\(section)]")
            } else if inSection, line.hasPrefix("\"\(name)\"=") {
                return line.dropFirst(name.count + 3) == expected
            }
        }
        return false
    }

    private func applyRegistryOverrides(wineURL: URL, scaling: DisplayScaling) throws {
        fputs("[BambuScanLauncher] Applying registry overrides\n", stderr)
        // Unknown display scale: write no RetinaMode/LogPixels, so an earlier value stays.
        let displaySection = scaling.registry.map { """
        [HKEY_CURRENT_USER\\Software\\Wine\\Mac Driver]
        "RetinaMode"="\($0.retinaMode)"

        [HKEY_CURRENT_USER\\Control Panel\\Desktop]
        "LogPixels"=\($0.logPixelsRegValue)

        """ } ?? ""
        let regContent = """
        Windows Registry Editor Version 5.00

        [HKEY_CURRENT_USER\\Software\\Wine\\DllOverrides]
        "winemenubuilder.exe"=""
        "cudart64_12"="builtin"
        "rc_super_resolution"="builtin"
        "wlanapi"="builtin"
        "nvinfer_10"="builtin"
        "nvml"="builtin"
        "gpu_info"="builtin"
        "vcruntime140_threads"="builtin"

        \(displaySection)[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders]
        "Personal"="E:\\\\"

        [HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders]
        "Personal"="E:\\\\"

        [HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services\\wineusb]
        "Type"=dword:00000001
        "Start"=dword:00000003
        "ErrorControl"=dword:00000001
        "Group"="WinePlugPlay"
        "DisplayName"="Wine USB bus"
        "ImagePath"="C:\\\\windows\\\\system32\\\\drivers\\\\wineusb.sys"

        [HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Enum\\ROOT\\WINE\\WINEUSB]
        "Service"="wineusb"

        """
        let tempReg = paths.runDir.appendingPathComponent("bambuscan-overrides.reg")
        try regContent.write(to: tempReg, atomically: true, encoding: .utf8)
        defer { try? FileManager.default.removeItem(at: tempReg) }

        let env = buildWineEnvironment(dllOverrides: "winemenubuilder.exe=d;mscoree=d;mshtml=d")
        let (rc, out) = try runAndCapture(
            executable: wineURL,
            arguments: ["regedit", "/S", tempReg.path],
            environment: env,
            workingDirectory: paths.winePrefixDir
        )
        if rc != 0 {
            throw WineManagerError.registrySetupFailed(rc, out)
        }
        // services.exe reads its service list only at session start, so this session cannot start the
        // new wineusb service; end it so the app's launch boots a session that autostarts the driver.
        if let wineserver = paths.wineserverBinaryURL() {
            _ = try? runAndCapture(executable: wineserver, arguments: ["-w"], environment: env, workingDirectory: paths.winePrefixDir)
        }
    }

    /// Starts native `arm64` `bambuscan-engine` (`--socket` + `--cache-dir`) and waits for `engine.sock` readiness.
    func startEngineIfNeeded(timeoutSeconds: TimeInterval = 10.0) throws {
        try paths.ensureBaseDirectories()

        if pingEngineSocket(path: paths.engineSocketPath) {
            return
        }

        if FileManager.default.fileExists(atPath: paths.engineSocketPath) {
            try? FileManager.default.removeItem(at: paths.engineSocketURL)
        }

        guard let engineURL = paths.bundledEngineURL() else {
            throw WineManagerError.engineMissing("Expected Contents/MacOS/bambuscan-engine")
        }

        let logURL = paths.logsDir.appendingPathComponent("engine.log")
        FileManager.default.createFile(atPath: logURL.path, contents: nil)
        let logHandle = try FileHandle(forWritingTo: logURL)
        try logHandle.truncate(atOffset: 0)

        let proc = Process()
        proc.executableURL = engineURL
        proc.arguments = [
            "--socket", paths.engineSocketPath,
            "--cache-dir", paths.metalCacheDir.path,
        ]
        var env = ProcessInfo.processInfo.environment
        env["BAMBUSCAN_ENGINE_SOCK"] = paths.engineSocketPath
        env["BAMBUSCAN_METAL_CACHE"] = paths.metalCacheDir.path
        env["BAMBUSCAN_WLAN_PROFILES"] = paths.wlanProfilesDir.path
        env["BAMBUSCAN_WLAN_PROFILES_DIR"] = paths.wlanProfilesDir.path
        env["MTL_SHADER_VALIDATION"] = "0"
        proc.environment = env
        proc.standardOutput = logHandle
        proc.standardError = logHandle

        try proc.run()
        try? "\(proc.processIdentifier)\n".write(to: paths.enginePidFile, atomically: true, encoding: .utf8)

        lock.lock()
        engineProcess = proc
        lock.unlock()

        let deadline = Date().addingTimeInterval(timeoutSeconds)
        while Date() < deadline {
            try checkStartup()
            if !proc.isRunning {
                let logText = (try? String(contentsOf: logURL, encoding: .utf8)) ?? ""
                throw WineManagerError.engineFailedToStart("Process exited with \(proc.terminationStatus): \(logText)")
            }
            if pingEngineSocket(path: paths.engineSocketPath) {
                return
            }
            Thread.sleep(forTimeInterval: 0.05)
        }

        throw WineManagerError.engineFailedToStart("Timed out waiting for \(paths.engineSocketPath)")
    }

    /// Starts the in-process CoreWLAN AF_UNIX server on `Run/wlan.sock` so Location Services TCC applies to Bambu Scan (macport).app.
    func startWlanServerIfNeeded() throws {
        try paths.ensureBaseDirectories()
        setenv("BAMBUSCAN_WLAN_PROFILES", paths.wlanProfilesDir.path, 1)
        setenv("BAMBUSCAN_WLAN_PROFILES_DIR", paths.wlanProfilesDir.path, 1)

        if pingEngineSocket(path: paths.wlanSocketPath) {
            return
        }

        let rc = paths.wlanSocketPath.withCString { bs_wlan_server_start($0) }
        guard rc == 0 else {
            let errCode = errno
            throw WineManagerError.wlanServerFailedToStart(
                "bs_wlan_server_start(\(paths.wlanSocketPath)) failed (rc=\(rc), errno=\(errCode))"
            )
        }
        guard pingEngineSocket(path: paths.wlanSocketPath) else {
            throw WineManagerError.wlanServerFailedToStart(
                "Server started but ping check failed at \(paths.wlanSocketPath)"
            )
        }
    }

    /// Prepares live Metal pipelines in the engine that will serve Wine.
    private func precompileShaders() throws {
        guard let compilerURL = paths.bundledPtxCompileURL() else {
            throw WineManagerError.launchFailed("The bundled CUDA shader compiler is missing.")
        }

        let logURL = paths.logsDir.appendingPathComponent("prewarm.log")
        FileManager.default.createFile(atPath: logURL.path, contents: nil)
        let logHandle = try FileHandle(forWritingTo: logURL)
        defer { try? logHandle.close() }
        try logHandle.truncate(atOffset: 0)

        let proc = Process()
        proc.executableURL = compilerURL
        proc.arguments = [
            "--app-dir", paths.extractedAppDir.path,
            "--cache-dir", paths.metalCacheDir.path,
            "--engine-socket", paths.engineSocketPath,
        ]
        proc.standardOutput = logHandle
        proc.standardError = logHandle
        try runStartupHelper(proc)
        guard proc.terminationStatus == 0 else {
            throw WineManagerError.launchFailed("CUDA shader preparation failed. See \(logURL.path) and engine.log.")
        }
    }

    private func syncFiles(_ names: [String], from srcDir: URL, to dstDir: URL) throws {
        let fm = FileManager.default
        for name in names {
            let src = srcDir.appendingPathComponent(name)
            let dst = dstDir.appendingPathComponent(name)
            guard fm.fileExists(atPath: src.path), !fm.contentsEqual(atPath: src.path, andPath: dst.path) else { continue }
            try? fm.removeItem(at: dst)
            try fm.copyItem(at: src, to: dst)
        }
    }

    /// Keeps custom builtin Wine PE DLLs in `drive_c/windows/system32/` synced with the current `.app` bundle
    /// when reusing an existing Wine prefix created by an older build.
    private func syncBundledBuiltinDLLs() throws {
        guard let peDir = paths.bundledWineRootURL()?.appendingPathComponent("lib/wine/x86_64-windows", isDirectory: true) else { return }
        let sys32 = paths.winePrefixDir.appendingPathComponent("drive_c/windows/system32", isDirectory: true)
        guard FileManager.default.fileExists(atPath: sys32.path) else { return }
        try syncFiles(
            [
                "cudart64_12.dll",
                "rc_super_resolution.dll",
                "wlanapi.dll",
                "nvinfer_10.dll",
                "nvml.dll",
                "gpu_info.dll",
                "vcruntime140_threads.dll",
                "vcomp140.dll",
                "winusb.dll",
                "kernelbase.dll",
                "setupapi.dll",
                "setupapw.dll",
                "advapi32.dll",
                "advapi3w.dll",
            ],
            from: peDir,
            to: sys32
        )
        try syncFiles(["wineusb.sys"], from: peDir, to: sys32.appendingPathComponent("drivers", isDirectory: true))
    }

    /// Mesa build for `Bambu Scan.exe`: macOS OpenGL stops at 4.1 and SceneRenderer's GLSL 440-460 shaders
    /// draw nothing there. `mesa-kk` (wine-dlls/mesa-kk) is zink on KosmicKrisp, on the GPU, and needs Metal 4
    /// (macOS 26); `mesa` is llvmpipe on the CPU, kept as the fallback (`BAMBUSCAN_GL=llvmpipe`).
    private var bundledMesaDir: URL? {
        guard let wine = paths.bundledWineRootURL() else { return nil }
        let kk = wine.appendingPathComponent("mesa-kk", isDirectory: true)
        if ProcessInfo.processInfo.environment["BAMBUSCAN_GL"] != "llvmpipe",
           ProcessInfo.processInfo.isOperatingSystemAtLeast(OperatingSystemVersion(majorVersion: 26, minorVersion: 0, patchVersion: 0)),
           FileManager.default.fileExists(atPath: kk.appendingPathComponent("libgallium_wgl.dll").path),
           FileManager.default.fileExists(atPath: kk.appendingPathComponent("vulkan/libMoltenVK.dylib").path) {
            return kk
        }
        return wine.appendingPathComponent("mesa", isDirectory: true)
    }

    /// Copies the chosen Mesa next to `Bambu Scan.exe`; `opengl32=n,b` loads it, else Wine's builtin.
    private func installBundledMesa() throws {
        guard let mesaDir = bundledMesaDir else { return }
        try syncFiles(["opengl32.dll", "libgallium_wgl.dll"], from: mesaDir, to: paths.extractedAppDir)
    }

    /// Environment for the chosen Mesa build.
    private func mesaEnvironment(_ env: inout [String: String]) {
        // With glthread every glGet* costs two wineserver calls (thrd_equal -> GetThreadId). The app reads
        // GL_VIEWPORT once per projected point on the UI thread, which froze Feature fitting for ~50 s
        env["mesa_glthread"] = "false"
        guard let mesaDir = bundledMesaDir, mesaDir.lastPathComponent == "mesa-kk" else {
            env["GALLIUM_DRIVER"] = "llvmpipe"
            return
        }
        // KosmicKrisp has no transform feedback or fp64, so zink derives GL 2.1; SceneRenderer uses neither
        env["MESA_GL_VERSION_OVERRIDE"] = "4.6"
        env["MESA_GLSL_VERSION_OVERRIDE"] = "460"
        // Wine dlopens libMoltenVK.dylib by name; this directory's copy forwards to KosmicKrisp
        env["DYLD_LIBRARY_PATH"] = mesaDir.appendingPathComponent("vulkan", isDirectory: true).path
    }

    /// Prepares CUDA shaders, then starts `Bambu Scan.exe` under Wine.
    func launchBambuScan(initialURL: URL? = nil, onTermination: @escaping @Sendable (Int32) -> Void) throws {
        lifecycleLock.lock()
        defer { lifecycleLock.unlock() }
        try checkStartup()
        guard paths.isAppInstalled else {
            throw WineManagerError.appNotInstalled(paths.bambuScanExe.path)
        }
        guard let wineURL = paths.wineBinaryURL() else {
            throw WineManagerError.wineMissing("Expected Contents/Resources/wine/bin/wine")
        }

        try startEngineIfNeeded()
        try precompileShaders()
        try checkStartup()
        try startWlanServerIfNeeded()
        try checkStartup()
        try preparePrefix()
        try checkStartup()
        try installBundledMesa()

        let wineLogURL = paths.logsDir.appendingPathComponent("wine.log")
        FileManager.default.createFile(atPath: wineLogURL.path, contents: nil)
        let logHandle = try FileHandle(forWritingTo: wineLogURL)
        try logHandle.truncate(atOffset: 0)

        let proc = Process()
        proc.executableURL = wineURL
        var arguments = ["C:\\BambuScan\\Bambu Scan.exe"]
        if let initialURL {
            arguments.append(initialURL.absoluteString)
        }
        proc.arguments = arguments
        var env = buildWineEnvironment()
        mesaEnvironment(&env)
        env["BAMBUSCAN_REQUIRE_PRECOMPILED"] = "1"
        proc.environment = env
        proc.currentDirectoryURL = paths.extractedAppDir
        proc.standardOutput = logHandle
        proc.standardError = logHandle

        proc.terminationHandler = { [weak self] finished in
            let reason = finished.terminationReason == .uncaughtSignal ? "uncaught signal" : "exit"
            fputs("[BambuScanLauncher] Wine process ended: status \(finished.terminationStatus), reason \(reason)\n", stderr)
            try? logHandle.close()
            self?.lock.lock()
            if self?.wineProcess === finished {
                self?.wineProcess = nil
            }
            self?.lock.unlock()
            onTermination(finished.terminationStatus)
        }

        do {
            try checkStartup()
            try proc.run()
        } catch {
            try? logHandle.close()
            throw WineManagerError.launchFailed(error.localizedDescription)
        }

        lock.withLock {
            if proc.isRunning { wineProcess = proc }
        }
    }

    /// Forwards a `bambu-scan://` callback URL to the running `Bambu Scan.exe` instance via its single-instance IPC.
    func forwardCallbackURL(_ url: URL) {
        guard paths.isAppInstalled, let wineURL = paths.wineBinaryURL() else {
            return
        }
        let urlString = url.absoluteString
        let scheme = url.scheme ?? "unknown"
        let host = url.host ?? ""
        DispatchQueue.global(qos: .userInitiated).async {
            self.lifecycleLock.lock()
            defer { self.lifecycleLock.unlock() }
            guard !self.isStopping, self.runningWinePID != nil else { return }
            let proc = Process()
            proc.executableURL = wineURL
            proc.arguments = ["C:\\BambuScan\\Bambu Scan.exe", urlString]
            var env = self.buildWineEnvironment()
            self.mesaEnvironment(&env)
            env["BAMBUSCAN_REQUIRE_PRECOMPILED"] = "1"
            proc.environment = env
            proc.currentDirectoryURL = self.paths.extractedAppDir
            proc.standardOutput = FileHandle.nullDevice
            proc.standardError = FileHandle.nullDevice
            proc.terminationHandler = { finished in
                fputs("[BambuScanLauncher] Forwarded \(scheme)://\(host) callback URL (exit \(finished.terminationStatus))\n", stderr)
            }
            do {
                try proc.run()
            } catch {
                fputs("[BambuScanLauncher] Failed to forward \(scheme)://\(host) callback URL: \(error.localizedDescription)\n", stderr)
            }
        }
    }

    /// Runs headless verification: preflight, engine startup + socket readiness, Wine prefix & hygiene, and Wine cmd smoke check.
    func runHeadlessSmoke() throws -> [String] {
        var report: [String] = []
        let preflight = Preflight.run()
        report.append("Preflight: arch=\(preflight.architectureName), metal3=\(preflight.supportsMetal3) (\(preflight.metalDeviceName ?? "none")), rosetta=\(preflight.rosettaInstalled)")
        guard preflight.isAppleSilicon else {
            throw WineManagerError.launchFailed("Apple Silicon arm64 required (got \(preflight.architectureName))")
        }
        guard preflight.supportsMetal3 else {
            throw WineManagerError.launchFailed("Metal 3 GPU required")
        }

        try paths.ensureBaseDirectories()
        try applyFilesystemHygiene()
        report.append("Hygiene: Z:\\ -> \(paths.restrictedRootDir.path), D:\\ -> \(paths.sharedExportsDir.path), E:\\ -> Documents (UserFiles isolated)")

        if paths.bundledEngineURL() != nil {
            try startEngineIfNeeded()
            report.append("Engine: ready at \(paths.engineSocketPath)")
        } else {
            throw WineManagerError.engineMissing("bambuscan-engine binary not found")
        }

        try startWlanServerIfNeeded()
        let (ifaceCount, bsdName, locAuth) = try queryWlanEnumInterfaces(socketPath: paths.wlanSocketPath)
        report.append("WlanServer: ready at \(paths.wlanSocketPath) (ifaces=\(ifaceCount), bsd=\(bsdName), loc_auth=\(locAuth))")

        if paths.wineBinaryURL() != nil {
            guard preflight.rosettaInstalled else {
                throw WineManagerError.launchFailed("Rosetta 2 is required for Wine x86_64 execution")
            }
            try preparePrefix()
            report.append("WinePrefix: initialized at \(paths.winePrefixDir.path)")

            guard let wineURL = paths.wineBinaryURL() else {
                throw WineManagerError.wineMissing("wine binary disappeared")
            }
            let (rc, out) = try runAndCapture(
                executable: wineURL,
                arguments: ["cmd", "/c", "echo WINE_SMOKE_OK"],
                environment: buildWineEnvironment(),
                workingDirectory: paths.winePrefixDir
            )
            if rc != 0 || !out.contains("WINE_SMOKE_OK") {
                throw WineManagerError.launchFailed("Wine smoke command failed (exit \(rc)): \(out)")
            }
            report.append("WineSmoke: cmd echo passed")
        } else {
            throw WineManagerError.wineMissing("Wine runtime not found")
        }

        shutdownAll()
        report.append("Shutdown: clean")
        return report
    }

    /// How long to wait before cancelling a normal quit or escalating an explicit reset.
    /// Bambu Scan logs out of the scanner through the SDK on a normal exit ("Calling the SDK to deinit device" ...
    /// "End SDK device deinit"), which was measured at 1.8-4.2 s; the margin covers a slow scanner or a busy machine.
    static let gracefulExitTimeout: TimeInterval = 10.0

    /// Asks `Bambu Scan.exe` to close like a user clicking the window's close button: `taskkill` without `/F` posts
    /// WM_CLOSE to the process's top-level windows, so the app runs its normal exit path including the scanner deinit.
    private func requestGracefulClose() {
        if let wineURL = paths.wineBinaryURL() {
            runShutdownHelper(wineURL, arguments: ["taskkill", "/IM", "Bambu Scan.exe"])
        }
    }

    @discardableResult
    private func runShutdownHelper(_ executable: URL, arguments: [String]) -> Bool {
        let proc = Process()
        proc.executableURL = executable
        proc.arguments = arguments
        proc.environment = buildWineEnvironment()
        proc.currentDirectoryURL = paths.winePrefixDir
        proc.standardOutput = FileHandle.nullDevice
        proc.standardError = FileHandle.nullDevice
        guard (try? proc.run()) != nil else { return false }
        guard waitForExit(proc, timeout: 5.0) else {
            fputs("[BambuScanLauncher] \(executable.lastPathComponent) \(arguments.joined(separator: " ")) timed out\n", stderr)
            proc.terminate()
            return false
        }
        return proc.terminationStatus == 0
    }

    private func stopWine(forReset: Bool) -> Bool {
        let activeWine = lock.withLock { wineProcess }

        if let activeWine, activeWine.isRunning {
            requestGracefulClose()
            if !waitForExit(activeWine, timeout: Self.gracefulExitTimeout) {
                // WM_CLOSE may have opened a save dialog, or the user may have cancelled it.
                guard forReset else { return false }
                activeWine.terminate()
                waitForExit(activeWine, timeout: 2.0)
            }
        }

        guard FileManager.default.fileExists(atPath: paths.winePrefixDir.path) else {
            return activeWine?.isRunning != true
        }
        guard let server = paths.wineserverBinaryURL() else { return !forReset }
        runShutdownHelper(server, arguments: ["-k"])
        // A kill request alone doesn't establish that the prefix is safe to delete.
        if forReset && !runShutdownHelper(server, arguments: ["-w"]) { return false }
        return activeWine?.isRunning != true
    }

    /// Returns false when Bambu Scan stays open. Preserve the session so the user can finish or retry.
    @discardableResult
    func shutdownAll() -> Bool {
        shutdown(forReset: false)
    }

    private func shutdown(forReset: Bool) -> Bool {
        // Leave the gate closed on success, including through reset's directory removal.
        lock.withLock { shutdownRequested = true }
        lifecycleLock.lock()
        defer { lifecycleLock.unlock() }
        guard stopWine(forReset: forReset) else {
            // Only a live session can resume. A failed reset during startup must
            // still reject any launch queued before the reset.
            lock.withLock { shutdownRequested = wineProcess?.isRunning != true }
            return false
        }

        lock.lock()
        let activeEngine = engineProcess
        wineProcess = nil
        engineProcess = nil
        lock.unlock()

        bs_wlan_server_stop()

        if let activeEngine, activeEngine.isRunning {
            activeEngine.terminate()
            if !waitForExit(activeEngine, timeout: 2.0) {
                kill(activeEngine.processIdentifier, SIGKILL)
            }
        } else if let pidStr = try? String(contentsOf: paths.enginePidFile, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines),
                  let pid = Int32(pidStr), pid > 0, engineSocketPID() == pid {
            kill(pid, SIGTERM)
            Thread.sleep(forTimeInterval: 0.3)
            if engineSocketPID() == pid { kill(pid, SIGKILL) }
        }

        try? FileManager.default.removeItem(at: paths.wlanSocketURL)
        try? FileManager.default.removeItem(at: paths.engineSocketURL)
        try? FileManager.default.removeItem(at: paths.enginePidFile)
        return true
    }

    /// Shuts down runtime processes and removes `~/Library/Application Support/BambuScan/` completely.
    /// Shutdown can block for 20 s or more in the worst case (see `shutdownAll()`), so the GUI calls it off the main thread.
    func resetAppData() throws {
        guard shutdown(forReset: true) else { throw WineManagerError.resetFailed }
        if FileManager.default.fileExists(atPath: paths.baseDir.path) {
            try FileManager.default.removeItem(at: paths.baseDir)
        }
    }

    func pingEngineSocket(path: String) -> Bool {
        guard let fd = connectUnixSocket(path: path) else { return false }
        defer { Darwin.close(fd) }

        var timeout = timeval(tv_sec: 1, tv_usec: 0)
        guard setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout))) == 0 else { return false }
        let hdr = encodeHeader(cmd: 2) // BS_CMD_PING
        return writeFull(fd: fd, bytes: hdr) && readExact(fd: fd, count: hdr.count) == hdr
    }

    private func engineSocketPID() -> pid_t? {
        guard let fd = connectUnixSocket(path: paths.engineSocketPath) else { return nil }
        defer { Darwin.close(fd) }
        var pid: pid_t = 0
        var length = socklen_t(MemoryLayout.size(ofValue: pid))
        return getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) == 0 ? pid : nil
    }

    private func queryWlanEnumInterfaces(socketPath: String) throws -> (count: UInt32, bsdName: String, locAuth: UInt32) {
        guard let fd = connectUnixSocket(path: socketPath) else {
            throw WineManagerError.wlanServerFailedToStart("Unable to connect to \(socketPath)")
        }
        defer { Darwin.close(fd) }

        let reqHdr = encodeHeader(cmd: 80) // BS_CMD_WLAN_ENUM_INTERFACES
        guard writeFull(fd: fd, bytes: reqHdr) else {
            throw WineManagerError.wlanServerFailedToStart("Failed to write BS_CMD_WLAN_ENUM_INTERFACES request")
        }
        guard let respHdr = readExact(fd: fd, count: 32) else {
            throw WineManagerError.wlanServerFailedToStart("Failed to read BS_CMD_WLAN_ENUM_INTERFACES header")
        }
        let magic = readLE32(respHdr, at: 0)
        let status = readLE32(respHdr, at: 12)
        let payloadSize = Int(readLE32(respHdr, at: 24))
        guard magic == 0x42534331, status == 0, payloadSize >= 8, payloadSize <= 65536 else {
            throw WineManagerError.wlanServerFailedToStart(
                "Unexpected WLAN enum response (magic=\(magic), status=\(status), size=\(payloadSize))"
            )
        }
        guard let payload = readExact(fd: fd, count: payloadSize) else {
            throw WineManagerError.wlanServerFailedToStart("Failed to read BS_CMD_WLAN_ENUM_INTERFACES payload")
        }

        let count = readLE32(payload, at: 0)
        guard count > 0 else {
            return (0, "none", 0)
        }
        // BsWlanEnumResp: count (0..3), reserved (4..7), ifaces[0] starts at 8 (296 bytes each).
        // BsWlanInterfaceWire: bsd_name[32] at +24 (=32), location_authorized at +284 (=292).
        guard payload.count >= 8 + 296 else {
            throw WineManagerError.wlanServerFailedToStart("Truncated BsWlanEnumResp payload (\(payload.count) bytes)")
        }
        let bsdBytes = payload[32..<64].prefix { $0 != 0 }
        let bsdName = String(decoding: bsdBytes, as: UTF8.self)
        let locAuth = readLE32(payload, at: 292)
        return (count, bsdName.isEmpty ? "unknown" : bsdName, locAuth)
    }

    private func connectUnixSocket(path: String) -> Int32? {
        guard path.utf8.count < 104 else { return nil }
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return nil }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(path.utf8CString)
        withUnsafeMutableBytes(of: &addr.sun_path) { rawPtr in
            let dst = rawPtr.bindMemory(to: CChar.self)
            for i in 0..<min(bytes.count, dst.count) {
                dst[i] = bytes[i]
            }
        }

        let len = socklen_t(MemoryLayout<sockaddr_un>.size)
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, len)
            }
        }
        guard rc == 0 else {
            Darwin.close(fd)
            return nil
        }
        return fd
    }

    private func encodeHeader(cmd: UInt32, requestId: UInt64 = 1, payloadSize: UInt32 = 0) -> [UInt8] {
        var hdr = [UInt8](repeating: 0, count: 32)
        func writeU32(_ val: UInt32, at offset: Int) {
            hdr[offset] = UInt8(val & 0xFF)
            hdr[offset + 1] = UInt8((val >> 8) & 0xFF)
            hdr[offset + 2] = UInt8((val >> 16) & 0xFF)
            hdr[offset + 3] = UInt8((val >> 24) & 0xFF)
        }
        writeU32(0x42534331, at: 0)
        writeU32(1, at: 4)
        writeU32(cmd, at: 8)
        for i in 0..<8 {
            hdr[16 + i] = UInt8((requestId >> (i * 8)) & 0xFF)
        }
        writeU32(payloadSize, at: 24)
        return hdr
    }

    private func readLE32(_ buf: [UInt8], at offset: Int) -> UInt32 {
        UInt32(buf[offset])
            | (UInt32(buf[offset + 1]) << 8)
            | (UInt32(buf[offset + 2]) << 16)
            | (UInt32(buf[offset + 3]) << 24)
    }

    private func writeFull(fd: Int32, bytes: [UInt8]) -> Bool {
        var sent = 0
        return bytes.withUnsafeBytes { ptr in
            guard let base = ptr.baseAddress else { return bytes.isEmpty }
            while sent < bytes.count {
                let n = Darwin.write(fd, base.advanced(by: sent), bytes.count - sent)
                if n < 0 {
                    if errno == EINTR { continue }
                    return false
                }
                if n == 0 { return false }
                sent += n
            }
            return true
        }
    }

    private func readExact(fd: Int32, count: Int) -> [UInt8]? {
        guard count >= 0 else { return nil }
        if count == 0 { return [] }
        var buf = [UInt8](repeating: 0, count: count)
        var got = 0
        let ok = buf.withUnsafeMutableBytes { ptr in
            guard let base = ptr.baseAddress else { return false }
            while got < count {
                let n = Darwin.read(fd, base.advanced(by: got), count - got)
                if n < 0 {
                    if errno == EINTR { continue }
                    return false
                }
                if n == 0 { return false }
                got += n
            }
            return true
        }
        return ok ? buf : nil
    }

    private func replaceSymlink(at linkURL: URL, destinationPath: String) throws {
        let fm = FileManager.default
        if fm.fileExists(atPath: linkURL.path) || (try? fm.attributesOfItem(atPath: linkURL.path)) != nil {
            if let existingDest = try? fm.destinationOfSymbolicLink(atPath: linkURL.path),
               existingDest == destinationPath {
                return
            }
            try fm.removeItem(at: linkURL)
        }
        try fm.createSymbolicLink(atPath: linkURL.path, withDestinationPath: destinationPath)
    }

    @discardableResult
    private func waitForExit(_ proc: Process, timeout: TimeInterval) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while proc.isRunning && Date() < deadline {
            Thread.sleep(forTimeInterval: 0.05)
        }
        return !proc.isRunning
    }

    private func checkStartup() throws {
        if isStopping { throw CancellationError() }
    }

    // Shader compilation can take minutes, and prefix tools can block waiting for Wine.
    private func runStartupHelper(_ proc: Process) throws {
        try checkStartup()
        try proc.run()
        while !waitForExit(proc, timeout: 0.1) {
            guard isStopping else { continue }
            proc.terminate()
            if !waitForExit(proc, timeout: 2.0) {
                kill(proc.processIdentifier, SIGKILL)
                proc.waitUntilExit()
            }
            throw CancellationError()
        }
    }

    private func runAndCapture(
        executable: URL,
        arguments: [String],
        environment: [String: String],
        workingDirectory: URL
    ) throws -> (Int32, String) {
        let proc = Process()
        proc.executableURL = executable
        proc.arguments = arguments
        proc.environment = environment
        proc.currentDirectoryURL = workingDirectory
        // Wine descendants can keep a pipe open after the helper exits, blocking shutdown on EOF.
        guard let file = tmpfile() else { throw POSIXError(.EIO) }
        defer { fclose(file) }
        let output = FileHandle(fileDescriptor: fileno(file), closeOnDealloc: false)
        proc.standardOutput = output
        proc.standardError = output
        try runStartupHelper(proc)
        try output.seek(toOffset: 0)
        let data = try output.readToEnd() ?? Data()
        let text = String(data: data, encoding: .utf8) ?? ""
        return (proc.terminationStatus, text)
    }
}
