import CoreMedia
import Foundation
import WebRTC

enum MediaAnnexB {
    private static let startCode = Data([0, 0, 0, 1])

    static func image(from sample: CMSampleBuffer, timestamp: UInt32, captureTimeMs: Int64,
                      rotation: RTCVideoRotation, screenshare: Bool) -> RTCEncodedImage? {
        guard let block = sample.dataBuffer, let format = sample.formatDescription,
              let headerSize = format.nalUnitHeaderLength, (1...4).contains(headerSize) else { return nil }

        let keyFrame = sample.sampleAttachments.first?[.notSync] as? Bool != true
        var bytes = Data()
        if keyFrame {
            for parameterSet in format.parameterSets {
                bytes.append(startCode)
                bytes.append(parameterSet)
            }
        }

        // VideoToolbox prefixes each NAL with its byte count. WebRTC expects Annex B.
        let size = block.dataLength
        bytes.reserveCapacity(bytes.count + size)
        var offset = 0
        while offset < size {
            var lengthBE: UInt32 = 0
            let status = withUnsafeMutableBytes(of: &lengthBE) { raw in
                CMBlockBufferCopyDataBytes(block, atOffset: offset, dataLength: headerSize,
                                           destination: raw.baseAddress! + (4 - headerSize))
            }
            offset += headerSize
            let length = Int(UInt32(bigEndian: lengthBE))
            guard status == noErr, length > 0, length <= size - offset else { return nil }

            bytes.append(startCode)
            let destination = bytes.count
            bytes.count += length
            let copied = bytes.withUnsafeMutableBytes { raw in
                CMBlockBufferCopyDataBytes(block, atOffset: offset, dataLength: length,
                                           destination: raw.baseAddress! + destination)
            }
            guard copied == noErr else { return nil }
            offset += length
        }

        let frame = RTCEncodedImage()
        frame.buffer = bytes
        frame.timeStamp = timestamp
        frame.captureTimeMs = captureTimeMs
        frame.encodedWidth = format.dimensions.width
        frame.encodedHeight = format.dimensions.height
        frame.frameType = keyFrame ? .videoFrameKey : .videoFrameDelta
        frame.rotation = rotation
        frame.contentType = screenshare ? .screenshare : .unspecified
        frame.flags = UInt8.max  // WebRTC VideoSendTiming::kInvalid
        frame.qp = -1
        return frame
    }
}
