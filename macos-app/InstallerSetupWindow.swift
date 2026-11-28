import AppKit
import CoreLocation
import Foundation
import UniformTypeIdentifiers

@MainActor
final class InstallerSetupWindowController: NSWindowController, URLSessionDownloadDelegate {
    private static let officialDownloadPageURL = URL(string: "https://bambulab.com/en/download/bambu-scan")!
    private nonisolated static let installerFileName = "Bambu_Scan_01.00.00.50_public_win64.exe"

    private let onSetupComplete: () -> Void

    private let archValueLabel = NSTextField(labelWithString: "")
    private let metalValueLabel = NSTextField(labelWithString: "")
    private let rosettaValueLabel = NSTextField(labelWithString: "")
    private let installRosettaButton = NSButton(title: "Install Rosetta 2...", target: nil, action: nil)
    private let locationValueLabel = NSTextField(labelWithString: "")
    private let locationActionButton = NSButton(title: "Grant...", target: nil, action: nil)
    private let shaValueLabel = NSTextField(labelWithString: "Waiting for Bambu Scan Windows installer (.exe)")
    private let statusLabel = NSTextField(labelWithString: "Select or download the official Windows installer to import Bambu Scan cleanly without executing Windows drivers.")
    private let progressBar = NSProgressIndicator()

    private let downloadButton = NSButton(title: "Download Official Bambu Scan Installer...", target: nil, action: nil)
    private let chooseLocalButton = NSButton(title: "Choose Local Installer (.exe)...", target: nil, action: nil)

    private var downloadSession: URLSession?
    private var downloadTask: URLSessionDownloadTask?
    private var downloadsWatchTimer: Timer?
    private var locationAuthObserver: NSObjectProtocol?
    private var isBusy = false

    init(onSetupComplete: @escaping () -> Void) {
        self.onSetupComplete = onSetupComplete

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 600, height: 500),
            styleMask: [.titled, .closable, .miniaturizable],
            backing: .buffered,
            defer: false
        )
        window.title = "Bambu Scan Setup"
        window.center()
        window.isReleasedWhenClosed = false
        super.init(window: window)

        buildUI()
        observeLocationAuthorization()
        refreshPreflightStatus()
        checkDownloadsFolderForExistingInstaller()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    deinit {
        downloadsWatchTimer?.invalidate()
        downloadTask?.cancel()
        if let locationAuthObserver {
            NotificationCenter.default.removeObserver(locationAuthObserver)
        }
    }

    private func observeLocationAuthorization() {
        locationAuthObserver = NotificationCenter.default.addObserver(
            forName: .bambuScanLocationAuthChanged,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor in
                self?.refreshPreflightStatus()
            }
        }
    }

    private func buildUI() {
        guard let contentView = window?.contentView else { return }

        let rootStack = NSStackView()
        rootStack.orientation = .vertical
        rootStack.alignment = .leading
        rootStack.spacing = 14
        rootStack.translatesAutoresizingMaskIntoConstraints = false
        contentView.addSubview(rootStack)

        NSLayoutConstraint.activate([
            rootStack.topAnchor.constraint(equalTo: contentView.topAnchor, constant: 24),
            rootStack.leadingAnchor.constraint(equalTo: contentView.leadingAnchor, constant: 24),
            rootStack.trailingAnchor.constraint(equalTo: contentView.trailingAnchor, constant: -24),
            rootStack.bottomAnchor.constraint(lessThanOrEqualTo: contentView.bottomAnchor, constant: -20),
        ])

        // Header
        let headerStack = NSStackView()
        headerStack.orientation = .horizontal
        headerStack.alignment = .centerY
        headerStack.spacing = 14

        let iconView = NSImageView()
        iconView.image = NSApp.applicationIconImage
        iconView.imageScaling = .scaleProportionallyUpOrDown
        iconView.translatesAutoresizingMaskIntoConstraints = false
        iconView.widthAnchor.constraint(equalToConstant: 56).isActive = true
        iconView.heightAnchor.constraint(equalToConstant: 56).isActive = true

        let titleCol = NSStackView()
        titleCol.orientation = .vertical
        titleCol.alignment = .leading
        titleCol.spacing = 4

        let titleLabel = NSTextField(labelWithString: "Welcome to Bambu Scan for macOS")
        titleLabel.font = .systemFont(ofSize: 18, weight: .semibold)
        let subtitleLabel = NSTextField(wrappingLabelWithString: "Apple Silicon Metal 3 port • Confined to ~/Library/Application Support/BambuScan")
        subtitleLabel.font = .systemFont(ofSize: 12)
        subtitleLabel.textColor = .secondaryLabelColor

        titleCol.addArrangedSubview(titleLabel)
        titleCol.addArrangedSubview(subtitleLabel)
        headerStack.addArrangedSubview(iconView)
        headerStack.addArrangedSubview(titleCol)
        rootStack.addArrangedSubview(headerStack)

        // Status Box
        let statusBox = NSBox()
        statusBox.title = "System & Verification Status"
        statusBox.boxType = .primary
        statusBox.translatesAutoresizingMaskIntoConstraints = false

        let grid = NSGridView(numberOfColumns: 3, rows: 5)
        grid.rowSpacing = 8
        grid.columnSpacing = 12
        grid.translatesAutoresizingMaskIntoConstraints = false

        let labels = ["Architecture:", "Metal 3 GPU:", "Rosetta 2:", "Wi-Fi Location:", "Installer SHA-256:"]
        let valueFields = [archValueLabel, metalValueLabel, rosettaValueLabel, locationValueLabel, shaValueLabel]
        for (idx, title) in labels.enumerated() {
            let keyLabel = NSTextField(labelWithString: title)
            keyLabel.font = .systemFont(ofSize: 12, weight: .medium)
            keyLabel.textColor = .secondaryLabelColor
            keyLabel.alignment = .right

            let valField = valueFields[idx]
            valField.font = .systemFont(ofSize: 12)
            valField.lineBreakMode = .byTruncatingMiddle

            let trailingView: NSView
            if idx == 2 {
                installRosettaButton.target = self
                installRosettaButton.action = #selector(onInstallRosettaClicked)
                installRosettaButton.bezelStyle = .rounded
                installRosettaButton.controlSize = .small
                trailingView = installRosettaButton
            } else if idx == 3 {
                locationActionButton.target = self
                locationActionButton.action = #selector(onLocationActionClicked)
                locationActionButton.bezelStyle = .rounded
                locationActionButton.controlSize = .small
                trailingView = locationActionButton
            } else {
                trailingView = NSView()
            }

            grid.row(at: idx).cell(at: 0).contentView = keyLabel
            grid.row(at: idx).cell(at: 1).contentView = valField
            grid.row(at: idx).cell(at: 2).contentView = trailingView
        }
        grid.column(at: 0).width = 118
        grid.column(at: 1).xPlacement = .leading

        statusBox.contentView = NSView()
        statusBox.contentView?.addSubview(grid)
        if let boxContent = statusBox.contentView {
            NSLayoutConstraint.activate([
                grid.topAnchor.constraint(equalTo: boxContent.topAnchor, constant: 10),
                grid.leadingAnchor.constraint(equalTo: boxContent.leadingAnchor, constant: 12),
                grid.trailingAnchor.constraint(equalTo: boxContent.trailingAnchor, constant: -12),
                grid.bottomAnchor.constraint(equalTo: boxContent.bottomAnchor, constant: -10),
            ])
        }
        rootStack.addArrangedSubview(statusBox)
        statusBox.widthAnchor.constraint(equalTo: rootStack.widthAnchor).isActive = true

        // Status text & progress bar
        statusLabel.font = .systemFont(ofSize: 12)
        statusLabel.textColor = .labelColor
        statusLabel.maximumNumberOfLines = 3
        rootStack.addArrangedSubview(statusLabel)
        statusLabel.widthAnchor.constraint(equalTo: rootStack.widthAnchor).isActive = true

        progressBar.style = .bar
        progressBar.isIndeterminate = false
        progressBar.minValue = 0.0
        progressBar.maxValue = 1.0
        progressBar.doubleValue = 0.0
        progressBar.isHidden = true
        rootStack.addArrangedSubview(progressBar)
        progressBar.widthAnchor.constraint(equalTo: rootStack.widthAnchor).isActive = true

        // Action Buttons
        let buttonRow = NSStackView()
        buttonRow.orientation = .horizontal
        buttonRow.spacing = 12
        buttonRow.alignment = .centerY

        downloadButton.target = self
        downloadButton.action = #selector(onDownloadClicked)
        downloadButton.bezelStyle = .rounded
        downloadButton.keyEquivalent = "\r"

        chooseLocalButton.target = self
        chooseLocalButton.action = #selector(onChooseLocalClicked)
        chooseLocalButton.bezelStyle = .rounded

        buttonRow.addArrangedSubview(downloadButton)
        buttonRow.addArrangedSubview(chooseLocalButton)
        rootStack.addArrangedSubview(buttonRow)

        let footnote = NSTextField(wrappingLabelWithString: "Expected SHA-256: \(NSISExtractor.expectedSHA256)")
        footnote.font = .monospacedSystemFont(ofSize: 10, weight: .regular)
        footnote.textColor = .tertiaryLabelColor
        footnote.isSelectable = true
        rootStack.addArrangedSubview(footnote)
    }

    func refreshPreflightStatus() {
        let report = Preflight.run()
        if report.isAppleSilicon {
            archValueLabel.stringValue = "\(report.architectureName) (Apple Silicon)"
            archValueLabel.textColor = .systemGreen
        } else {
            archValueLabel.stringValue = "\(report.architectureName) (Unsupported — Apple Silicon required)"
            archValueLabel.textColor = .systemRed
        }

        if report.supportsMetal3, let name = report.metalDeviceName {
            let memGB = Double(report.unifiedMemoryBytes) / (1024.0 * 1024.0 * 1024.0)
            metalValueLabel.stringValue = String(format: "%@ (Metal 3, %.1f GB max)", name, memGB)
            metalValueLabel.textColor = .systemGreen
        } else {
            metalValueLabel.stringValue = report.metalDeviceName ?? "No Metal 3 GPU detected"
            metalValueLabel.textColor = .systemRed
        }

        if report.rosettaInstalled {
            rosettaValueLabel.stringValue = "Installed"
            rosettaValueLabel.textColor = .systemGreen
            installRosettaButton.isHidden = true
        } else {
            rosettaValueLabel.stringValue = "Missing (Required for Wine x86_64)"
            rosettaValueLabel.textColor = .systemOrange
            installRosettaButton.isHidden = false
        }

        if report.locationAuthorized {
            locationValueLabel.stringValue = "Authorized"
            locationValueLabel.textColor = .systemGreen
            locationActionButton.isHidden = true
        } else {
            locationValueLabel.stringValue = "Not Authorized (SSIDs redacted)"
            locationValueLabel.textColor = .systemOrange
            locationActionButton.title = report.locationStatus == .notDetermined ? "Grant..." : "Open Settings..."
            locationActionButton.isHidden = false
        }
    }

    private func checkDownloadsFolderForExistingInstaller() {
        guard let downloadsDir = FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first else { return }
        let candidate = downloadsDir.appendingPathComponent(Self.installerFileName)
        guard FileManager.default.fileExists(atPath: candidate.path) else { return }

        statusLabel.stringValue = "Found \(Self.installerFileName) in ~/Downloads. Click 'Choose Local Installer (.exe)...' or wait for SHA-256 check..."
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let sha = try? NSISExtractor.sha256File(at: candidate)
            DispatchQueue.main.async {
                guard let self, !self.isBusy else { return }
                if sha == NSISExtractor.expectedSHA256 {
                    self.shaValueLabel.stringValue = "Verified in ~/Downloads (\(Self.shortHash(sha!)))"
                    self.shaValueLabel.textColor = .systemGreen
                    self.promptAndImportVerifiedInstaller(at: candidate)
                }
            }
        }
    }

    private func promptAndImportVerifiedInstaller(at url: URL) {
        let alert = NSAlert()
        alert.messageText = "Official Installer Found"
        alert.informativeText = "Found verified \(url.lastPathComponent) in your Downloads folder (SHA-256 matched). Import it into Bambu Scan now?"
        alert.addButton(withTitle: "Import & Launch")
        alert.addButton(withTitle: "Not Now")
        guard let win = window else { return }
        alert.beginSheetModal(for: win) { [weak self] resp in
            if resp == .alertFirstButtonReturn {
                self?.importInstaller(at: url, verifySHA256: true)
            }
        }
    }

    @objc private func onLocationActionClicked() {
        LocationPermissionController.shared.requestOrOpenSettings()
    }

    @objc private func onInstallRosettaClicked() {
        guard !isBusy else { return }
        setBusy(true, message: "Installing Rosetta 2 via softwareupdate...")
        progressBar.isHidden = false
        progressBar.isIndeterminate = true
        progressBar.startAnimation(nil)

        Preflight.installRosetta(
            progress: { [weak self] line in
                DispatchQueue.main.async {
                    self?.statusLabel.stringValue = "Rosetta 2: \(line)"
                }
            },
            completion: { [weak self] success, output in
                DispatchQueue.main.async {
                    guard let self else { return }
                    self.progressBar.stopAnimation(nil)
                    self.progressBar.isHidden = true
                    self.progressBar.isIndeterminate = false
                    self.setBusy(false)
                    self.refreshPreflightStatus()
                    if success {
                        self.statusLabel.stringValue = "Rosetta 2 installed successfully."
                    } else {
                        let alert = NSAlert()
                        alert.alertStyle = .warning
                        alert.messageText = "Rosetta 2 Installation Needs Attention"
                        alert.informativeText = "Automatic Rosetta 2 installation returned an error:\n\(output)\n\nYou can run:\nsoftwareupdate --install-rosetta --agree-to-license"
                        alert.addButton(withTitle: "OK")
                        if let win = self.window {
                            alert.beginSheetModal(for: win)
                        }
                    }
                }
            }
        )
    }

    @objc private func onDownloadClicked() {
        guard !isBusy else { return }

        if let envURLStr = ProcessInfo.processInfo.environment["BAMBUSCAN_INSTALLER_URL"],
           let directURL = URL(string: envURLStr),
           directURL.scheme == "https" || directURL.scheme == "http" {
            startDirectDownload(from: directURL)
            return
        }

        if let savedURLStr = UserDefaults.standard.string(forKey: "BambuScanOfficialInstallerURL"),
           let directURL = URL(string: savedURLStr),
           directURL.scheme == "https" || directURL.scheme == "http" {
            startDirectDownload(from: directURL)
            return
        }

        setBusy(true, message: "Resolving official Bambu Scan installer download URL...")
        progressBar.isHidden = false
        progressBar.isIndeterminate = true
        progressBar.startAnimation(nil)

        var req = URLRequest(url: Self.officialDownloadPageURL, timeoutInterval: 15.0)
        req.setValue("Mozilla/5.0 (Macintosh; Apple Silicon Mac OS X 14_0)", forHTTPHeaderField: "User-Agent")

        URLSession.shared.dataTask(with: req) { [weak self] data, response, error in
            DispatchQueue.main.async {
                guard let self else { return }
                self.progressBar.stopAnimation(nil)
                self.progressBar.isIndeterminate = false

                if error == nil,
                   let http = response as? HTTPURLResponse,
                   (200..<300).contains(http.statusCode),
                   let data,
                   let html = String(data: data, encoding: .utf8),
                   let resolvedExeURL = self.extractInstallerURL(fromHTML: html) {
                    self.startDirectDownload(from: resolvedExeURL)
                } else {
                    // Browser click-through needed on Bambu Lab download page
                    self.progressBar.isHidden = true
                    self.setBusy(false)
                    self.openBrowserAndWatchDownloads()
                }
            }
        }.resume()
    }

    private func extractInstallerURL(fromHTML html: String) -> URL? {
        let pattern = #"https://[^"'\s<>]*Bambu_Scan[^"'\s<>]*\.exe"#
        guard let regex = try? NSRegularExpression(pattern: pattern, options: [.caseInsensitive]) else {
            return nil
        }
        let range = NSRange(html.startIndex..<html.endIndex, in: html)
        guard let match = regex.firstMatch(in: html, options: [], range: range),
              let swiftRange = Range(match.range, in: html) else {
            return nil
        }
        return URL(string: String(html[swiftRange]))
    }

    private func startDirectDownload(from url: URL) {
        setBusy(true, message: "Downloading \(url.lastPathComponent)...")
        progressBar.isHidden = false
        progressBar.isIndeterminate = false
        progressBar.doubleValue = 0.0
        shaValueLabel.stringValue = "Downloading..."
        shaValueLabel.textColor = .secondaryLabelColor

        let config = URLSessionConfiguration.default
        let session = URLSession(configuration: config, delegate: self, delegateQueue: .main)
        downloadSession = session
        let task = session.downloadTask(with: url)
        downloadTask = task
        task.resume()
    }

    private func openBrowserAndWatchDownloads() {
        NSWorkspace.shared.open(Self.officialDownloadPageURL)
        shaValueLabel.stringValue = "Watching ~/Downloads for Bambu_Scan_*.exe..."
        shaValueLabel.textColor = .systemBlue
        statusLabel.stringValue = "Opened Bambu Lab's download page in your browser. Once Bambu_Scan_*.exe finishes downloading into ~/Downloads, it will be verified and imported automatically."

        downloadsWatchTimer?.invalidate()
        let startDate = Date().addingTimeInterval(-30)
        downloadsWatchTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] timer in
            Task { @MainActor in
                guard let self else {
                    timer.invalidate()
                    return
                }
                if let found = self.scanDownloadsForCompletedInstaller(newerThan: startDate) {
                    timer.invalidate()
                    self.downloadsWatchTimer = nil
                    self.handleLocalInstallerSelection(found)
                }
            }
        }
    }

    private func scanDownloadsForCompletedInstaller(newerThan cutoff: Date) -> URL? {
        let fm = FileManager.default
        guard let downloadsDir = fm.urls(for: .downloadsDirectory, in: .userDomainMask).first,
              let entries = try? fm.contentsOfDirectory(
                at: downloadsDir,
                includingPropertiesForKeys: [.contentModificationDateKey, .fileSizeKey],
                options: [.skipsHiddenFiles]
              ) else {
            return nil
        }

        for entry in entries {
            let name = entry.lastPathComponent
            guard name.hasPrefix("Bambu_Scan_"), name.hasSuffix(".exe") else { continue }
            // Skip in-progress browser downloads (Safari .download bundle, Chrome .crdownload, Firefox .part)
            let crdownload = downloadsDir.appendingPathComponent(name + ".crdownload")
            let part = downloadsDir.appendingPathComponent(name + ".part")
            if fm.fileExists(atPath: crdownload.path) || fm.fileExists(atPath: part.path) {
                continue
            }
            let values = try? entry.resourceValues(forKeys: [.contentModificationDateKey, .fileSizeKey])
            guard let size = values?.fileSize, size > 100 * 1024 * 1024,
                  let mod = values?.contentModificationDate, mod >= cutoff else {
                continue
            }
            return entry
        }
        return nil
    }

    // MARK: - URLSessionDownloadDelegate

    nonisolated func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didWriteData bytesWritten: Int64,
        totalBytesWritten: Int64,
        totalBytesExpectedToWrite: Int64
    ) {
        Task { @MainActor in
            if totalBytesExpectedToWrite > 0 {
                let frac = Double(totalBytesWritten) / Double(totalBytesExpectedToWrite)
                self.progressBar.isIndeterminate = false
                self.progressBar.doubleValue = frac
                let mbDone = Double(totalBytesWritten) / (1024.0 * 1024.0)
                let mbTotal = Double(totalBytesExpectedToWrite) / (1024.0 * 1024.0)
                self.statusLabel.stringValue = String(format: "Downloading installer: %.1f / %.1f MiB", mbDone, mbTotal)
            } else {
                self.progressBar.isIndeterminate = true
                let mbDone = Double(totalBytesWritten) / (1024.0 * 1024.0)
                self.statusLabel.stringValue = String(format: "Downloading installer: %.1f MiB", mbDone)
            }
        }
    }

    nonisolated func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didFinishDownloadingTo location: URL
    ) {
        let paths = AppPaths.shared
        do {
            try paths.ensureBaseDirectories()
            let stagedURL = paths.downloadsStagingDir.appendingPathComponent(Self.installerFileName)
            if FileManager.default.fileExists(atPath: stagedURL.path) {
                try FileManager.default.removeItem(at: stagedURL)
            }
            try FileManager.default.moveItem(at: location, to: stagedURL)
            Task { @MainActor in
                self.handleLocalInstallerSelection(stagedURL, deleteAfterImport: true)
            }
        } catch {
            Task { @MainActor in
                self.setBusy(false, message: "Download staging failed: \(error.localizedDescription)")
                self.progressBar.isHidden = true
            }
        }
    }

    nonisolated func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard let error else { return }
        Task { @MainActor in
            self.progressBar.stopAnimation(nil)
            self.progressBar.isHidden = true
            self.setBusy(false)
            self.shaValueLabel.stringValue = "Direct download unavailable; opened browser fallback."
            self.shaValueLabel.textColor = .systemOrange
            self.statusLabel.stringValue = "Download error (\(error.localizedDescription)). Opening Bambu Lab download page..."
            self.openBrowserAndWatchDownloads()
        }
    }

    // MARK: - Local Installer Selection & Extraction

    @objc private func onChooseLocalClicked() {
        guard !isBusy else { return }
        let panel = NSOpenPanel()
        panel.title = "Choose Bambu Scan Windows Installer (.exe)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if let exeType = UTType(filenameExtension: "exe") {
            panel.allowedContentTypes = [exeType]
        }
        guard let win = window else { return }
        panel.beginSheetModal(for: win) { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            self?.handleLocalInstallerSelection(url)
        }
    }

    private func handleLocalInstallerSelection(_ url: URL, deleteAfterImport: Bool = false) {
        downloadsWatchTimer?.invalidate()
        downloadsWatchTimer = nil

        setBusy(true, message: "Verifying SHA-256 of \(url.lastPathComponent)...")
        progressBar.isHidden = false
        progressBar.isIndeterminate = false
        progressBar.doubleValue = 0.0
        shaValueLabel.stringValue = "Computing SHA-256..."
        shaValueLabel.textColor = .secondaryLabelColor

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            do {
                let actual = try NSISExtractor.sha256File(at: url) { frac in
                    DispatchQueue.main.async {
                        self?.progressBar.doubleValue = frac
                    }
                }
                DispatchQueue.main.async {
                    guard let self else { return }
                    if actual.lowercased() == NSISExtractor.expectedSHA256 {
                        self.shaValueLabel.stringValue = "Verified (\(Self.shortHash(actual)))"
                        self.shaValueLabel.textColor = .systemGreen
                        self.importInstaller(at: url, verifySHA256: true, deleteSourceAfterImport: deleteAfterImport)
                    } else {
                        self.shaValueLabel.stringValue = "Mismatch (\(Self.shortHash(actual)))"
                        self.shaValueLabel.textColor = .systemOrange
                        self.confirmUnverifiedInstaller(url: url, actualHash: actual, deleteSourceAfterImport: deleteAfterImport)
                    }
                }
            } catch {
                DispatchQueue.main.async {
                    self?.progressBar.isHidden = true
                    self?.setBusy(false, message: "Failed to read installer: \(error.localizedDescription)")
                }
            }
        }
    }

    private func confirmUnverifiedInstaller(url: URL, actualHash: String, deleteSourceAfterImport: Bool) {
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "Installer SHA-256 Does Not Match Tested Version"
        alert.informativeText = """
        File: \(url.lastPathComponent)
        Expected: \(NSISExtractor.expectedSHA256)
        Actual:   \(actualHash)

        This may be a different version of Bambu Scan or a modified file. Do you want to attempt importing it anyway?
        """
        alert.addButton(withTitle: "Import Anyway")
        alert.addButton(withTitle: "Cancel")

        guard let win = window else {
            setBusy(false)
            progressBar.isHidden = true
            return
        }
        alert.beginSheetModal(for: win) { [weak self] resp in
            guard let self else { return }
            if resp == .alertFirstButtonReturn {
                self.importInstaller(at: url, verifySHA256: false, deleteSourceAfterImport: deleteSourceAfterImport)
            } else {
                if deleteSourceAfterImport {
                    try? FileManager.default.removeItem(at: url)
                }
                self.progressBar.isHidden = true
                self.setBusy(false, message: "Import canceled due to SHA-256 mismatch.")
            }
        }
    }

    private func importInstaller(at url: URL, verifySHA256: Bool, deleteSourceAfterImport: Bool = false) {
        setBusy(true, message: "Extracting Bambu Scan application files (skipping Windows drivers)...")
        progressBar.isHidden = false
        progressBar.isIndeterminate = false
        progressBar.doubleValue = 0.0

        let destDir = AppPaths.shared.extractedAppDir
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            defer {
                if deleteSourceAfterImport {
                    try? FileManager.default.removeItem(at: url)
                }
            }
            do {
                try AppPaths.shared.ensureBaseDirectories()
                let result = try NSISExtractor.extractInstaller(
                    at: url,
                    to: destDir,
                    verifySHA256: verifySHA256,
                    includeFirmware: true,
                    firmwareDestDir: AppPaths.shared.programDataBambuScanDir
                ) { prog in
                    DispatchQueue.main.async {
                        self?.progressBar.doubleValue = prog.fraction
                        let mib = Double(prog.extractedBytes) / (1024.0 * 1024.0)
                        self?.statusLabel.stringValue = String(
                            format: "Extracting (%d files, %.1f MiB): %@",
                            prog.extractedFiles,
                            mib,
                            prog.currentFile
                        )
                    }
                }
                DispatchQueue.main.async {
                    guard let self else { return }
                    self.progressBar.doubleValue = 1.0
                    let mib = Double(result.extractedBytes) / (1024.0 * 1024.0)
                    self.statusLabel.stringValue = String(
                        format: "Extracted %d files (%.1f MiB), skipped %d driver/temp files. Launching...",
                        result.extractedFiles,
                        mib,
                        result.skippedFiles
                    )
                    self.setBusy(false)
                    self.window?.close()
                    self.onSetupComplete()
                }
            } catch {
                DispatchQueue.main.async {
                    guard let self else { return }
                    self.progressBar.isHidden = true
                    self.setBusy(false, message: "Extraction failed: \(error.localizedDescription)")
                    self.shaValueLabel.stringValue = "Extraction failed"
                    self.shaValueLabel.textColor = .systemRed
                }
            }
        }
    }

    private func setBusy(_ busy: Bool, message: String? = nil) {
        isBusy = busy
        downloadButton.isEnabled = !busy
        chooseLocalButton.isEnabled = !busy
        installRosettaButton.isEnabled = !busy
        if let message {
            statusLabel.stringValue = message
        }
    }

    private static func shortHash(_ hash: String) -> String {
        guard hash.count > 16 else { return hash }
        return "\(hash.prefix(8))...\(hash.suffix(8))"
    }
}
