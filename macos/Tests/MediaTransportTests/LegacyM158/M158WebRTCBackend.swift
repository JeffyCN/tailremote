import CoreVideo
import Foundation
import WebRTC
import RTCAudioDeviceSupport
@testable import TailRemote

final class M158WebRTCBackend: MediaTransportBackend {
    private static let initializeRTC: Void = {
        let env = ProcessInfo.processInfo.environment
        var trials: [String: String] = [:]
        if env["TAILREMOTE_PACING"] != "stock" {
            // Keep M158's screenshare probe settings and shorten its 2875 ms send queue target.
            trials["WebRTC-ProbingScreenshareBwe"] = "2.5,100,80,40,-60,3"
        }
        if env["TAILREMOTE_PLAYOUT"] != "stock" {
            trials["WebRTC-ForceSendPlayoutDelay"] = "min_ms:0,max_ms:50"
        }
        let window = env["TAILREMOTE_TRENDLINE"] ?? "60"
        if ["40", "60"].contains(window) {
            trials["WebRTC-Bwe-TrendlineEstimatorSettings"] = "window_size:" + window
        }
        if !trials.isEmpty { RTCInitFieldTrialDictionary(trials) }
        RTCInitializeSSL()
    }()

    let kind: MediaTransportBackendKind = .m158
    private let useSystemAudioCapture: Bool
    private let sharedFactory: RTCPeerConnectionFactory?
    private let sharedAudioDevice: SystemAudioDevice?

    init(useSystemAudioCapture: Bool = true) {
        _ = Self.initializeRTC
        self.useSystemAudioCapture = useSystemAudioCapture
        if useSystemAudioCapture {
            let (factory, audioDevice) = Self.makeFactoryAndAudioDevice(captureSystemAudio: true)
            self.sharedFactory = factory
            self.sharedAudioDevice = audioDevice
        } else {
            self.sharedFactory = nil
            self.sharedAudioDevice = nil
        }
    }

    private static func makeFactoryAndAudioDevice(
        captureSystemAudio: Bool
    ) -> (RTCPeerConnectionFactory, SystemAudioDevice) {
        let encoder = MediaEncoderFactory()
        let audioDevice = SystemAudioDevice(captureSystemAudio: captureSystemAudio)
        let factory = RTCPeerConnectionFactory(
            encoderFactory: encoder,
            decoderFactory: NullVideoDecoderFactory(),
            audioDevice: audioDevice
        )
        let options = RTCPeerConnectionFactoryOptions()
        options.ignoreLoopbackNetworkAdapter = false
        options.ignoreVPNNetworkAdapter = false
        factory.setOptions(options)
        return (factory, audioDevice)
    }

    var supportedCodecs: [String] {
        Self.supportedCodecs
    }

    static var supportedCodecs: [String] {
        let names = Set(MediaEncoderFactory.supportedCodecs().map { $0.name.uppercased() })
        return ["H264", "H265"].filter(names.contains)
    }

    @MainActor
    func makeSession() throws -> any MediaTransportSession {
        if useSystemAudioCapture, let factory = sharedFactory, let audioDevice = sharedAudioDevice {
            return try M158WebRTCSession(
                factory: factory,
                audioDevice: audioDevice,
                ownsFactory: false
            )
        }
        let (factory, audioDevice) = Self.makeFactoryAndAudioDevice(captureSystemAudio: false)
        return try M158WebRTCSession(
            factory: factory,
            audioDevice: audioDevice,
            ownsFactory: true
        )
    }
}

private final class M158WebRTCSession: NSObject, MediaTransportSession, RTCPeerConnectionDelegate, RTCDataChannelDelegate {
    private static let playoutDelayURI = "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay"
    private static let interactivePlayout = ProcessInfo.processInfo.environment["TAILREMOTE_PLAYOUT"] != "stock"
    private static let connectionStates = ["new", "connecting", "connected", "disconnected", "failed", "closed"]
    private static let iceStates = ["new", "checking", "connected", "completed", "failed", "disconnected", "closed"]

    private let ownsFactory: Bool
    private var factory: RTCPeerConnectionFactory?
    private var audioDevice: SystemAudioDevice?
    private var peer: RTCPeerConnection?
    private let videoStateLock = NSLock()
    private var source: RTCVideoSource?
    private var capturer: RTCVideoCapturer?
    private var isVideoClosed = false

    @MainActor var hasAudio = false
    @MainActor var onConnected: (() -> Void)?
    @MainActor var onDisconnected: (() -> Void)?
    @MainActor var onDataChannelOpen: ((String) -> Void)?
    @MainActor var onDataChannelMessage: ((Data) -> Void)?
    var onFrameDropped: (() -> Void)?
    var onKeyframeRequest: (() -> Void)?

    @MainActor private var hostIPs: [String] = []
    @MainActor private var direct = false
    @MainActor private var videoTransceiver: RTCRtpTransceiver?
    @MainActor private var hasEventLog = false
    @MainActor private var connected = false
    @MainActor private var closed = false
    @MainActor private var gatherWait: CheckedContinuation<Void, Error>?
    @MainActor private var gatherTimeoutTask: Task<Void, Never>?
    @MainActor private var targetIPs: Set<String> = []
    @MainActor private var gatheredIPs: Set<String> = []
    @MainActor private var candidateReady = false

    private let channelLock = NSLock()
    private var channel: RTCDataChannel?
    private let audioStateLock = NSLock()
    private var audioTrack: RTCAudioTrack?
    private var isAudioClosed = false

    @MainActor
    init(factory: RTCPeerConnectionFactory, audioDevice: SystemAudioDevice, ownsFactory: Bool) throws {
        self.ownsFactory = ownsFactory
        self.factory = factory
        self.audioDevice = audioDevice
        let videoSource = factory.videoSource(forScreenCast: true)
        self.source = videoSource
        self.capturer = RTCVideoCapturer(delegate: videoSource)
        super.init()

        let config = RTCConfiguration()
        config.sdpSemantics = .unifiedPlan
        config.tcpCandidatePolicy = .disabled
        let constraints = RTCMediaConstraints(mandatoryConstraints: nil, optionalConstraints: nil)
        guard let peer = factory.peerConnection(with: config, constraints: constraints, delegate: self) else {
            throw MediaError("Could not initialize WebRTC.")
        }
        self.peer = peer
    }

    @MainActor
    func negotiateOffer(
        _ options: MediaTransportOfferOptions,
        onNegotiated: ((CaptureLimits) async throws -> Void)?
    ) async throws -> MediaTransportAnswerResult {
        guard !closed, let peer, let factory else { throw MediaError("Session closed.") }
        guard let videoSource = videoStateLock.withLock({ isVideoClosed ? nil : source }) else {
            throw MediaError("Session closed.")
        }
        self.hostIPs = options.hostIPs
        self.direct = options.direct

        if let eventLogPath = options.traceEventLogPath {
            _ = peer.startRtcEventLog(withFilePath: eventLogPath, maxSizeInBytes: 16 * 1024 * 1024)
            hasEventLog = true
        }

        let video = factory.videoTrack(with: videoSource, trackId: "screen")
        guard let sender = peer.add(video, streamIds: ["desktop"]) else {
            throw MediaError("Could not add video track.")
        }
        if options.audio { try addAudio() }

        let filteredOffer: String
        if options.direct {
            filteredOffer = options.sdp
        } else {
            guard let primaryHostIP = options.hostIPs.first else {
                throw MediaError("No host IP available for WebRTC negotiation.")
            }
            filteredOffer = Self.reachableOffer(options.sdp, hostIP: primaryHostIP)
        }
        try await peer.setRemoteDescription(RTCSessionDescription(type: .offer, sdp: filteredOffer))
        guard !closed else { throw MediaError("Session closed.") }

        let requested = options.codec?.uppercased() ?? "AUTO"
        let auto = requested == "AUTO" || requested.isEmpty
        let codecs = factory.rtpSenderCapabilities(forKind: "video").codecs
        let preferred = auto ? (options.preferredCodec == "H265" ? "H265" : "H264") : requested
        let primary = codecs.filter { $0.name.uppercased() == preferred }
        guard auto || !primary.isEmpty else { throw MediaError("Unsupported host codec: " + requested) }
        guard let transceiver = peer.transceivers.first(where: { $0.sender.senderId == sender.senderId }) else {
            throw MediaError("Could not configure the video sender.")
        }

        // This host publishes video. Its decoder capabilities must not narrow the answer.
        var directionError: NSError?
        transceiver.setDirection(.sendOnly, error: &directionError)
        if let directionError { throw directionError }
        videoTransceiver = transceiver
        if options.audio { try useSynchronizedPlayout(transceiver) }

        let alternate = auto && preferred == "H265" ? codecs.filter { $0.name.uppercased() == "H264" } : []
        let rest = codecs.filter { c in
            !primary.contains(c) && !alternate.contains(c) &&
                (auto || ["rtx", "red", "ulpfec", "flexfec-03"].contains(c.name.lowercased()))
        }
        try transceiver.setCodecPreferences(primary + alternate + rest, error: ())

        let constraints = RTCMediaConstraints(mandatoryConstraints: nil, optionalConstraints: nil)
        let answer = try await peer.answer(for: constraints)
        let sections = Self.sdpLines(answer.sdp)
        let limits = try Self.captureLimits(in: sections)
        try await onNegotiated?(limits)
        guard !closed else { throw MediaError("Session closed.") }

        let mids = sections.filter { $0.hasPrefix("a=mid:") }.map { String($0.dropFirst(6)) }
        // The viewer bundles all tracks and input onto a single ICE transport.
        if mids.count == 1 || sections.contains("a=group:BUNDLE " + mids.joined(separator: " ")) {
            targetIPs = Set(options.hostIPs)
        }

        try await peer.setLocalDescription(answer)
        try await waitForCandidate()
        guard !closed, let gathered = peer.localDescription else { throw MediaError("Session closed.") }

        let lines = Self.sdpLines(gathered.sdp).filter { line in
            guard line.hasPrefix("a=candidate:") else { return true }
            return Self.candidateIP(line).map(options.hostIPs.contains) == true
        }
        guard lines.contains(where: { $0.hasPrefix("a=candidate:") }) else {
            throw MediaError("WebRTC found no UDP candidate on " + options.hostIPs.joined(separator: ", "))
        }

        let fixedRate: NSNumber? = options.fixedBenchmarkBitrateBps.map { NSNumber(value: $0) }
        let capMbps = min(max(options.maxBitrateMbps ?? 50, 1), 50)
        let maximumRate: NSNumber = fixedRate ?? NSNumber(value: capMbps * 1_000_000)
        let parameters = sender.parameters
        for layer in parameters.encodings {
            layer.maxFramerate = NSNumber(value: options.fps)
            layer.minBitrateBps = fixedRate
            layer.maxBitrateBps = maximumRate
        }
        sender.parameters = parameters
        let acceptedRate = peer.setBweMinBitrateBps(fixedRate, currentBitrateBps: fixedRate, maxBitrateBps: maximumRate)
        if fixedRate != nil && !acceptedRate { throw MediaError("WebRTC rejected the benchmark bitrate.") }

        return MediaTransportAnswerResult(sdp: lines.joined(separator: "\r\n") + "\r\n", captureLimits: limits)
    }

    @MainActor
    func renegotiateAudio(offerSDP: String) async throws -> String? {
        guard !closed, let peer, let video = videoTransceiver else { return nil }
        let filteredOffer: String
        if direct {
            filteredOffer = offerSDP
        } else {
            guard let primaryHostIP = hostIPs.first else {
                throw MediaError("No host IP available for audio renegotiation.")
            }
            filteredOffer = Self.reachableOffer(offerSDP, hostIP: primaryHostIP)
        }
        try await peer.setRemoteDescription(RTCSessionDescription(type: .offer, sdp: filteredOffer))
        guard !closed else { return nil }
        try addAudio()
        try useSynchronizedPlayout(video)
        let answer = try await peer.answer(for: RTCMediaConstraints(mandatoryConstraints: nil, optionalConstraints: nil))
        guard !closed else { return nil }
        try await peer.setLocalDescription(answer)
        guard !closed else { return nil }
        let lines = Self.sdpLines(peer.localDescription?.sdp ?? answer.sdp).filter {
            !$0.hasPrefix("a=candidate:") || Self.candidateIP($0).map(hostIPs.contains) == true
        }
        return lines.joined(separator: "\r\n") + "\r\n"
    }

    @MainActor
    func updateStream(maxBitrateMbps: Int?, updateBitrate: Bool, fps: Int?) -> Bool {
        guard !closed, let peer, let sender = videoTransceiver?.sender else { return false }
        let parameters = sender.parameters
        if updateBitrate {
            let capMbps = min(max(maxBitrateMbps ?? 50, 1), 50)
            let maximumRate = NSNumber(value: capMbps * 1_000_000)
            for layer in parameters.encodings {
                layer.maxBitrateBps = maximumRate
            }
            _ = peer.setBweMinBitrateBps(nil, currentBitrateBps: nil, maxBitrateBps: maximumRate)
        }
        if let fps {
            for layer in parameters.encodings {
                layer.maxFramerate = NSNumber(value: fps)
            }
        }
        sender.parameters = parameters
        return true
    }

    @MainActor
    @discardableResult
    func sendDataChannelText(_ text: String) -> Bool {
        let activeChannel = channelLock.withLock { channel }
        guard let activeChannel, activeChannel.readyState == .open else { return false }
        return activeChannel.sendData(RTCDataBuffer(data: Data(text.utf8), isBinary: false))
    }

    @MainActor
    func snapshot() async -> MediaTransportSessionSnapshot {
        guard let peer else {
            return MediaTransportSessionSnapshot(
                connectionState: "closed",
                iceState: "closed",
                encoder: nil,
                width: nil,
                height: nil,
                framesEncoded: nil,
                fps: nil
            )
        }
        let report = await peer.statistics()
        let video = report.statistics.values.first {
            $0.type == "outbound-rtp" && $0.values["kind"] as? String == "video"
        }
        return MediaTransportSessionSnapshot(
            connectionState: Self.connectionStates[peer.connectionState.rawValue],
            iceState: Self.iceStates[peer.iceConnectionState.rawValue],
            encoder: video?.values["encoderImplementation"] as? String,
            width: (video?.values["frameWidth"] as? NSNumber)?.intValue,
            height: (video?.values["frameHeight"] as? NSNumber)?.intValue,
            framesEncoded: (video?.values["framesEncoded"] as? NSNumber)?.intValue,
            fps: (video?.values["framesPerSecond"] as? NSNumber)?.doubleValue
        )
    }

    @MainActor
    func stats(includeExtended: Bool) async -> [String: Any] {
        guard let peer else { return [:] }
        let report = await peer.statistics()
        let video = report.statistics.values.first {
            $0.type == "outbound-rtp" && $0.values["kind"] as? String == "video"
        }
        let keys: Set<String> = [
            "encoderImplementation", "powerEfficientEncoder", "framesPerSecond",
            "frameWidth", "frameHeight", "framesEncoded", "totalEncodeTime", "qualityLimitationReason"
        ]
        var result: [String: Any] = video?.values.filter { keys.contains($0.key) } ?? [:]
        if let sourceID = video?.values["mediaSourceId"] as? String, let source = report.statistics[sourceID] {
            result["sourceFrames"] = source.values["frames"]
            result["sourceFramesPerSecond"] = source.values["framesPerSecond"]
        }
        if includeExtended {
            for key in [
                "framesSent", "keyFramesEncoded", "packetsSent", "bytesSent", "retransmittedPacketsSent", "retransmittedBytesSent",
                "nackCount", "pliCount", "totalPacketSendDelay", "targetBitrate", "totalEncodedBytesTarget", "qpSum"
            ] {
                result[key] = video?.values[key]
            }
            if let transportID = video?.values["transportId"] as? String,
               let pairID = report.statistics[transportID]?.values["selectedCandidatePairId"] as? String,
               let pair = report.statistics[pairID] {
                result["availableOutgoingBitrate"] = pair.values["availableOutgoingBitrate"]
                result["currentRoundTripTime"] = pair.values["currentRoundTripTime"]
            }
            if let audio = report.statistics.values.first(where: {
                $0.type == "outbound-rtp" && $0.values["kind"] as? String == "audio"
            }) {
                result["audioPacketsSent"] = audio.values["packetsSent"]
                result["audioBytesSent"] = audio.values["bytesSent"]
            }
        }
        return result
    }

    @MainActor
    func close() {
        guard !closed else { return }
        closed = true
        let ownedAudioDevice: SystemAudioDevice? = audioStateLock.withLock {
            isAudioClosed = true
            audioTrack = nil
            guard ownsFactory else { return nil }
            let device = audioDevice
            audioDevice = nil
            return device
        }
        videoStateLock.withLock {
            isVideoClosed = true
            source = nil
            capturer = nil
        }
        gatherTimeoutTask?.cancel()
        gatherTimeoutTask = nil
        gatherWait?.resume(throwing: MediaError("Session closed."))
        gatherWait = nil
        channelLock.withLock {
            channel?.delegate = nil
            channel = nil
        }
        if hasEventLog {
            peer?.stopRtcEventLog()
            hasEventLog = false
        }
        videoTransceiver = nil
        peer?.close()
        peer = nil
        if ownsFactory {
            _ = ownedAudioDevice?.stopRecording()
            factory = nil
        }
    }

    func pushVideoFrame(_ pixelBuffer: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) {
        let activeVideo: (RTCVideoSource, RTCVideoCapturer)? = videoStateLock.withLock {
            guard !isVideoClosed, let source, let capturer else { return nil }
            return (source, capturer)
        }
        guard let (activeSource, activeCapturer) = activeVideo else { return }
        if forceKeyFrame {
            VideoToolboxEncoder.requestKeyFrame(for: pixelBuffer)
        }
        let frame = RTCVideoFrame(buffer: RTCCVPixelBuffer(pixelBuffer: pixelBuffer), rotation: ._0, timeStampNs: timestampNs)
        activeSource.capturer(activeCapturer, didCapture: frame)
    }

    func pushAudioPCM(_ interleavedInt16: UnsafeBufferPointer<Int16>, hostTime: UInt64) {
        let activeAudioDevice: SystemAudioDevice? = audioStateLock.withLock {
            guard !isAudioClosed, audioTrack != nil else { return nil }
            return audioDevice
        }
        activeAudioDevice?.pushPCM(interleavedInt16, hostTime: hostTime)
    }

    // MARK: - Private helpers

    @MainActor
    private func addAudio() throws {
        if hasAudio { return }
        guard let factory, let peer else { throw MediaError("Session closed.") }
        let track = SystemAudioDevice.audioTrack(factory: factory, trackID: "system-audio")
        guard peer.add(track, streamIds: ["desktop"]) != nil else {
            throw MediaError("Could not add system audio.")
        }
        audioStateLock.withLock { audioTrack = track }
        hasAudio = true
    }

    @MainActor
    private func useSynchronizedPlayout(_ video: RTCRtpTransceiver) throws {
        if !Self.interactivePlayout { return }
        let extensions = video.headerExtensionsToNegotiate
        if let playout = extensions.first(where: { $0.uri == Self.playoutDelayURI }) {
            playout.direction = .stopped
            try video.setHeaderExtensionsToNegotiate(extensions)
        }
    }

    @MainActor
    private func finishGatheringWait() {
        candidateReady = true
        gatherTimeoutTask?.cancel()
        gatherTimeoutTask = nil
        gatherWait?.resume()
        gatherWait = nil
    }

    @MainActor
    private func waitForCandidate() async throws {
        guard !closed, let peer else { throw MediaError("Session closed.") }
        if candidateReady || peer.iceGatheringState == .complete { return }
        try await withCheckedThrowingContinuation { continuation in
            gatherWait = continuation
            gatherTimeoutTask?.cancel()
            gatherTimeoutTask = Task { @MainActor [weak self] in
                try? await Task.sleep(for: .seconds(5))
                guard let self, let pending = self.gatherWait else { return }
                self.gatherWait = nil
                self.gatherTimeoutTask = nil
                pending.resume(throwing: MediaError("Timed out gathering WebRTC ICE candidates."))
            }
        }
    }

    private static func captureLimits(in lines: [String]) throws -> CaptureLimits {
        guard let video = lines.first(where: { $0.hasPrefix("m=video ") }),
              let payload = video.split(separator: " ").dropFirst(3).first,
              let mapping = lines.first(where: { $0.hasPrefix("a=rtpmap:\(payload) ") }) else {
            throw MediaError("No video codec was negotiated.")
        }
        let format = lines.first(where: { $0.hasPrefix("a=fmtp:\(payload) ") }) ?? ""
        let parameters = format.split(separator: " ", maxSplits: 1).last?.split(separator: ";") ?? []
        let values = Dictionary(parameters.compactMap { parameter -> (String, String)? in
            let pair = parameter.trimmingCharacters(in: .whitespaces).split(separator: "=", maxSplits: 1)
            return pair.count == 2 ? (String(pair[0]), String(pair[1])) : nil
        }, uniquingKeysWith: { first, _ in first })
        if mapping.contains("H265/"), let level = Int(values["level-id"] ?? ""),
           let limits = CaptureLimits.hevcLevels[level] { return limits }
        if mapping.contains("H264/"), let profile = values["profile-level-id"],
           let level = H264HighLevel.formats["6400" + profile.suffix(2).lowercased()] {
            return level.captureLimits
        }
        throw MediaError("Unsupported negotiated video level.")
    }

    private static func sdpLines(_ sdp: String) -> [String] {
        sdp.components(separatedBy: .newlines).filter { !$0.isEmpty }
    }

    private static func candidateIP(_ line: String) -> String? {
        let fields = line.split(separator: " ")
        return fields.count >= 6 ? String(fields[4]) : nil
    }

    private static func reachableOffer(_ sdp: String, hostIP: String) -> String {
        let loopback = hostIP == "127.0.0.1" || hostIP == "::1"
        return sdpLines(sdp).filter { line in
            guard line.hasPrefix("a=candidate:") else { return true }
            guard let ip = candidateIP(line) else { return false }
            if loopback { return ip == "127.0.0.1" || ip == "::1" }
            let parts = ip.split(separator: ".")
            return ip.hasPrefix("fd7a:115c:a1e0:") || (parts.count == 4 && parts[0] == "100" && (64...127).contains(Int(parts[1]) ?? -1))
        }.joined(separator: "\r\n") + "\r\n"
    }

    // MARK: - RTCPeerConnectionDelegate

    func peerConnection(_ peerConnection: RTCPeerConnection, didChange newState: RTCPeerConnectionState) {
        Task { @MainActor in
            if newState == .connected, !closed, !connected {
                connected = true
                onConnected?()
            } else if (newState == .failed || newState == .closed), !closed {
                onDisconnected?()
            }
        }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didChange newState: RTCIceGatheringState) {
        guard newState == .complete else { return }
        Task { @MainActor in finishGatheringWait() }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didOpen dataChannel: RTCDataChannel) {
        guard dataChannel.label == "input" else { return }
        channelLock.withLock { channel = dataChannel }
        dataChannel.delegate = self
        let label = dataChannel.label
        Task { @MainActor in
            guard !closed else { return }
            onDataChannelOpen?(label)
        }
    }

    func peerConnection(_ peerConnection: RTCPeerConnection, didChange stateChanged: RTCSignalingState) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didAdd stream: RTCMediaStream) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didRemove stream: RTCMediaStream) {}
    func peerConnectionShouldNegotiate(_ peerConnection: RTCPeerConnection) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didChange newState: RTCIceConnectionState) {}
    func peerConnection(_ peerConnection: RTCPeerConnection, didGenerate candidate: RTCIceCandidate) {
        Task { @MainActor in
            if let ip = Self.candidateIP(candidate.sdp) { gatheredIPs.insert(ip) }
            if !targetIPs.isEmpty, targetIPs.isSubset(of: gatheredIPs) { finishGatheringWait() }
        }
    }
    func peerConnection(_ peerConnection: RTCPeerConnection, didRemove candidates: [RTCIceCandidate]) {}

    // MARK: - RTCDataChannelDelegate

    func dataChannel(_ dataChannel: RTCDataChannel, didReceiveMessageWith buffer: RTCDataBuffer) {
        guard !buffer.isBinary else { return }
        let data = buffer.data
        Task { @MainActor in
            guard !closed else { return }
            onDataChannelMessage?(data)
        }
    }

    func dataChannelDidChangeState(_ dataChannel: RTCDataChannel) {
        if dataChannel.readyState == .closed {
            Task { @MainActor in
                guard !closed else { return }
                onDisconnected?()
            }
        }
    }
}
