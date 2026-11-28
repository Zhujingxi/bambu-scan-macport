import AppKit
import CoreLocation
import Foundation
import Metal

extension Notification.Name {
    static let bambuScanLocationAuthChanged = Notification.Name("BambuScanLocationAuthChanged")
}

struct PreflightReport: Sendable {
    let isAppleSilicon: Bool
    let architectureName: String
    let metalDeviceName: String?
    let supportsMetal3: Bool
    let unifiedMemoryBytes: UInt64
    let rosettaInstalled: Bool
    let locationServicesEnabled: Bool
    let locationStatus: CLAuthorizationStatus

    var locationAuthorized: Bool {
        LocationPermissionController.isAuthorized(status: locationStatus)
    }

    var isReady: Bool {
        isAppleSilicon && supportsMetal3 && rosettaInstalled
    }
}

@MainActor
final class LocationPermissionController: NSObject, CLLocationManagerDelegate {
    static let shared = LocationPermissionController()

    private let manager = CLLocationManager()

    override init() {
        super.init()
        manager.delegate = self
    }

    var authorizationStatus: CLAuthorizationStatus {
        manager.authorizationStatus
    }

    var isAuthorized: Bool {
        Self.isAuthorized(status: manager.authorizationStatus)
    }

    nonisolated static func currentStatus() -> CLAuthorizationStatus {
        CLLocationManager().authorizationStatus
    }

    nonisolated static func isAuthorized(status: CLAuthorizationStatus) -> Bool {
        status == .authorizedAlways || status.rawValue == 4
    }

    func requestIfNeeded() {
        if manager.authorizationStatus == .notDetermined {
            manager.requestWhenInUseAuthorization()
        }
    }

    func requestOrOpenSettings() {
        if manager.authorizationStatus == .notDetermined {
            manager.requestWhenInUseAuthorization()
        } else {
            openLocationSettings()
        }
    }

    func openLocationSettings() {
        let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_LocationServices")!
        NSWorkspace.shared.open(url)
    }

    nonisolated func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        Task { @MainActor in
            NotificationCenter.default.post(name: .bambuScanLocationAuthChanged, object: nil)
        }
    }

    nonisolated func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {}
}

enum Preflight {
    static func run() -> PreflightReport {
        let archName = hostArchitecture()
        let isArm64 = archName == "arm64"

        let device = MTLCreateSystemDefaultDevice()
        let gpuName = device?.name
        let metal3 = device?.supportsFamily(.metal3) ?? false
        let unifiedMem = UInt64(device?.recommendedMaxWorkingSetSize ?? 0)

        let rosettaOK = checkRosettaInstalled()
        let locationServicesOK = CLLocationManager.locationServicesEnabled()
        let locationStatus = LocationPermissionController.currentStatus()

        return PreflightReport(
            isAppleSilicon: isArm64,
            architectureName: archName,
            metalDeviceName: gpuName,
            supportsMetal3: metal3,
            unifiedMemoryBytes: unifiedMem,
            rosettaInstalled: rosettaOK,
            locationServicesEnabled: locationServicesOK,
            locationStatus: locationStatus
        )
    }

    static func hostArchitecture() -> String {
        var sysinfo = utsname()
        uname(&sysinfo)
        return withUnsafePointer(to: &sysinfo.machine) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: Int(_SYS_NAMELEN)) { cstr in
                String(cString: cstr)
            }
        }
    }

    static func checkRosettaInstalled() -> Bool {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/arch")
        proc.arguments = ["-x86_64", "/usr/bin/true"]
        proc.standardOutput = FileHandle.nullDevice
        proc.standardError = FileHandle.nullDevice
        do {
            try proc.run()
            proc.waitUntilExit()
            return proc.terminationStatus == 0
        } catch {
            return false
        }
    }

    /// Launches `/usr/sbin/softwareupdate --install-rosetta --agree-to-license` on a background queue.
    static func installRosetta(
        progress: @escaping @Sendable (String) -> Void,
        completion: @escaping @Sendable (Bool, String) -> Void
    ) {
        DispatchQueue.global(qos: .userInitiated).async {
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/sbin/softwareupdate")
            proc.arguments = ["--install-rosetta", "--agree-to-license"]

            let pipe = Pipe()
            proc.standardOutput = pipe
            proc.standardError = pipe

            final class OutputBox: @unchecked Sendable {
                private let lock = NSLock()
                private var data = Data()
                func append(_ chunk: Data) {
                    lock.lock()
                    data.append(chunk)
                    lock.unlock()
                }
                func text() -> String {
                    lock.lock()
                    defer { lock.unlock() }
                    return String(data: data, encoding: .utf8) ?? ""
                }
            }
            let box = OutputBox()

            pipe.fileHandleForReading.readabilityHandler = { handle in
                let chunk = handle.availableData
                guard !chunk.isEmpty else { return }
                box.append(chunk)
                if let line = String(data: chunk, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
                   !line.isEmpty {
                    progress(line)
                }
            }

            do {
                try proc.run()
                proc.waitUntilExit()
                pipe.fileHandleForReading.readabilityHandler = nil
                let remaining = pipe.fileHandleForReading.readDataToEndOfFile()
                if !remaining.isEmpty {
                    box.append(remaining)
                }
                completion(proc.terminationStatus == 0, box.text())
            } catch {
                pipe.fileHandleForReading.readabilityHandler = nil
                completion(false, error.localizedDescription)
            }
        }
    }
}
