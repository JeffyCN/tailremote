import Foundation
import WebRTC
@testable import TailRemote

// M158 uses the same protocol for its built-in encoder and our test variants.
// Instrument the protocol boundary so both runs report comparable timestamps.
final class TraceEncoder: NSObject, RTCVideoEncoder {
    private let encoder: RTCVideoEncoder
    private let trace: FrameTrace

    static func wrap(_ encoder: RTCVideoEncoder?) -> RTCVideoEncoder? {
        guard let encoder, FrameTrace.directory != nil,
              let trace = FrameTrace(file: "encoder-\(UUID().uuidString).csv",
                        columns: "phase,monoMs,rtp,captureMs,bytes,width,height,key") else { return encoder }
        return TraceEncoder(encoder, trace)
    }

    private init(_ encoder: RTCVideoEncoder, _ trace: FrameTrace) {
        self.encoder = encoder
        self.trace = trace
    }

    func setCallback(_ callback: RTCVideoEncoderCallback?) {
        guard let callback else { encoder.setCallback(nil); return }
        encoder.setCallback { [trace] image, info in
            trace.append("out,\(FrameTrace.nowMs),\(image.timeStamp),\(image.captureTimeMs),\(image.buffer.count),\(image.encodedWidth),\(image.encodedHeight),\(image.frameType == .videoFrameKey ? 1 : 0)")
            return callback(image, info)
        }
    }

    func startEncode(with settings: RTCVideoEncoderSettings, numberOfCores: Int32) -> Int {
        encoder.startEncode(with: settings, numberOfCores: numberOfCores)
    }
    func release() -> Int {
        let status = encoder.release()
        trace.flush()
        return status
    }
    func encode(_ frame: RTCVideoFrame, codecSpecificInfo info: RTCCodecSpecificInfo?, frameTypes: [NSNumber]) -> Int {
        let key = frameTypes.contains(NSNumber(value: RTCFrameType.videoFrameKey.rawValue))
        trace.append("in,\(FrameTrace.nowMs),\(UInt32(bitPattern: frame.timeStamp)),\(Double(frame.timeStampNs) / 1_000_000),0,\(frame.width),\(frame.height),\(key ? 1 : 0)")
        return encoder.encode(frame, codecSpecificInfo: info, frameTypes: frameTypes)
    }
    func setBitrate(_ bitrateKbit: UInt32, framerate: UInt32) -> Int32 {
        encoder.setBitrate(bitrateKbit, framerate: framerate)
    }
    func implementationName() -> String { encoder.implementationName() }
    func scalingSettings() -> RTCVideoEncoderQpThresholds? { encoder.scalingSettings() }
    var resolutionAlignment: Int { encoder.resolutionAlignment }
    var applyAlignmentToAllSimulcastLayers: Bool { encoder.applyAlignmentToAllSimulcastLayers }
    var supportsNativeHandle: Bool { encoder.supportsNativeHandle }
}
