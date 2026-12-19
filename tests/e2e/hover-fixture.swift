import AppKit

final class HoverWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

final class HoverButtons: NSView {
    override var isFlipped: Bool { true }

    private var selected = 0
    private var drawn = 0
    private var area: NSTrackingArea?
    private let clock = ProcessInfo.processInfo

    private func button(_ index: Int) -> CGRect {
        let centerX = index == 1 ? 0.3 : 0.7
        return CGRect(x: (centerX - 0.14) * bounds.width, y: 0.39 * bounds.height,
                      width: 0.28 * bounds.width, height: 0.22 * bounds.height)
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let area { removeTrackingArea(area) }
        let area = NSTrackingArea(rect: .zero, options: [.mouseMoved, .activeAlways, .inVisibleRect],
                                  owner: self)
        self.area = area
        addTrackingArea(area)
    }

    override func mouseMoved(with event: NSEvent) {
        let point = convert(event.locationInWindow, from: nil)
        guard let index = [1, 2].first(where: { button($0).contains(point) }), index != selected else { return }
        selected = index
        let received = Date().timeIntervalSince1970 * 1_000
        let eventTime = received - (clock.systemUptime - event.timestamp) * 1_000
        print("{\"kind\":\"event\",\"zone\":\(index),\"hostMs\":\(received),\"injectedMs\":\(eventTime)}")
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        let drawTime = Date().timeIntervalSince1970 * 1_000
        NSColor(srgbRed: 0.07, green: 0.08, blue: 0.09, alpha: 1).setFill()
        bounds.fill()
        for index in [1, 2] {
            let rect = button(index)
            (selected == index ? NSColor(srgbRed: 0.96, green: 0.77, blue: 0.16, alpha: 1)
                               : NSColor(srgbRed: 0.20, green: 0.24, blue: 0.28, alpha: 1)).setFill()
            NSBezierPath(roundedRect: rect, xRadius: 14, yRadius: 14).fill()
            let text = index == 1 ? "Left test button" : "Right test button"
            let font = NSFont.systemFont(ofSize: 16, weight: .semibold)
            text.draw(at: CGPoint(x: rect.minX + 16, y: rect.minY + 12),
                      withAttributes: [.font: font, .foregroundColor: selected == index ? NSColor.black : NSColor.white])
        }

        // A witness patch makes the viewer verify the test surface before sending input.
        NSColor(srgbRed: 0.75, green: 0.34, blue: 0.90, alpha: 1).setFill()
        CGRect(x: bounds.width * 0.46, y: bounds.height * 0.8,
               width: bounds.width * 0.08, height: bounds.height * 0.08).fill()
        if drawn != selected {
            drawn = selected
            print("{\"kind\":\"draw\",\"zone\":\(selected),\"hostMs\":\(drawTime)}")
        }
    }
}

setlinebuf(stdout)
let app = NSApplication.shared
app.setActivationPolicy(.accessory)
guard let screen = NSScreen.screens.first(where: { $0.localizedName == "TailRemote Display" }) else {
    fatalError("Create the test virtual display before starting the hover fixture.")
}
let window = HoverWindow(contentRect: screen.frame, styleMask: [.borderless],
                         backing: .buffered, defer: false, screen: screen)
window.setFrame(screen.frame, display: false)
window.level = .floating
window.acceptsMouseMovedEvents = true
window.contentView = HoverButtons(frame: NSRect(origin: .zero, size: screen.frame.size))
window.makeKeyAndOrderFront(nil)
app.activate()
print("{\"kind\":\"ready\"}")
app.run()
