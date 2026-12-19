import Foundation

struct DesktopPeer: Sendable, Equatable {
    let id: String
    let name: String
    let available: Bool
    let latencyMs: Int?
    let networkPath: String?
    let viewing: Bool
    let deviceType: String?
    let url: URL?
    let lan: [LANInterface]

    var primaryLAN: LANInterface? { lan.first }
    var canWake: Bool { !lan.isEmpty }

    init(
        id: String,
        name: String,
        available: Bool,
        latencyMs: Int? = nil,
        networkPath: String? = nil,
        viewing: Bool = false,
        deviceType: String? = nil,
        url: URL? = nil,
        lan: [LANInterface] = []
    ) {
        self.id = id
        self.name = name
        self.available = available
        self.latencyMs = latencyMs
        self.networkPath = networkPath
        self.viewing = viewing
        self.deviceType = deviceType
        self.url = url
        self.lan = lan
    }
}

struct ReverseControlActive: Error {}

enum PeerDiscovery {
    private static let directSession: URLSession = {
        let config = URLSessionConfiguration.ephemeral
        config.connectionProxyDictionary = [:]
        return URLSession(configuration: config)
    }()

    static func probeViewing(url: URL) async -> Bool? {
        let request = URLRequest(url: url.appendingPathComponent("api/device"),
                                 cachePolicy: .reloadIgnoringLocalCacheData,
                                 timeoutInterval: 1.5)
        guard let (data, response) = try? await directSession.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200,
              let dict = try? JSONObject.decode(data),
              dict["service"] as? String == "tailremote" else { return nil }
        return JSONObject.bool(dict, "viewing") ?? false
    }

    static func checkControlDirection(_ viewer: TSAccess.Node, switchDirection: Bool) async throws {
        guard ["macOS", "windows"].contains(viewer.OS), let url = viewer.url else { return }
        var request = URLRequest(url: url.appendingPathComponent("api/control-state"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        if switchDirection {
            request.httpMethod = "POST"
            request.setValue(url.absoluteString, forHTTPHeaderField: "Origin")
        }
        guard let (data, response) = try? await directSession.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200,
              let dict = try? JSONObject.decode(data),
              let viewing = JSONObject.bool(dict, "viewing") else { return }
        if viewing && !switchDirection {
            throw ReverseControlActive()
        }
    }

    private static func sortedPeers(_ peers: [DesktopPeer]) -> [DesktopPeer] {
        peers.insertionSorted {
            if $0.available != $1.available { return $0.available }
            return $0.name.localizedStandardCompare($1.name) == .orderedAscending
        }
    }

    @inline(never)
    private static func parseOnlinePeer(
        data: Data, response: URLResponse, node: TSAccess.Node, url: URL,
        cached: CachedPeerWOL?, latencyMs: Int
    ) -> DesktopPeer? {
        guard (response as? HTTPURLResponse)?.statusCode == 200,
              let dict = try? JSONObject.decode(data),
              dict["service"] as? String == "tailremote",
              let name = dict["name"] as? String else { return nil }
        let viewing = JSONObject.bool(dict, "viewing") ?? false
        let deviceType = dict["deviceType"] as? String
        let lan = ((dict["lan"] as? [[String: Any]]) ?? []).compactMap(LANInterface.init(dictionary:))
        return DesktopPeer(id: node.ID, name: name, available: true,
                           latencyMs: latencyMs, networkPath: node.activeNetworkPath,
                           viewing: viewing, deviceType: deviceType, url: url,
                           lan: lan.isEmpty ? (cached?.lan ?? []) : lan)
    }

    @inline(never)
    private static func offlinePeer(node: TSAccess.Node, cached: CachedPeerWOL?, recent: [String: String]) -> DesktopPeer? {
        if let cached {
            return DesktopPeer(id: node.ID, name: recent[node.ID] ?? cached.name, available: false,
                               deviceType: cached.deviceType, url: node.url, lan: cached.lan)
        }
        return recent[node.ID].map { DesktopPeer(id: node.ID, name: $0, available: false, url: node.url) }
    }

    @inline(never)
    private static func finalizeDiscoveredPeers(
        probed: [DesktopPeer], latestNodes: [TSAccess.Node], wolCacheURL: URL
    ) -> [DesktopPeer] {
        var latestByID: [String: TSAccess.Node] = [:]
        for n in latestNodes { latestByID[n.ID] = n }
        let finalPeers = sortedPeers(probed.map { peer in
            guard peer.available, let node = latestByID[peer.id] else { return peer }
            return DesktopPeer(id: peer.id, name: peer.name, available: true,
                               latencyMs: peer.latencyMs, networkPath: node.activeNetworkPath ?? peer.networkPath,
                               viewing: peer.viewing, deviceType: peer.deviceType, url: peer.url ?? node.url,
                               lan: peer.lan)
        })
        WakeOnLAN.cacheOnlinePeers(finalPeers, to: wolCacheURL)
        return finalPeers
    }

    static func discover(
        recent: [String: String],
        nodes prefetchedNodes: [TSAccess.Node]? = nil,
        wolCacheURL: URL = SettingsStore.defaultURL,
        onPartial: (@Sendable ([DesktopPeer]) -> Void)? = nil
    ) async throws -> [DesktopPeer] {
        let nodes = if let prefetchedNodes { prefetchedNodes } else { try await TSAccess.peers() }
        let desktopNodes = nodes.filter { ["macOS", "windows"].contains($0.OS) }
        let cachedWOL = WakeOnLAN.loadCachedPeers(from: wolCacheURL)
        let probed: [DesktopPeer] = await withTaskGroup(of: DesktopPeer?.self) { group in
            for node in desktopNodes {
                let cached = cachedWOL[node.ID]
                group.addTask {
                    if node.Online, let url = node.url {
                        let request = URLRequest(url: url.appendingPathComponent("api/device"),
                                                 cachePolicy: .reloadIgnoringLocalCacheData,
                                                 timeoutInterval: 2)
                        let started = CFAbsoluteTimeGetCurrent()
                        if let (data, response) = try? await directSession.data(for: request) {
                            var ms = max(1, Int(((CFAbsoluteTimeGetCurrent() - started) * 1000).rounded()))
                            if var peer = parseOnlinePeer(data: data, response: response, node: node, url: url, cached: cached, latencyMs: ms) {
                                // On background refreshes, measure one warm 1-RTT if the first probe paid cold TCP+TLS cost.
                                if ms > 100, onPartial == nil {
                                    let warmStart = CFAbsoluteTimeGetCurrent()
                                    if let (_, warmResp) = try? await directSession.data(for: request),
                                       (warmResp as? HTTPURLResponse)?.statusCode == 200 {
                                        ms = max(1, Int(((CFAbsoluteTimeGetCurrent() - warmStart) * 1000).rounded()))
                                        peer = DesktopPeer(id: peer.id, name: peer.name, available: true,
                                                           latencyMs: ms, networkPath: peer.networkPath,
                                                           viewing: peer.viewing, deviceType: peer.deviceType,
                                                           url: peer.url, lan: peer.lan)
                                    }
                                }
                                return peer
                            }
                        }
                    }
                    return offlinePeer(node: node, cached: cached, recent: recent)
                }
            }
            var peers: [DesktopPeer] = []
            for await peer in group {
                if let peer {
                    peers.append(peer)
                    if peer.available, let onPartial {
                        onPartial(sortedPeers(peers))
                    }
                }
            }
            return peers
        }
        // Re-read Tailscale status once after probing so Active/CurAddr/Relay reflect the fresh traffic.
        let latestNodes: [TSAccess.Node]
        if probed.contains(where: \.available), let latest = try? await TSAccess.peers() {
            latestNodes = latest
        } else {
            latestNodes = nodes
        }
        return finalizeDiscoveredPeers(probed: probed, latestNodes: latestNodes, wolCacheURL: wolCacheURL)
    }
}
