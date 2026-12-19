import AppKit
import Darwin
import Foundation
import Security
import ServiceManagement

/// Manages the embedded SMAppService LaunchDaemon used to inject HID events on the macOS Lock Screen.
@MainActor
enum PrivilegedDaemonService {
    static let plistName = "com.reddawn.tailremote.daemon.plist"
    nonisolated static let socketDirectory = "/var/run/tailremote"
    nonisolated static let socketPath = "/var/run/tailremote/input.sock"

    static var service: SMAppService {
        SMAppService.daemon(plistName: plistName)
    }

    static var isEnabled: Bool {
        service.status == .enabled
    }

    static func setEnabled(_ enabled: Bool) throws {
        if enabled {
            try service.register()
            if service.status == .requiresApproval {
                SMAppService.openSystemSettingsLoginItems()
            }
        } else {
            try service.unregister()
        }
    }
}

/// Lightweight client inside TailRemote.app that forwards input events to the root LaunchDaemon
/// when macOS SecureInput (Lock Screen / password fields) blocks non-root CGEventPost.
final class PrivilegedInputClient: @unchecked Sendable {
    static let shared = PrivilegedInputClient()
    private let lock = NSLock()
    private var fd: Int32 = -1

    private init() {}

    func forward(sessionID: String, display: CGDirectDisplayID, data: Data) -> Bool {
        if data.first != 0x7B {
            let b64 = data.base64EncodedString()
            let line = "{\"session\":\"\(sessionID)\",\"display\":\(display),\"payloadB64\":\"\(b64)\"}\n"
            return sendLine(line)
        }
        guard let payload = String(data: data, encoding: .utf8) else { return false }
        let line = "{\"session\":\"\(sessionID)\",\"display\":\(display),\"payload\":\(payload)}\n"
        return sendLine(line)
    }

    func release(sessionID: String) {
        let line = "{\"session\":\"\(sessionID)\",\"action\":\"release\"}\n"
        _ = sendLine(line, connectIfNeeded: false)
    }

    private func sendLine(_ line: String, connectIfNeeded: Bool = true) -> Bool {
        guard let bytes = line.data(using: .utf8) else { return false }
        return lock.withLock {
            if fd < 0 {
                guard connectIfNeeded, connectLocked() else { return false }
            }
            let sent = bytes.withUnsafeBytes { raw -> Int in
                guard let base = raw.baseAddress else { return -1 }
                return Darwin.send(fd, base, bytes.count, MSG_NOSIGNAL_COMPAT)
            }
            if sent == bytes.count { return true }
            closeConnectionLocked()
            guard connectIfNeeded, connectLocked() else { return false }
            let retry = bytes.withUnsafeBytes { raw -> Int in
                guard let base = raw.baseAddress else { return -1 }
                return Darwin.send(fd, base, bytes.count, MSG_NOSIGNAL_COMPAT)
            }
            if retry != bytes.count {
                closeConnectionLocked()
                return false
            }
            return true
        }
    }

    private var MSG_NOSIGNAL_COMPAT: Int32 { 0 }

    private func connectLocked() -> Bool {
        let sock = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else { return false }
        var nosigpipe: Int32 = 1
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, socklen_t(MemoryLayout<Int32>.size))
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let path = PrivilegedDaemonService.socketPath
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard path.utf8.count < maxLen else {
            Darwin.close(sock)
            return false
        }
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { cstr in
                strncpy(ptr, cstr, maxLen - 1)
            }
        }
        let result = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(sock, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if result != 0 {
            Darwin.close(sock)
            return false
        }
        fd = sock
        return true
    }

    private func closeConnectionLocked() {
        if fd >= 0 {
            Darwin.close(fd)
            fd = -1
        }
    }
}

/// Headless root daemon entry point (`TailRemote --daemon`), registered via SMAppService.daemon.
enum PrivilegedInputDaemon {
    static func run() -> Never {
        signal(SIGPIPE, SIG_IGN)
        let dir = PrivilegedDaemonService.socketDirectory
        mkdir(dir, 0o755)
        chmod(dir, 0o755)
        let path = PrivilegedDaemonService.socketPath
        unlink(path)

        let serverFD = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard serverFD >= 0 else {
            NSLog("TailRemote daemon: socket() failed (%d)", errno)
            exit(1)
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { cstr in
                strncpy(ptr, cstr, maxLen - 1)
            }
        }
        let bound = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(serverFD, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bound == 0, Darwin.listen(serverFD, 4) == 0 else {
            NSLog("TailRemote daemon: bind/listen failed (%d)", errno)
            Darwin.close(serverFD)
            exit(1)
        }
        chmod(path, 0o666)
        NSLog("TailRemote daemon: listening on %@", path)

        let acceptQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.accept", qos: .userInteractive)
        let clientQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.client", qos: .userInteractive, attributes: .concurrent)
        acceptQueue.async {
            while true {
                let clientFD = Darwin.accept(serverFD, nil, nil)
                guard clientFD >= 0 else { continue }
                guard isTrustedTailRemotePeer(clientFD) else {
                    Darwin.close(clientFD)
                    continue
                }
                clientQueue.async {
                    handleClient(clientFD)
                }
            }
        }
        RunLoop.main.run()
        exit(0)
    }

    private static let trustedPeerRequirement: SecRequirement? = {
        var selfCode: SecCode?
        guard SecCodeCopySelf([], &selfCode) == errSecSuccess, let selfCode else { return nil }
        var staticCode: SecStaticCode?
        guard SecCodeCopyStaticCode(selfCode, [], &staticCode) == errSecSuccess, let staticCode else { return nil }
        var requirement: SecRequirement?
        guard SecCodeCopyDesignatedRequirement(staticCode, [], &requirement) == errSecSuccess else { return nil }
        return requirement
    }()

    /// Ensures only a validly signed TailRemote process matching our designated requirement can submit HID events.
    private static func isTrustedTailRemotePeer(_ fd: Int32) -> Bool {
        guard let requirement = trustedPeerRequirement else { return false }
        var token = audit_token_t()
        var len = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &len) == 0,
              len == socklen_t(MemoryLayout<audit_token_t>.size) else { return false }
        let tokenData = withUnsafeBytes(of: &token) { Data($0) }
        var peerCode: SecCode?
        let attrs = [kSecGuestAttributeAudit: tokenData] as CFDictionary
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &peerCode) == errSecSuccess,
              let peerCode else { return false }
        return SecCodeCheckValidity(peerCode, [], requirement) == errSecSuccess
    }

    private static func handleClient(_ fd: Int32) {
        defer { Darwin.close(fd) }
        var buffer = Data()
        let maxBufferBytes = 64 * 1024
        var chunk = [UInt8](repeating: 0, count: 4096)
        var sessions: [String: PlatformInputSession] = [:]

        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n <= 0 { break }
            if buffer.count + n > maxBufferBytes {
                NSLog("TailRemote daemon: client exceeded max line buffer (%d bytes)", maxBufferBytes)
                break
            }
            buffer.append(chunk, count: n)
            while let newline = buffer.firstIndex(of: 0x0A) {
                let line = buffer.prefix(upTo: newline)
                buffer.removeSubrange(...newline)
                guard !line.isEmpty,
                      let obj = try? JSONSerialization.jsonObject(with: line) as? [String: Any] else {
                    continue
                }
                if (obj["action"] as? String) == "release",
                   let sessionKey = obj["session"] as? String, !sessionKey.isEmpty {
                    DispatchQueue.main.sync {
                        if let session = sessions.removeValue(forKey: sessionKey) {
                            session.releaseHeld()
                        }
                    }
                    continue
                }
                guard let rawDisplay = obj["display"] as? NSNumber else {
                    continue
                }
                let payloadData: Data
                if let b64 = obj["payloadB64"] as? String, let decoded = Data(base64Encoded: b64) {
                    payloadData = decoded
                } else if let payloadObj = obj["payload"],
                          let jsonData = try? JSONSerialization.data(withJSONObject: payloadObj) {
                    payloadData = jsonData
                } else {
                    continue
                }
                let displayID = CGDirectDisplayID(rawDisplay.uint32Value)
                let sessionKey = (obj["session"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? "display-\(displayID)"
                DispatchQueue.main.sync {
                    PlatformPower.wakeDisplay()
                    let session = sessions[sessionKey] ?? {
                        let created = PlatformInputSession(display: displayID)
                        sessions[sessionKey] = created
                        return created
                    }()
                    session.handleDirect(payloadData)
                }
            }
        }
        DispatchQueue.main.sync {
            for session in sessions.values { session.releaseHeld() }
            sessions.removeAll()
        }
    }
}
