import AVFoundation
// swiftc -O Tests/E2E/movie-fixture.swift -o /tmp/tailremote-movie-fixture
// movie-fixture CLIP TRIGGER_FILE SOURCE.jsonl. Once ready, write a future Unix time
// in milliseconds to the trigger file. The window holds the final frame until quit.
import AppKit
import QuartzCore

@MainActor
final class SourceClock: NSObject {
  let output: AVPlayerItemVideoOutput
  let log: FileHandle
  let epochOffset =
    Date.timeIntervalSinceReferenceDate + Date.timeIntervalBetween1970AndReferenceDate
    - CACurrentMediaTime()
  var started = false
  var lastFrame = -1
  var ticks = 0

  init(output: AVPlayerItemVideoOutput, log: FileHandle) {
    self.output = output
    self.log = log
  }

  func write(_ event: [String: Any]) {
    var line = try! JSONSerialization.data(withJSONObject: event)
    line.append(10)
    try! log.write(contentsOf: line)
  }

  var nowMs: Double { (CACurrentMediaTime() + epochOffset) * 1000 }

  @objc func tick(_ link: CADisplayLink) {
    guard started else { return }
    ticks += 1
    let target = link.targetTimestamp
    let requested = output.itemTime(forHostTime: target)
    guard requested.isNumeric && output.hasNewPixelBuffer(forItemTime: requested) else { return }
    var pts = CMTime.invalid
    guard output.copyPixelBuffer(forItemTime: requested, itemTimeForDisplay: &pts) != nil,
      pts.isNumeric
    else { return }
    let index = Int((pts.seconds * 60).rounded())
    guard index != lastFrame else { return }
    lastFrame = index
    write([
      "type": "frame", "epochMs": (target + epochOffset) * 1000, "hostMs": target * 1000,
      "callbackEpochMs": nowMs, "tick": ticks, "mediaMs": pts.seconds * 1000, "index": index,
    ])
  }
}

@MainActor
func runFixture() throws {
  let args = CommandLine.arguments
  guard args.count == 4 else { fatalError("Expected CLIP TRIGGER_FILE SOURCE.jsonl") }
  let app = NSApplication.shared
  app.setActivationPolicy(.accessory)
  guard let screen = NSScreen.screens.first(where: { $0.localizedName == "TailRemote Display" })
  else {
    fatalError("Create the TailRemote virtual display before starting the fixture")
  }
  let trigger = URL(fileURLWithPath: args[2])
  let logURL = URL(fileURLWithPath: args[3])
  try Data().write(to: logURL, options: .withoutOverwriting)
  let item = AVPlayerItem(url: URL(fileURLWithPath: args[1]))
  let output = AVPlayerItemVideoOutput(pixelBufferAttributes: nil)
  item.add(output)
  let player = AVPlayer(playerItem: item)
  player.automaticallyWaitsToMinimizeStalling = false
  player.isMuted = true
  let source = SourceClock(output: output, log: try FileHandle(forWritingTo: logURL))
  let view = NSView(frame: NSRect(origin: .zero, size: screen.frame.size))
  view.wantsLayer = true
  let playerLayer = AVPlayerLayer(player: player)
  playerLayer.frame = view.bounds
  playerLayer.videoGravity = .resizeAspect
  view.layer?.addSublayer(playerLayer)
  let window = NSWindow(
    contentRect: screen.frame, styleMask: .borderless, backing: .buffered, defer: false)
  window.contentView = view
  window.level = .floating
  window.ignoresMouseEvents = true
  window.orderFrontRegardless()
  let screenName = screen.localizedName
  let link = view.displayLink(target: source, selector: #selector(SourceClock.tick(_:)))
  link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
  link.add(to: .main, forMode: .common)

  var prerollStarted = false
  var ready = false
  let timer = Timer.scheduledTimer(withTimeInterval: 0.05, repeats: true) { timer in
    MainActor.assumeIsolated {
      if item.status == .failed {
        fatalError(item.error?.localizedDescription ?? "Movie failed to load")
      }
      if item.status == .readyToPlay && !prerollStarted {
        prerollStarted = true
        player.preroll(atRate: 1) { finished in
          DispatchQueue.main.async {
            guard finished else { fatalError("AVPlayer preroll cancelled") }
            ready = true
            source.write([
              "type": "ready", "epochMs": source.nowMs, "fps": 60,
              "durationMs": 1000 * item.duration.seconds, "screen": screenName,
            ])
          }
        }
      }
      guard ready, let text = try? String(contentsOf: trigger, encoding: .utf8),
        let epochMs = Double(text.trimmingCharacters(in: .whitespacesAndNewlines))
      else { return }
      guard epochMs > source.nowMs else { fatalError("Requested start must be in the future") }
      timer.invalidate()
      let host = epochMs / 1000 - source.epochOffset
      source.started = true
      player.setRate(
        1, time: .zero, atHostTime: CMTime(seconds: host, preferredTimescale: 1_000_000_000))
      source.write(["type": "start", "epochMs": epochMs, "hostMs": host * 1000, "fps": 60])
    }
  }
  let endToken = NotificationCenter.default.addObserver(
    forName: .AVPlayerItemDidPlayToEndTime, object: item, queue: .main
  ) { _ in
    MainActor.assumeIsolated {
      var event: [String: Any] = ["type": "end", "epochMs": source.nowMs]
      if let events = item.accessLog()?.events, !events.isEmpty {
        event["dropped"] = events.reduce(0) { $0 + $1.numberOfDroppedVideoFrames }
      }
      source.write(event)
    }
  }
  withExtendedLifetime((window, playerLayer, link, timer, endToken)) { app.run() }
}
try MainActor.assumeIsolated { try runFixture() }
