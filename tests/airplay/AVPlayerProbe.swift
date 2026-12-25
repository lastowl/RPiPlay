import AppKit
import AVKit
import AVFoundation

// Independent macOS sender. The Python harness selects the named AirPlay route.
let app = NSApplication.shared
app.setActivationPolicy(.regular)
let player = AVPlayer(url: URL(string: CommandLine.arguments[1])!)
// Keep AVPlayer decoding locally so the picker routes audio instead of URLs.
// Only the receiver's stream SETUP and output counters establish success.
let streamAudio = CommandLine.arguments.dropFirst(2).first == "--stream-audio"
player.allowsExternalPlayback = !streamAudio
let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 640, height: 410),
                      styleMask: [.titled, .closable], backing: .buffered, defer: false)
window.title = "RPiPlay AVPlayer probe"
let video = AVPlayerView(frame: NSRect(x: 0, y: 50, width: 640, height: 360))
video.controlsStyle = .none
video.player = player
let picker = AVRoutePickerView(frame: NSRect(x: 290, y: 0, width: 60, height: 50))
picker.player = player
window.contentView!.addSubview(video)
window.contentView!.addSubview(picker)
window.center()
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps: true)
player.play()

func finish(_ code: Int32) -> Never {
    player.pause()
    player.replaceCurrentItem(with: nil)
    exit(code)
}
let audioProbe = streamAudio || CommandLine.arguments.dropFirst(2).first == "--audio"
let groupProbe = audioProbe && CommandLine.arguments.count == 5 && CommandLine.arguments[3] == "--group"
if CommandLine.arguments.contains("--group") && !groupProbe { finish(2) }
let start = Date()
var connected: Date?
var step = 0
let schedule: [Double] = [6, 8, 11, 14, 18, 22]
let timer = Timer.scheduledTimer(withTimeInterval: 0.2, repeats: true) { _ in
    if Date().timeIntervalSince(start) > 60 || !window.isVisible { finish(2) }
    let groupReady = groupProbe && FileManager.default.fileExists(atPath: CommandLine.arguments[4])
    let ready = streamAudio ? Date().timeIntervalSince(start) >= 8 : player.isExternalPlaybackActive
    guard groupProbe ? groupReady : ready else { return }
    if connected == nil { connected = Date() }
    if audioProbe {
        let elapsed = Date().timeIntervalSince(connected!)
        if step == 0 && (groupReady || elapsed >= 2) {
            print("After route switch, rate", player.rate, "status", player.timeControlStatus.rawValue,
                  "waiting", player.reasonForWaitingToPlay?.rawValue ?? "none")
            // Replacing the item while grouping can request a pause and flush.
            if !streamAudio && (!groupProbe || ProcessInfo.processInfo.environment["RPIPLAY_GROUP_REPLACE"] == "1") {
                player.replaceCurrentItem(with: AVPlayerItem(url: URL(string: CommandLine.arguments[1])!))
                player.playImmediately(atRate: 1)
            }
            fflush(stdout)
            step = 1
        }
        if elapsed >= (groupProbe ? 32 : 12) {
            print("End of audio probe, rate", player.rate, "status", player.timeControlStatus.rawValue,
                  "waiting", player.reasonForWaitingToPlay?.rawValue ?? "none")
            print("AVPlayer external", player.isExternalPlaybackActive, "elapsed", player.currentTime().seconds)
            finish(0)
        }
        return
    }
    guard Date().timeIntervalSince(connected!) >= schedule[step] else { return }
    let pos = player.currentTime().seconds
    print("AVPlayer step", step, "seconds", pos, "rate", player.rate)
    fflush(stdout)
    switch step {
    case 0:
        guard pos > 0, player.rate > 0 else { finish(3) }
        player.pause()
    case 1, 2:
        guard player.rate == 0, step == 1 || abs(pos-120) < 0.5 else { finish(4) }
        player.seek(to: CMTime(seconds: step == 1 ? 120 : 25, preferredTimescale: 600),
                    toleranceBefore: .zero, toleranceAfter: .zero)
    case 3:
        guard player.rate == 0, abs(pos-25) < 0.5 else { finish(5) }
        player.play()
    case 4:
        guard (25.5...31).contains(pos), player.rate > 0 else { finish(6) }
        player.seek(to: CMTime(seconds: 90, preferredTimescale: 600),
                    toleranceBefore: .zero, toleranceAfter: .zero)
    default:
        finish((90...96).contains(pos) && player.rate > 0 ? 0 : 7)
    }
    step += 1
}
app.run()
