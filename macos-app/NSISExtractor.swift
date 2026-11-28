import CryptoKit
import Foundation
import zlib

enum NSISExtractorError: LocalizedError {
    case installerNotFound(String)
    case sha256Mismatch(expected: String, actual: String)
    case signatureNotFound
    case malformedHeader(String)
    case decompressionFailed(Int32)
    case unsafePath(String)

    var errorDescription: String? {
        switch self {
        case .installerNotFound(let path):
            return "Installer not found at \(path)"
        case .sha256Mismatch(let expected, let actual):
            return "SHA-256 mismatch: expected \(expected), got \(actual)"
        case .signatureNotFound:
            return "NullsoftInst NSIS header signature not found in installer."
        case .malformedHeader(let detail):
            return "Malformed NSIS header: \(detail)"
        case .decompressionFailed(let code):
            return "zlib raw inflate failed with status code \(code)."
        case .unsafePath(let path):
            return "Unsafe extraction path rejected: \(path)"
        }
    }
}

struct NSISExtractionResult: Sendable {
    let extractedFiles: Int
    let skippedFiles: Int
    let extractedBytes: UInt64
    let destinationDir: URL
}

struct NSISExtractionProgress: Sendable {
    let fraction: Double
    let extractedFiles: Int
    let totalExtractCandidates: Int
    let extractedBytes: UInt64
    let currentFile: String
}

/// Pure native arm64 NSIS 3.x extractor matching `tools/extract_bambuscan_nsis.py` 1:1.
enum NSISExtractor {
    static let expectedSHA256 = "fb4f9f0d15bfd5a819b118d2b567a25596da520d1fab309056dcfa9e2f7c0013"

    private static let nsisVarBase: UInt16 = 0x8080
    private static let varInstDir = 21
    private static let varOutDir = 22
    private static let varPluginsDir = 26

    private static let skipPrefixes = [
        "$PLUGINSDIR",
        "$INSTDIR/TempFile",
        "$INSTDIR/Drivers",
    ]

    static func sha256File(
        at url: URL,
        progress: ((Double) -> Void)? = nil
    ) throws -> String {
        guard FileManager.default.fileExists(atPath: url.path) else {
            throw NSISExtractorError.installerNotFound(url.path)
        }
        let attrs = try FileManager.default.attributesOfItem(atPath: url.path)
        let totalSize = (attrs[.size] as? NSNumber)?.uint64Value ?? 0

        let handle = try FileHandle(forReadingFrom: url)
        defer { try? handle.close() }

        var hasher = SHA256()
        let chunkSize = 4 * 1024 * 1024
        var processed: UInt64 = 0

        while true {
            let chunk = try handle.read(upToCount: chunkSize) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
            processed += UInt64(chunk.count)
            if totalSize > 0 {
                progress?(min(1.0, Double(processed) / Double(totalSize)))
            }
        }
        let digest = hasher.finalize()
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    static func extractInstaller(
        at installerURL: URL,
        to destDir: URL,
        verifySHA256: Bool = true,
        includeFirmware: Bool = false,
        firmwareDestDir: URL? = nil,
        progress: ((NSISExtractionProgress) -> Void)? = nil
    ) throws -> NSISExtractionResult {
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: installerURL.path, isDirectory: &isDir), !isDir.boolValue else {
            throw NSISExtractorError.installerNotFound(installerURL.path)
        }

        if verifySHA256 {
            let actual = try sha256File(at: installerURL)
            if actual.lowercased() != expectedSHA256 {
                throw NSISExtractorError.sha256Mismatch(expected: expectedSHA256, actual: actual)
            }
        }

        try fm.createDirectory(at: destDir, withIntermediateDirectories: true)
        let resolvedDestRoot = destDir.standardizedFileURL.resolvingSymlinksInPath()

        let handle = try FileHandle(forReadingFrom: installerURL)
        defer { try? handle.close() }

        guard let head = try handle.read(upToCount: 2 * 1024 * 1024), !head.isEmpty else {
            throw NSISExtractorError.signatureNotFound
        }

        let signature = Data([0xEF, 0xBE, 0xAD, 0xDE]) + Data("NullsoftInst".utf8)
        guard let sigRange = head.range(of: signature), sigRange.lowerBound >= 4 else {
            throw NSISExtractorError.signatureNotFound
        }

        let fhPos = sigRange.lowerBound - 4
        let blockPos = fhPos + 28
        guard blockPos + 4 <= head.count else {
            throw NSISExtractorError.malformedHeader("Truncated block length header")
        }

        let compLenRaw = readUInt32LE(head, at: blockPos)
        let isComp = (compLenRaw & 0x8000_0000) != 0
        let compLen = Int(compLenRaw & 0x7FFF_FFFF)

        let hdrOffset = UInt64(blockPos + 4)
        try handle.seek(toOffset: hdrOffset)
        guard let hdrRaw = try handle.read(upToCount: compLen), hdrRaw.count == compLen else {
            throw NSISExtractorError.malformedHeader("Truncated NSIS header payload")
        }

        let hdr = isComp ? try rawInflate(hdrRaw) : hdrRaw
        let dataBase = hdrOffset + UInt64(compLen)

        guard hdr.count >= 4 + 8 * 8 else {
            throw NSISExtractorError.malformedHeader("Header smaller than 8-block table")
        }

        var blocks: [(offset: UInt32, count: UInt32)] = []
        blocks.reserveCapacity(8)
        for i in 0..<8 {
            let base = 4 + i * 8
            blocks.append((readUInt32LE(hdr, at: base), readUInt32LE(hdr, at: base + 4)))
        }

        let entriesOff = Int(blocks[2].offset)
        let entriesNum = Int(blocks[2].count)
        let strOff = Int(blocks[3].offset)

        guard entriesOff >= 0, entriesOff + entriesNum * 28 <= hdr.count else {
            throw NSISExtractorError.malformedHeader("Entries table out of bounds")
        }

        var totalExtractCandidates = 0
        for i in 0..<entriesNum {
            let which = readInt32LE(hdr, at: entriesOff + i * 28)
            if which == 20 {
                totalExtractCandidates += 1
            }
        }

        var nsisVars: [Int: String] = [
            varInstDir: "$INSTDIR",
            varOutDir: "$INSTDIR",
            varPluginsDir: "$PLUGINSDIR",
        ]

        var extracted = 0
        var skipped = 0
        var totalBytes: UInt64 = 0
        var seenExtractEntries = 0

        for i in 0..<entriesNum {
            let base = entriesOff + i * 28
            let which = readInt32LE(hdr, at: base)
            let p0 = readInt32LE(hdr, at: base + 4)
            let p1 = readInt32LE(hdr, at: base + 8)
            let p2 = readInt32LE(hdr, at: base + 12)

            if which == 11 {
                // EW_CREATEDIR / SetOutPath
                let newDir = normalizeNsisPath(decodeNsisString(hdr: hdr, strOff: strOff, idx: p0, nsisVars: nsisVars))
                if p1 != 0 {
                    nsisVars[varOutDir] = newDir
                }
            } else if which == 25 {
                // EW_ASSIGNVAR
                if p0 >= 0 {
                    nsisVars[Int(p0)] = normalizeNsisPath(decodeNsisString(hdr: hdr, strOff: strOff, idx: p1, nsisVars: nsisVars))
                }
            } else if which == 20 {
                // EW_EXTRACTFILE
                seenExtractEntries += 1
                let fname = decodeNsisString(hdr: hdr, strOff: strOff, idx: p1, nsisVars: nsisVars)
                    .replacingOccurrences(of: "\\", with: "/")
                let curDir = (nsisVars[varOutDir] ?? "$INSTDIR")
                    .replacingOccurrences(of: "\\", with: "/")

                if fname.hasPrefix("$PLUGINSDIR") || skipPrefixes.contains(where: { curDir.hasPrefix($0) }) {
                    skipped += 1
                    continue
                }

                let target: URL
                let resolvedAllowedRoot: URL
                if curDir == "$INSTDIR/Bambu Scan" || curDir.hasPrefix("$INSTDIR/Bambu Scan/") {
                    let relDir = stripLeadingSlashes(String(curDir.dropFirst("$INSTDIR/Bambu Scan".count)))
                    target = try safeAppendRelative(base: destDir, relDir: relDir, fileName: fname)
                    resolvedAllowedRoot = resolvedDestRoot
                } else if includeFirmware && (curDir == "$COMMONAPPDATA/BambuScan" || curDir.hasPrefix("$COMMONAPPDATA/BambuScan/")) {
                    let relDir = stripLeadingSlashes(String(curDir.dropFirst("$COMMONAPPDATA/BambuScan".count)))
                    let fwRoot = firmwareDestDir ?? destDir.appendingPathComponent("ProgramData_BambuScan", isDirectory: true)
                    try fm.createDirectory(at: fwRoot, withIntermediateDirectories: true)
                    target = try safeAppendRelative(base: fwRoot, relDir: relDir, fileName: fname)
                    resolvedAllowedRoot = fwRoot.standardizedFileURL.resolvingSymlinksInPath()
                } else {
                    skipped += 1
                    continue
                }

                let resolvedTarget = target.standardizedFileURL.resolvingSymlinksInPath()
                let rootPrefix = resolvedAllowedRoot.path.hasSuffix("/") ? resolvedAllowedRoot.path : resolvedAllowedRoot.path + "/"
                guard resolvedTarget.path.hasPrefix(rootPrefix) else {
                    throw NSISExtractorError.unsafePath(target.path)
                }

                let relDataOffset = UInt64(UInt32(bitPattern: p2))
                try handle.seek(toOffset: dataBase + relDataOffset)
                guard let lenData = try handle.read(upToCount: 4), lenData.count == 4 else {
                    throw NSISExtractorError.malformedHeader("Truncated data block length at \(relDataOffset)")
                }
                let rawLen = readUInt32LE(lenData, at: 0)
                let blkComp = (rawLen & 0x8000_0000) != 0
                let blkLen = Int(rawLen & 0x7FFF_FFFF)

                let payload: Data
                if blkLen == 0 {
                    payload = Data()
                } else {
                    guard let chunk = try handle.read(upToCount: blkLen), chunk.count == blkLen else {
                        throw NSISExtractorError.malformedHeader("Truncated data block payload (\(blkLen) bytes)")
                    }
                    payload = chunk
                }

                let data = blkComp ? try rawInflate(payload) : payload
                try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true)
                try data.write(to: target, options: .atomic)

                extracted += 1
                totalBytes += UInt64(data.count)

                if let progress {
                    let frac = totalExtractCandidates > 0 ? Double(seenExtractEntries) / Double(totalExtractCandidates) : 1.0
                    progress(
                        NSISExtractionProgress(
                            fraction: min(1.0, frac),
                            extractedFiles: extracted,
                            totalExtractCandidates: totalExtractCandidates,
                            extractedBytes: totalBytes,
                            currentFile: fname
                        )
                    )
                }
            }
        }

        return NSISExtractionResult(
            extractedFiles: extracted,
            skippedFiles: skipped,
            extractedBytes: totalBytes,
            destinationDir: destDir
        )
    }

    private static func decodeNsisString(
        hdr: Data,
        strOff: Int,
        idx: Int32,
        nsisVars: [Int: String]
    ) -> String {
        if idx < 0 { return "" }
        var pos = strOff + Int(idx) * 2
        if pos >= hdr.count { return "" }

        var out = ""
        var utf16Units: [UInt16] = []
        var tokenCount = 0

        func flushUTF16() {
            if !utf16Units.isEmpty {
                out.append(String(decoding: utf16Units, as: UTF16.self))
                utf16Units.removeAll(keepingCapacity: true)
            }
        }

        while pos + 1 < hdr.count && tokenCount < 1024 {
            let ch = readUInt16LE(hdr, at: pos)
            pos += 2
            if ch == 0 {
                break
            }
            if ch == 1 || ch == 2 || ch == 3 || ch == 4 {
                flushUTF16()
                let c2: UInt16
                if pos + 1 < hdr.count {
                    c2 = readUInt16LE(hdr, at: pos)
                } else {
                    c2 = 0
                }
                pos += 2
                if ch == 3 && c2 >= nsisVarBase {
                    let vIdx = Int(c2 - nsisVarBase)
                    out.append(nsisVars[vIdx] ?? "${VAR:\(vIdx)}")
                } else if ch == 2 && c2 == 8986 {
                    out.append("$COMMONAPPDATA")
                } else {
                    out.append("${\(ch):\(c2)}")
                }
                tokenCount += 1
            } else {
                utf16Units.append(ch)
                tokenCount += 1
            }
        }
        flushUTF16()
        return out
    }

    private static func rawInflate(_ compressed: Data) throws -> Data {
        if compressed.isEmpty { return Data() }

        var strm = z_stream()
        let initRc = inflateInit2_(&strm, -MAX_WBITS, zlibVersion(), Int32(MemoryLayout<z_stream>.size))
        guard initRc == Z_OK else {
            throw NSISExtractorError.decompressionFailed(initRc)
        }
        defer { inflateEnd(&strm) }

        var output = Data()
        let chunkSize = 256 * 1024
        var scratch = [UInt8](repeating: 0, count: chunkSize)

        try compressed.withUnsafeBytes { rawBuf in
            guard let basePtr = rawBuf.bindMemory(to: Bytef.self).baseAddress else { return }
            strm.next_in = UnsafeMutablePointer(mutating: basePtr)
            strm.avail_in = uInt(compressed.count)

            while true {
                let status: Int32 = scratch.withUnsafeMutableBufferPointer { outBuf in
                    strm.next_out = outBuf.baseAddress
                    strm.avail_out = uInt(chunkSize)
                    return inflate(&strm, Z_NO_FLUSH)
                }

                let produced = chunkSize - Int(strm.avail_out)
                if produced > 0 {
                    output.append(contentsOf: scratch[0..<produced])
                }

                if status == Z_STREAM_END {
                    break
                }
                if status != Z_OK {
                    throw NSISExtractorError.decompressionFailed(status)
                }
                if strm.avail_in == 0 && strm.avail_out > 0 {
                    // Wait for Z_STREAM_END; if no more input and output buffer wasn't filled, stream truncated.
                    throw NSISExtractorError.decompressionFailed(Z_DATA_ERROR)
                }
            }
        }

        return output
    }

    private static func safeAppendRelative(base: URL, relDir: String, fileName: String) throws -> URL {
        var components: [String] = []
        for raw in relDir.split(separator: "/") {
            let part = String(raw)
            if part.isEmpty || part == "." { continue }
            if part == ".." {
                throw NSISExtractorError.unsafePath("\(relDir)/\(fileName)")
            }
            components.append(part)
        }
        let cleanFileParts = fileName.split(separator: "/").map(String.init)
        if cleanFileParts.isEmpty {
            throw NSISExtractorError.unsafePath(fileName)
        }
        for part in cleanFileParts {
            if part.isEmpty || part == "." || part == ".." {
                throw NSISExtractorError.unsafePath("\(relDir)/\(fileName)")
            }
            components.append(part)
        }
        var url = base
        for c in components.dropLast() {
            url.appendPathComponent(c, isDirectory: true)
        }
        if let last = components.last {
            url.appendPathComponent(last, isDirectory: false)
        }
        return url
    }

    private static func normalizeNsisPath(_ value: String) -> String {
        var s = value.replacingOccurrences(of: "\\", with: "/")
        while s.hasSuffix("/") {
            s.removeLast()
        }
        return s
    }

    private static func stripLeadingSlashes(_ value: String) -> String {
        var s = value
        while s.hasPrefix("/") {
            s.removeFirst()
        }
        return s
    }

    private static func readUInt16LE(_ data: Data, at offset: Int) -> UInt16 {
        UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }

    private static func readUInt32LE(_ data: Data, at offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }

    private static func readInt32LE(_ data: Data, at offset: Int) -> Int32 {
        Int32(bitPattern: readUInt32LE(data, at: offset))
    }
}
