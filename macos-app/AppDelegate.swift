import AppKit
import Foundation

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var setupWindowController: InstallerSetupWindowController?
    private var statusItem: NSStatusItem?
    private var appLocationMenuItem: NSMenuItem?
    private var statusLocationMenuItem: NSMenuItem?
    private var isResettingAndQuitting = false

    func applicationDidFinishLaunching(_ notification: Notification) {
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

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        false
    }

    func applicationWillTerminate(_ notification: Notification) {
        if !isResettingAndQuitting {
            WineManager.shared.shutdownAll()
        }
    }

    private func startWorkflow() {
        let report = Preflight.run()
        if !report.isAppleSilicon || !report.supportsMetal3 {
            let alert = NSAlert()
            alert.alertStyle = .critical
            alert.messageText = "Unsupported Hardware"
            alert.informativeText = "Bambu Scan requires an Apple Silicon Mac (arm64) with Metal 3 support. Detected architecture: \(report.architectureName), GPU: \(report.metalDeviceName ?? "none")."
            alert.addButton(withTitle: "Quit")
            alert.runModal()
            NSApp.terminate(nil)
            return
        }

        if !AppPaths.shared.isAppInstalled || !report.rosettaInstalled {
            showSetupWindow()
            return
        }

        launchBambuScanProcess()
    }

    private func showSetupWindow() {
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
        AppIcon.applyFromInstalledApp()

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
                try WineManager.shared.launchBambuScan { exitCode in
                    DispatchQueue.main.async {
                        if exitCode != 0 && exitCode != 15 {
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
                        NSApp.terminate(nil)
                    }
                }
            } catch {
                DispatchQueue.main.async {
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
                    NSApp.terminate(nil)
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
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "Reset & Remove All Bambu Scan App Data?"
        alert.informativeText = "This shuts down Wine and the Metal compute engine, then deletes ~/Library/Application Support/BambuScan/ (extracted application, Wine prefix, WLAN profiles, logs, and shader cache). SharedExports/ will also be removed—back up any exported scans first."
        alert.addButton(withTitle: "Remove App Data & Quit")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        isResettingAndQuitting = true
        do {
            try WineManager.shared.resetAppData()
        } catch {
            let errAlert = NSAlert(error: error)
            errAlert.runModal()
        }
        NSApp.terminate(nil)
    }

    @objc private func quitBambuScan() {
        WineManager.shared.shutdownAll()
        NSApp.terminate(nil)
    }
}
