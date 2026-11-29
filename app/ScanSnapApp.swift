import AppKit
import SwiftUI

@main
struct ScanSnapApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate
    @StateObject private var model = AppDelegate.model

    var body: some Scene {
        Window("ScanSnap", id: "main") {
            ContentView()
                .environmentObject(model)
                .frame(minWidth: 860, minHeight: 560)
        }
        .defaultSize(width: 1120, height: 760)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("Scan") { model.scan() }
                    .keyboardShortcut("r")
                    .disabled(!model.canScan)
                Button("Stop After This Sheet") { model.stop() }
                    .keyboardShortcut(".")
                    .disabled(!model.isScanning)
            }
        }
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    static let model = ScannerModel()

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    /// Diagnostics: SCANSNAP_SNAPSHOT=/path/prefix makes the app render its own
    /// window to prefix-N.png every few seconds (no screen-recording permission
    /// needed). SCANSNAP_AUTOSCAN=1 starts one scan as soon as the scanner is ready.
    func applicationDidFinishLaunching(_ notification: Notification) {
        // the first text recognition on a Mac loads Vision's model (about 25 s
        // the very first time); do it now rather than during the first scan
        DispatchQueue.global(qos: .utility).async { ocr_warm_up() }
        let env = ProcessInfo.processInfo.environment
        if let prefix = env["SCANSNAP_SNAPSHOT"] {
            var n = 0
            Timer.scheduledTimer(withTimeInterval: 3, repeats: true) { _ in
                guard let frame = NSApp.windows.first(where: { $0.isVisible })?.contentView?.superview else { return }
                n += 1
                guard let rep = frame.bitmapImageRepForCachingDisplay(in: frame.bounds) else { return }
                frame.cacheDisplay(in: frame.bounds, to: rep)
                try? rep.representation(using: .png, properties: [:])?
                    .write(to: URL(fileURLWithPath: "\(prefix)-\(n).png"))
            }
        }
        if env["SCANSNAP_AUTOSCAN"] != nil {
            var fired = false
            Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { t in
                if !fired && Self.model.canScan {
                    fired = true
                    t.invalidate()
                    Self.model.scan()
                }
            }
        }
    }

    /// Quitting mid-scan would leave the scanner half way through a sheet:
    /// stop after the current sheet, save, then quit.
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard Self.model.isScanning else { return .terminateNow }
        Self.model.whenIdle { NSApp.reply(toApplicationShouldTerminate: true) }
        Self.model.stop()
        return .terminateLater
    }

    /// release the scanner (lamp off) before quitting
    func applicationWillTerminate(_ notification: Notification) { Self.model.shutdown() }
}
