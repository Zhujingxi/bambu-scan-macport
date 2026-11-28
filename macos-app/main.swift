import AppKit
import Foundation

enum CLIHandler {
    static func handleIfPresent(_ arguments: [String]) -> Never? {
        guard arguments.count > 1 else { return nil }
        let args = Array(arguments.dropFirst())

        if args.contains("--help") || args.contains("-h") {
            printUsage()
            exit(0)
        }

        if let idx = args.firstIndex(of: "--import-installer") {
            let pathIdx = idx + 1
            guard pathIdx < args.count else {
                writeError("Missing <path-to-exe> after --import-installer")
                exit(2)
            }
            let exeURL = URL(fileURLWithPath: args[pathIdx])
            let verifySHA = !args.contains("--no-verify")
            let includeFirmware = !args.contains("--skip-firmware")
            var destDir = AppPaths.shared.extractedAppDir
            var explicitOut = false
            if let outIdx = args.firstIndex(of: "--out"), outIdx + 1 < args.count {
                destDir = URL(fileURLWithPath: args[outIdx + 1], isDirectory: true)
                explicitOut = true
            }

            do {
                if !explicitOut {
                    try AppPaths.shared.ensureBaseDirectories()
                }
                let fwDest = explicitOut ? nil : AppPaths.shared.programDataBambuScanDir
                let result = try NSISExtractor.extractInstaller(
                    at: exeURL,
                    to: destDir,
                    verifySHA256: verifySHA,
                    includeFirmware: includeFirmware,
                    firmwareDestDir: fwDest
                )
                let mib = Double(result.extractedBytes) / (1024.0 * 1024.0)
                print(String(
                    format: "Imported %d files (%.2f MiB), skipped %d driver/temp files -> %@",
                    result.extractedFiles,
                    mib,
                    result.skippedFiles,
                    result.destinationDir.path
                ))
                exit(0)
            } catch {
                writeError("Installer import failed: \(error.localizedDescription)")
                exit(1)
            }
        }

        if args.contains("--reset-app-data") {
            do {
                try WineManager.shared.resetAppData()
                print("Removed \(AppPaths.shared.baseDir.path)")
                exit(0)
            } catch {
                writeError("Reset failed: \(error.localizedDescription)")
                exit(1)
            }
        }

        if args.contains("--headless-smoke") {
            do {
                let lines = try WineManager.shared.runHeadlessSmoke()
                for line in lines {
                    print(line)
                }
                exit(0)
            } catch {
                WineManager.shared.shutdownAll()
                writeError("Headless smoke test failed: \(error.localizedDescription)")
                exit(1)
            }
        }

        // Ignore macOS LaunchServices `-psn_*` argument when launched from Finder.
        if args.allSatisfy({ $0.hasPrefix("-psn_") || $0.hasPrefix("-NSDocumentRevisionsDebugMode") || $0.hasPrefix("-Apple") }) {
            return nil
        }

        writeError("Unknown argument(s): \(args.joined(separator: " "))")
        printUsage()
        exit(2)
    }

    private static func printUsage() {
        print("""
        Usage: BambuScanLauncher [options]
          (no arguments)                 Launch GUI app (setup wizard on first run)
          --import-installer <exe>       Extract NSIS installer into WinePrefix/drive_c/BambuScan/
            [--out <dir>]                Optional custom destination directory
            [--no-verify]                Skip SHA-256 verification
            [--skip-firmware]            Skip extracting offline OTA firmware zips into ProgramData
          --headless-smoke               Run preflight, start engine, init Wine prefix, smoke check, exit
          --reset-app-data               Shut down Wine/engine and delete ~/Library/Application Support/BambuScan/
        """)
    }

    private static func writeError(_ message: String) {
        FileHandle.standardError.write(Data((message + "\n").utf8))
    }
}

_ = CLIHandler.handleIfPresent(CommandLine.arguments)

MainActor.assumeIsolated {
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    let delegate = AppDelegate()
    app.delegate = delegate
    app.run()
}
