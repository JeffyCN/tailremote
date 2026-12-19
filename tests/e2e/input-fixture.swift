// Run on the host after creating the TailRemote virtual display:
// swift input-fixture.swift
import AppKit
import CoreGraphics

class TargetWindow: NSWindow {
  override var canBecomeKey: Bool { true }
  override var canBecomeMain: Bool { true }
}

class TargetView: NSView {
  var clicked = false
  var typed = false
  var reachedRed = false
  var phase = 0
  override var acceptsFirstResponder: Bool { true }
  override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
  @objc func animate(_ sender: Any) {
    phase = (phase + 1) % 120
    needsDisplay = true
  }
  override func draw(_ dirtyRect: NSRect) {
    NSColor.black.setFill()
    bounds.fill()
    let width = bounds.width
    let height = bounds.height
    for (offset, color) in [
      (0.2, NSColor.red), (0.8, .blue), (0.5, typed ? .green : .black),
      (0.65, reachedRed ? .green : .black),
    ] {
      color.setFill()
      NSRect(
        x: width * CGFloat(offset - 0.07), y: height * 0.4, width: width * 0.14,
        height: height * 0.2
      ).fill()
    }
    NSColor.white.setFill()
    NSRect(
      x: CGFloat(phase) / 119 * width * 0.9, y: height * 0.2, width: width * 0.1,
      height: height * 0.08
    ).fill()
  }
  override func mouseMoved(with event: NSEvent) {
    let p = convert(event.locationInWindow, from: nil)
    if abs(p.x / bounds.width - 0.2) < 0.025 && abs(p.y / bounds.height - 0.5) < 0.025 {
      reachedRed = true
      needsDisplay = true
    }
  }
  override func mouseDown(with event: NSEvent) {
    let p = convert(event.locationInWindow, from: nil)
    reachedRed = false
    clicked = abs(p.x / bounds.width - 0.5) < 0.04 && abs(p.y / bounds.height - 0.5) < 0.04
  }
  override func keyDown(with event: NSEvent) {
    if event.charactersIgnoringModifiers?.lowercased() == "t" && clicked {
      typed.toggle()
      clicked = false
      needsDisplay = true
    }
  }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
guard let screen = NSScreen.screens.first(where: { $0.localizedName == "TailRemote Display" })
else {
  fatalError("Create the TailRemote virtual display before starting the input fixture.")
}
let window = TargetWindow(
  contentRect: screen.frame, styleMask: [.borderless], backing: .buffered, defer: false)
let view = TargetView(frame: NSRect(origin: .zero, size: screen.frame.size))
window.contentView = view
window.level = .floating
window.acceptsMouseMovedEvents = true
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps: true)
window.makeFirstResponder(view)
if #available(macOS 14.0, *) {
  let link = view.displayLink(target: view, selector: #selector(TargetView.animate(_:)))
  link.add(to: .main, forMode: .common)
} else {
  let timer = Timer(timeInterval: 1.0 / 60, target: view,
                    selector: #selector(TargetView.animate(_:)), userInfo: nil, repeats: true)
  RunLoop.main.add(timer, forMode: .common)
}
app.run()
