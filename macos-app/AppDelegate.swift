import AppKit
import CoreServices
import Foundation

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var setupWindowController: InstallerSetupWindowController?
    private var statusItem: NSStatusItem?
    private var scannerWindow: ScannerWindow?
    private let projectBackup = ProjectBackupController()
    private var wineSessionStart: Date?
    private var appLocationMenuItem: NSMenuItem?
    private var statusLocationMenuItem: NSMenuItem?
    private enum ShutdownState { case idle, quitting, resetting, finished }
    private var shutdownState = ShutdownState.idle
    private var pendingCallbackURLs: [URL] = []
    private var wineLaunched = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        // Ensure Launch Services knows this bundle handles bambu-scan:// even when run outside /Applications.
        LSRegisterURL(Bundle.main.bundleURL as CFURL, true)
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(handleLocationAuthChanged),
            name: .bambuScanLocationAuthChanged,
            object: nil
        )
        buildMenus()
        buildStatusMenuBarItem()
        LocationPermissionController.shared.requestIfNeeded()
        startWorkflow()
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        let callbackURLs = urls.filter { $0.scheme?.lowercased() == "bambu-scan" }
        guard !callbackURLs.isEmpty else { return }

        pendingCallbackURLs.append(contentsOf: callbackURLs)
        forwardPendingCallbacks()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        false
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if activateWineWindow() {
            return false
        }
        if shutdownState == .idle, let window = setupWindowController?.window {
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
        }
        return false
    }

    @discardableResult
    private func activateWineWindow() -> Bool {
        guard let pid = WineManager.shared.runningWinePID,
              let wineApp = NSRunningApplication(processIdentifier: pid) else {
            return false
        }
        wineApp.activate(options: [.activateAllWindows])
        return true
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        switch shutdownState {
        case .resetting: return .terminateCancel
        case .finished: return .terminateNow
        case .quitting: return .terminateLater
        case .idle: break
        }
        // Wine can exit during a copy. Finish publishing or cleaning up before quitting.
        if projectBackup.isBusy {
            projectBackup.onFinish = { [weak self] in self?.terminateFromRunLoop() }
            return .terminateCancel
        }
        // Shutting down waits for Bambu Scan to log out of the scanner (up to several seconds), so keep the main thread free.
        shutdownState = .quitting
        statusItem?.length = NSStatusItem.variableLength
        statusItem?.button?.title = "Quitting…"
        DispatchQueue.global(qos: .userInitiated).async {
            let didQuit = WineManager.shared.shutdownAll()
            // Not `DispatchQueue.main.async`: if `terminate:` was called from inside a GCD main-queue block, the nested
            // run loop it spins while waiting for this reply never drains the main queue (a block is already running),
            // so the reply would never be delivered. A run-loop block is serviced by that nested loop too.
            Self.performOnMainRunLoop {
                if didQuit {
                    self.shutdownState = .finished
                } else {
                    self.resumeAfterCancelledShutdown()
                }
                NSApp.reply(toApplicationShouldTerminate: didQuit)
            }
        }
        return .terminateLater
    }

    private func resumeAfterCancelledShutdown() {
        shutdownState = .idle
        statusItem?.button?.title = ""
        statusItem?.length = NSStatusItem.squareLength
        // Wine may have exited between the timeout and this reply. Its exit callback
        // may already have returned early while the quit or reset was pending.
        guard WineManager.shared.runningWinePID != nil else {
            terminateFromRunLoop()
            return
        }
        wineLaunched = true
        forwardPendingCallbacks()
    }

    /// Runs `block` on the main thread as a run-loop callout, not as a GCD main-queue block. Unlike
    /// `DispatchQueue.main.async` it also runs while an outer main-queue block is blocked in a nested run loop
    /// (`terminate:` with `.terminateLater` waits in NSModalPanelRunLoopMode), so list that mode explicitly.
    private nonisolated static func performOnMainRunLoop(_ block: @escaping @MainActor () -> Void) {
        RunLoop.main.perform(inModes: [.common, .modalPanel]) {
            MainActor.assumeIsolated(block)
        }
        CFRunLoopWakeUp(CFRunLoopGetMain())
    }

    /// `NSApp.terminate(nil)` for callers that run inside a GCD main-queue block (Wine exit handler, error dialogs).
    /// `terminate:` can wait for `applicationShouldTerminate`'s `.terminateLater` reply in a nested run loop; started
    /// from within a main-queue block that nested loop would starve the main queue. Hop out of the block first.
    private func terminateFromRunLoop() {
        Self.performOnMainRunLoop {
            if self.shutdownState == .idle { NSApp.terminate(nil) }
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        // Normally a no-op: `applicationShouldTerminate` has already shut down. Safety net if termination skipped it.
        if shutdownState == .idle {
            WineManager.shared.shutdownAll()
        }
    }

    private func startWorkflow() {
        let report = Preflight.run()
        if !report.isAppleSilicon || !report.supportsMetal3 {
            NSApp.activate(ignoringOtherApps: true)
            let alert = NSAlert()
            alert.alertStyle = .critical
            alert.messageText = "Unsupported Hardware"
            alert.informativeText = "Bambu Scan requires an Apple Silicon Mac (arm64) with Metal 3 support. Detected architecture: \(report.architectureName), GPU: \(report.metalDeviceName ?? "none")."
            alert.addButton(withTitle: "Quit")
            alert.runModal()
            terminateFromRunLoop()
            return
        }

        if !AppPaths.shared.isAppInstalled || !report.rosettaInstalled {
            showSetupWindow()
            return
        }

        launchBambuScanProcess()
    }

    private func showSetupWindow() {
        NSApp.setActivationPolicy(.regular)
        if setupWindowController == nil {
            setupWindowController = InstallerSetupWindowController { [weak self] in
                self?.launchBambuScanProcess()
            }
        }
        setupWindowController?.refreshPreflightStatus()
        setupWindowController?.showWindow(nil)
        setupWindowController?.window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    private func launchBambuScanProcess() {
        guard shutdownState == .idle else { return }
        let report = Preflight.run()
        guard report.rosettaInstalled else {
            showSetupWindow()
            return
        }
        // Wine registers its own foreground Dock icon for Bambu Scan.exe; keep the launcher as a menu bar accessory so only one icon appears in the Dock.
        if NSApp.activationPolicy() != .accessory {
            NSApp.setActivationPolicy(.accessory)
        }

        let initialURL = pendingCallbackURLs.isEmpty ? nil : pendingCallbackURLs.removeFirst()

        statusItem?.length = NSStatusItem.variableLength
        statusItem?.button?.title = "Preparing CUDA shaders…"
        DispatchQueue.global(qos: .userInitiated).async {
            defer {
                DispatchQueue.main.async {
                    guard self.shutdownState == .idle else { return }
                    self.statusItem?.button?.title = ""
                    self.statusItem?.length = NSStatusItem.squareLength
                }
            }
            do {
                let sessionStart = Date()
                try WineManager.shared.launchBambuScan(initialURL: initialURL) { exitCode in
                    DispatchQueue.main.async {
                        self.wineLaunched = false
                        // A quit or reset is already underway (Bambu Scan was closed by the launcher): no alert, no second terminate.
                        guard self.shutdownState == .idle else { return }
                        if exitCode != 0 && exitCode != 15 {
                            NSApp.activate(ignoringOtherApps: true)
                            let alert = NSAlert()
                            alert.alertStyle = .warning
                            alert.messageText = "Bambu Scan Exited (Code \(exitCode))"
                            alert.informativeText = "Inspect logs at \(AppPaths.shared.logsDir.path) for details."
                            alert.addButton(withTitle: "Open Logs Folder")
                            alert.addButton(withTitle: "Quit")
                            if alert.runModal() == .alertFirstButtonReturn {
                                NSWorkspace.shared.open(AppPaths.shared.logsDir)
                            }
                        }
                        self.terminateFromRunLoop()
                    }
                }
                DispatchQueue.main.async {
                    guard self.shutdownState == .idle, WineManager.shared.runningWinePID != nil else { return }
                    self.wineSessionStart = sessionStart
                    self.wineLaunched = true
                    if !self.pendingCallbackURLs.isEmpty {
                        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) {
                            self.forwardPendingCallbacks()
                        }
                    }
                }
            } catch {
                DispatchQueue.main.async {
                    guard self.shutdownState == .idle else { return }
                    NSApp.activate(ignoringOtherApps: true)
                    let alert = NSAlert()
                    alert.alertStyle = .critical
                    alert.messageText = "Failed to Start Bambu Scan"
                    alert.informativeText = error.localizedDescription
                    alert.addButton(withTitle: "Open Logs Folder")
                    alert.addButton(withTitle: "Quit")
                    if alert.runModal() == .alertFirstButtonReturn {
                        try? AppPaths.shared.ensureBaseDirectories()
                        NSWorkspace.shared.open(AppPaths.shared.logsDir)
                    }
                    self.terminateFromRunLoop()
                }
            }
        }
    }

    private func forwardPendingCallbacks() {
        guard shutdownState == .idle, wineLaunched else { return }
        for url in pendingCallbackURLs {
            WineManager.shared.forwardCallbackURL(url)
        }
        pendingCallbackURLs.removeAll()
        activateWineWindow()
    }

    // MARK: - Menu Bar

    private func buildMenus() {
        let mainMenu = NSMenu()
        let appMenuItem = NSMenuItem()
        mainMenu.addItem(appMenuItem)

        let appMenu = NSMenu(title: "Bambu Scan (macport)")
        appMenu.delegate = self
        addScannerActions(to: appMenu)
        appMenu.addItem(withTitle: "Open Shared Exports Folder (D:\\)", action: #selector(openSharedExportsFolder), keyEquivalent: "d")
        appMenu.addItem(withTitle: "Open Logs Folder", action: #selector(openLogsFolder), keyEquivalent: "l")
        appMenu.addItem(NSMenuItem.separator())
        let locationItem = appMenu.addItem(withTitle: locationMenuTitle(), action: #selector(manageLocationPermission), keyEquivalent: "")
        locationItem.target = self
        appLocationMenuItem = locationItem
        appMenu.addItem(NSMenuItem.separator())
        appMenu.addItem(withTitle: "Clear Metal Shader Cache", action: #selector(clearMetalShaderCache), keyEquivalent: "")
        appMenu.addItem(withTitle: "Reset / Remove App Data...", action: #selector(resetAppData), keyEquivalent: "")
        appMenu.addItem(NSMenuItem.separator())
        appMenu.addItem(withTitle: "Quit Bambu Scan (macport)", action: #selector(quitBambuScan), keyEquivalent: "q")

        appMenuItem.submenu = appMenu
        NSApp.mainMenu = mainMenu
    }

    private func buildStatusMenuBarItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let button = item.button {
            button.image = NSImage(systemSymbolName: "cube.transparent", accessibilityDescription: "Bambu Scan (macport)")
            button.toolTip = "Bambu Scan (macport)"
        }

        let menu = NSMenu()
        menu.delegate = self
        addScannerActions(to: menu)
        menu.addItem(withTitle: "Open Shared Exports Folder (D:\\)", action: #selector(openSharedExportsFolder), keyEquivalent: "")
        menu.addItem(withTitle: "Open Logs Folder", action: #selector(openLogsFolder), keyEquivalent: "")
        menu.addItem(NSMenuItem.separator())
        let locationItem = menu.addItem(withTitle: locationMenuTitle(), action: #selector(manageLocationPermission), keyEquivalent: "")
        locationItem.target = self
        statusLocationMenuItem = locationItem
        menu.addItem(NSMenuItem.separator())
        menu.addItem(withTitle: "Clear Metal Shader Cache", action: #selector(clearMetalShaderCache), keyEquivalent: "")
        menu.addItem(withTitle: "Reset / Remove App Data...", action: #selector(resetAppData), keyEquivalent: "")
        menu.addItem(NSMenuItem.separator())
        menu.addItem(withTitle: "Quit Bambu Scan (macport)", action: #selector(quitBambuScan), keyEquivalent: "")
        item.menu = menu
        statusItem = item
    }

    private func addScannerActions(to menu: NSMenu) {
        menu.addItem(withTitle: "Scanner Diagnostics…", action: #selector(showScannerDiagnostics), keyEquivalent: "")
        menu.addItem(.separator())
        menu.addItem(withTitle: "Back Up Project…", action: #selector(backUpProject), keyEquivalent: "")
        menu.addItem(withTitle: "Restore Project Copy…", action: #selector(restoreProject), keyEquivalent: "")
    }

    @objc private func showScannerDiagnostics() {
        if scannerWindow == nil {
            scannerWindow = ScannerWindow { [weak self] in
                guard self?.wineLaunched == true else { return nil }
                return self?.wineSessionStart
            }
        }
        scannerWindow?.present()
    }

    @objc private func backUpProject() {
        guard shutdownState == .idle else { return }
        projectBackup.backUp()
    }

    @objc private func restoreProject() {
        guard shutdownState == .idle else { return }
        projectBackup.restore()
    }

    private func locationMenuTitle() -> String {
        if LocationPermissionController.shared.isAuthorized {
            return "Wi-Fi Location: Authorized"
        }
        return "Wi-Fi Location: Grant Access..."
    }

    private func updateLocationMenuItems() {
        let title = locationMenuTitle()
        appLocationMenuItem?.title = title
        statusLocationMenuItem?.title = title
    }

    func menuWillOpen(_ menu: NSMenu) {
        updateLocationMenuItems()
    }

    @objc private func handleLocationAuthChanged() {
        updateLocationMenuItems()
    }

    @objc private func manageLocationPermission() {
        LocationPermissionController.shared.requestOrOpenSettings()
    }

    @objc private func openSharedExportsFolder() {
        guard shutdownState == .idle else { return }
        try? AppPaths.shared.ensureBaseDirectories()
        NSWorkspace.shared.open(AppPaths.shared.sharedExportsDir)
    }

    @objc private func openLogsFolder() {
        guard shutdownState == .idle else { return }
        try? AppPaths.shared.ensureBaseDirectories()
        NSWorkspace.shared.open(AppPaths.shared.logsDir)
    }

    @objc private func clearMetalShaderCache() {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = "Clear Metal Shader Cache?"
        alert.informativeText = "This removes cached .binarchive and compiled shader files in \(AppPaths.shared.metalCacheDir.path). They will be regenerated on next launch."
        alert.addButton(withTitle: "Clear Cache")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        let cacheDir = AppPaths.shared.metalCacheDir
        if let items = try? FileManager.default.contentsOfDirectory(at: cacheDir, includingPropertiesForKeys: nil) {
            for item in items {
                try? FileManager.default.removeItem(at: item)
            }
        }
    }

    @objc private func resetAppData() {
        guard shutdownState == .idle else { return }
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        if projectBackup.isBusy {
            alert.messageText = "A project copy is in progress"
            alert.informativeText = "Wait for the copy to finish before resetting app data."
            alert.runModal()
            return
        }
        // Setup extracts directly into the prefix on a separate worker.
        if setupWindowController?.isBusy == true || setupWindowController?.window?.attachedSheet != nil {
            alert.messageText = "Finish the current setup step before resetting Bambu Scan."
            alert.runModal()
            return
        }
        alert.alertStyle = .warning
        alert.messageText = "Reset & Remove All Bambu Scan App Data?"
        alert.informativeText = "Reset will force Bambu Scan to quit if it stays open, discarding unsaved changes. It deletes ~/Library/Application Support/BambuScan/, including saved projects and exports. Before resetting, back up each complete project folder from WinePrefix/drive_c/users/<username>/Documents/BambuScan/Projects/ and any files you need from SharedExports/ and UserFiles/."
        alert.addButton(withTitle: "Remove App Data & Quit")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn, shutdownState == .idle else { return }

        shutdownState = .resetting
        setupWindowController?.close()
        statusItem?.length = NSStatusItem.variableLength
        statusItem?.button?.title = "Quitting…"
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result {
                try WineManager.shared.resetAppData()
            }
            // Run-loop block rather than `DispatchQueue.main.async`, see `applicationShouldTerminate`.
            Self.performOnMainRunLoop {
                if case .failure(let resetError) = result {
                    NSAlert(error: resetError).runModal()
                    self.resumeAfterCancelledShutdown()
                    return
                }
                self.shutdownState = .finished
                NSApp.terminate(nil)
            }
        }
    }

    @objc private func quitBambuScan() {
        guard shutdownState == .idle else { return }
        NSApp.terminate(nil)
    }
}
