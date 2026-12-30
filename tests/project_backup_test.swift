// Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
// See packaging/S1_HELPER_NOTICE.txt.

import Foundation
import Darwin

@main enum ProjectBackupTests {
    static let fm = FileManager.default

    static func expect<T>(_ expected: ProjectBackup.Failure, _ action: () throws -> T) throws {
        do {
            _ = try action()
            fatalError("Expected \(expected)")
        } catch let error as ProjectBackup.Failure {
            guard error == expected else { fatalError("Expected \(expected), received \(error)") }
        }
    }

    static func main() throws {
        // Only synthetic data under a disposable, canonical directory.
        guard let canonical = realpath(fm.temporaryDirectory.path, nil) else { throw ProjectBackup.Failure.io }
        defer { free(canonical) }
        let parent = URL(fileURLWithPath: String(cString: canonical)).appendingPathComponent(UUID().uuidString)
        let support = parent.appendingPathComponent("Support")
        let base = support.appendingPathComponent("BambuScan")
        let projects = base.appendingPathComponent("Projects")
        let exports = base.appendingPathComponent("SharedExports")
        let backup = ProjectBackup.Destination.backup(support: support)
        let restore = ProjectBackup.Destination.workingCopy(exports: exports)
        let root = ProjectBackup.root(in: support)
        func make(_ url: URL) throws {
            try fm.createDirectory(at: url, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        }
        func contents(_ url: URL) throws -> [String] {
            try fm.contentsOfDirectory(atPath: url.path).sorted()
        }
        func check(_ condition: @autoclosure () throws -> Bool, line: Int = #line) throws {
            guard try condition() else { fatalError("Unexpected result at line \(line)") }
        }
        func mode(_ url: URL) throws -> Int {
            let attributes = try fm.attributesOfItem(atPath: url.path)
            return (attributes[.posixPermissions] as! NSNumber).intValue
        }
        try make(support)
        defer { try? fm.removeItem(at: parent) }

        let scan = "scans/scan_001/scan_001.epj"
        let saved = projects.appendingPathComponent("Turntable 旋转台")
        let imported = projects.appendingPathComponent("Import")
        for project in [saved, imported] {
            try make(project.appendingPathComponent("merged"))
            try Data("{}".utf8).write(to: project.appendingPathComponent("project.json"))
            try Data("bspr".utf8).write(to: project.appendingPathComponent("project.bspr"))
        }
        try make(saved.appendingPathComponent("scans/scan_001"))
        let data = saved.appendingPathComponent(scan)
        let initial = Data(repeating: 0x23, count: (1 << 20) + 5)
        try initial.write(to: data)
        try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: data.path)
        let mesh = "merged/import.ply"
        let model = Data("mesh".utf8)
        try model.write(to: imported.appendingPathComponent(mesh))

        func snapshot(_ project: URL) throws -> URL {
            try ProjectBackup.copy(project: project, to: backup, reserve: 0)
        }
        func work(_ project: URL) throws -> URL {
            try ProjectBackup.copy(project: project, to: restore, reserve: 0)
        }
        try expect(.invalidProject) { try snapshot(projects) }
        let first = try snapshot(saved)
        let replica = first.appendingPathComponent(scan)
        try check(first.lastPathComponent == saved.lastPathComponent)
        try check(first.deletingLastPathComponent().deletingLastPathComponent().path == root.path)
        try check(contents(first) == contents(saved) && Data(contentsOf: replica) == initial)
        try check(mode(root) == 0o700 && mode(first) == 0o700 && mode(replica) == 0o600)
        try check(mode(data) == 0o644)
        let importedBackup = try snapshot(imported)
        try check(Data(contentsOf: importedBackup.appendingPathComponent(mesh)) == model)
        print("PASS selected scan and import without EPJ, complete tree and private permissions")

        var update = initial
        update[update.count - 1] = 9
        try update.write(to: data)
        let second = try snapshot(saved)
        try check(second != first && Data(contentsOf: second.appendingPathComponent(scan)) == update)
        try check(Data(contentsOf: replica) == initial)
        let history = try contents(root)
        try expect(.full) { try ProjectBackup.copy(project: saved, to: backup, reserve: Int64.max) }
        var interrupted = false
        try expect(.changed) {
            try ProjectBackup.copy(project: saved, to: backup, reserve: 0) { _ in
                guard !interrupted else { return }
                interrupted = true
                try expect(.busy) { try snapshot(saved) }
                try Data("changed".utf8).write(to: data)
            }
        }
        try check(interrupted && contents(root) == history && Data(contentsOf: replica) == initial)
        print("PASS independent backups, low space, exclusion lock and rollback after concurrent edits")

        let unsafe = saved.appendingPathComponent("linked")
        try fm.createSymbolicLink(at: unsafe, withDestinationURL: data)
        try expect(.unsafe) { try snapshot(saved) }
        try fm.removeItem(at: unsafe)
        try fm.linkItem(at: data, to: unsafe)
        try expect(.unsafe) { try snapshot(saved) }
        try fm.removeItem(at: unsafe)
        try check(mkfifo(unsafe.path, 0o600) == 0)
        try expect(.unsafe) { try snapshot(saved) }
        try fm.removeItem(at: unsafe)
        let alias = parent.appendingPathComponent("alias")
        try fm.createSymbolicLink(at: alias, withDestinationURL: saved)
        try expect(.unsafe) { try snapshot(alias) }
        try expect(.unsafe) { try snapshot(projects.appendingPathComponent("../Projects/Import")) }
        try expect(.unsafe) { try snapshot(first) }
        try expect(.unsafe) { try ProjectBackup.copy(project: saved, to: .backup(support: saved)) }
        let other = parent.appendingPathComponent("Other")
        try make(other)
        try fm.createSymbolicLink(at: ProjectBackup.root(in: other), withDestinationURL: saved)
        try expect(.unsafe) { try ProjectBackup.copy(project: saved, to: .backup(support: other)) }
        try check(contents(root) == history)
        print("PASS rejection of links, FIFO, traversal and nested destinations")

        // Simulate a reset, then restore into a new D: drive.
        try fm.removeItem(at: base)
        try expect(.missingExports) { try work(first) }
        try check(!fm.fileExists(atPath: exports.path))
        try make(exports)
        let importedCopy = try work(importedBackup)
        try check(Data(contentsOf: importedCopy.appendingPathComponent(mesh)) == model)
        let legacy = parent.appendingPathComponent("Manual backup")
        try fm.copyItem(at: first, to: legacy)
        let keep = exports.appendingPathComponent("existing.txt")
        try Data("keep".utf8).write(to: keep)
        let restored = try work(legacy)
        let fresh = try work(first)
        let repeatedWork = try work(first)
        try check(Set([restored, fresh, repeatedWork]).count == 3)
        for url in [restored, fresh, repeatedWork] {
            try check(url.deletingLastPathComponent().path == exports.path)
            try check(contents(url) == contents(legacy) && mode(url) == 0o700)
            try check(mode(url.appendingPathComponent(scan)) == 0o600)
            try check(Data(contentsOf: url.appendingPathComponent(scan)) == initial)
        }
        try Data().write(to: restored.appendingPathComponent(scan))
        try fm.removeItem(at: fresh.appendingPathComponent("project.bspr"))
        try check(Data(contentsOf: replica) == initial && Data(contentsOf: legacy.appendingPathComponent(scan)) == initial)
        try check(Data(contentsOf: first.appendingPathComponent("project.bspr")) == Data("bspr".utf8))
        try check(Data(contentsOf: repeatedWork.appendingPathComponent(scan)) == initial)
        print("PASS reset survival, repeated recovery, legacy backups and independent D: edits")

        let preserved = try contents(exports)
        try expect(.invalidProject) { try work(first.deletingLastPathComponent()) }
        for path in ["project.bspr", "project.json"] {
            let file = legacy.appendingPathComponent(path)
            let original = try Data(contentsOf: file)
            try Data().write(to: file)
            try expect(.invalidProject) { try work(legacy) }
            try expect(.invalidProject) { try snapshot(legacy) }
            try fm.removeItem(at: file)
            try expect(.invalidProject) { try work(legacy) }
            try expect(.invalidProject) { try snapshot(legacy) }
            try original.write(to: file)
        }
        for invalid in ["{", "[]"] {
            try Data(invalid.utf8).write(to: legacy.appendingPathComponent("project.json"))
            try expect(.invalidProject) { try work(legacy) }
            try expect(.invalidProject) { try snapshot(legacy) }
        }
        try Data("{}".utf8).write(to: legacy.appendingPathComponent("project.json"))
        let badLink = legacy.appendingPathComponent("unexpected")
        try fm.createSymbolicLink(at: badLink, withDestinationURL: exports)
        try expect(.unsafe) { try work(legacy) }
        try fm.removeItem(at: badLink)
        try expect(.unsafe) { try work(restored) }
        try expect(.unsafe) { try ProjectBackup.copy(project: legacy, to: .workingCopy(exports: legacy)) }
        let nested = legacy.appendingPathComponent("merged")
        try expect(.unsafe) { try ProjectBackup.copy(project: legacy, to: .workingCopy(exports: nested)) }
        let destinationAlias = parent.appendingPathComponent("exports-alias")
        try fm.createSymbolicLink(at: destinationAlias, withDestinationURL: exports)
        try expect(.unsafe) { try ProjectBackup.copy(project: legacy, to: .workingCopy(exports: destinationAlias)) }

        var tampered = false
        try expect(.changed) {
            try ProjectBackup.copy(project: legacy, to: restore, reserve: 0) { _ in
                guard !tampered else { return }
                let name = try contents(exports).first { $0.hasPrefix(".partial-") }!
                let stage = exports.appendingPathComponent(name)
                try Data("added".utf8).write(to: stage.appendingPathComponent("unexpected"))
                tampered = true
            }
        }
        try check(tampered && contents(root) == history)
        try check(contents(exports) == preserved && Data(contentsOf: keep) == Data("keep".utf8))
        print("PASS invalid metadata, overlap, tampered staging and preservation of existing exports")
    }
}
