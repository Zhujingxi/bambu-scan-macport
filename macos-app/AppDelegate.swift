import AppKit
import CoreServices
import Foundation

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var setupWindowController: InstallerSetupWindowController?
    private var statusItem: NSStatusItem?
    private var appLocationMenuItem: NSMenuItem?
    private var statusLocationMenuItem: NSMenuItem?
    private var isResettingAndQuitting = false
    private var pendingCallbackURLs: [URL] = []
    private var wineLaunched = false
    private var isShuttingDown = false
    private var shutdownFinished = false
    private var resetFinished = false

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

        if wineLaunched {
            for url in callbackURLs {
                WineManager.shared.forwardCallbackURL(url)
            }
            activateWineWindow()
        } else {
            pendingCallbackURLs.append(contentsOf: callbackURLs)
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        false
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if activateWineWindow() {
            return false
        }
        if let window = setupWindowController?.window {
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
        // Reset shuts down and deletes in the background. A quit request that arrives meanwhile (Cmd+Q, the Wine exit
        // handler) must neither skip the deletion nor start a second shutdown; the reset itself terminates when done.
        if isResettingAndQuitting {
            return resetFinished ? .terminateNow : .terminateCancel
        }
        // A finished shutdown must not run twice.
        if shutdownFinished {
            return .terminateNow
        }
        if isShuttingDown {
            return .terminateLater
        }
        // Shutting down waits for Bambu Scan to log out of the scanner (up to several seconds), so keep the main thread free.
        isShuttingDown = true
        statusItem?.length = NSStatusItem.variableLength
        statusItem?.button?.title = "Quitting…"
        DispatchQueue.global(qos: .userInitiated).async {
            WineManager.shared.shutdownAll()
            // Not `DispatchQueue.main.async`: if `terminate:` was called from inside a GCD main-queue block, the nested
            // run loop it spins while waiting for this reply never drains the main queue (a block is already running),
            // so the reply would never be delivered. A run-loop block is serviced by that nested loop too.
            Self.performOnMainRunLoop {
                self.shutdownFinished = true
                NSApp.reply(toApplicationShouldTerminate: true)
            }
        }
        return .terminateLater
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
        Self.performOnMainRunLoop { NSApp.terminate(nil) }
    }

    func applicationWillTerminate(_ notification: Notification) {
        // Normally a no-op: `applicationShouldTerminate` has already shut down. Safety net if termination skipped it.
        if !isResettingAndQuitting && !shutdownFinished {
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
                    self.statusItem?.button?.title = ""
                    self.statusItem?.length = NSStatusItem.squareLength
                }
            }
            do {
                try WineManager.shared.launchBambuScan(initialURL: initialURL) { exitCode in
                    DispatchQueue.main.async {
                        self.wineLaunched = false
                        // A quit or reset is already underway (Bambu Scan was closed by the launcher): no alert, no second terminate.
                        if self.isShuttingDown || self.isResettingAndQuitting { return }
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
                    self.wineLaunched = true
                    let queued = self.pendingCallbackURLs
                    self.pendingCallbackURLs.removeAll()
                    if !queued.isEmpty {
                        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) {
                            for url in queued {
                                WineManager.shared.forwardCallbackURL(url)
                            }
                            self.activateWineWindow()
                        }
                    }
                }
            } catch {
                DispatchQueue.main.async {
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

    // MARK: - Menu Bar

    private func buildMenus() {
        let mainMenu = NSMenu()
        let appMenuItem = NSMenuItem()
        mainMenu.addItem(appMenuItem)

        let appMenu = NSMenu(title: "Bambu Scan (macport)")
        appMenu.delegate = self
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
        try? AppPaths.shared.ensureBaseDirectories()
        NSWorkspace.shared.open(AppPaths.shared.sharedExportsDir)
    }

    @objc private func openLogsFolder() {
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
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "Reset & Remove All Bambu Scan App Data?"
        alert.informativeText = "This shuts down Wine and the Metal compute engine and deletes ~/Library/Application Support/BambuScan/, including saved projects and exports. Before resetting, back up each complete project folder from WinePrefix/drive_c/users/<username>/Documents/BambuScan/Projects/ and any files you need from SharedExports/ and UserFiles/."
        alert.addButton(withTitle: "Remove App Data & Quit")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        isResettingAndQuitting = true
        statusItem?.length = NSStatusItem.variableLength
        statusItem?.button?.title = "Quitting…"
        // Same order as before (shut down, delete the data, quit), but off the main thread: the shutdown waits for Bambu Scan
        // to log out of the scanner, which would otherwise freeze the menu bar for many seconds.
        DispatchQueue.global(qos: .userInitiated).async {
            var resetError: Error?
            do {
                try WineManager.shared.resetAppData()
            } catch {
                resetError = error
            }
            // Run-loop block rather than `DispatchQueue.main.async`, see `applicationShouldTerminate`.
            Self.performOnMainRunLoop {
                if let resetError {
                    NSAlert(error: resetError).runModal()
                }
                self.resetFinished = true
                NSApp.terminate(nil)
            }
        }
    }

    @objc private func quitBambuScan() {
        NSApp.terminate(nil)
    }
}
