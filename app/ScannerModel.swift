import AppKit
import Foundation
import SwiftUI

/// UI state. Updated only on the main queue.
final class ScannerModel: ObservableObject {
    enum Connection: Equatable {
        case searching, connecting, connected, failed(String)
    }

    @Published private(set) var connection: Connection = .searching
    @Published private(set) var modelName = ""
    @Published private(set) var usbPower = false
    @Published private(set) var paperLoaded = false
    @Published private(set) var coverOpen = false
    @Published private(set) var isScanning = false
    @Published private(set) var stopping = false
    @Published private(set) var currentSheet = 0
    @Published private(set) var pages: [ScannedPage] = []
    @Published private(set) var history: [SavedScan] = []
    @Published var message: String?
    @Published var messageIsError = false
    @Published private(set) var finishing: String?      // "Recognizing text…" after the last sheet
    @Published private(set) var lastSaved: SavedScan?   // what "Add More Pages" adds to
    @Published private(set) var appendArmed = false      // the next scan adds to lastSaved
    @Published var selection: Set<UUID> = []             // cards selected in "Saved this session"
    var hovered: UUID?                                   // the card under the pointer, not published: no redraws

    @Published var profile: Profile {
        didSet {
            Prefs.profile = profile
            settings = Prefs.settings(for: profile)
        }
    }
    @Published var settings: ScanSettings {
        didSet {
            Prefs.save(settings, for: profile)
            pushButtonJob()
        }
    }
    @Published var folder: URL {
        didSet { Prefs.folder = folder; pushButtonJob() }
    }
    @Published var openAfter: Bool {
        didSet { Prefs.openAfter = openAfter; pushButtonJob() }
    }
    @Published var buttonEnabled: Bool {
        didSet { Prefs.buttonEnabled = buttonEnabled; pushButtonJob() }
    }

    private let engine = ScannerEngine()
    let fileDrag = FileDrag()

    init() {
        let p = Prefs.profile
        profile = p
        settings = Prefs.settings(for: p)
        folder = Prefs.folder
        openAfter = Prefs.openAfter
        buttonEnabled = Prefs.buttonEnabled
        engine.onEvent = { [weak self] e in self?.handle(e) }
        fileDrag.model = self
        pushButtonJob()
        engine.start()
    }

    var canScan: Bool { connection == .connected && !isScanning }

    var statusText: String {
        switch connection {
        case .searching: return "Scanner not found. Connect it and open its feeder cover to switch it on."
        case .connecting: return "Connecting to the scanner…"
        case .failed(let m): return m
        case .connected:
            if isScanning {
                if let finishing { return finishing }
                return stopping ? "Stopping after this sheet…" : "Scanning sheet \(currentSheet)…"
            }
            var s = "\(modelName) · \(usbPower ? "USB power" : "AC adapter")"
            if coverOpen { s += " · top section open" }
            return s
        }
    }

    var job: ScanJob { ScanJob(profile: profile, settings: settings, folder: folder, openAfter: openAfter) }

    func scan() {
        guard canScan else { return }
        engine.requestScan(job)
    }

    func stop() {
        stopping = true
        engine.cancel()
    }

    func shutdown() { engine.stop() }

    /// The next scan, from the window or the scanner's button, adds its
    /// pages to the file saved last instead of starting a new one.
    func addMorePages() {
        guard lastSaved != nil else { return }
        engine.armAppend(true)
    }

    func cancelAddMorePages() { engine.armAppend(false) }

    /// "Add More Pages" needs the same output format as the file it extends.
    var canAddMorePages: Bool {
        guard let last = lastSaved, !isScanning, !appendArmed else { return false }
        return last.files.first?.pathExtension == settings.format.ext
    }

    private var idleWaiters: [() -> Void] = []
    /// run `f` once the current scan has finished
    func whenIdle(_ f: @escaping () -> Void) {
        if isScanning { idleWaiters.append(f) } else { f() }
    }

    func resetProfile() { settings = .defaults(for: profile) }

    func applyPaperSize(_ p: Paper) {
        settings.paper = p
    }

    func chooseFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.directoryURL = folder
        panel.prompt = "Choose"
        if panel.runModal() == .OK, let url = panel.url { folder = url }
    }

    func open(_ s: SavedScan) {
        let ws = NSWorkspace.shared
        if let app = ws.urlForApplication(toOpen: s.files[0]) {
            ws.open(s.files, withApplicationAt: app, configuration: NSWorkspace.OpenConfiguration())
        }
    }

    func reveal(_ s: SavedScan) { NSWorkspace.shared.activateFileViewerSelecting(s.files) }

    /// Empties "Saved this session". Only the list: the files stay where they are.
    func clearHistory() {
        history = []
        selection = []
        hovered = nil
    }

    /// A click selects the card; ⌘-click adds it to the selection or takes it out.
    func click(_ s: SavedScan, command: Bool) {
        if command {
            if selection.contains(s.id) { selection.remove(s.id) } else { selection.insert(s.id) }
        } else {
            selection = [s.id]
        }
    }

    /// Dragging a selected card takes the whole selection; any other card goes alone.
    ///
    /// The card is the one under the pointer, not the one whose gesture fired:
    /// AppKit's dragging session swallows the mouse-up, so the previous card's
    /// SwiftUI drag gesture never ends and fires again on the next drag.
    func beginDrag(from gestureCard: SavedScan) {
        let s = history.first(where: { $0.id == hovered }) ?? gestureCard
        if !selection.contains(s.id) { selection = [s.id] }
        let scans = history.filter { selection.contains($0.id) }
        // a scan that is adding pages to the last file is still writing it
        if isScanning, let last = lastSaved, scans.contains(where: { $0.id == last.id }) { return }
        fileDrag.begin(scans)
    }

    /// A file was dragged out of the window and now lives at `to`.
    func fileMoved(from: URL, to: URL) {
        guard from != to,
              let i = history.firstIndex(where: { $0.files.contains(from) }),
              let j = history[i].files.firstIndex(of: from) else { return }
        history[i].files[j] = to
        // "Add More Pages" rewrites the file where it was saved; once moved, it is no longer ours to extend
        if lastSaved?.id == history[i].id {
            lastSaved = nil
            if appendArmed { engine.armAppend(false) }
        }
    }

    func fileMoveFailed(_ url: URL, _ error: Error) {
        message = "Could not move \(url.lastPathComponent): \(error.localizedDescription)"
        messageIsError = true
    }

    private func pushButtonJob() { engine.setButtonJob(buttonEnabled ? job : nil) }

    private func handle(_ e: EngineEvent) {
        switch e {
        case .searching:
            connection = .searching
            paperLoaded = false
        case .connecting:
            connection = .connecting
        case .connected(let model, let usb):
            connection = .connected
            modelName = model
            usbPower = usb
            if messageIsError { message = nil }
        case .disconnected:
            connection = .searching
            paperLoaded = false
            if isScanning {
                isScanning = false
                let waiters = idleWaiters
                idleWaiters = []
                waiters.forEach { $0() }
            }
        case .failed(let m):
            connection = .failed(m)
        case .sensors(let paper, let cover):
            paperLoaded = paper
            coverOpen = cover
        case .scanStarted(_, let appendingTo):
            isScanning = true
            stopping = false
            finishing = nil
            currentSheet = 0
            appendArmed = false
            if appendingTo == nil { pages = [] }
            message = nil
        case .finishing(let what):
            finishing = what
        case .appendArmed(let on):
            appendArmed = on
        case .sheet(let n):
            currentSheet = n
        case .page(let p):
            pages.append(p)
        case .scanFinished(let saved, let dropped, let error):
            isScanning = false
            stopping = false
            finishing = nil
            if let saved {
                // more pages for an existing file replace its entry
                history.removeAll { $0.id == saved.id }
                history.insert(saved, at: 0)
                lastSaved = saved
                var m = "Saved \(saved.title), \(saved.pages) page\(saved.pages == 1 ? "" : "s")"
                if saved.searchable { m += ", text searchable" }
                if dropped > 0 { m += ", \(dropped) blank page\(dropped == 1 ? "" : "s") removed" }
                if let error { m += ". \(error)" }
                message = m
                messageIsError = error != nil
            } else if let error {
                message = error
                messageIsError = true
            } else {
                message = dropped > 0 ? "All pages were blank; nothing saved." : "Nothing was scanned."
                messageIsError = false
            }
            let waiters = idleWaiters
            idleWaiters = []
            waiters.forEach { $0() }
        }
    }
}
