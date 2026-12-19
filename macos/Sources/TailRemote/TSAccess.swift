import Foundation

/// TailRemote receives HTTPS signaling through a private Tailscale Serve route.
/// The media socket is negotiated separately using the host's tailnet address.
struct TSAccess: Sendable {
    static let localPort: UInt16 = 17581
    static let localAuthority = "127.0.0.1:\(localPort)"
    static let localURL = URL(string: "http://\(localAuthority)")!
    static let remotePort = 7443

    let url: URL
    let addresses: [String]
    let peers: [Node]

    struct AccessError: LocalizedError, Equatable {
        let errorDescription: String?
        let isTransient: Bool

        init(_ message: String, isTransient: Bool = false) {
            self.errorDescription = message
            self.isTransient = isTransient
        }

        static let reconnecting = AccessError("Tailscale is reconnecting...", isTransient: true)
    }

    struct ValidatedStatus: Sendable {
        let url: URL
        let host: String
        let addresses: [String]
        let certDomains: [String]
        let peers: [Node]
    }

    static let reconnectGraceDelay: Duration = .seconds(2)

    static func isTransientError(_ error: Error) -> Bool {
        (error as? AccessError)?.isTransient == true
    }

    static func connect() async throws -> TSAccess {
        try await Task.detached(priority: .utility) { try configure() }.value
    }

    /// Connects to Tailscale with a single-retry grace window for transient failures
    /// (such as brief sleep-wake `Online == false` or CLI timeouts) when already connected.
    static func connectWithGrace(
        wasConnected: Bool,
        graceDelay: Duration = reconnectGraceDelay,
        connect: () async throws -> TSAccess = { try await TSAccess.connect() },
        sleep: (Duration) async throws -> Void = { try await Task.sleep(for: $0) }
    ) async throws -> TSAccess {
        do {
            return try await connect()
        } catch {
            guard wasConnected, isTransientError(error) else {
                throw error
            }
            try await sleep(graceDelay)
            return try await connect()
        }
    }

    struct Node: Sendable {
        let ID: String
        let DNSName: String
        let OS: String
        let Online: Bool
        let Active: Bool?
        let TailscaleIPs: [String]?
        let CurAddr: String?
        let Relay: String?

        init?(dictionary dict: [String: Any]) {
            guard let id = dict["ID"] as? String,
                  let dns = dict["DNSName"] as? String,
                  let os = dict["OS"] as? String,
                  let online = JSONObject.bool(dict, "Online") else { return nil }
            self.ID = id
            self.DNSName = dns
            self.OS = os
            self.Online = online
            self.Active = JSONObject.bool(dict, "Active")
            self.TailscaleIPs = dict["TailscaleIPs"] as? [String]
            self.CurAddr = dict["CurAddr"] as? String
            self.Relay = dict["Relay"] as? String
        }

        var url: URL? {
            let host = DNSName.trimmingCharacters(in: CharacterSet(charactersIn: "."))
            return host.isEmpty ? nil : URL(string: "https://\(host):\(TSAccess.remotePort)")
        }

        var networkPath: String? {
            if let cur = CurAddr?.trimmingCharacters(in: .whitespacesAndNewlines), !cur.isEmpty {
                return "direct"
            }
            if let relay = Relay?.trimmingCharacters(in: .whitespacesAndNewlines), !relay.isEmpty {
                return "relay:\(relay)"
            }
            return nil
        }

        /// Path reported for peer list display: avoids false DERP warnings on idle peers.
        var activeNetworkPath: String? {
            if let cur = CurAddr?.trimmingCharacters(in: .whitespacesAndNewlines), !cur.isEmpty {
                return "direct"
            }
            if Active == true, let relay = Relay?.trimmingCharacters(in: .whitespacesAndNewlines), !relay.isEmpty {
                return "relay:\(relay)"
            }
            return nil
        }
    }

    private struct State {
        let BackendState: String
        let `Self`: Node?
        let Peer: [String: Node]?
        let CertDomains: [String]?

        init(data: Data) throws {
            let dict = try JSONObject.decode(data)
            guard let backendState = dict["BackendState"] as? String else {
                throw AccessError("Unexpected Tailscale status output.")
            }
            self.BackendState = backendState
            self.`Self` = (dict["Self"] as? [String: Any]).flatMap(Node.init(dictionary:))
            if let rawPeers = dict["Peer"] as? [String: Any] {
                var parsed: [String: Node] = [:]
                for (k, v) in rawPeers {
                    if let obj = v as? [String: Any], let node = Node(dictionary: obj) { parsed[k] = node }
                }
                self.Peer = parsed
            } else {
                self.Peer = nil
            }
            self.CertDomains = dict["CertDomains"] as? [String]
        }
    }

    static let defaultCandidatePaths = [
        "/Applications/Tailscale.app/Contents/MacOS/Tailscale",
        "/opt/homebrew/bin/tailscale",
        "/usr/local/bin/tailscale"
    ]

    static func resolveExecutable(candidates: [String] = defaultCandidatePaths) throws -> String {
        for path in candidates where FileManager.default.isExecutableFile(atPath: path) {
            if (try? run(path, ["--version"])) != nil {
                return path
            }
        }
        throw AccessError("Connect Tailscale to continue.")
    }

    private static func executable() throws -> String {
        try resolveExecutable()
    }

    private static func status(_ cli: String) throws -> State {
        let state = try State(data: run(cli, ["status", "--json"]))
        if state.BackendState == "Starting" {
            throw AccessError.reconnecting
        }
        guard state.BackendState == "Running" else { throw AccessError("Connect to Tailscale.") }
        return state
    }

    struct Link: Sendable {
        let hostIPs: [String]
        let viewer: Node
    }

    func cachedLink(from clientIP: String?) throws -> Link? {
        guard !addresses.isEmpty else { return nil }
        guard let clientIP, !addresses.contains(clientIP) else {
            throw PlatformError("This is your own Mac. Choose another desktop from the TailRemote menu.", status: 409)
        }
        guard let viewer = peers.first(where: { $0.TailscaleIPs?.contains(clientIP) == true }) else {
            return nil
        }
        let hostIPs = addresses.filter { !$0.contains(":") } + addresses.filter { $0.contains(":") }
        return Link(hostIPs: hostIPs, viewer: viewer)
    }

    static func link(from clientIP: String?) async throws -> Link {
        try await Task.detached(priority: .userInitiated) {
            let state = try status(executable())
            guard let own = state.Self, let ips = own.TailscaleIPs, !ips.isEmpty else {
                throw AccessError("Tailscale address unavailable.")
            }
            guard let clientIP, own.TailscaleIPs?.contains(clientIP) != true else {
                throw PlatformError("This is your own Mac. Choose another desktop from the TailRemote menu.", status: 409)
            }
            guard let viewer = state.Peer?.values.first(where: { $0.TailscaleIPs?.contains(clientIP) == true }) else {
                throw AccessError("Could not identify the viewing device on Tailscale.")
            }
            let hostIPs = ips.filter { !$0.contains(":") } + ips.filter { $0.contains(":") }
            return Link(hostIPs: hostIPs, viewer: viewer)
        }.value
    }

    private actor PathCache {
        private var fetchedAt: Date = .distantPast
        private var paths: [String: String] = [:]

        func path(for viewerID: String) async -> String? {
            let now = Date()
            if now.timeIntervalSince(fetchedAt) >= 5 {
                if let nodes = try? await TSAccess.peers() {
                    var next: [String: String] = [:]
                    for node in nodes {
                        if let path = node.networkPath { next[node.ID] = path }
                    }
                    paths = next
                    fetchedAt = Date()
                }
            }
            return paths[viewerID]
        }
    }

    private static let pathCache = PathCache()

    static func connectionPath(for viewerID: String) async -> String? {
        await pathCache.path(for: viewerID)
    }

    static func peers() async throws -> [Node] {
        try await Task.detached(priority: .utility) {
            let state = try status(executable())
            return Array((state.Peer ?? [:]).values)
        }.value
    }

    static func validateStatus(data: Data) throws -> ValidatedStatus {
        let state = try State(data: data)
        if state.BackendState == "Starting" {
            throw AccessError.reconnecting
        }
        guard state.BackendState == "Running" else {
            throw AccessError("Connect to Tailscale.")
        }
        guard let node = state.Self, let addresses = node.TailscaleIPs,
              !addresses.isEmpty, let url = node.url, let host = url.host else {
            throw AccessError("A Tailscale address and DNS name are required for HTTPS.")
        }
        guard node.Online else {
            throw AccessError.reconnecting
        }
        guard let certDomains = state.CertDomains, !certDomains.isEmpty else {
            throw AccessError("Enable MagicDNS and HTTPS Certificates in your Tailscale Admin Console (https://login.tailscale.com/admin/dns).")
        }
        return ValidatedStatus(
            url: url,
            host: host,
            addresses: addresses,
            certDomains: certDomains,
            peers: Array((state.Peer ?? [:]).values)
        )
    }

    private static func configure() throws -> TSAccess {
        let cli = try executable()
        let validated = try validateStatus(data: run(cli, ["status", "--json"]))
        let authority = "\(validated.host):\(remotePort)"
        let config = try JSONObject.decode(run(cli, ["serve", "status", "--json"]))
        let allowFunnel = config["AllowFunnel"] as? [String: Any]
        guard (allowFunnel.flatMap { JSONObject.bool($0, authority) }) != true else {
            throw AccessError("Tailscale port \(remotePort) is public. TailRemote requires a private Serve route.")
        }
        let tcpMap = config["TCP"] as? [String: Any]
        if let tcp = tcpMap?[String(remotePort)] as? [String: Any] {
            let webMap = config["Web"] as? [String: Any]
            let webEntry = webMap?[authority] as? [String: Any]
            let handlers = webEntry?["Handlers"] as? [String: Any]
            let rootHandler = handlers?["/"] as? [String: Any]
            let proxy = rootHandler?["Proxy"] as? String
            guard JSONObject.bool(tcp, "HTTPS") == true, proxy == localURL.absoluteString else {
                throw AccessError("Tailscale port \(remotePort) already serves a different application.")
            }
        } else {
            _ = try run(cli, ["serve", "--bg", "--https=\(remotePort)", localURL.absoluteString])
        }
        return TSAccess(url: validated.url, addresses: validated.addresses, peers: validated.peers)
    }

    private static func run(_ executable: String, _ arguments: [String]) throws -> Data {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: executable)
        task.arguments = arguments
        // Tailscale.app uses TERM to select its CLI when invoked by a GUI app.
        var environment = ProcessInfo.processInfo.environment
        environment["TERM"] = "dumb"
        task.environment = environment
        task.standardInput = FileHandle.nullDevice
        let pipe = Pipe()
        task.standardOutput = pipe
        // Status is JSON; Tailscale can write version warnings to stderr.
        let errors = Pipe()
        task.standardError = errors
        try task.run()
        // Drain stdout and stderr concurrently to avoid pipe-buffer deadlocks when stderr > 64KB.
        let errBox = LockedData()
        let errDone = DispatchSemaphore(value: 0)
        DispatchQueue.global(qos: .userInitiated).async {
            errBox.set(errors.fileHandleForReading.readDataToEndOfFile())
            errDone.signal()
        }
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        errDone.wait()
        let detail = errBox.get()
        task.waitUntilExit()
        guard task.terminationStatus == 0 else {
            let message = String(decoding: detail + output, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
            throw AccessError(message.isEmpty ? "Tailscale exited with code \(task.terminationStatus)." : message, isTransient: true)
        }
        return output
    }
}

private final class LockedData: @unchecked Sendable {
    private let lock = NSLock()
    private var data = Data()
    func set(_ value: Data) { lock.withLock { data = value } }
    func get() -> Data { lock.withLock { data } }
}
