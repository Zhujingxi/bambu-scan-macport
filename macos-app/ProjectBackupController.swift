// Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
// See packaging/S1_HELPER_NOTICE.txt.

import AppKit

@MainActor
final class ProjectBackupController {
    private let paths = AppPaths.shared
    private(set) var isBusy = false
    var onFinish: (() -> Void)?

    // Reset removes baseDir, including the Wine prefix and SharedExports.
    private var support: URL { paths.baseDir.deletingLastPathComponent() }

    func backUp() {
        let projects = paths.winePrefixDir.appendingPathComponent(
            "drive_c/users/\(NSUserName())/Documents/BambuScan/Projects", isDirectory: true
        )
        chooseProject(
            title: "Back Up Project", prompt: "Back Up", directory: projects,
            message: "Pause scanning and wait for saving to finish. Choose the folder containing project.bspr and project.json. Unfinished projects may fail to reopen.",
            destination: .backup(support: support)
        )
    }

    func restore() {
        chooseProject(
            title: "Restore Project", prompt: "Create Working Copy", directory: ProjectBackup.root(in: support),
            message: "Choose the backup folder containing project.bspr and project.json to create a working copy on drive D. Unfinished projects may fail to reopen.",
            destination: .workingCopy(exports: paths.sharedExportsDir)
        )
    }

    private func chooseProject(title: String, prompt: String, directory: URL, message: String,
                               destination: ProjectBackup.Destination) {
        guard !isBusy else { return }
        NSApp.activate(ignoringOtherApps: true)
        let panel = NSOpenPanel()
        panel.title = title
        panel.message = message
        panel.prompt = prompt
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = false
        panel.allowsMultipleSelection = false
        panel.resolvesAliases = false
        panel.directoryURL = FileManager.default.fileExists(atPath: directory.path) ? directory : support
        guard panel.runModal() == .OK, let project = panel.url, !isBusy else { return }

        isBusy = true
        Task {
            let result = await Task.detached(priority: .userInitiated) {
                try ProjectBackup.copy(project: project, to: destination)
            }.result
            isBusy = false
            let pendingQuit = onFinish
            onFinish = nil
            defer { pendingQuit?() }

            let alert = NSAlert()
            switch result {
            case .success(let copy):
                alert.alertStyle = .informational
                switch destination {
                case .backup:
                    alert.messageText = "Project Backed Up"
                    alert.informativeText = copy.path
                case .workingCopy:
                    alert.messageText = "Working Copy Created"
                    alert.informativeText = "In Bambu Scan, choose File → Open Project and open D:\\\(copy.lastPathComponent)\\project.bspr."
                }
                alert.addButton(withTitle: "OK")
                alert.addButton(withTitle: "Show in Finder")
                if alert.runModal() == .alertSecondButtonReturn {
                    NSWorkspace.shared.activateFileViewerSelecting([copy])
                }
            case .failure(let error):
                alert.alertStyle = .warning
                alert.messageText = "\(title) Failed"
                alert.informativeText = error.localizedDescription
                alert.runModal()
            }
        }
    }
}
