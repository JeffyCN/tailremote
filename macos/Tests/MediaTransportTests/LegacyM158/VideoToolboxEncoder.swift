import VideoToolbox
import WebRTC
@testable import TailRemote

/// WebRTC controls bitrate, keyframe requests and RTP timestamps for both codecs.
final class VideoToolboxEncoder: NSObject, RTCVideoEncoder {
    enum Codec { case h264High(H264HighLevel), hevcMain }

    private static let keyframeLock = NSLock()
    private static var pendingKeyFrameBuffers: Set<ObjectIdentifier> = []

    static func requestKeyFrame(for pixelBuffer: CVPixelBuffer) {
        let id = ObjectIdentifier(pixelBuffer)
        keyframeLock.withLock {
            if pendingKeyFrameBuffers.count >= 32 { pendingKeyFrameBuffers.removeAll() }
            pendingKeyFrameBuffers.insert(id)
        }
    }

    private static func consumeKeyFrameRequest(for pixelBuffer: CVPixelBuffer) -> Bool {
        let id = ObjectIdentifier(pixelBuffer)
        return keyframeLock.withLock {
            pendingKeyFrameBuffers.remove(id) != nil
        }
    }

    private let codec: Codec
    private var session: VTCompressionSession?
    private var callback: RTCVideoEncoderCallback?
    private let packetInfo: RTCCodecSpecificInfo
    private var screenshare = true
    private var width: Int32 = 0
    private var height: Int32 = 0
    private var bitrate: UInt32 = 0
    private var fps: UInt32 = 0

    init(codec: Codec) {
        self.codec = codec
        switch codec {
        case .h264High:
            let h264 = RTCCodecSpecificInfoH264()
            h264.packetizationMode = .nonInterleaved
            packetInfo = h264
        case .hevcMain:
            packetInfo = HEVCPacketInfo()
        }
        super.init()
    }

    let supportsNativeHandle = true
    let applyAlignmentToAllSimulcastLayers = false
    let resolutionAlignment = 2
    func implementationName() -> String {
        switch codec {
        case .h264High: return "VideoToolbox Low Latency"
        case .hevcMain: return "VideoToolbox HEVC"
        }
    }
    func scalingSettings() -> RTCVideoEncoderQpThresholds? { nil }
    func setCallback(_ callback: RTCVideoEncoderCallback?) { self.callback = callback }

    func startEncode(with settings: RTCVideoEncoderSettings, numberOfCores: Int32) -> Int {
        _ = release()
        width = Int32(settings.width)
        height = Int32(settings.height)
        screenshare = settings.mode == .screensharing
        var specification = [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true]
        var properties: [CFString: CFTypeRef] = [
            kVTCompressionPropertyKey_RealTime: kCFBooleanTrue,
            kVTCompressionPropertyKey_AllowFrameReordering: kCFBooleanFalse,
            kVTCompressionPropertyKey_ColorPrimaries: kCVImageBufferColorPrimaries_ITU_R_709_2,
            kVTCompressionPropertyKey_TransferFunction: kCVImageBufferTransferFunction_ITU_R_709_2,
            kVTCompressionPropertyKey_YCbCrMatrix: kCVImageBufferYCbCrMatrix_ITU_R_709_2
        ]
        let type: CMVideoCodecType
        switch codec {
        case .h264High(let level):
            let blocks = ((Int(width) + 15) / 16) * ((Int(height) + 15) / 16)
            guard blocks <= level.maxBlocks, blocks * Int(settings.maxFramerate) <= level.maxBlocksPerSecond else { return -4 }
            properties[kVTCompressionPropertyKey_ProfileLevel] = level.profile
            type = kCMVideoCodecType_H264
            specification[kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = true
        case .hevcMain:
            // Match libwebrtc's long GOP. PLI requests still force the next keyframe.
            properties[kVTCompressionPropertyKey_MaxKeyFrameInterval] = 7200 as CFNumber
            properties[kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration] = 240 as CFNumber
            type = kCMVideoCodecType_HEVC
            properties[kVTCompressionPropertyKey_ProfileLevel] = kVTProfileLevel_HEVC_Main_AutoLevel
        }
        let attributes = [kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                          kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary
        let status = VTCompressionSessionCreate(allocator: nil, width: width, height: height,
            codecType: type, encoderSpecification: specification as CFDictionary,
            imageBufferAttributes: attributes, compressedDataAllocator: nil, outputCallback: nil,
            refcon: nil, compressionSessionOut: &session)
        guard status == noErr, let session else { return -1 }
        guard VTSessionSetProperties(session, propertyDictionary: properties as CFDictionary) == noErr else { return -1 }
        // Disable internal lookahead buffering so frames emit immediately without waiting for the next frame.
        _ = VTSessionSetProperty(session, key: kVTCompressionPropertyKey_MaxFrameDelayCount, value: 0 as CFNumber)
        _ = VTSessionSetProperty(session, key: kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, value: kCFBooleanTrue)
        return Int(setBitrate(settings.startBitrate, framerate: settings.maxFramerate))
    }

    func setBitrate(_ bitrateKbit: UInt32, framerate: UInt32) -> Int32 {
        guard let session else { return -1 }
        if fps != framerate {
            guard VTSessionSetProperty(session, key: kVTCompressionPropertyKey_ExpectedFrameRate,
                                       value: NSNumber(value: framerate)) == noErr else { return -1 }
            fps = framerate
        }
        if bitrate != bitrateKbit {
            guard VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AverageBitRate,
                                       value: NSNumber(value: UInt64(bitrateKbit) * 1000)) == noErr else { return -1 }
            bitrate = bitrateKbit
        }
        return 0
    }

    func encode(_ frame: RTCVideoFrame, codecSpecificInfo: RTCCodecSpecificInfo?, frameTypes: [NSNumber]) -> Int {
        guard let session, let callback, let buffer = frame.buffer as? RTCCVPixelBuffer else { return -1 }
        let image: CVPixelBuffer
        if buffer.requiresCropping() {
            guard let pool = VTCompressionSessionGetPixelBufferPool(session) else { return -1 }
            var cropped: CVPixelBuffer?
            guard CVPixelBufferPoolCreatePixelBuffer(nil, pool, &cropped) == kCVReturnSuccess,
                  let cropped else { return -1 }
            let bytes = Int(buffer.bufferSizeForCroppingAndScaling(toWidth: width, height: height))
            var scratch = [UInt8](repeating: 0, count: bytes)
            guard scratch.withUnsafeMutableBufferPointer({ buffer.cropAndScale(to: cropped, withTempBuffer: $0.baseAddress) }) else { return -1 }
            image = cropped
        } else {
            image = buffer.pixelBuffer
        }
        let keyframe = frameTypes.contains(NSNumber(value: RTCFrameType.videoFrameKey.rawValue))
            || Self.consumeKeyFrameRequest(for: buffer.pixelBuffer)
        let options = keyframe ? [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary : nil
        let rotation = frame.rotation, timestamp = UInt32(bitPattern: frame.timeStamp), captured = frame.timeStampNs / 1_000_000
        let pts = CMTime(value: frame.timeStampNs, timescale: 1_000_000_000)
        let status = VTCompressionSessionEncodeFrame(session, imageBuffer: image, presentationTimeStamp: pts,
            duration: .invalid, frameProperties: options, infoFlagsOut: nil) { [packetInfo, screenshare] status, flags, sample in
            guard status == noErr, !flags.contains(.frameDropped), let sample,
                  let encoded = MediaAnnexB.image(from: sample, timestamp: timestamp,
                      captureTimeMs: captured, rotation: rotation, screenshare: screenshare) else { return }
            _ = callback(encoded, packetInfo)
        }
        return status == noErr ? 0 : -1
    }

    func release() -> Int {
        if let session { VTCompressionSessionInvalidate(session) }
        session = nil
        bitrate = 0
        fps = 0
        return 0
    }
}

// RFC 7798 uses the negotiated payload type and the Annex B NAL headers.
private final class HEVCPacketInfo: NSObject, RTCCodecSpecificInfo {}
