import AVFoundation
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

// Extract the requested frame IDs from the host fixture's 60 fps movie.
// Match the sRGB color space used by Chrome's snapshot canvas.
@main
struct MovieReference {
    static func main() async throws {
        let arguments = CommandLine.arguments
        let asset = AVURLAsset(url: URL(fileURLWithPath: arguments[1]))
        let directory = URL(fileURLWithPath: arguments[2])
        let generator = AVAssetImageGenerator(asset: asset)
        generator.requestedTimeToleranceBefore = .zero
        generator.requestedTimeToleranceAfter = .zero

        for frame in arguments.dropFirst(3).compactMap(Int64.init) {
            let middle = CMTime(value: frame * 2 + 1, timescale: 120)
            let (image, _) = try await generator.image(at: middle)
            let context = CGContext(
                data: nil,
                width: image.width, height: image.height,
                bitsPerComponent: 8, bytesPerRow: 0,
                space: CGColorSpace(name: CGColorSpace.sRGB)!,
                bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue
            )!
            context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
            let file = directory.appendingPathComponent("\(frame).png")
            let writer = CGImageDestinationCreateWithURL(file as CFURL, UTType.png.identifier as CFString, 1, nil)!
            CGImageDestinationAddImage(writer, context.makeImage()!, nil)
            guard CGImageDestinationFinalize(writer) else { throw CocoaError(.fileWriteUnknown) }
        }
    }
}
