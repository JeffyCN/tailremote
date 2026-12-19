import AudioToolbox
import CoreMedia
import Foundation
import OSLog
import RTCAudioDeviceSupport
import ScreenCaptureKit
import WebRTC

/// One system-audio source per WebRTC factory, shared by its outgoing peers.
/// WebRTC calls the device methods on its audio worker. We also deliver PCM on
/// that same thread, since a serial GCD queue need not use a single thread.
final class SystemAudioDevice: NSObject, RTCAudioDevice {
    static func audioTrack(factory: RTCPeerConnectionFactory, trackID: String) -> RTCAudioTrack {
        let constraints = RTCMediaConstraints(mandatoryConstraints: [
            "googEchoCancellation": "false",
            "googAutoGainControl": "false",
            "googNoiseSuppression": "false",
            "googHighpassFilter": "false",
        ], optionalConstraints: nil)
        return factory.audioTrack(with: factory.audioSource(with: constraints), trackId: trackID)
    }

    let deviceInputSampleRate = 48_000.0
    let deviceOutputSampleRate = 48_000.0
    let inputNumberOfChannels = 2
    let outputNumberOfChannels = 2
    let inputIOBufferDuration = 0.01
    let outputIOBufferDuration = 0.01
    let inputLatency = 0.0
    let outputLatency = 0.0

    private struct PCMChunk {
        var samples: [Int16] = [Int16](repeating: 0, count: 960)
        var frames: Int = 0
        var hostTime: UInt64 = 0
    }

    private let captureSystemAudio: Bool
    private let stateLock = NSLock()
    private let pcmLock = NSLock()
    private let pcmRingSlots = 8
    private var pcmRing: [PCMChunk] = Array(repeating: PCMChunk(), count: 8)
    private var pcmRingHead = 0
    private var pcmRingTail = 0
    private var pcmRingPending = 0
    /// Audio-worker-owned scratch buffer so `pcmLock` is never held across `deliverRecordedData`.
    private var deliveryScratch: [Int16] = [Int16](repeating: 0, count: 960)
    private var pcmRecordingID: UUID?
    private var delegate: RTCAudioDeviceDelegate?
    private var output: SystemAudioOutput?
    private var recordingID: UUID?
    private var capture: Task<SCStream, Error>?
    private(set) var isPlaying = false

    init(captureSystemAudio: Bool = true) {
        self.captureSystemAudio = captureSystemAudio
        super.init()
    }

    var isInitialized: Bool { stateLock.withLock { delegate != nil } }
    var isPlayoutInitialized: Bool { isInitialized }
    var isRecordingInitialized: Bool { isInitialized }
    var isRecording: Bool { stateLock.withLock { recordingID != nil } }

    func initialize(with delegate: RTCAudioDeviceDelegate) -> Bool {
        stateLock.withLock { self.delegate = delegate }
        return true
    }

    func terminateDevice() -> Bool {
        _ = stopRecording()
        isPlaying = false
        stateLock.withLock { delegate = nil }
        return true
    }

    func initializeRecording() -> Bool { isInitialized }
    func initializePlayout() -> Bool { isInitialized }
    func startPlayout() -> Bool { isPlaying = true; return true }
    func stopPlayout() -> Bool { isPlaying = false; return true }

    func startRecording() -> Bool {
        let activeDelegate = stateLock.withLock { delegate }
        guard let delegate = activeDelegate else { return false }
        if isRecording { return true }
        let id = UUID()
        pcmLock.withLock {
            pcmRecordingID = id
            pcmRingHead = 0
            pcmRingTail = 0
            pcmRingPending = 0
        }
        stateLock.withLock { recordingID = id }
        guard captureSystemAudio else { return true }
        let output = SystemAudioOutput { [weak self] buffer in
            delegate.dispatchAsync {
                guard self?.stateLock.withLock({ self?.recordingID == id }) == true else { return }
                SystemAudioOutput.deliver(buffer, to: delegate)
            }
        }
        self.output = output
        capture = Task { [weak self] in
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
                try Task.checkCancellation()
                guard let display = content.displays.first else { throw AudioError.noDisplay }
                let filter = SCContentFilter(display: display, excludingWindows: [])
                let config = SCStreamConfiguration()
                config.width = 2
                config.height = 2
                config.minimumFrameInterval = CMTime(value: 1, timescale: 1)
                config.capturesAudio = true
                config.excludesCurrentProcessAudio = true
                config.sampleRate = 48_000
                config.channelCount = 2

                let stream = SCStream(filter: filter, configuration: config, delegate: nil)
                try stream.addStreamOutput(output, type: .audio, sampleHandlerQueue: output.queue)
                try await stream.startCapture()
                return stream
            } catch {
                delegate.dispatchAsync { [weak self] in
                    guard let self else { return }
                    let matches = self.stateLock.withLock { () -> Bool in
                        guard self.recordingID == id else { return false }
                        self.recordingID = nil
                        return true
                    }
                    guard matches else { return }
                    self.pcmLock.withLock {
                        if self.pcmRecordingID == id {
                            self.pcmRecordingID = nil
                            self.pcmRingHead = 0
                            self.pcmRingTail = 0
                            self.pcmRingPending = 0
                        }
                    }
                    self.capture = nil
                    self.output = nil
                }
                if !Task.isCancelled {
                    Logger(subsystem: "TailRemote", category: "Audio").error("System audio capture failed: \(error.localizedDescription, privacy: .public)")
                }
                throw error
            }
        }
        return true
    }

    func stopRecording() -> Bool {
        stateLock.withLock { recordingID = nil }
        pcmLock.withLock {
            pcmRecordingID = nil
            pcmRingHead = 0
            pcmRingTail = 0
            pcmRingPending = 0
        }
        if let capture {
            capture.cancel()
            Task { try? await capture.value.stopCapture() }
        }
        capture = nil
        output = nil
        return true
    }

    /// Delivers synthetic or external 48 kHz stereo interleaved Int16 PCM to WebRTC's ADM
    /// without per-call heap allocations on the 100 Hz real-time audio path.
    /// Drops incoming chunks if all 8 ring slots are undelivered so an in-flight slot is never overwritten.
    func pushPCM(_ interleavedInt16: UnsafeBufferPointer<Int16>, hostTime: UInt64) {
        let frames = interleavedInt16.count / 2
        guard frames > 0, let srcBase = interleavedInt16.baseAddress else { return }
        let activeDelegate = stateLock.withLock { delegate }
        guard let delegate = activeDelegate else { return }
        let sampleCount = frames * 2
        let byteCount = frames * 4
        let expectedID: UUID? = pcmLock.withLock {
            guard let currentID = pcmRecordingID, pcmRingPending < pcmRingSlots else { return nil }
            let slot = pcmRingTail
            if pcmRing[slot].samples.count < sampleCount {
                pcmRing[slot].samples = [Int16](repeating: 0, count: sampleCount)
            }
            pcmRing[slot].samples.withUnsafeMutableBufferPointer { dst in
                _ = memcpy(dst.baseAddress!, srcBase, byteCount)
            }
            pcmRing[slot].frames = frames
            pcmRing[slot].hostTime = hostTime
            pcmRingTail = (pcmRingTail + 1) % pcmRingSlots
            pcmRingPending += 1
            return currentID
        }
        guard let expectedID else { return }
        delegate.dispatchAsync { [weak self] in
            guard let self else { return }
            let chunk: (frames: Int, hostTime: UInt64)? = self.pcmLock.withLock {
                guard self.pcmRecordingID == expectedID, self.pcmRingPending > 0 else { return nil }
                let slot = self.pcmRingHead
                let chunkFrames = self.pcmRing[slot].frames
                let chunkHostTime = self.pcmRing[slot].hostTime
                swap(&self.pcmRing[slot].samples, &self.deliveryScratch)
                self.pcmRingHead = (self.pcmRingHead + 1) % self.pcmRingSlots
                self.pcmRingPending -= 1
                return (chunkFrames, chunkHostTime)
            }
            guard let chunk else { return }
            var stamp = AudioTimeStamp()
            stamp.mHostTime = chunk.hostTime
            stamp.mFlags = .hostTimeValid
            var flags = AudioUnitRenderActionFlags()
            let frameCount = UInt32(chunk.frames)
            // Use renderBlock rather than prefilled inputData: libwebrtc M158's inputData path
            // mishandles stereo interleaved byte counts, whereas renderBlock supplies a stereo buffer.
            self.deliveryScratch.withUnsafeBufferPointer { src in
                guard let base = src.baseAddress, src.count >= chunk.frames * 2 else { return }
                _ = delegate.deliverRecordedData(&flags, &stamp, 1, frameCount, nil, nil) { _, _, _, count, list, _ in
                    let data = list.pointee.mBuffers
                    guard let pcm = data.mData?.assumingMemoryBound(to: Int16.self),
                          Int(data.mDataByteSize) >= Int(count) * 4, count == frameCount else { return kAudio_ParamError }
                    memcpy(pcm, base, Int(count) * 4)
                    return noErr
                }
            }
        }
    }
}

private enum AudioError: Error { case noDisplay }

private final class SystemAudioOutput: NSObject, SCStreamOutput {
    let queue = DispatchQueue(label: "tailremote.system-audio", qos: .userInitiated)
    private let receive: (CMSampleBuffer) -> Void

    init(receive: @escaping (CMSampleBuffer) -> Void) { self.receive = receive }

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        receive(sampleBuffer)
    }

    // ScreenCaptureKit delivers 32-bit float audio. Fill WebRTC's interleaved
    // stereo int16 buffer in place through the ADM render callback.
    static func deliver(_ buffer: CMSampleBuffer, to delegate: RTCAudioDeviceDelegate) {
        guard buffer.isValid, buffer.numSamples > 0,
              let asbd = buffer.formatDescription?.audioStreamBasicDescription,
              asbd.mFormatID == kAudioFormatLinearPCM, asbd.mBitsPerChannel == 32,
              asbd.mFormatFlags & kAudioFormatFlagIsFloat != 0,
              asbd.mSampleRate == 48_000, asbd.mChannelsPerFrame == 2 else { return }
        let frames = buffer.numSamples
        try? buffer.withAudioBufferList { channels, _ in
            let planar = asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved != 0
            guard channels.count == (planar ? 2 : 1),
                  let left = channels[0].mData?.assumingMemoryBound(to: Float.self),
                  let right = planar ? channels[1].mData?.assumingMemoryBound(to: Float.self) : left + 1,
                  channels.allSatisfy({ Int($0.mDataByteSize) >= frames * (planar ? 4 : 8) }) else { return }
            let stride = planar ? 1 : 2
            var stamp = AudioTimeStamp()
            stamp.mHostTime = CMClockConvertHostTimeToSystemUnits(buffer.presentationTimeStamp)
            stamp.mFlags = .hostTimeValid
            var flags = AudioUnitRenderActionFlags()
            _ = delegate.deliverRecordedData(&flags, &stamp, 1, UInt32(frames), nil, nil) { _, _, _, count, list, _ in
                let data = list.pointee.mBuffers
                guard let pcm = data.mData?.assumingMemoryBound(to: Int16.self),
                      Int(data.mDataByteSize) >= Int(count) * 4, Int(count) == frames else { return kAudio_ParamError }
                for i in 0..<frames {
                    pcm[i * 2] = sample(left[i * stride])
                    pcm[i * 2 + 1] = sample(right[i * stride])
                }
                return noErr
            }
        }
    }

    private static func sample(_ value: Float) -> Int16 {
        Int16(min(32767, max(-32768, value * 32768)))
    }
}
