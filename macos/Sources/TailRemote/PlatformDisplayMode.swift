import CoreGraphics

// The mode ID can change after a reboot. Keep its geometry and refresh rate to
// identify the same original mode when macOS assigns it another ID.
struct PlatformDisplayMode {
    let id: Int32
    let width: Int
    let height: Int
    let pixelWidth: Int
    let pixelHeight: Int
    let refreshRate: Double

    init(_ mode: CGDisplayMode) {
        id = mode.ioDisplayModeID
        width = mode.width
        height = mode.height
        pixelWidth = mode.pixelWidth
        pixelHeight = mode.pixelHeight
        refreshRate = mode.refreshRate
    }

    init?(dictionary dict: [String: Any]) {
        guard let idVal = JSONObject.int(dict, "id"), let id32 = Int32(exactly: idVal),
              let width = JSONObject.int(dict, "width"),
              let height = JSONObject.int(dict, "height"),
              let pixelWidth = JSONObject.int(dict, "pixelWidth"),
              let pixelHeight = JSONObject.int(dict, "pixelHeight"),
              let refreshRate = JSONObject.double(dict, "refreshRate") else { return nil }
        self.id = id32
        self.width = width
        self.height = height
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.refreshRate = refreshRate
    }

    var dictionary: [String: Any] {
        [
            "id": Int(id),
            "width": width,
            "height": height,
            "pixelWidth": pixelWidth,
            "pixelHeight": pixelHeight,
            "refreshRate": refreshRate,
        ]
    }

    func matches(_ mode: CGDisplayMode) -> Bool {
        width == mode.width && height == mode.height &&
        pixelWidth == mode.pixelWidth && pixelHeight == mode.pixelHeight &&
        abs(mode.refreshRate - refreshRate) < 0.01
    }

    func restored(from modes: [CGDisplayMode]) -> CGDisplayMode? {
        let candidates = modes.filter(matches)
        return candidates.first { $0.ioDisplayModeID == id } ?? candidates.first
    }

    static func available(on display: CGDirectDisplayID) -> [CGDisplayMode] {
        let options = [kCGDisplayShowDuplicateLowResolutionModes: true] as CFDictionary
        return CGDisplayCopyAllDisplayModes(display, options) as? [CGDisplayMode] ?? []
    }

    static func swapsAxes(display: CGDirectDisplayID, mode: CGDisplayMode) -> Bool {
        let size = CGDisplayBounds(display).size
        return mode.width != mode.height && Int(size.width) == mode.height && Int(size.height) == mode.width
    }

    static func matching(on display: CGDirectDisplayID, current: CGDisplayMode,
                         width: Int, height: Int, hiDPI: Bool) -> CGDisplayMode? {
        let swap = swapsAxes(display: display, mode: current)
        let logicalWidth = swap ? height : width
        let logicalHeight = swap ? width : height
        let scale = hiDPI ? 2 : 1
        func fits(_ mode: CGDisplayMode) -> Bool {
            mode.width == logicalWidth && mode.height == logicalHeight &&
            mode.pixelWidth == mode.width * scale && mode.pixelHeight == mode.height * scale
        }
        if fits(current) { return current }
        let candidates = available(on: display).filter { fits($0) && $0.isUsableForDesktopGUI() }
        let rate = current.refreshRate
        if let sameRate = candidates.first(where: { abs($0.refreshRate - rate) < 0.1 }) { return sameRate }
        // Keep the desktop at 60 Hz or better when moving a high-refresh
        // display to a new size. Quartz reports 0 for an unspecified rate.
        let preferredRate = rate > 0 ? rate : 60
        let minimumRate = min(preferredRate, 60) - 0.1
        return candidates.filter { $0.refreshRate >= minimumRate }.min {
            abs($0.refreshRate - preferredRate) < abs($1.refreshRate - preferredRate)
        }
    }

    static func set(_ mode: CGDisplayMode, on display: CGDirectDisplayID) throws {
        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success else { throw PlatformError("Cannot configure displays.") }
        let result = CGConfigureDisplayWithDisplayMode(config, display, mode, nil)
        guard result == .success else {
            CGCancelDisplayConfiguration(config)
            throw PlatformError("macOS could not set this display mode (\(result.rawValue)).")
        }
        let commit = CGCompleteDisplayConfiguration(config, .forSession)
        guard commit == .success else { throw PlatformError("macOS could not apply this display mode (\(commit.rawValue)).") }
    }
}
