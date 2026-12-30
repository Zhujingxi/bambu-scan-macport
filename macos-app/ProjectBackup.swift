// Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
// See packaging/S1_HELPER_NOTICE.txt.

import Darwin
import Foundation

/// Synchronous filesystem work. The caller selects a single project and runs the copy off the main thread.
enum ProjectBackup {
    enum Destination: Sendable {
        case backup(support: URL)
        case workingCopy(exports: URL)
    }

    private static let folderName = "S1ScanBackups"

    static func root(in support: URL) -> URL {
        support.appendingPathComponent(folderName, isDirectory: true)
    }

    enum Failure: LocalizedError {
        case invalidProject, missingExports, unsafe, changed, full, busy, io

        var errorDescription: String? {
            switch self {
            case .invalidProject:
                return "Select the folder containing a saved project.bspr and a complete project.json."
            case .missingExports:
                return "Launch Bambu Scan to set up the D: drive, then try restoring again."
            case .unsafe:
                return "Choose a separate project folder with regular files. Check for links, special files, and unsafe folder permissions."
            case .changed:
                return "The project or destination changed during the copy. Pause scanning and wait for saving to finish before trying again."
            case .full:
                return "Free enough disk space for the project plus 5 GB, then try again."
            case .busy:
                return "Another copy is in progress. Try again when it finishes."
            case .io:
                return "Couldn’t copy the project. Check file permissions and disk access."
            }
        }
    }

    private static func problem(_ code: Int32 = errno) -> Failure {
        switch code {
        case ELOOP, ENOTDIR, EEXIST, EMLINK: return .unsafe
        case ENOSPC, EDQUOT: return .full
        case ENOENT, ESTALE: return .changed
        default: return .io
        }
    }

    // Keep all operations beneath open directory descriptors. In particular, never
    // enumerate through a symlink or use a path supplied by the project's JSON.
    private static let readFlags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK

    private static func directory(_ at: Int32, _ name: String) throws -> Int32 {
        let fd = openat(at, name, readFlags | O_DIRECTORY)
        guard fd >= 0 else { throw problem() }
        return fd
    }

    private static func names(_ fd: Int32) throws -> [String] {
        // A fresh descriptor has an independent directory offset for each pass.
        let copy = try directory(fd, ".")
        guard let stream = fdopendir(copy) else {
            let failure = problem()
            close(copy)
            throw failure
        }
        defer { closedir(stream) }
        var result = [String]()
        while true {
            errno = 0
            guard let entry = readdir(stream) else {
                guard errno == 0 else { throw problem() }
                break
            }
            let count = Int(entry.pointee.d_namlen)
            let name = withUnsafeBytes(of: &entry.pointee.d_name) {
                String(bytes: $0.prefix(count), encoding: .utf8)
            }
            guard let name, !name.isEmpty else { throw Failure.unsafe }
            if name == "." || name == ".." { continue }
            try validateName(name)
            result.append(name)
        }
        return result.sorted()
    }

    private static func validateName(_ name: String) throws {
        guard name.rangeOfCharacter(from: .controlCharacters) == nil,
              !name.contains("/"), !name.contains("\\"), !name.contains(":") else { throw Failure.unsafe }
    }

    private struct Stamp: Equatable {
        let device: dev_t
        let inode: ino_t
        let directory: Bool
        let bytes: Int64
        let modified, nanos, changed, changeNanos: Int

        init(_ s: stat) throws {
            let kind = s.st_mode & S_IFMT
            guard kind == S_IFDIR || (kind == S_IFREG && s.st_nlink == 1 && s.st_size >= 0) else {
                throw Failure.unsafe
            }
            device = s.st_dev
            inode = s.st_ino
            directory = kind == S_IFDIR
            bytes = directory ? 0 : s.st_size
            modified = s.st_mtimespec.tv_sec
            nanos = s.st_mtimespec.tv_nsec
            changed = s.st_ctimespec.tv_sec
            changeNanos = s.st_ctimespec.tv_nsec
        }

        func sameFile(as other: Stamp) -> Bool {
            device == other.device && inode == other.inode
        }
    }

    private static func stamp(_ fd: Int32, _ name: String = ".") throws -> Stamp {
        var s = stat()
        guard fstatat(fd, name, &s, AT_SYMLINK_NOFOLLOW_ANY) == 0 else { throw problem() }
        return try Stamp(s)
    }

    private struct Item: Equatable {
        let path: String
        let info: Stamp
    }

    private static func tree(_ fd: Int32, _ prefix: String = "", depth: Int = 0) throws -> [Item] {
        guard depth < 64 else { throw Failure.unsafe }
        var items = [Item]()
        for name in try names(fd) {
            let path = prefix + name
            let info = try stamp(fd, name)
            items.append(Item(path: path, info: info))
            if info.directory {
                let child = try directory(fd, name)
                defer { close(child) }
                items += try tree(child, path + "/", depth: depth + 1)
            }
        }
        return items
    }

    private static func size(_ items: [Item]) throws -> Int64 {
        try items.reduce(0) { n, item in
            guard n <= Int64.max - item.info.bytes else { throw Failure.full }
            return n + item.info.bytes
        }
    }

    private static func checkSpace(_ fd: Int32, _ bytes: Int64, _ reserve: Int64) throws {
        var fs = statfs()
        guard fstatfs(fd, &fs) == 0 else { throw problem() }
        let (available, overflow) = UInt64(fs.f_bavail).multipliedReportingOverflow(by: UInt64(fs.f_bsize))
        guard !overflow, available >= UInt64(bytes) + UInt64(reserve) else { throw Failure.full }
    }

    private static func openFile(_ parent: Int32, _ item: Item) throws -> Int32 {
        let fd = openat(parent, item.path, readFlags)
        guard fd >= 0 else { throw problem() }
        var info = stat()
        guard fstat(fd, &info) == 0, (try? Stamp(info)) == item.info else {
            close(fd)
            throw Failure.changed
        }
        return fd
    }

    private static func copyItem(_ item: Item, _ src: Int32, _ dst: Int32) throws -> Stamp {
        let parts = item.path.split(separator: "/")
        let name = String(parts.last!)
        let parent = try directory(dst, parts.count == 1 ? "." : parts.dropLast().joined(separator: "/"))
        defer { close(parent) }
        if item.info.directory {
            guard mkdirat(parent, name, 0o700) == 0 else { throw problem() }
            return try stamp(parent, name)
        }
        let input = try openFile(src, item)
        defer { close(input) }
        let output: Int32
        if fclonefileat(input, parent, name, UInt32(CLONE_NOOWNERCOPY)) == 0 {
            output = openat(parent, name, readFlags)
            guard output >= 0 else { throw problem() }
        } else {
            guard [EXDEV, ENOTSUP, ENOSYS, EINVAL].contains(errno) else { throw problem() }
            output = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW_ANY, 0o600)
            guard output >= 0 else { throw problem() }
            if fcopyfile(input, output, nil, copyfile_flags_t(COPYFILE_DATA)) != 0 {
                let failure = problem()
                close(output)
                throw failure
            }
        }
        defer { close(output) }
        var s = stat()
        guard fstat(output, &s) == 0, s.st_uid == geteuid(), s.st_nlink == 1,
              (s.st_mode & S_IFMT) == S_IFREG, s.st_size == item.info.bytes else { throw Failure.changed }
        guard fchmod(output, 0o600) == 0 else { throw problem() }
        guard fstat(output, &s) == 0 else { throw problem() }
        return try Stamp(s)
    }

    private static func validate(_ url: URL) throws {
        guard url.isFileURL, (url.host ?? "").isEmpty, url.path.hasPrefix("/"), url.path != "/",
              !url.path.contains("\0"), !url.pathComponents.contains(".."), !url.pathComponents.contains(".")
        else { throw Failure.unsafe }
    }

    // macOS 26's SDK does not expose removefileat. Remove only the private staging
    // directory that this invocation created, without resolving paths outside it.
    private static func discard(_ fd: Int32, depth: Int = 0) {
        guard depth <= 66, let entries = try? names(fd) else { return }
        for name in entries {
            if unlinkat(fd, name, 0) == 0 { continue }
            guard let sub = try? directory(fd, name) else { continue }
            defer { close(sub) }
            discard(sub, depth: depth + 1)
            _ = unlinkat(fd, name, AT_REMOVEDIR)
        }
    }

    // Compare filesystem identities as well as paths. macOS can expose the same
    // directories through different paths, including via the system data volume.
    private static func contains(_ ancestor: Stamp, directoryFD: Int32) throws -> Bool {
        var fd = try directory(directoryFD, ".")
        defer { close(fd) }
        while true {
            let current = try stamp(fd)
            if current.sameFile(as: ancestor) { return true }
            let parent = try stamp(fd, "..")
            if current.sameFile(as: parent) { return false }
            let next = try directory(fd, "..")
            close(fd)
            fd = next
        }
    }

    // Imports can have meshes or point clouds without a scans directory or an EPJ.
    // Check the two project files directly and never follow paths from the metadata.
    private static func projectItems(_ src: Int32) throws -> [Item] {
        let metadata: Item
        do {
            guard try stamp(src, "project.bspr").bytes > 0 else { throw Failure.invalidProject }
            metadata = Item(path: "project.json", info: try stamp(src, "project.json"))
        } catch Failure.changed {
            throw Failure.invalidProject
        }
        // Bound the amount of memory used to parse an externally selected backup.
        guard (1...64 * 1024 * 1024).contains(metadata.info.bytes) else { throw Failure.invalidProject }
        let handle = FileHandle(fileDescriptor: try openFile(src, metadata), closeOnDealloc: true)
        defer { try? handle.close() }
        guard let data = try handle.read(upToCount: Int(metadata.info.bytes)),
              data.count == metadata.info.bytes,
              (try? JSONSerialization.jsonObject(with: data)) is [String: Any] else {
            throw Failure.invalidProject
        }
        let items = try tree(src)
        guard items.contains(metadata),
              items.contains(where: { $0.path == "project.bspr" && $0.info.bytes > 0 }) else {
            throw Failure.changed
        }
        return items
    }

    static func copy(project: URL, to destination: Destination, reserve: Int64 = 5_000_000_000,
                     progress: ((Int64) throws -> Void)? = nil) throws -> URL {
        try validate(project)
        try validateName(project.lastPathComponent)
        guard reserve >= 0 else { throw Failure.unsafe }
        let src: Int32
        do { src = try directory(AT_FDCWD, project.path) }
        catch Failure.changed { throw Failure.invalidProject }
        defer { close(src) }
        let sourceID = try stamp(src)
        let items = try projectItems(src)

        let dest: Int32
        let destinationURL: URL
        let final: String
        let subfolder: String?
        switch destination {
        case .backup(let support):
            try validate(support)
            let supportFD = try directory(AT_FDCWD, support.path)
            defer { close(supportFD) }
            guard try !contains(sourceID, directoryFD: supportFD) else { throw Failure.unsafe }
            guard mkdirat(supportFD, folderName, 0o700) == 0 || errno == EEXIST else { throw problem() }
            dest = try directory(supportFD, folderName)
            destinationURL = root(in: support)
            let formatter = DateFormatter()
            formatter.locale = Locale(identifier: "en_US_POSIX")
            formatter.timeZone = TimeZone(secondsFromGMT: 0)
            formatter.dateFormat = "yyyyMMdd-HHmmss-SSS"
            final = formatter.string(from: Date()) + "-" + UUID().uuidString
            subfolder = project.lastPathComponent
        case .workingCopy(let exports):
            try validate(exports)
            do { dest = try directory(AT_FDCWD, exports.path) }
            catch Failure.changed { throw Failure.missingExports }
            destinationURL = exports
            final = "S1-Work-" + UUID().uuidString
            subfolder = nil
        }
        defer { close(dest) }
        if case .backup = destination {
            var rootInfo = stat()
            guard fstat(dest, &rootInfo) == 0, rootInfo.st_uid == geteuid(),
                  rootInfo.st_mode & 0o077 == 0 else { throw Failure.unsafe }
        }
        let destID = try stamp(dest)
        guard try !contains(sourceID, directoryFD: dest), try !contains(destID, directoryFD: src) else {
            throw Failure.unsafe
        }
        guard flock(dest, LOCK_EX | LOCK_NB) == 0 else { throw Failure.busy }
        try publish(items, from: src, to: dest, as: final, subfolder: subfolder,
                    total: try size(items), reserve: reserve, progress: progress) {
            guard try stamp(AT_FDCWD, destinationURL.path).sameFile(as: destID),
                  try stamp(AT_FDCWD, project.path) == sourceID,
                  try tree(src) == items else { throw Failure.changed }
        }
        let result = destinationURL.appendingPathComponent(final, isDirectory: true)
        if let subfolder { return result.appendingPathComponent(subfolder, isDirectory: true) }
        return result
    }

    // Snapshots retain the project folder under a timestamp. Working copies
    // expose project.bspr directly inside a uniquely named directory on D:.
    private static func publish(_ items: [Item], from src: Int32, to dest: Int32, as final: String,
                                subfolder: String?, total: Int64, reserve: Int64,
                                progress: ((Int64) throws -> Void)?, recheck: () throws -> Void) throws {
        try checkSpace(dest, total, reserve)
        let staging = ".partial-" + UUID().uuidString
        guard mkdirat(dest, staging, 0o700) == 0 else { throw problem() }
        var published = false
        var temp: Int32 = -1
        defer {
            if !published {
                if temp >= 0 { discard(temp) }
                _ = unlinkat(dest, staging, AT_REMOVEDIR)
            }
            if temp >= 0 { close(temp) }
        }
        temp = try directory(dest, staging)
        if let subfolder {
            guard mkdirat(temp, subfolder, 0o700) == 0 else { throw problem() }
        }
        let copy = try directory(temp, subfolder ?? ".")
        defer { close(copy) }
        var done: Int64 = 0
        var staged = [Stamp]()
        for item in items {
            staged.append(try copyItem(item, src, copy))
            if !item.info.directory {
                done += item.info.bytes
                try progress?(done)
                try checkSpace(dest, total - done, reserve)
            }
        }

        // Creating children changes directory times. Compare their identities and
        // the full stamps of regular files before publishing the staged tree.
        let current = try tree(copy)
        guard current.count == items.count else { throw Failure.changed }
        for index in items.indices {
            let info = current[index].info
            guard current[index].path == items[index].path,
                  info.directory ? info.sameFile(as: staged[index]) : info == staged[index] else {
                throw Failure.changed
            }
        }
        try recheck()
        guard try stamp(dest, staging) == stamp(temp), try stamp(temp, subfolder ?? ".") == stamp(copy) else {
            throw Failure.unsafe
        }
        guard renameatx_np(dest, staging, dest, final, UInt32(RENAME_EXCL)) == 0 else { throw problem() }
        published = true
    }
}
