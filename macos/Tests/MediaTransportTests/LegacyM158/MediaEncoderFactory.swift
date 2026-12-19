import VideoToolbox
import WebRTC
@testable import TailRemote

final class MediaEncoderFactory: NSObject, RTCVideoEncoderFactory {
    // The benchmark can select the SDK encoder for a stock comparison.
    private static let useNativeEncoders = ProcessInfo.processInfo.environment["TAILREMOTE_ENCODER"] != "stock"
    private static let h264Profiles = hardwareProfiles(kCMVideoCodecType_H264)
    private static let h264LowLatency = hardwareProfiles(kCMVideoCodecType_H264, lowLatency: true)
    private static let hevcProfiles = hardwareProfiles(kCMVideoCodecType_HEVC)
    private let h264Fallback = RTCVideoEncoderFactoryH264()

    private static func hardwareProfiles(_ type: CMVideoCodecType, lowLatency: Bool = false) -> [String] {
        var properties: CFDictionary?
        var spec = [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true]
        if lowLatency { spec[kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = true }
        let status = VTCopySupportedPropertyDictionaryForEncoder(width: 3840, height: 2160, codecType: type,
            encoderSpecification: spec as CFDictionary, encoderIDOut: nil, supportedPropertiesOut: &properties)
        guard status == noErr,
              let profile = (properties as NSDictionary?)?[kVTCompressionPropertyKey_ProfileLevel] as? NSDictionary,
              let names = profile[kVTPropertySupportedValueListKey] as? [String] else { return [] }
        return names
    }

    func createEncoder(_ info: RTCVideoCodecInfo) -> RTCVideoEncoder? {
        if Self.useNativeEncoders, info.name == "H265" {
            return TraceEncoder.wrap(VideoToolboxEncoder(codec: .hevcMain))
        }
        guard info.name == "H264" else { return nil }
        if Self.useNativeEncoders, info.parameters["packetization-mode"] == "1",
           let id = info.parameters["profile-level-id"], let level = H264HighLevel.formats[id] {
            return TraceEncoder.wrap(VideoToolboxEncoder(codec: .h264High(level)))
        }
        return TraceEncoder.wrap(h264Fallback.createEncoder(info))
    }

    func supportedCodecs() -> [RTCVideoCodecInfo] {
        Self.supportedCodecs()
    }

    class func supportedCodecs() -> [RTCVideoCodecInfo] {
        // M158 advertises level 3.1 on macOS. Query native 4K support before offering level 5.2.
        // Only expose hardware-backed H.265/H.264; drop CPU-only AV1/VP9/VP8 encoders.
        var codecs = RTCVideoEncoderFactoryH264().supportedCodecs()
            .filter { $0.name == "H264" }
            .map { codec in
                guard let id = codec.parameters["profile-level-id"] else { return codec }
                let profile: CFString
                switch id {
                case "42e01f": profile = kVTProfileLevel_H264_Baseline_5_2
                case "640c1f": profile = kVTProfileLevel_H264_High_5_2
                default: return codec
                }
                guard h264Profiles.contains(profile as String) else { return codec }
                var parameters = codec.parameters
                parameters["profile-level-id"] = id.prefix(4) + "34"
                return RTCVideoCodecInfo(name: codec.name, parameters: parameters)
            }
        if useNativeEncoders, h264LowLatency.contains(kVTProfileLevel_H264_High_5_2 as String) {
            // The low-latency encoder produces regular High; constrained profiles use M158.
            codecs.insert(RTCVideoCodecInfo(name: "H264", parameters: [
                "profile-level-id": "640034", "packetization-mode": "1", "level-asymmetry-allowed": "1"]), at: 0)
        }
        if useNativeEncoders, hevcProfiles.contains(kVTProfileLevel_HEVC_Main_AutoLevel as String) {
            codecs.insert(RTCVideoCodecInfo(name: "H265", parameters: [
                "profile-id": "1", "level-id": "156", "tier-flag": "0", "tx-mode": "SRST"]), at: 0)
        }
        return codecs
    }
}

final class NullVideoDecoderFactory: NSObject, RTCVideoDecoderFactory {
    func createDecoder(_ info: RTCVideoCodecInfo) -> RTCVideoDecoder? { nil }
    func supportedCodecs() -> [RTCVideoCodecInfo] { [] }
}
