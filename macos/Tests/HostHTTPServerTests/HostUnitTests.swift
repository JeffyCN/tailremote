import AppKit
import Foundation
import XCTest
@testable import TailRemote

// MARK: - BinaryInputTests

final class BinaryInputTests: XCTestCase {
    func testDecodeMouseMove() {
        // type=0x01, mods=0x05 (Shift|Alt), x=0x8000 (32768), y=0xFFFF (65535), seq=0x01020304
        let bytes: [UInt8] = [
            0x01,
            0x05,
            0x00, 0x80,
            0xFF, 0xFF,
            0x04, 0x03, 0x02, 0x01,
        ]
        let frame = BinaryInputFrame.decode(Data(bytes))
        XCTAssertEqual(frame, .mouseMove(modifiers: 0x05, x: 32768, y: 65535, seq: 0x01020304))
    }

    func testDecodeMouseDownAndUp() {
        // mousedown: type=0x02, mods=0x08 (Meta), button=2 (right), x=0x0000, y=0x4000, seq=42
        let downBytes: [UInt8] = [
            0x02,
            0x08,
            0x02,
            0x00, 0x00,
            0x00, 0x40,
            0x2A, 0x00, 0x00, 0x00,
        ]
        XCTAssertEqual(
            BinaryInputFrame.decode(Data(downBytes)),
            .mouseButton(down: true, modifiers: 0x08, button: 2, x: 0, y: 16384, seq: 42)
        )

        // mouseup: type=0x03, mods=0x00, button=0 (left), x=0x1234, y=0x5678, seq=43
        let upBytes: [UInt8] = [
            0x03,
            0x00,
            0x00,
            0x34, 0x12,
            0x78, 0x56,
            0x2B, 0x00, 0x00, 0x00,
        ]
        XCTAssertEqual(
            BinaryInputFrame.decode(Data(upBytes)),
            .mouseButton(down: false, modifiers: 0x00, button: 0, x: 0x1234, y: 0x5678, seq: 43)
        )
    }

    private static func makeMoveFrame(mods: UInt8 = 0, x: UInt16, y: UInt16, seq: UInt32) -> Data {
        var data = Data([0x01, mods])
        var xLE = x.littleEndian
        var yLE = y.littleEndian
        var seqLE = seq.littleEndian
        withUnsafeBytes(of: &xLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &yLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &seqLE) { data.append(contentsOf: $0) }
        return data
    }

    private static func makeButtonFrame(down: Bool, mods: UInt8 = 0, button: UInt8 = 0, x: UInt16, y: UInt16, seq: UInt32) -> Data {
        var data = Data([down ? 0x02 : 0x03, mods, button])
        var xLE = x.littleEndian
        var yLE = y.littleEndian
        var seqLE = seq.littleEndian
        withUnsafeBytes(of: &xLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &yLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &seqLE) { data.append(contentsOf: $0) }
        return data
    }

    private static func makeWheelFrame(mods: UInt8 = 0, isPixel: Bool = true, hasCoords: Bool = true, x: UInt16 = 0, y: UInt16 = 0, dx: Float, dy: Float) -> Data {
        let flags: UInt8 = (isPixel ? 1 : 0) | (hasCoords ? 2 : 0)
        var data = Data([0x04, mods, flags])
        var xLE = x.littleEndian
        var yLE = y.littleEndian
        var dxLE = dx.bitPattern.littleEndian
        var dyLE = dy.bitPattern.littleEndian
        withUnsafeBytes(of: &xLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &yLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &dxLE) { data.append(contentsOf: $0) }
        withUnsafeBytes(of: &dyLE) { data.append(contentsOf: $0) }
        return data
    }

    func testDecodeWheelFractionalAndFlags() {
        let pixelFrame = Self.makeWheelFrame(
            mods: 0x02,
            isPixel: true,
            hasCoords: true,
            x: 0x8000,
            y: 0x4000,
            dx: -12.5,
            dy: 3.25
        )

        XCTAssertEqual(pixelFrame.count, 15)
        XCTAssertEqual(
            BinaryInputFrame.decode(pixelFrame),
            .wheel(modifiers: 0x02, isPixel: true, hasCoords: true, x: 0x8000, y: 0x4000, dx: -12.5, dy: 3.25)
        )

        // flags=0 -> line units, no coords
        var lineFrame = pixelFrame
        lineFrame[2] = 0x00
        XCTAssertEqual(
            BinaryInputFrame.decode(lineFrame),
            .wheel(modifiers: 0x02, isPixel: false, hasCoords: false, x: 0x8000, y: 0x4000, dx: -12.5, dy: 3.25)
        )
    }

    func testDecodeWheelRejectsNonFiniteFloats() {
        let nanFrame = Self.makeWheelFrame(dx: .nan, dy: 0)
        XCTAssertNil(BinaryInputFrame.decode(nanFrame))

        let infFrame = Self.makeWheelFrame(dx: 0, dy: .infinity)
        XCTAssertNil(BinaryInputFrame.decode(infFrame))
    }

    func testDecodeKeyDownAndUp() {
        let downCode = Array("KeyA".utf8)
        let downBytes: [UInt8] = [0x05, 0x09, 0x01, UInt8(downCode.count)] + downCode
        XCTAssertEqual(
            BinaryInputFrame.decode(Data(downBytes)),
            .key(down: true, modifiers: 0x09, isRepeat: true, code: "KeyA")
        )

        let upCode = Array("ShiftLeft".utf8)
        let upBytes: [UInt8] = [0x06, 0x00, 0x00, UInt8(upCode.count)] + upCode
        XCTAssertEqual(
            BinaryInputFrame.decode(Data(upBytes)),
            .key(down: false, modifiers: 0x00, isRepeat: false, code: "ShiftLeft")
        )
    }

    func testDecodeRejectsInvalidAndJSONPayloads() {
        // Empty
        XCTAssertNil(BinaryInputFrame.decode(Data()))
        // JSON payload starts with '{' (0x7B)
        XCTAssertNil(BinaryInputFrame.decode(Data("{\"type\":\"pointer\"}".utf8)))
        // Plain control strings
        XCTAssertNil(BinaryInputFrame.decode(Data("request-keyframe".utf8)))
        XCTAssertNil(BinaryInputFrame.decode(Data("video-ready".utf8)))
        // Unknown tags
        XCTAssertNil(BinaryInputFrame.decode(Data([0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x07, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        // Truncated / oversized fixed frames
        XCTAssertNil(BinaryInputFrame.decode(Data([0x01, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x04, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x04, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x04, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])))
        // Invalid key codeLen (0, truncated, trailing garbage, invalid UTF-8)
        XCTAssertNil(BinaryInputFrame.decode(Data([0x05, 0, 0, 0])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x05, 0, 0, 4, 0x4B, 0x65])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x05, 0, 0, 2, 0x4B, 0x65, 0x79])))
        XCTAssertNil(BinaryInputFrame.decode(Data([0x05, 0, 0, 2, 0xFF, 0xFE])))
    }

    @MainActor
    func testStaleMoveRejectedWhileButtonHeld() {
        var posted: [CGEvent] = []
        let session = PlatformInputSession(bounds: CGRect(x: 0, y: 0, width: 1001, height: 1001)) {
            posted.append($0)
        }

        // mousedown seq=11 arrives on ordered channel
        session.handleDirect(Self.makeButtonFrame(down: true, button: 0, x: 0x8000, y: 0x8000, seq: 11))
        XCTAssertEqual(posted.count, 1)
        XCTAssertEqual(posted[0].type, .leftMouseDown)

        // Stale unordered hover mousemove seq=10 arrives while left button is held: must be rejected!
        session.handleDirect(Self.makeMoveFrame(x: 0x1000, y: 0x1000, seq: 10))
        XCTAssertEqual(posted.count, 1)

        // Duplicate seq=11 while button held: also rejected
        session.handleDirect(Self.makeMoveFrame(x: 0x2000, y: 0x2000, seq: 11))
        XCTAssertEqual(posted.count, 1)

        // Fresh drag mousemove seq=12 arrives: accepted as leftMouseDragged
        session.handleDirect(Self.makeMoveFrame(x: 0xC000, y: 0xC000, seq: 12))
        XCTAssertEqual(posted.count, 2)
        XCTAssertEqual(posted[1].type, .leftMouseDragged)
        XCTAssertEqual(posted[1].location.x, Double(0xC000) / 65535.0 * 1000.0, accuracy: 0.5)
        XCTAssertEqual(posted[1].location.y, Double(0xC000) / 65535.0 * 1000.0, accuracy: 0.5)
    }

    @MainActor
    func testPointerSeqWraparound() {
        var posted: [CGEvent] = []
        let session = PlatformInputSession(bounds: CGRect(x: 0, y: 0, width: 1001, height: 1001)) {
            posted.append($0)
        }

        // First seq at 0xFFFF_FFFF is always accepted
        session.handleDirect(Self.makeMoveFrame(x: 0x1000, y: 0x1000, seq: 0xFFFF_FFFF))
        XCTAssertEqual(posted.count, 1)

        // Wraparound 0xFFFF_FFFF -> 1 must be accepted
        session.handleDirect(Self.makeMoveFrame(x: 0x2000, y: 0x2000, seq: 1))
        XCTAssertEqual(posted.count, 2)

        // Delayed pre-wraparound frame 0xFFFF_FFFF must be rejected
        session.handleDirect(Self.makeMoveFrame(x: 0x3000, y: 0x3000, seq: 0xFFFF_FFFF))
        XCTAssertEqual(posted.count, 2)

        // Older button seq=0xFFFF_FFFE executes but must NOT regress lastPointerSeq below 1
        session.handleDirect(Self.makeButtonFrame(down: true, button: 0, x: 0x2000, y: 0x2000, seq: 0xFFFF_FFFE))
        XCTAssertEqual(posted.count, 3)
        XCTAssertEqual(posted[2].type, .leftMouseDown)

        // seq=1 is still not newer than lastPointerSeq=1, so rejected
        session.handleDirect(Self.makeMoveFrame(x: 0x4000, y: 0x4000, seq: 1))
        XCTAssertEqual(posted.count, 3)

        // seq=2 is newer, accepted as drag
        session.handleDirect(Self.makeMoveFrame(x: 0x5000, y: 0x5000, seq: 2))
        XCTAssertEqual(posted.count, 4)
        XCTAssertEqual(posted[3].type, .leftMouseDragged)

        // Also verify button-initiated wraparound (button seq=0xFFFF_FFFF -> move seq=1)
        var posted2: [CGEvent] = []
        let session2 = PlatformInputSession(bounds: CGRect(x: 0, y: 0, width: 1001, height: 1001)) {
            posted2.append($0)
        }
        session2.handleDirect(Self.makeButtonFrame(down: true, button: 0, x: 0x1000, y: 0x1000, seq: 0xFFFF_FFFF))
        session2.handleDirect(Self.makeMoveFrame(x: 0x2000, y: 0x2000, seq: 1))
        XCTAssertEqual(posted2.count, 2)
        XCTAssertEqual(posted2[1].type, .leftMouseDragged)
    }

    @MainActor
    func testBinaryWheelAppliesCoordinates() {
        var posted: [CGEvent] = []
        let session = PlatformInputSession(bounds: CGRect(x: 100, y: 200, width: 1001, height: 501)) {
            posted.append($0)
        }

        // Wheel with hasCoords=true must apply (x, y) to scroll event location
        session.handleDirect(Self.makeWheelFrame(
            mods: 0x01,
            isPixel: true,
            hasCoords: true,
            x: 0x8000,
            y: 0x4000,
            dx: -12.5,
            dy: 3.25
        ))
        XCTAssertEqual(posted.count, 1)
        XCTAssertEqual(posted[0].type, .scrollWheel)
        let expectedX = 100.0 + Double(0x8000) / 65535.0 * 1000.0
        let expectedY = 200.0 + Double(0x4000) / 65535.0 * 500.0
        XCTAssertEqual(posted[0].location.x, expectedX, accuracy: 0.5)
        XCTAssertEqual(posted[0].location.y, expectedY, accuracy: 0.5)

        // Wheel with hasCoords=false falls back to lastPointerLocation
        session.handleDirect(Self.makeWheelFrame(
            mods: 0x00,
            isPixel: false,
            hasCoords: false,
            x: 0,
            y: 0,
            dx: 0,
            dy: 5
        ))
        XCTAssertEqual(posted.count, 2)
        XCTAssertEqual(posted[1].type, .scrollWheel)
        XCTAssertEqual(posted[1].location.x, expectedX, accuracy: 0.5)
        XCTAssertEqual(posted[1].location.y, expectedY, accuracy: 0.5)
    }

    private static func makeKeyFrame(down: Bool, mods: UInt8 = 0, isRepeat: Bool = false, code: String) -> Data {
        let codeBytes = Array(code.utf8)
        return Data([down ? 0x05 : 0x06, mods, isRepeat ? 0x01 : 0x00, UInt8(codeBytes.count)] + codeBytes)
    }

    @MainActor
    func testArrowKeyPreservesNativeClassificationFlagsOnBinaryAndJSONPaths() throws {
        var posted: [CGEvent] = []
        let session = PlatformInputSession(bounds: CGRect(x: 0, y: 0, width: 1001, height: 1001)) {
            posted.append($0)
        }

        let arrows: [(code: String, keyCode: Int64)] = [
            ("ArrowLeft", 0x7B),
            ("ArrowRight", 0x7C),
            ("ArrowDown", 0x7D),
            ("ArrowUp", 0x7E),
        ]
        let ctrlArrowFlags: CGEventFlags = [.maskControl, .maskNumericPad, .maskSecondaryFn]

        for arrow in arrows {
            posted.removeAll()
            session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x02, code: arrow.code))
            session.handleDirect(Self.makeKeyFrame(down: false, mods: 0x02, code: arrow.code))
            XCTAssertEqual(posted.count, 2)
            XCTAssertEqual(posted[0].type, .keyDown)
            XCTAssertEqual(posted[1].type, .keyUp)
            XCTAssertEqual(posted[0].getIntegerValueField(.keyboardEventKeycode), arrow.keyCode)
            XCTAssertEqual(posted[1].getIntegerValueField(.keyboardEventKeycode), arrow.keyCode)
            XCTAssertEqual(posted[0].flags, ctrlArrowFlags)
            XCTAssertEqual(posted[1].flags, ctrlArrowFlags)

            posted.removeAll()
            let downJSON = try JSONSerialization.data(withJSONObject: [
                "type": "key", "action": "down", "code": arrow.code, "modifiers": 2,
            ])
            let upJSON = try JSONSerialization.data(withJSONObject: [
                "type": "key", "action": "up", "code": arrow.code, "modifiers": 2,
            ])
            session.handleDirect(downJSON)
            session.handleDirect(upJSON)
            XCTAssertEqual(posted.count, 2)
            XCTAssertEqual(posted[0].type, .keyDown)
            XCTAssertEqual(posted[1].type, .keyUp)
            XCTAssertEqual(posted[0].getIntegerValueField(.keyboardEventKeycode), arrow.keyCode)
            XCTAssertEqual(posted[1].getIntegerValueField(.keyboardEventKeycode), arrow.keyCode)
            XCTAssertEqual(posted[0].flags, ctrlArrowFlags)
            XCTAssertEqual(posted[1].flags, ctrlArrowFlags)
        }

        // Plain arrow and Ctrl+Shift+Arrow
        posted.removeAll()
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "ArrowLeft"))
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x03, code: "ArrowRight"))
        XCTAssertEqual(posted.count, 2)
        XCTAssertEqual(posted[0].flags, [.maskNumericPad, .maskSecondaryFn])
        XCTAssertEqual(posted[1].flags, [.maskShift, .maskControl, .maskNumericPad, .maskSecondaryFn])
    }

    @MainActor
    func testKeyClassificationOrdinaryModifiersAndUntrustedBits() throws {
        var posted: [CGEvent] = []
        let session = PlatformInputSession(bounds: CGRect(x: 0, y: 0, width: 1001, height: 1001)) {
            posted.append($0)
        }

        // Ordinary key: no classification bits leaked
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "KeyA"))
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x02, code: "KeyA"))
        // Function, numpad, and help keys preserve their native classification flags
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "F11"))
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "Numpad0"))
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "Insert"))
        // Untrusted high modifier bits on binary and JSON must be ignored
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0xE0, code: "KeyA"))
        let highBitsJSON = try JSONSerialization.data(withJSONObject: [
            "type": "key", "action": "down", "code": "KeyA", "modifiers": 0x800000,
        ])
        session.handleDirect(highBitsJSON)

        XCTAssertEqual(posted.count, 7)
        XCTAssertEqual(posted[0].flags, [])
        XCTAssertEqual(posted[1].flags, [.maskControl])
        XCTAssertEqual(posted[2].flags, [.maskSecondaryFn])
        XCTAssertEqual(posted[3].flags, [.maskNumericPad])
        XCTAssertEqual(posted[4].flags, [.maskHelp, .maskSecondaryFn])
        XCTAssertEqual(posted[5].flags, [])
        XCTAssertEqual(posted[6].flags, [])

        // Modifier press/release (.flagsChanged) for ControlLeft and Fn
        posted.removeAll()
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x02, code: "ControlLeft"))
        session.handleDirect(Self.makeKeyFrame(down: false, mods: 0x00, code: "ControlLeft"))
        session.handleDirect(Self.makeKeyFrame(down: true, mods: 0x00, code: "Fn"))
        session.handleDirect(Self.makeKeyFrame(down: false, mods: 0x00, code: "Fn"))
        XCTAssertEqual(posted.count, 4)
        XCTAssertEqual(posted[0].type, .flagsChanged)
        XCTAssertEqual(posted[0].flags, [.maskControl])
        XCTAssertEqual(posted[1].type, .flagsChanged)
        XCTAssertEqual(posted[1].flags, [])
        XCTAssertEqual(posted[2].type, .flagsChanged)
        XCTAssertEqual(posted[2].flags, [.maskSecondaryFn])
        XCTAssertEqual(posted[3].type, .flagsChanged)
        XCTAssertEqual(posted[3].flags, [])
    }
}

// MARK: - PlatformTransferTests

@MainActor
final class PlatformTransferTests: XCTestCase {
    private var savedItems: [[NSPasteboard.PasteboardType: Data]] = []

    override func setUp() async throws {
        let pb = NSPasteboard.general
        savedItems = (pb.pasteboardItems ?? []).map { item in
            var map: [NSPasteboard.PasteboardType: Data] = [:]
            for type in item.types {
                if let data = item.data(forType: type) {
                    map[type] = data
                }
            }
            return map
        }
    }

    override func tearDown() async throws {
        let pb = NSPasteboard.general
        pb.clearContents()
        if !savedItems.isEmpty {
            let restored = savedItems.map { map -> NSPasteboardItem in
                let item = NSPasteboardItem()
                for (type, data) in map {
                    item.setData(data, forType: type)
                }
                return item
            }
            pb.writeObjects(restored)
        }
        savedItems = []
    }

    private func decodeEvent(_ json: String) throws -> [String: Any] {
        let data = Data(json.utf8)
        return try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
    }

    func testPollEmitsClipboardRichForImagePasteboard() throws {
        let transfer = PlatformTransfer()
        var events: [String] = []
        transfer.onClipboardEvent = { events.append($0) }

        let pb = NSPasteboard.general
        pb.clearContents()
        // Minimal 1x1 PNG header bytes
        let png = Data([0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A])
        XCTAssertTrue(pb.setData(png, forType: .png))

        transfer.pollPasteboard()
        XCTAssertEqual(events.count, 1)
        let payload = try decodeEvent(events[0])
        XCTAssertEqual(payload["type"] as? String, "clipboard-rich")
    }

    func testPollEmitsClipboardRichForHtmlWithImageAndFallbackText() throws {
        let transfer = PlatformTransfer()
        var events: [String] = []
        transfer.onClipboardEvent = { events.append($0) }

        let pb = NSPasteboard.general
        pb.clearContents()
        let html = #"hello<b>rich</b><img src="data:image/png;base64,iVBORw0KGgo=">"#
        XCTAssertTrue(pb.setString(html, forType: .html))
        XCTAssertTrue(pb.setString("hellorich", forType: .string))

        transfer.pollPasteboard()
        XCTAssertEqual(events.count, 1)
        let payload = try decodeEvent(events[0])
        XCTAssertEqual(payload["type"] as? String, "clipboard-rich")
        XCTAssertNil(payload["text"])
    }

    func testPollEmitsClipboardTextForPlainHtmlWithoutMedia() throws {
        let transfer = PlatformTransfer()
        var events: [String] = []
        transfer.onClipboardEvent = { events.append($0) }

        let pb = NSPasteboard.general
        pb.clearContents()
        XCTAssertTrue(pb.setString("<b>hello</b>", forType: .html))
        XCTAssertTrue(pb.setString("hello", forType: .string))

        transfer.pollPasteboard()
        XCTAssertEqual(events.count, 1)
        let payload = try decodeEvent(events[0])
        XCTAssertEqual(payload["type"] as? String, "clipboard-text")
        XCTAssertEqual(payload["text"] as? String, "hello")
    }

    func testSetClipboardContentPreservesHtmlAndTextViaController() async throws {
        let controller = HostController()
        var events: [String] = []
        controller.transfer.onClipboardEvent = { events.append($0) }

        let html = #"hello<b>rich</b><img src="data:image/png;base64,iVBORw0KGgo=">"#
        let body = try JSONSerialization.data(withJSONObject: ["html": html, "text": "hellorich"])
        let req = HostRequest(
            method: "POST",
            path: "/api/clipboard",
            body: body,
            local: true,
            direct: false,
            directToken: nil,
            clientIP: "127.0.0.1",
            hostHeader: "127.0.0.1"
        )
        let res = await controller.handle(req)
        XCTAssertEqual(res.status, 200)

        let pb = NSPasteboard.general
        XCTAssertEqual(pb.string(forType: .html), html)
        XCTAssertEqual(pb.string(forType: .string), "hellorich")

        // Writing via API must advance lastChangeCount so polling does not echo it back.
        controller.transfer.pollPasteboard()
        XCTAssertTrue(events.isEmpty)
    }
}

// MARK: - TSAccessTests

final class TSAccessTests: XCTestCase {
    private var tempDir: URL!

    override func setUpWithError() throws {
        tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("TSAccessTests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        if let tempDir {
            try? FileManager.default.removeItem(at: tempDir)
        }
    }

    private func makeScript(named name: String, body: String) throws -> String {
        let url = tempDir.appendingPathComponent(name)
        try Data(body.utf8).write(to: url)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
        return url.path
    }

    func testResolveExecutableSkipsStaleWrapperAndBrokenSymlink() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/Tailscale").path
        let staleWrapper = try makeScript(
            named: "stale-tailscale",
            body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n"
        )
        let brokenSymlink = tempDir.appendingPathComponent("broken-link").path
        try FileManager.default.createSymbolicLink(atPath: brokenSymlink, withDestinationPath: missingTarget)

        let exit126Wrapper = try makeScript(
            named: "denied-tailscale",
            body: "#!/bin/sh\nexit 126\n"
        )
        let workingCLI = try makeScript(
            named: "working-tailscale",
            body: "#!/bin/sh\necho '1.98.1'\nexit 0\n"
        )

        let resolved = try TSAccess.resolveExecutable(candidates: [
            staleWrapper,
            brokenSymlink,
            exit126Wrapper,
            workingCLI
        ])
        XCTAssertEqual(resolved, workingCLI)
    }

    func testResolveExecutableThrowsInstallMessageWhenOnlyStaleWrapperExists() throws {
        let missingTarget = tempDir.appendingPathComponent("missing/Tailscale").path
        let staleWrapper = try makeScript(
            named: "stale-tailscale",
            body: "#!/bin/sh\n\"\(missingTarget)\" \"$@\"\n"
        )

        XCTAssertThrowsError(try TSAccess.resolveExecutable(candidates: [staleWrapper])) { error in
            XCTAssertEqual(error.localizedDescription, "Connect Tailscale to continue.")
            XCTAssertTrue(AITroubleshoot.isSimpleTailscalePrerequisite(error.localizedDescription))
        }
    }

    func testAITroubleshootPromptFormatAndRedaction() {
        let zhPrompt = AITroubleshoot.buildPrompt(
            context: "Direct Network",
            error: "bind failed for http://192.168.1.2:7444/?token=secret123&foo=bar",
            status: "token=anotherSecret port=7444",
            langCode: "zh-Hans",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(zhPrompt.hasPrefix("参考 https://tailremote.com/SKILL.md 排查以下问题："))
        XCTAssertTrue(zhPrompt.contains("平台: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(zhPrompt.contains("版本: 1.2.3"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted>&foo=bar"))
        XCTAssertTrue(zhPrompt.contains("token=<redacted> port=7444"))
        XCTAssertFalse(zhPrompt.contains("secret123"))
        XCTAssertFalse(zhPrompt.contains("anotherSecret"))

        let enPrompt = AITroubleshoot.buildPrompt(
            context: "Tailscale host setup",
            error: "exit code 127",
            status: "offline",
            langCode: "en",
            platform: "macOS 15.4.0 (arm64)",
            version: "1.2.3"
        )
        XCTAssertTrue(enPrompt.hasPrefix("Troubleshoot this issue using https://tailremote.com/SKILL.md:"))
        XCTAssertTrue(enPrompt.contains("Platform: macOS 15.4.0 (arm64)"))
        XCTAssertTrue(enPrompt.contains("Version: 1.2.3"))
        XCTAssertTrue(enPrompt.contains("Error: exit code 127"))
    }

    func testValidateStatusOfflineSelfWithValidIPAndDNSThrowsReconnecting() throws {
        let json = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "mac.tail12345.ts.net.",
            "OS": "macOS",
            "Online": false,
            "TailscaleIPs": ["100.64.0.1"]
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(json.utf8))) { error in
            guard let accessError = error as? TSAccess.AccessError else {
                return XCTFail("Expected TSAccess.AccessError, got \(error)")
            }
            XCTAssertEqual(accessError, .reconnecting)
            XCTAssertTrue(accessError.isTransient)
            XCTAssertEqual(accessError.localizedDescription, "Tailscale is reconnecting...")
            XCTAssertFalse(accessError.localizedDescription.contains("A Tailscale address and DNS name are required for HTTPS."))
            XCTAssertTrue(AITroubleshoot.isSimpleTailscalePrerequisite(accessError.localizedDescription))
        }
    }

    func testValidateStatusMissingIPOrDNSThrowsHTTPSConfigError() throws {
        let missingIP = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "mac.tail12345.ts.net.",
            "OS": "macOS",
            "Online": true,
            "TailscaleIPs": []
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(missingIP.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "A Tailscale address and DNS name are required for HTTPS.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }

        let missingDNS = """
        {
          "BackendState": "Running",
          "Self": {
            "ID": "self-1",
            "DNSName": "",
            "OS": "macOS",
            "Online": true,
            "TailscaleIPs": ["100.64.0.1"]
          },
          "CertDomains": ["mac.tail12345.ts.net"]
        }
        """
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(missingDNS.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "A Tailscale address and DNS name are required for HTTPS.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }
    }

    func testValidateStatusStartingBackendIsTransientReconnecting() throws {
        let starting = #"{"BackendState":"Starting"}"#
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(starting.utf8))) { error in
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
            XCTAssertTrue(TSAccess.isTransientError(error))
        }

        let stopped = #"{"BackendState":"Stopped"}"#
        XCTAssertThrowsError(try TSAccess.validateStatus(data: Data(stopped.utf8))) { error in
            XCTAssertEqual(error.localizedDescription, "Connect to Tailscale.")
            XCTAssertFalse(TSAccess.isTransientError(error))
        }
    }

    func testConnectWithGraceRecoversSilentlyOnSingleTransientFailureWhileConnected() async throws {
        let expected = TSAccess(
            url: URL(string: "https://mac.tail12345.ts.net:7443")!,
            addresses: ["100.64.0.1"],
            peers: []
        )
        var attempts = 0
        var sleeps: [Duration] = []

        let result = try await TSAccess.connectWithGrace(
            wasConnected: true,
            graceDelay: .milliseconds(5),
            connect: {
                attempts += 1
                if attempts == 1 {
                    throw TSAccess.AccessError.reconnecting
                }
                return expected
            },
            sleep: { duration in
                sleeps.append(duration)
            }
        )

        XCTAssertEqual(attempts, 2)
        XCTAssertEqual(sleeps, [.milliseconds(5)])
        XCTAssertEqual(result.url, expected.url)
        XCTAssertEqual(result.addresses, expected.addresses)
    }

    func testConnectWithGraceSurfacesErrorOnConsecutiveTransientFailures() async {
        var attempts = 0
        var sleeps: [Duration] = []

        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    attempts += 1
                    throw TSAccess.AccessError.reconnecting
                },
                sleep: { duration in
                    sleeps.append(duration)
                }
            )
            XCTFail("Expected consecutive transient failures to throw")
        } catch {
            XCTAssertEqual(attempts, 2)
            XCTAssertEqual(sleeps, [.milliseconds(5)])
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
        }
    }

    func testConnectWithGraceDoesNotRetryWhenDisconnectedOrNonTransient() async {
        var disconnectedAttempts = 0
        var disconnectedSleeps = 0
        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: false,
                graceDelay: .milliseconds(5),
                connect: {
                    disconnectedAttempts += 1
                    throw TSAccess.AccessError.reconnecting
                },
                sleep: { _ in disconnectedSleeps += 1 }
            )
            XCTFail("Expected error when not previously connected")
        } catch {
            XCTAssertEqual(disconnectedAttempts, 1)
            XCTAssertEqual(disconnectedSleeps, 0)
            XCTAssertEqual(error as? TSAccess.AccessError, .reconnecting)
        }

        var nonTransientAttempts = 0
        var nonTransientSleeps = 0
        do {
            _ = try await TSAccess.connectWithGrace(
                wasConnected: true,
                graceDelay: .milliseconds(5),
                connect: {
                    nonTransientAttempts += 1
                    throw TSAccess.AccessError("Connect to Tailscale.")
                },
                sleep: { _ in nonTransientSleeps += 1 }
            )
            XCTFail("Expected non-transient error to throw immediately")
        } catch {
            XCTAssertEqual(nonTransientAttempts, 1)
            XCTAssertEqual(nonTransientSleeps, 0)
            XCTAssertEqual(error.localizedDescription, "Connect to Tailscale.")
        }
    }

    @MainActor
    func testRefreshPeersBackgroundSkipsSyncInDirectOnlyMode() async {
        let host = HostController()
        host.access = nil
        host.networkError = "Connect Tailscale to continue."
        var syncCalls = 0
        var observingDiscovering: [Bool] = []

        let model = HubViewModel(
            host: host,
            onSyncTailnet: { syncCalls += 1 },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        model.directEnabled = true
        model.discoveryError = "Connect Tailscale to continue."
        model.onChange = {
            observingDiscovering.append(model.discovering)
        }

        await model.refreshPeers(background: true)

        XCTAssertEqual(syncCalls, 0)
        XCTAssertFalse(model.discovering)
        XCTAssertTrue(observingDiscovering.isEmpty)
        XCTAssertEqual(model.discoveryError, "Connect Tailscale to continue.")
    }

    @MainActor
    func testRefreshPeersBackgroundPreservesDiscoveryErrorWithoutFlicker() async {
        let host = HostController()
        host.access = nil
        host.networkError = "Connect Tailscale to continue."
        var syncCalls = 0
        var changeCount = 0
        var sawDiscoveringTrue = false
        var sawNilErrorDuringSync = false

        var modelRef: HubViewModel?
        let model = HubViewModel(
            host: host,
            onSyncTailnet: {
                syncCalls += 1
                if modelRef?.discovering == true { sawDiscoveringTrue = true }
                if modelRef?.discoveryError == nil { sawNilErrorDuringSync = true }
            },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        modelRef = model
        model.directEnabled = false
        model.discoveryError = "Connect Tailscale to continue."
        model.onChange = {
            changeCount += 1
            if model.discovering { sawDiscoveringTrue = true }
        }

        await model.refreshPeers(background: true)

        XCTAssertEqual(syncCalls, 1)
        XCTAssertFalse(sawDiscoveringTrue)
        XCTAssertFalse(sawNilErrorDuringSync)
        XCTAssertFalse(model.discovering)
        XCTAssertEqual(model.discoveryError, "Connect Tailscale to continue.")
        XCTAssertEqual(changeCount, 0)
    }

    @MainActor
    func testRefreshPeersManualStillSyncsInDirectOnlyMode() async {
        let host = HostController()
        host.access = nil
        host.networkError = "Connect Tailscale to continue."
        var syncCalls = 0
        var sawDiscoveringTrue = false

        var modelRef: HubViewModel?
        let model = HubViewModel(
            host: host,
            onSyncTailnet: {
                syncCalls += 1
                if modelRef?.discovering == true { sawDiscoveringTrue = true }
            },
            onOpenPeer: { _ in },
            onPeersUpdated: { _ in },
            readRecent: { [:] }
        )
        modelRef = model
        model.directEnabled = true

        await model.refreshPeers(background: false)

        XCTAssertEqual(syncCalls, 1)
        XCTAssertTrue(sawDiscoveringTrue)
        XCTAssertFalse(model.discovering)
        XCTAssertEqual(model.discoveryError, "Connect Tailscale to continue.")
    }
}

// MARK: - HEVCLimitsTests

final class HEVCLimitsTests: XCTestCase {
    func testVerifiedClientLevelOverridesConservativeSDPLevel93() {
        let fmtp = "level-id=93;profile-id=1;tier-flag=0;tx-mode=SRST"
        let clamped = TailRTCSession.resolveHEVCLimits(fmtp: fmtp)
        XCTAssertEqual(clamped.maxBlocksPerFrame, CaptureLimits.hevcLevels[93]!.maxBlocksPerFrame)
        let clampedSize = MediaCapture.fittedPixelSize(width: 2940, height: 1912, fps: 60, limits: clamped)
        XCTAssertEqual(clampedSize.0, 922)
        XCTAssertEqual(clampedSize.1, 598)

        let upgraded = TailRTCSession.resolveHEVCLimits(fmtp: fmtp, verifiedClientLevel: 153)
        XCTAssertEqual(upgraded.maxBlocksPerFrame, CaptureLimits.hevcLevels[153]!.maxBlocksPerFrame)
        XCTAssertEqual(upgraded.maxBlocksPerSecond, CaptureLimits.hevcLevels[153]!.maxBlocksPerSecond)
        let fullSize = MediaCapture.fittedPixelSize(width: 2940, height: 1912, fps: 60, limits: upgraded)
        XCTAssertEqual(fullSize.0, 2940)
        XCTAssertEqual(fullSize.1, 1912)
    }

    func testResolveHEVCLimitsPrefersHigherOfSDPAndClientLevelAndIgnoresInvalid() {
        let higherSDP = TailRTCSession.resolveHEVCLimits(fmtp: "level-id=180;profile-id=1", verifiedClientLevel: 153)
        XCTAssertEqual(higherSDP.maxBlocksPerFrame, CaptureLimits.hevcLevels[180]!.maxBlocksPerFrame)

        let invalidClient = TailRTCSession.resolveHEVCLimits(fmtp: "level-id=93;profile-id=1", verifiedClientLevel: 999)
        XCTAssertEqual(invalidClient.maxBlocksPerFrame, CaptureLimits.hevcLevels[93]!.maxBlocksPerFrame)

        let missingSDP = TailRTCSession.resolveHEVCLimits(fmtp: "", verifiedClientLevel: 123)
        XCTAssertEqual(missingSDP.maxBlocksPerFrame, CaptureLimits.hevcLevels[123]!.maxBlocksPerFrame)
        XCTAssertEqual(missingSDP.maxBlocksPerSecond, CaptureLimits.hevcLevels[123]!.maxBlocksPerSecond)
    }

    func testFittedPixelSizeRespectsViewportMaxSize() {
        let level6 = CaptureLimits.hevcLevels[183]!

        // 5K HiDPI (5120x2880) downscaled to 3840x1600 ultrawide -> exact 16:9 fit 2816x1584
        let ultrawide = MediaCapture.fittedPixelSize(width: 5120, height: 2880, fps: 60, limits: level6, maxSize: (3840, 1600))
        XCTAssertEqual(ultrawide.0, 2816)
        XCTAssertEqual(ultrawide.1, 1584)

        // Preserves source 16:9 ratio when both viewport cap and HEVC level 5.0 (150) apply
        let level5 = CaptureLimits.hevcLevels[150]!
        let combined = MediaCapture.fittedPixelSize(width: 5120, height: 2880, fps: 60, limits: level5, maxSize: (3840, 1600))
        XCTAssertEqual(combined.0, 2784)
        XCTAssertEqual(combined.1, 1566)

        // 5K HiDPI downscaled to 4K (3840x2160) -> exact 3840x2160
        let fourK = MediaCapture.fittedPixelSize(width: 5120, height: 2880, fps: 60, limits: level6, maxSize: (3840, 2160))
        XCTAssertEqual(fourK.0, 3840)
        XCTAssertEqual(fourK.1, 2160)

        // Exact match -> no downscale
        let exact = MediaCapture.fittedPixelSize(width: 5120, height: 2880, fps: 60, limits: level6, maxSize: (5120, 2880))
        XCTAssertEqual(exact.0, 5120)
        XCTAssertEqual(exact.1, 2880)

        // Smaller source -> never upscales
        let noUpscale = MediaCapture.fittedPixelSize(width: 2560, height: 1440, fps: 60, limits: level6, maxSize: (3840, 2160))
        XCTAssertEqual(noUpscale.0, 2560)
        XCTAssertEqual(noUpscale.1, 1440)

        // nil maxSize -> unchanged existing behavior
        let uncapped = MediaCapture.fittedPixelSize(width: 5120, height: 2880, fps: 60, limits: level6, maxSize: nil)
        XCTAssertEqual(uncapped.0, 5120)
        XCTAssertEqual(uncapped.1, 2880)
    }
}

// MARK: - WakeOnLANTests

final class WakeOnLANTests: XCTestCase {
    func testMagicPacketExact102ByteFormat() {
        let mac = "aa:bb:cc:11:22:33"
        let packet = WakeOnLAN.magicPacket(mac: mac)
        XCTAssertNotNil(packet)
        guard let packet else { return }

        XCTAssertEqual(packet.count, 102)
        // First 6 bytes must be 0xFF
        XCTAssertEqual(Array(packet[0..<6]), [0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF])

        let expectedMAC: [UInt8] = [0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33]
        for repetition in 0..<16 {
            let start = 6 + repetition * 6
            XCTAssertEqual(Array(packet[start..<(start + 6)]), expectedMAC, "Mismatch at repetition \(repetition)")
        }
    }

    func testMACParsingAndStrictValidation() {
        XCTAssertEqual(WakeOnLAN.normalizeMAC("00:11:22:aa:bb:cc"), "00:11:22:AA:BB:CC")
        XCTAssertEqual(WakeOnLAN.parseMAC("DE:AD:BE:EF:01:23"), [0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x23])

        // Reject non-colon separators, wrong length, invalid hex, all-zero, broadcast
        XCTAssertNil(WakeOnLAN.parseMAC("AA-BB-CC-DD-EE-FF"))
        XCTAssertNil(WakeOnLAN.parseMAC("AABBCCDDEEFF"))
        XCTAssertNil(WakeOnLAN.parseMAC("AA:BB:CC:DD:EE"))
        XCTAssertNil(WakeOnLAN.parseMAC("AA:BB:CC:DD:EE:FF:00"))
        XCTAssertNil(WakeOnLAN.parseMAC("GG:11:22:33:44:55"))
        XCTAssertNil(WakeOnLAN.parseMAC("00:00:00:00:00:00"))
        XCTAssertNil(WakeOnLAN.parseMAC("FF:FF:FF:FF:FF:FF"))
        XCTAssertNil(WakeOnLAN.parseMAC("ff:ff:ff:ff:ff:ff"))
        XCTAssertNil(WakeOnLAN.parseMAC(" AA:BB:CC:DD:EE:FF"))
        XCTAssertNil(WakeOnLAN.magicPacket(mac: "invalid"))
    }

    func testSubnetComputationAndMatching() {
        let ip = WakeOnLAN.parseIPv4("192.168.1.42")!
        let mask24 = WakeOnLAN.parseIPv4("255.255.255.0")!
        let sub24 = WakeOnLAN.computeSubnet(ip: ip, mask: mask24)
        XCTAssertNotNil(sub24)
        XCTAssertEqual(sub24?.cidr, "192.168.1.0/24")
        XCTAssertEqual(WakeOnLAN.formatIPv4(sub24!.broadcast), "192.168.1.255")

        let ip25 = WakeOnLAN.parseIPv4("10.0.4.130")!
        let mask25 = WakeOnLAN.parseIPv4("255.255.255.128")!
        let sub25 = WakeOnLAN.computeSubnet(ip: ip25, mask: mask25)
        XCTAssertEqual(sub25?.cidr, "10.0.4.128/25")
        XCTAssertEqual(WakeOnLAN.formatIPv4(sub25!.broadcast), "10.0.4.255")

        // Invalid masks: /32, /31, /0, non-contiguous
        XCTAssertNil(WakeOnLAN.computeSubnet(ip: ip, mask: 0xFFFFFFFF))
        XCTAssertNil(WakeOnLAN.computeSubnet(ip: ip, mask: 0xFFFFFFFE))
        XCTAssertNil(WakeOnLAN.computeSubnet(ip: ip, mask: 0x00000000))
        XCTAssertNil(WakeOnLAN.computeSubnet(ip: ip, mask: 0xFF00FF00))

        XCTAssertTrue(WakeOnLAN.ipInSubnet("192.168.1.99", cidr: "192.168.1.0/24"))
        XCTAssertFalse(WakeOnLAN.ipInSubnet("192.168.2.99", cidr: "192.168.1.0/24"))
        XCTAssertTrue(WakeOnLAN.subnetsMatch("192.168.1.0/24", "192.168.1.50/24"))
        XCTAssertFalse(WakeOnLAN.subnetsMatch("192.168.1.0/24", "192.168.1.0/16"))

        XCTAssertTrue(WakeOnLAN.isValidBroadcastIPv4("192.168.1.255"))
        XCTAssertTrue(WakeOnLAN.isValidBroadcastIPv4("255.255.255.255"))
        XCTAssertFalse(WakeOnLAN.isValidBroadcastIPv4("127.0.0.1"))
        XCTAssertFalse(WakeOnLAN.isValidBroadcastIPv4("0.0.0.0"))
        XCTAssertFalse(WakeOnLAN.isValidBroadcastIPv4("not-an-ip"))
    }

    func testPeerCachingAndLookupRoundTrip() {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("wol-test-\(UUID().uuidString)")
        let url = dir.appendingPathComponent("settings.json")
        defer { try? FileManager.default.removeItem(at: dir) }

        let lan = LANInterface(name: "en0", mac: "10:20:30:40:50:60", ip: "192.168.50.10", broadcast: "192.168.50.255", subnet: "192.168.50.0/24")
        let peer = DesktopPeer(
            id: "node-studio",
            name: "Mac Studio",
            available: true,
            deviceType: "desktop",
            url: URL(string: "https://mac-studio.tailnet.ts.net:7443"),
            lan: [lan]
        )
        WakeOnLAN.cacheOnlinePeers([peer], to: url)

        let loaded = WakeOnLAN.loadCachedPeers(from: url)
        XCTAssertEqual(loaded["node-studio"]?.mac, "10:20:30:40:50:60")
        XCTAssertEqual(loaded["node-studio"]?.broadcast, "192.168.50.255")
        XCTAssertEqual(loaded["node-studio"]?.subnet, "192.168.50.0/24")

        XCTAssertEqual(WakeOnLAN.findCachedPeer(matching: "Mac Studio", from: url)?.id, "node-studio")
        XCTAssertEqual(WakeOnLAN.findCachedPeer(matching: "mac-studio", from: url)?.id, "node-studio")
        XCTAssertEqual(WakeOnLAN.findCachedPeer(matching: "10:20:30:40:50:60", from: url)?.id, "node-studio")
        XCTAssertNil(WakeOnLAN.findCachedPeer(matching: "nonexistent", from: url))
    }

    func testWakeRoutingLocalVsRelay() async throws {
        let homeLAN = LANInterface(name: "en0", mac: "AA:11:22:33:44:55", ip: "192.168.1.10", broadcast: "192.168.1.255", subnet: "192.168.1.0/24")
        let remoteLAN = LANInterface(name: "en0", mac: "BB:11:22:33:44:55", ip: "10.99.0.5", broadcast: "10.99.0.255", subnet: "10.99.0.0/24")
        let relayPeer = DesktopPeer(
            id: "node-mini",
            name: "Mac mini",
            available: true,
            url: URL(string: "https://mac-mini.tailnet.ts.net:7443"),
            lan: [LANInterface(name: "en0", mac: "CC:11:22:33:44:55", ip: "192.168.1.20", broadcast: "192.168.1.255", subnet: "192.168.1.0/24")]
        )

        // 1. Same subnet -> sends locally, does not relay
        var sentLocal: (String, String?)?
        var relayed = false
        let localRes = try await WakeOnLAN.wake(
            mac: "12:34:56:78:9a:bc",
            broadcast: "192.168.1.255",
            subnet: "192.168.1.0/24",
            onlinePeers: [relayPeer],
            localDeviceName: "MacBook Pro",
            localLANs: [homeLAN],
            localSender: { mac, bcast in sentLocal = (mac, bcast) },
            relaySender: { _, _, _ in relayed = true; return "Mac mini" }
        )
        XCTAssertEqual(localRes, WakeResult(mac: "12:34:56:78:9A:BC", via: "MacBook Pro", relayed: false))
        XCTAssertEqual(sentLocal?.0, "12:34:56:78:9A:BC")
        XCTAssertEqual(sentLocal?.1, "192.168.1.255")
        XCTAssertFalse(relayed)

        // 2. Different subnet -> relays over Tailscale HTTPS to online peer on target LAN
        sentLocal = nil
        var relayTargetURL: URL?
        let relayRes = try await WakeOnLAN.wake(
            mac: "12:34:56:78:9a:bc",
            broadcast: "192.168.1.255",
            subnet: "192.168.1.0/24",
            onlinePeers: [relayPeer],
            localDeviceName: "MacBook Pro",
            localLANs: [remoteLAN],
            localSender: { mac, bcast in sentLocal = (mac, bcast) },
            relaySender: { url, mac, bcast in
                relayTargetURL = url
                XCTAssertEqual(mac, "12:34:56:78:9A:BC")
                XCTAssertEqual(bcast, "192.168.1.255")
                return "Mac mini"
            }
        )
        XCTAssertNil(sentLocal)
        XCTAssertEqual(relayTargetURL?.absoluteString, "https://mac-mini.tailnet.ts.net:7443")
        XCTAssertEqual(relayRes, WakeResult(mac: "12:34:56:78:9A:BC", via: "Mac mini", relayed: true))

        // 3. Different subnet with no relay peer -> throws 409
        do {
            _ = try await WakeOnLAN.wake(
                mac: "12:34:56:78:9a:bc",
                broadcast: "192.168.1.255",
                subnet: "192.168.1.0/24",
                onlinePeers: [],
                localDeviceName: "MacBook Pro",
                localLANs: [remoteLAN],
                localSender: { _, _ in XCTFail("Should not send locally on mismatched subnet") },
                relaySender: { _, _, _ in XCTFail("Should not relay without candidate"); return "" }
            )
            XCTFail("Expected relay unavailable error")
        } catch let err as PlatformError {
            XCTAssertEqual(err.status, 409)
        }
    }

    @MainActor
    func testWakeEndpointRejectsDirectNetworkAndInvalidInput() async {
        let host = HostController()
        let directReq = HostRequest(
            method: "POST",
            path: "/api/wake",
            body: Data("{\"mac\":\"AA:BB:CC:DD:EE:01\"}".utf8),
            local: false,
            direct: true,
            directToken: "tok",
            clientIP: "192.168.1.50",
            hostHeader: "192.168.1.10:7444"
        )
        let directResp = await host.handle(directReq)
        XCTAssertEqual(directResp.status, 403)

        let badMacReq = HostRequest(
            method: "POST",
            path: "/api/wake",
            body: Data("{\"mac\":\"AA-BB-CC-DD-EE-01\"}".utf8),
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let badMacResp = await host.handle(badMacReq)
        XCTAssertEqual(badMacResp.status, 400)

        let badBcastReq = HostRequest(
            method: "POST",
            path: "/api/wake",
            body: Data("{\"mac\":\"AA:BB:CC:DD:EE:01\",\"broadcast\":\"127.0.0.1\"}".utf8),
            local: true,
            direct: false,
            directToken: nil,
            clientIP: nil,
            hostHeader: "127.0.0.1:17581"
        )
        let badBcastResp = await host.handle(badBcastReq)
        XCTAssertEqual(badBcastResp.status, 400)

        // Arbitrary public/unicast IP must be rejected with 400 (no arbitrary UDP send)
        let publicIPReq = HostRequest(
            method: "POST",
            path: "/api/wake",
            body: Data("{\"mac\":\"AA:BB:CC:DD:EE:01\",\"broadcast\":\"8.8.8.8\"}".utf8),
            local: false,
            direct: false,
            directToken: nil,
            clientIP: "100.64.0.2",
            hostHeader: "host.ts.net:7443"
        )
        let publicIPResp = await host.handle(publicIPReq)
        XCTAssertEqual(publicIPResp.status, 400)
    }

    func testAllowedLocalBroadcastRejectsUnicastAndForeignBroadcasts() {
        let localLAN = [
            LANInterface(name: "en0", mac: "AA:11:22:33:44:55", ip: "192.168.1.10", broadcast: "192.168.1.255", subnet: "192.168.1.0/24")
        ]
        XCTAssertTrue(WakeOnLAN.isAllowedLocalBroadcast("192.168.1.255", localLANs: localLAN))
        XCTAssertTrue(WakeOnLAN.isAllowedLocalBroadcast("255.255.255.255", localLANs: localLAN))
        XCTAssertFalse(WakeOnLAN.isAllowedLocalBroadcast("8.8.8.8", localLANs: localLAN))
        XCTAssertFalse(WakeOnLAN.isAllowedLocalBroadcast("192.168.1.42", localLANs: localLAN))
        XCTAssertFalse(WakeOnLAN.isAllowedLocalBroadcast("10.144.144.255", localLANs: localLAN))
    }

    func testMultiHomedSecondaryMACAndInterfaceSelection() async throws {
        let primaryIface = LANInterface(name: "en0", mac: "11:22:33:44:55:01", ip: "10.144.144.10", broadcast: "10.144.144.255", subnet: "10.144.144.0/24")
        let secondaryIface = LANInterface(name: "en1", mac: "11:22:33:44:55:02", ip: "192.168.2.10", broadcast: "192.168.2.255", subnet: "192.168.2.0/24")
        let cached = CachedPeerWOL(
            id: "node-multi",
            name: "Workstation",
            dns: "workstation.tailnet.ts.net",
            deviceType: "desktop",
            mac: primaryIface.mac,
            ip: primaryIface.ip,
            broadcast: primaryIface.broadcast,
            subnet: primaryIface.subnet,
            lan: [primaryIface, secondaryIface]
        )

        // Explicit secondary MAC must resolve to secondary interface, not primary
        let resolvedExplicit = WakeOnLAN.resolveInterfaces(for: "11:22:33:44:55:02", cached: cached)
        XCTAssertEqual(resolvedExplicit, [secondaryIface])

        // Peer name resolves all cached interfaces and wakes via the reachable secondary LAN
        let resolvedByName = WakeOnLAN.resolveInterfaces(for: "Workstation", cached: cached)
        XCTAssertEqual(resolvedByName.count, 2)

        let localOnSecondary = [
            LANInterface(name: "en0", mac: "AA:BB:CC:DD:EE:01", ip: "192.168.2.50", broadcast: "192.168.2.255", subnet: "192.168.2.0/24")
        ]
        var sentMAC: String?
        var sentBcast: String?
        let res = try await WakeOnLAN.wakeInterfaces(
            resolvedByName,
            onlinePeers: [],
            localDeviceName: "Laptop",
            localLANs: localOnSecondary,
            localSender: { mac, bcast in sentMAC = mac; sentBcast = bcast },
            relaySender: { _, _, _ in XCTFail("Should wake locally on secondary LAN"); return "" }
        )
        XCTAssertEqual(res, WakeResult(mac: secondaryIface.mac, via: "Laptop", relayed: false))
        XCTAssertEqual(sentMAC, secondaryIface.mac)
        XCTAssertEqual(sentBcast, secondaryIface.broadcast)
    }

    func testSettingsStoreSerializedUpdatesPreserveConcurrentKeys() {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("wol-rmw-\(UUID().uuidString)")
        let url = dir.appendingPathComponent("settings.json")
        defer { try? FileManager.default.removeItem(at: dir) }

        let group = DispatchGroup()
        let lan = LANInterface(name: "en0", mac: "10:20:30:40:50:60", ip: "192.168.1.10", broadcast: "192.168.1.255", subnet: "192.168.1.0/24")
        let peer = DesktopPeer(id: "node-1", name: "Host1", available: true, lan: [lan])

        for i in 0..<20 {
            group.enter()
            DispatchQueue.global().async {
                if i % 2 == 0 {
                    WakeOnLAN.cacheOnlinePeers([peer], to: url)
                } else {
                    SettingsStore.saveLanguage("ja", to: url)
                }
                group.leave()
            }
        }
        group.wait()

        XCTAssertEqual(SettingsStore.loadLanguage(from: url), "ja")
        XCTAssertEqual(WakeOnLAN.loadCachedPeers(from: url)["node-1"]?.mac, "10:20:30:40:50:60")
    }
}

// MARK: - ViewerBrowserSelectionTests

final class ViewerBrowserSelectionTests: XCTestCase {
    private let viewerURL = URL(string: "https://peer.tailnet.ts.net:7443")!
    private let chromeURL = URL(fileURLWithPath: "/Applications/Google Chrome.app")
    private let chromeBetaURL = URL(fileURLWithPath: "/Applications/Google Chrome Beta.app")
    private let edgeURL = URL(fileURLWithPath: "/Applications/Microsoft Edge.app")
    private let safariURL = URL(fileURLWithPath: "/Applications/Safari.app")
    private let firefoxURL = URL(fileURLWithPath: "/Applications/Firefox.app")

    private func bundleID(for appURL: URL) -> String? {
        switch appURL {
        case chromeURL: return "com.google.Chrome"
        case chromeBetaURL: return "com.google.Chrome.beta"
        case edgeURL: return "com.microsoft.edgemac"
        case safariURL: return "com.apple.Safari"
        case firefoxURL: return "org.mozilla.firefox"
        default: return nil
        }
    }

    func testPrioritizesChromeOverSafariDefault() {
        let target = AppDelegate.resolveViewerAppModeTarget(
            for: viewerURL,
            appURLForBundleID: { $0 == "com.google.Chrome" ? self.chromeURL : nil },
            defaultAppURL: { _ in self.safariURL },
            bundleIDForAppURL: bundleID(for:)
        )
        XCTAssertEqual(target?.appURL, chromeURL)
        XCTAssertEqual(target?.bundleID, "com.google.Chrome")
    }

    func testPrioritizesChromeOverEdgeDefault() {
        let target = AppDelegate.resolveViewerAppModeTarget(
            for: viewerURL,
            appURLForBundleID: { $0 == "com.google.Chrome" ? self.chromeURL : nil },
            defaultAppURL: { _ in self.edgeURL },
            bundleIDForAppURL: bundleID(for:)
        )
        XCTAssertEqual(target?.appURL, chromeURL)
        XCTAssertEqual(target?.bundleID, "com.google.Chrome")
    }

    func testKeepsChromeBetaWhenItIsSystemDefault() {
        let target = AppDelegate.resolveViewerAppModeTarget(
            for: viewerURL,
            appURLForBundleID: {
                if $0 == "com.google.Chrome" { return self.chromeURL }
                if $0 == "com.google.Chrome.beta" { return self.chromeBetaURL }
                return nil
            },
            defaultAppURL: { _ in self.chromeBetaURL },
            bundleIDForAppURL: bundleID(for:)
        )
        XCTAssertEqual(target?.appURL, chromeBetaURL)
        XCTAssertEqual(target?.bundleID, "com.google.Chrome.beta")
    }

    func testFallsBackToDefaultChromiumWhenChromeNotInstalled() {
        let target = AppDelegate.resolveViewerAppModeTarget(
            for: viewerURL,
            appURLForBundleID: { _ in nil },
            defaultAppURL: { _ in self.edgeURL },
            bundleIDForAppURL: bundleID(for:)
        )
        XCTAssertEqual(target?.appURL, edgeURL)
        XCTAssertEqual(target?.bundleID, "com.microsoft.edgemac")
    }

    func testReturnsNilWhenChromeNotInstalledAndDefaultIsNonChromium() {
        let target = AppDelegate.resolveViewerAppModeTarget(
            for: viewerURL,
            appURLForBundleID: { _ in nil },
            defaultAppURL: { _ in self.firefoxURL },
            bundleIDForAppURL: bundleID(for:)
        )
        XCTAssertNil(target)
    }
}
