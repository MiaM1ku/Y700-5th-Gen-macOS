// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import CryptoKit
import Darwin
import Foundation

// Native macOS lossless bidirectional clipboard sync (zero third-party dependencies).
// Mirrors NSPasteboard.pasteboardItems (all UTI types + exact raw bytes) verbatim,
// with zero format conversion or re-encoding.
//
// Wire format over single bidirectional TCP connection (AES-256-GCM via CryptoKit):
//   Outer frame: [UInt32 BE sealedLen][AES.GCM.SealedBox.combined]
//   Plaintext (kind=3, raw pasteboard items):
//     [UInt8 kind=3][UInt32 BE itemCount]
//       per item: [UInt32 BE typeCount]
//         per type: [UInt16 BE typeNameLen][UTF-8 UTI][UInt32 BE dataLen][raw bytes]
//   Plaintext (kind=4, lossless local file copies e.g. from Finder):
//     [UInt8 kind=4][UInt32 BE fileCount]
//       per file: [UInt16 BE nameLen][UTF-8 filename][UInt32 BE dataLen][exact raw file bytes]

enum PayloadKind: UInt8 {
    case rawItems = 3
    case files = 4
}

struct Config {
    var mode: Mode
    var peerHost: String = ""
    var port: UInt16 = 24802
    var intervalMs: Int = 250
    var idleIntervalMs: Int = 2000
    var adaptivePoll: Bool = true
    var maxBackoffSec: Int = 30
    var fixedBackoff: Bool = false
    var pskPath: String = NSString(string: "~/.config/clip-bridge/psk").expandingTildeInPath
    var maxBytes: Int = 64 * 1024 * 1024
    var verbose: Bool = false
}

enum Mode: String {
    case server
    case client
}

struct RawPasteboardTypeEntry {
    let uti: String
    let data: Data
}

struct RawPasteboardItemEntry {
    let entries: [RawPasteboardTypeEntry]
}

// Skip only internal promise/drag types that cannot be serialized without a live source process.
func shouldSkipType(_ uti: String) -> Bool {
    if uti == "com.apple.is-remote-clipboard" { return true }
    if uti.hasPrefix("dyn.") { return true }
    return false
}

func appendUInt16BE(_ out: inout Data, _ v: UInt16) {
    var be = v.bigEndian
    out.append(Data(bytes: &be, count: 2))
}

func appendUInt32BE(_ out: inout Data, _ v: UInt32) {
    var be = v.bigEndian
    out.append(Data(bytes: &be, count: 4))
}

func readUInt16BE(_ data: Data, offset: inout Int) -> UInt16? {
    guard offset + 2 <= data.count else { return nil }
    let v = data.subdata(in: offset..<(offset + 2)).withUnsafeBytes {
        $0.load(as: UInt16.self).bigEndian
    }
    offset += 2
    return v
}

func readUInt32BE(_ data: Data, offset: inout Int) -> UInt32? {
    guard offset + 4 <= data.count else { return nil }
    let v = data.subdata(in: offset..<(offset + 4)).withUnsafeBytes {
        $0.load(as: UInt32.self).bigEndian
    }
    offset += 4
    return v
}

func encodeItems(_ items: [RawPasteboardItemEntry], maxBytes: Int) -> Data? {
    // Filter oversized UTI entries up front so declared wire counts always match encoded entries.
    var validItems: [[(Data, Data)]] = []
    validItems.reserveCapacity(items.count)
    for item in items {
        var validEntries: [(Data, Data)] = []
        validEntries.reserveCapacity(item.entries.count)
        for entry in item.entries {
            let utiData = Data(entry.uti.utf8)
            guard utiData.count <= Int(UInt16.max) else { continue }
            validEntries.append((utiData, entry.data))
        }
        if !validEntries.isEmpty {
            validItems.append(validEntries)
        }
    }
    guard !validItems.isEmpty else { return nil }
    var out = Data([PayloadKind.rawItems.rawValue])
    appendUInt32BE(&out, UInt32(validItems.count))
    for entries in validItems {
        appendUInt32BE(&out, UInt32(entries.count))
        for (utiData, data) in entries {
            guard out.count + 2 + utiData.count + 4 + data.count <= maxBytes else {
                return nil
            }
            appendUInt16BE(&out, UInt16(utiData.count))
            out.append(utiData)
            appendUInt32BE(&out, UInt32(data.count))
            out.append(data)
        }
    }
    return out
}

func decodeItems(_ payload: Data) -> [RawPasteboardItemEntry]? {
    guard payload.count >= 5, payload[0] == PayloadKind.rawItems.rawValue else { return nil }
    var offset = 1
    guard let itemCount = readUInt32BE(payload, offset: &offset), itemCount <= 1024 else { return nil }
    var items: [RawPasteboardItemEntry] = []
    items.reserveCapacity(Int(itemCount))
    for _ in 0..<itemCount {
        guard let typeCount = readUInt32BE(payload, offset: &offset), typeCount <= 1024 else { return nil }
        var entries: [RawPasteboardTypeEntry] = []
        entries.reserveCapacity(Int(typeCount))
        for _ in 0..<typeCount {
            guard let utiLen = readUInt16BE(payload, offset: &offset),
                  offset + Int(utiLen) <= payload.count else { return nil }
            let utiData = payload.subdata(in: offset..<(offset + Int(utiLen)))
            offset += Int(utiLen)
            guard let uti = String(data: utiData, encoding: .utf8) else { return nil }
            guard let dataLen = readUInt32BE(payload, offset: &offset),
                  offset + Int(dataLen) <= payload.count else { return nil }
            let raw = payload.subdata(in: offset..<(offset + Int(dataLen)))
            offset += Int(dataLen)
            entries.append(RawPasteboardTypeEntry(uti: uti, data: raw))
        }
        if !entries.isEmpty {
            items.append(RawPasteboardItemEntry(entries: entries))
        }
    }
    return items.isEmpty ? nil : items
}

struct RawFileEntry {
    let filename: String
    let data: Data
}

func encodeFiles(_ files: [RawFileEntry], maxBytes: Int) -> Data? {
    // Filter empty/oversized filenames before writing the file count header.
    var validFiles: [(Data, Data)] = []
    validFiles.reserveCapacity(files.count)
    for f in files {
        let nameData = Data(f.filename.utf8)
        guard !nameData.isEmpty, nameData.count <= Int(UInt16.max) else { continue }
        validFiles.append((nameData, f.data))
    }
    guard !validFiles.isEmpty else { return nil }
    var out = Data([PayloadKind.files.rawValue])
    appendUInt32BE(&out, UInt32(validFiles.count))
    for (nameData, data) in validFiles {
        guard out.count + 2 + nameData.count + 4 + data.count <= maxBytes else {
            return nil
        }
        appendUInt16BE(&out, UInt16(nameData.count))
        out.append(nameData)
        appendUInt32BE(&out, UInt32(data.count))
        out.append(data)
    }
    return out
}

func decodeFiles(_ payload: Data) -> [RawFileEntry]? {
    guard payload.count >= 5, payload[0] == PayloadKind.files.rawValue else { return nil }
    var offset = 1
    guard let fileCount = readUInt32BE(payload, offset: &offset), fileCount <= 256 else { return nil }
    var files: [RawFileEntry] = []
    files.reserveCapacity(Int(fileCount))
    for _ in 0..<fileCount {
        guard let nameLen = readUInt16BE(payload, offset: &offset),
              offset + Int(nameLen) <= payload.count else { return nil }
        let nameData = payload.subdata(in: offset..<(offset + Int(nameLen)))
        offset += Int(nameLen)
        guard let rawName = String(data: nameData, encoding: .utf8) else { return nil }
        let safeName = URL(fileURLWithPath: rawName).lastPathComponent
        guard !safeName.isEmpty, safeName != ".", safeName != ".." else { return nil }
        guard let dataLen = readUInt32BE(payload, offset: &offset),
              offset + Int(dataLen) <= payload.count else { return nil }
        let raw = payload.subdata(in: offset..<(offset + Int(dataLen)))
        offset += Int(dataLen)
        files.append(RawFileEntry(filename: safeName, data: raw))
    }
    return files.isEmpty ? nil : files
}

func summarizeFiles(_ files: [RawFileEntry]) -> String {
    let total = files.reduce(0) { $0 + $1.data.count }
    let names = files.prefix(4).map { "\($0.filename):\($0.data.count)" }.joined(separator: ",")
    let suffix = files.count > 4 ? ",..." : ""
    return "\(files.count)file [\(names)\(suffix)] total=\(total)B"
}

func resolveLocalFileURLs(from pb: NSPasteboard) -> [URL] {
    guard let urls = pb.readObjects(forClasses: [NSURL.self], options: [.urlReadingFileURLsOnly: true]) as? [URL] else {
        return []
    }
    let fm = FileManager.default
    var resolved: [URL] = []
    for u in urls {
        // Resolve macOS /.file/id=... file-reference URLs to real POSIX paths.
        let pathURL = (u as NSURL).filePathURL ?? u
        var isDir: ObjCBool = false
        if fm.fileExists(atPath: pathURL.path, isDirectory: &isDir), !isDir.boolValue {
            resolved.append(pathURL)
        }
    }
    return resolved
}

func incomingCacheDir() -> URL {
    let base = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first!
    let dir = base.appendingPathComponent("clip-bridge/incoming", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    return dir
}

func summarizeItems(_ items: [RawPasteboardItemEntry]) -> String {
    var parts: [String] = []
    var total = 0
    for item in items {
        for e in item.entries {
            total += e.data.count
            if parts.count < 6 {
                parts.append("\(e.uti):\(e.data.count)")
            }
        }
    }
    let suffix = items.flatMap(\.entries).count > 6 ? ",..." : ""
    return "\(items.count)item [\(parts.joined(separator: ","))\(suffix)] total=\(total)B"
}

func parseArgs() -> Config {
    let args = CommandLine.arguments
    var mode: Mode? = nil
    var peerHost = ""
    var port: UInt16 = 24802
    var intervalMs = 250
    var idleIntervalMs = 2000
    var adaptivePoll = ProcessInfo.processInfo.environment["CLIP_BRIDGE_ADAPTIVE_POLL"] != "0"
    var maxBackoffSec = 30
    if let envMax = ProcessInfo.processInfo.environment["CLIP_BRIDGE_MAX_BACKOFF_SEC"],
       let v = Int(envMax), v >= 1, v <= 300 {
        maxBackoffSec = v
    }
    var fixedBackoff = ProcessInfo.processInfo.environment["CLIP_BRIDGE_FIXED_BACKOFF"] == "1"
    var pskPath = NSString(string: "~/.config/clip-bridge/psk").expandingTildeInPath
    var verbose = false

    var i = 1
    while i < args.count {
        switch args[i] {
        case "--mode":
            if i + 1 < args.count { mode = Mode(rawValue: args[i + 1]); i += 1 }
        case "--peer":
            if i + 1 < args.count { peerHost = args[i + 1]; i += 1 }
        case "--port":
            if i + 1 < args.count, let v = UInt16(args[i + 1]) { port = v; i += 1 }
        case "--interval":
            if i + 1 < args.count, let v = Int(args[i + 1]), v >= 50 { intervalMs = v; i += 1 }
        case "--idle-interval":
            if i + 1 < args.count, let v = Int(args[i + 1]), v >= 250 { idleIntervalMs = v; i += 1 }
        case "--no-adaptive-poll":
            adaptivePoll = false
        case "--max-backoff":
            if i + 1 < args.count, let v = Int(args[i + 1]), v >= 1, v <= 300 { maxBackoffSec = v; i += 1 }
        case "--fixed-backoff":
            fixedBackoff = true
        case "--psk-file":
            if i + 1 < args.count { pskPath = NSString(string: args[i + 1]).expandingTildeInPath; i += 1 }
        case "--verbose":
            verbose = true
        case "--help", "-h":
            print("Usage: clip_bridge --mode server|client [--peer <ip>] [--port 24802] [--interval 250] [--idle-interval 2000] [--no-adaptive-poll] [--max-backoff 30] [--fixed-backoff] [--psk-file <path>] [--verbose]")
            exit(0)
        default:
            fputs("Unknown arg: \(args[i])\n", stderr)
            exit(2)
        }
        i += 1
    }

    guard let m = mode else {
        fputs("Error: --mode server|client is required\n", stderr)
        exit(2)
    }
    if m == .client && peerHost.isEmpty {
        fputs("Error: --peer <ip> is required in client mode\n", stderr)
        exit(2)
    }
    if idleIntervalMs < intervalMs {
        idleIntervalMs = intervalMs
    }
    return Config(
        mode: m,
        peerHost: peerHost,
        port: port,
        intervalMs: intervalMs,
        idleIntervalMs: idleIntervalMs,
        adaptivePoll: adaptivePoll,
        maxBackoffSec: maxBackoffSec,
        fixedBackoff: fixedBackoff,
        pskPath: pskPath,
        verbose: verbose
    )
}

func loadKey(from path: String) -> SymmetricKey {
    guard let raw = try? String(contentsOfFile: path, encoding: .utf8) else {
        fputs("Error: cannot read PSK file at \(path)\n", stderr)
        exit(2)
    }
    let hex = raw.trimmingCharacters(in: .whitespacesAndNewlines)
    guard hex.count == 64 else {
        fputs("Error: PSK must be 64 hex chars (32 bytes)\n", stderr)
        exit(2)
    }
    var bytes = [UInt8]()
    bytes.reserveCapacity(32)
    var idx = hex.startIndex
    for _ in 0..<32 {
        let next = hex.index(idx, offsetBy: 2)
        guard let b = UInt8(hex[idx..<next], radix: 16) else {
            fputs("Error: invalid hex in PSK file\n", stderr)
            exit(2)
        }
        bytes.append(b)
        idx = next
    }
    return SymmetricKey(data: Data(bytes))
}

func sha256Hex(_ data: Data) -> String {
    let digest = SHA256.hash(data: data)
    return digest.map { String(format: "%02x", $0) }.joined()
}

let logLock = NSLock()
let logFormatter = ISO8601DateFormatter()

func logMsg(_ msg: String) {
    logLock.lock()
    let ts = logFormatter.string(from: Date())
    print("[\(ts)] \(msg)")
    fflush(stdout)
    logLock.unlock()
}

func configureSocket(_ fd: Int32) {
    var one: Int32 = 1
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, socklen_t(MemoryLayout<Int32>.size))
    var keepIdle: Int32 = 60
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &keepIdle, socklen_t(MemoryLayout<Int32>.size))
}

func writeAll(fd: Int32, data: Data) -> Bool {
    return data.withUnsafeBytes { rawBuf in
        guard let base = rawBuf.baseAddress else { return true }
        var sent = 0
        let total = data.count
        while sent < total {
            let n = Darwin.send(fd, base.advanced(by: sent), total - sent, 0)
            if n <= 0 {
                if n < 0 && errno == EINTR { continue }
                return false
            }
            sent += n
        }
        return true
    }
}

func readExact(fd: Int32, count: Int) -> Data? {
    var out = Data(count: count)
    let ok = out.withUnsafeMutableBytes { rawBuf -> Bool in
        guard let base = rawBuf.baseAddress else { return true }
        var got = 0
        while got < count {
            let n = Darwin.recv(fd, base.advanced(by: got), count - got, 0)
            if n <= 0 {
                if n < 0 && errno == EINTR { continue }
                return false
            }
            got += n
        }
        return true
    }
    return ok ? out : nil
}

func connectTCP(host: String, port: UInt16, timeoutSec: Int = 3) -> Int32 {
    let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
    guard fd >= 0 else { return -1 }

    configureSocket(fd)
    var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

    var addr = sockaddr_in()
    addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    addr.sin_family = sa_family_t(AF_INET)
    addr.sin_port = port.bigEndian
    guard inet_pton(AF_INET, host, &addr.sin_addr) == 1 else {
        Darwin.close(fd)
        return -1
    }

    let res = withUnsafePointer(to: &addr) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
        }
    }
    if res != 0 {
        let e = errno
        if e != ECONNREFUSED && e != ETIMEDOUT {
            fputs("connectTCP(\(host):\(port)) failed errno=\(e): \(String(cString: strerror(e)))\n", stderr)
            fflush(stderr)
        }
        Darwin.close(fd)
        return -1
    }
    return fd
}

func makeServerSocket(port: UInt16) -> Int32 {
    let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
    guard fd >= 0 else { return -1 }
    var yes: Int32 = 1
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))

    var addr = sockaddr_in()
    addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    addr.sin_family = sa_family_t(AF_INET)
    addr.sin_port = port.bigEndian
    addr.sin_addr = in_addr(s_addr: INADDR_ANY)

    let bindRes = withUnsafePointer(to: &addr) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
        }
    }
    guard bindRes == 0, Darwin.listen(fd, 4) == 0 else {
        Darwin.close(fd)
        return -1
    }
    return fd
}

final class ClipBridge {
    let config: Config
    let key: SymmetricKey
    let pb = NSPasteboard.general
    let connLock = NSLock()
    let sendQueue = DispatchQueue(label: "clipbridge.send")

    var activeFd: Int32 = -1
    var lastChangeCount: Int
    var lastHash: String = ""
    var timer: DispatchSourceTimer?
    var currentPollMs: Int = 0
    var lastActivityNs: UInt64 = DispatchTime.now().uptimeNanoseconds
    var peerConnected: Bool = false
    var sigIntSrc: DispatchSourceSignal?
    var sigTermSrc: DispatchSourceSignal?

    init(config: Config, key: SymmetricKey) {
        self.config = config
        self.key = key
        self.lastChangeCount = pb.changeCount
    }

    func desiredPollIntervalMs() -> (interval: Int, leeway: Int) {
        if !config.adaptivePoll {
            return (config.intervalMs, 50)
        }
        if !peerConnected {
            return (config.idleIntervalMs, min(500, config.idleIntervalMs / 4))
        }
        let nowNs = DispatchTime.now().uptimeNanoseconds
        let idleNs: UInt64 = 15_000_000_000
        if nowNs >= lastActivityNs && (nowNs - lastActivityNs) >= idleNs {
            let gentle = min(max(config.intervalMs * 4, 1000), config.idleIntervalMs)
            return (gentle, min(250, gentle / 4))
        }
        return (config.intervalMs, min(25, config.intervalMs / 4))
    }

    func updatePollCadenceOnMain() {
        let (wantMs, wantLeeway) = desiredPollIntervalMs()
        if wantMs == currentPollMs { return }
        currentPollMs = wantMs
        timer?.schedule(deadline: .now() + .milliseconds(wantMs),
                        repeating: .milliseconds(wantMs),
                        leeway: .milliseconds(wantLeeway))
        if config.verbose {
            logMsg("POLL cadence -> \(wantMs)ms (connected=\(peerConnected ? 1 : 0))")
        }
    }

    func notePeerState(connected: Bool) {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            self.peerConnected = connected
            if connected {
                self.lastActivityNs = DispatchTime.now().uptimeNanoseconds
            }
            self.updatePollCadenceOnMain()
        }
    }

    func shutdownActiveSocket() {
        connLock.lock()
        let fd = activeFd
        activeFd = -1
        if fd >= 0 {
            Darwin.shutdown(fd, SHUT_RDWR)
        }
        connLock.unlock()
    }

    // readLoop(fd:) is the sole owner of Darwin.close(fd). Replacement/error paths only call
    // Darwin.shutdown() while holding connLock so an FD is never double-closed or closed after reuse.
    func setActiveFd(_ fd: Int32) {
        connLock.lock()
        let old = activeFd
        activeFd = fd
        if old >= 0 && old != fd {
            Darwin.shutdown(old, SHUT_RDWR)
        }
        connLock.unlock()
    }

    func clearActiveFdIfMatch(_ fd: Int32) {
        connLock.lock()
        if activeFd == fd {
            activeFd = -1
        }
        connLock.unlock()
        Darwin.close(fd)
    }

    func extractRawPayload() -> (Data, String)? {
        // 1. Finder-style local file copy (public.file-url): transfer exact raw file bytes
        //    so the receiver gets a real local file in its original format (e.g. aaa.jpeg).
        let fileURLs = resolveLocalFileURLs(from: pb)
        if !fileURLs.isEmpty {
            let fm = FileManager.default
            var entries: [RawFileEntry] = []
            var total = 0
            var withinLimit = true
            for url in fileURLs {
                if let attrs = try? fm.attributesOfItem(atPath: url.path),
                   let size = attrs[.size] as? Int {
                    if total + size > config.maxBytes { withinLimit = false; break }
                    total += size
                }
                guard let data = try? Data(contentsOf: url, options: .mappedIfSafe),
                      !data.isEmpty else {
                    withinLimit = false; break
                }
                entries.append(RawFileEntry(filename: url.lastPathComponent, data: data))
            }
            if withinLimit, let encoded = encodeFiles(entries, maxBytes: config.maxBytes) {
                return (encoded, summarizeFiles(entries))
            }
        }

        // 2. General lossless pasteboard mirror (text, HTML, RTF, PNG, TIFF, JPEG, etc.).
        guard let pbItems = pb.pasteboardItems, !pbItems.isEmpty else { return nil }
        var rawItems: [RawPasteboardItemEntry] = []
        for item in pbItems {
            var entries: [RawPasteboardTypeEntry] = []
            for type in item.types {
                let uti = type.rawValue
                if shouldSkipType(uti) { continue }
                guard let data = item.data(forType: type), !data.isEmpty else { continue }
                entries.append(RawPasteboardTypeEntry(uti: uti, data: data))
            }
            if !entries.isEmpty {
                rawItems.append(RawPasteboardItemEntry(entries: entries))
            }
        }
        guard let encoded = encodeItems(rawItems, maxBytes: config.maxBytes) else {
            return nil
        }
        return (encoded, summarizeItems(rawItems))
    }

    func applyRawPayload(_ payload: Data) {
        guard let first = payload.first, let kind = PayloadKind(rawValue: first) else { return }
        let h = sha256Hex(payload)

        if kind == .files {
            guard let files = decodeFiles(payload) else {
                if config.verbose { logMsg("RECV failed to decode files (\(payload.count)B)") }
                return
            }
            let dir = incomingCacheDir()
            var urls: [NSURL] = []
            for f in files {
                let dest = dir.appendingPathComponent(f.filename)
                do {
                    try f.data.write(to: dest, options: .atomic)
                    urls.append(dest as NSURL)
                } catch {
                    logMsg("RECV file write failed: \(f.filename): \(error.localizedDescription)")
                }
            }
            guard !urls.isEmpty else { return }
            let summary = summarizeFiles(files)
            DispatchQueue.main.async {
                if h == self.lastHash { return }
                self.pb.clearContents()
                if self.pb.writeObjects(urls) {
                    self.lastHash = h
                    self.lastChangeCount = self.pb.changeCount
                    self.lastActivityNs = DispatchTime.now().uptimeNanoseconds
                    self.updatePollCadenceOnMain()
                    logMsg("RECV \(summary)")
                } else {
                    logMsg("RECV writeObjects(file-url) failed for \(summary)")
                }
            }
            return
        }

        guard let rawItems = decodeItems(payload) else {
            if config.verbose { logMsg("RECV failed to decode raw items (\(payload.count)B)") }
            return
        }
        let summary = summarizeItems(rawItems)

        DispatchQueue.main.async {
            if h == self.lastHash { return }
            self.pb.clearContents()
            var objects: [NSPasteboardItem] = []
            objects.reserveCapacity(rawItems.count)
            for rawItem in rawItems {
                let pbItem = NSPasteboardItem()
                for entry in rawItem.entries {
                    pbItem.setData(entry.data, forType: NSPasteboard.PasteboardType(entry.uti))
                }
                objects.append(pbItem)
            }
            if self.pb.writeObjects(objects) {
                self.lastHash = h
                self.lastChangeCount = self.pb.changeCount
                self.lastActivityNs = DispatchTime.now().uptimeNanoseconds
                self.updatePollCadenceOnMain()
                logMsg("RECV \(summary)")
            } else {
                logMsg("RECV writeObjects failed for \(summary)")
            }
        }
    }

    func sendPayload(_ payload: Data, summary: String) {
        sendQueue.async {
            guard let sealed = try? AES.GCM.seal(payload, using: self.key),
                  let combined = sealed.combined else {
                logMsg("SEND encrypt error")
                return
            }
            var lenBE = UInt32(combined.count).bigEndian
            var packet = Data(bytes: &lenBE, count: 4)
            packet.append(combined)

            self.connLock.lock()
            let fd = self.activeFd
            guard fd >= 0 else {
                self.connLock.unlock()
                if self.config.verbose { logMsg("SEND skipped (no peer): \(summary)") }
                return
            }
            let ok = writeAll(fd: fd, data: packet)
            if !ok {
                Darwin.shutdown(fd, SHUT_RDWR)
                self.activeFd = -1
            }
            self.connLock.unlock()

            if ok {
                if self.config.verbose {
                    logMsg("SEND \(summary)")
                }
            } else {
                logMsg("SEND write failed (connection dropped)")
            }
        }
    }

    func readLoop(fd: Int32, label: String) {
        logMsg("CONNECTED \(label)")
        setActiveFd(fd)
        notePeerState(connected: true)
        while true {
            guard let lenData = readExact(fd: fd, count: 4) else { break }
            let msgLen = lenData.withUnsafeBytes { $0.load(as: UInt32.self).bigEndian }
            if msgLen < 33 || Int(msgLen) > config.maxBytes + 64 {
                if config.verbose { logMsg("RECV invalid frame length \(msgLen)") }
                break
            }
            guard let combined = readExact(fd: fd, count: Int(msgLen)) else { break }
            guard let box = try? AES.GCM.SealedBox(combined: combined),
                  let payload = try? AES.GCM.open(box, using: key) else {
                if config.verbose { logMsg("RECV decrypt/auth failed") }
                continue
            }
            applyRawPayload(payload)
        }
        logMsg("DISCONNECTED \(label)")
        clearActiveFdIfMatch(fd)
        connLock.lock()
        let stillConnected = (activeFd >= 0)
        connLock.unlock()
        notePeerState(connected: stillConnected)
    }

    func startServer() {
        let listenFd = makeServerSocket(port: config.port)
        guard listenFd >= 0 else {
            fputs("Error: failed to bind port \(config.port)\n", stderr)
            exit(1)
        }
        logMsg("SERVER listening on 0.0.0.0:\(config.port) (raw lossless, interval \(config.intervalMs)ms, adaptive=\(config.adaptivePoll ? 1 : 0), AES-256-GCM)")

        DispatchQueue.global(qos: .utility).async {
            while true {
                var clientAddr = sockaddr_in()
                var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
                let cfd = withUnsafeMutablePointer(to: &clientAddr) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                        Darwin.accept(listenFd, $0, &addrLen)
                    }
                }
                if cfd < 0 {
                    if errno == EINTR { continue }
                    usleep(100_000)
                    continue
                }

                configureSocket(cfd)

                var ipBuf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
                var addrCopy = clientAddr.sin_addr
                inet_ntop(AF_INET, &addrCopy, &ipBuf, socklen_t(INET_ADDRSTRLEN))
                let peerStr = String(cString: ipBuf) + ":\(UInt16(bigEndian: clientAddr.sin_port))"

                DispatchQueue.global(qos: .utility).async {
                    self.readLoop(fd: cfd, label: peerStr)
                }
            }
        }
    }

    func startClient() {
        logMsg("CLIENT connecting to \(config.peerHost):\(config.port) (raw lossless, interval \(config.intervalMs)ms, maxBackoff \(config.maxBackoffSec)s, adaptive=\(config.adaptivePoll ? 1 : 0), AES-256-GCM)")
        DispatchQueue.global(qos: .utility).async {
            var backoffSec = self.config.fixedBackoff ? 2 : 1
            while true {
                let startNs = DispatchTime.now().uptimeNanoseconds
                let fd = connectTCP(host: self.config.peerHost, port: self.config.port, timeoutSec: 3)
                if fd >= 0 {
                    self.readLoop(fd: fd, label: "\(self.config.peerHost):\(self.config.port)")
                    let livedNs = DispatchTime.now().uptimeNanoseconds &- startNs
                    if !self.config.fixedBackoff && livedNs >= 5_000_000_000 {
                        backoffSec = 1
                    }
                }
                if self.config.verbose {
                    logMsg("RECONNECT sleeping \(backoffSec)s before retry")
                }
                sleep(UInt32(backoffSec))
                if !self.config.fixedBackoff {
                    backoffSec = min(backoffSec * 2, self.config.maxBackoffSec)
                }
            }
        }
    }

    func startPolling() {
        let t = DispatchSource.makeTimerSource(queue: .main)
        self.timer = t
        t.setEventHandler { [weak self] in
            guard let self = self else { return }
            let cc = self.pb.changeCount
            if cc == self.lastChangeCount {
                self.updatePollCadenceOnMain()
                return
            }
            self.lastChangeCount = cc
            self.lastActivityNs = DispatchTime.now().uptimeNanoseconds
            self.updatePollCadenceOnMain()
            guard let (payload, summary) = self.extractRawPayload() else { return }
            let h = sha256Hex(payload)
            if h == self.lastHash { return }
            self.lastHash = h
            self.sendPayload(payload, summary: summary)
        }
        updatePollCadenceOnMain()
        t.resume()
    }

    func installSignalHandlers() {
        let handleExit: () -> Void = { [weak self] in
            logMsg("SHUTDOWN signal received")
            self?.shutdownActiveSocket()
            exit(0)
        }
        signal(SIGINT, SIG_IGN)
        signal(SIGTERM, SIG_IGN)
        let sInt = DispatchSource.makeSignalSource(signal: SIGINT, queue: .main)
        sInt.setEventHandler(handler: handleExit)
        sInt.resume()
        self.sigIntSrc = sInt
        let sTerm = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
        sTerm.setEventHandler(handler: handleExit)
        sTerm.resume()
        self.sigTermSrc = sTerm
    }

    func run() {
        installSignalHandlers()
        switch config.mode {
        case .server:
            startServer()
        case .client:
            startClient()
        }
        startPolling()
        RunLoop.main.run()
    }
}

signal(SIGPIPE, SIG_IGN)
let cfg = parseArgs()
let key = loadKey(from: cfg.pskPath)
let bridge = ClipBridge(config: cfg, key: key)
bridge.run()
