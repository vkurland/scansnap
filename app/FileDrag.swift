import AppKit
import os
import SwiftUI
import UniformTypeIdentifiers

/// Drags saved scans out of the window as file promises. The drop target
/// names the destination and the files are written there by us. Dropped on
/// Finder (a folder window or the Desktop) they are moved, so they leave the
/// save folder; dropped on any other app, such as Mail, they are copied and
/// the scan stays where it was saved.
final class FileDrag: NSObject, NSDraggingSource, NSFilePromiseProviderDelegate {
    weak var model: ScannerModel?
    weak var anchor: NSView?          // a view in the window that drags start from
    private var dragging = false
    // where the pointer is, in AppKit screen coordinates; read on the promise queue
    private let pointer = OSAllocatedUnfairLock(initialState: NSPoint.zero)
    private let queue: OperationQueue = {
        let q = OperationQueue()
        q.qualityOfService = .userInitiated
        return q
    }()

    /// Called from a SwiftUI drag gesture, while AppKit is handling the mouse event.
    func begin(_ scans: [SavedScan]) {
        guard !dragging, let anchor, let event = NSApp.currentEvent,
              event.type == .leftMouseDragged || event.type == .leftMouseDown else { return }
        let p = anchor.convert(event.locationInWindow, from: nil)
        var items: [NSDraggingItem] = []
        for s in scans {
            let thumb = s.thumbnail.map { NSImage(cgImage: $0, size: NSSize(width: 44, height: 56)) }
            for url in s.files {
                let type = UTType(filenameExtension: url.pathExtension) ?? .data
                let provider = NSFilePromiseProvider(fileType: type.identifier, delegate: self)
                provider.userInfo = url
                let item = NSDraggingItem(pasteboardWriter: provider)
                let image = thumb ?? NSWorkspace.shared.icon(forFile: url.path)
                let offset = CGFloat(min(items.count, 6) * 4)   // a small stack, not a long trail
                item.setDraggingFrame(NSRect(x: p.x - 22 + offset, y: p.y - 28 - offset, width: 44, height: 56),
                                      contents: image)
                items.append(item)
            }
        }
        guard !items.isEmpty else { return }
        dragging = true
        pointer.withLock { $0 = NSEvent.mouseLocation }
        anchor.beginDraggingSession(with: items, event: event, source: self)
    }

    // MARK: NSDraggingSource

    func draggingSession(_ session: NSDraggingSession,
                         sourceOperationMaskFor context: NSDraggingContext) -> NSDragOperation {
        context == .outsideApplication ? [.move, .copy] : []
    }

    func draggingSession(_ session: NSDraggingSession, movedTo screenPoint: NSPoint) {
        pointer.withLock { $0 = screenPoint }
    }

    func draggingSession(_ session: NSDraggingSession, endedAt screenPoint: NSPoint, operation: NSDragOperation) {
        pointer.withLock { $0 = screenPoint }
        dragging = false
    }

    /// Whether the window under the drop point belongs to Finder. Window
    /// owners and bounds need no screen-recording permission (titles would).
    private func droppedOnFinder() -> Bool {
        let p = pointer.withLock { $0 }
        // CoreGraphics measures from the top of the main display, AppKit from the bottom
        let mainHeight = NSScreen.screens.first?.frame.height ?? 0
        let cg = CGPoint(x: p.x, y: mainHeight - p.y)
        let me = ProcessInfo.processInfo.processIdentifier
        guard let windows = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]]
        else { return false }
        for w in windows {   // front to back
            guard let pid = w[kCGWindowOwnerPID as String] as? pid_t, pid != me,
                  let b = w[kCGWindowBounds as String] as? NSDictionary,
                  let r = CGRect(dictionaryRepresentation: b), r.contains(cg) else { continue }
            if (w[kCGWindowAlpha as String] as? Double ?? 1) == 0 { continue }   // invisible overlays
            return NSRunningApplication(processIdentifier: pid)?.bundleIdentifier == "com.apple.finder"
        }
        return false
    }

    // MARK: NSFilePromiseProviderDelegate

    func filePromiseProvider(_ provider: NSFilePromiseProvider, fileNameForType fileType: String) -> String {
        (provider.userInfo as? URL)?.lastPathComponent ?? "Scan"
    }

    func operationQueue(for provider: NSFilePromiseProvider) -> OperationQueue { queue }

    func filePromiseProvider(_ provider: NSFilePromiseProvider, writePromiseTo dest: URL,
                             completionHandler: @escaping (Error?) -> Void) {
        guard let src = provider.userInfo as? URL else { completionHandler(nil); return }
        do {
            var target = dest
            if dest.standardizedFileURL.path != src.standardizedFileURL.path {
                let fm = FileManager.default
                if fm.fileExists(atPath: dest.path) {   // never replace a file already there
                    target = DocumentNamer.uniqueURL(in: dest.deletingLastPathComponent(),
                                                     base: dest.deletingPathExtension().lastPathComponent,
                                                     ext: dest.pathExtension)
                }
                if droppedOnFinder() {
                    // across volumes this copies, then deletes the original
                    try fm.moveItem(at: src, to: target)
                    DispatchQueue.main.async { self.model?.fileMoved(from: src, to: target) }
                } else {
                    try fm.copyItem(at: src, to: target)
                }
            }
            completionHandler(nil)
        } catch {
            DispatchQueue.main.async { self.model?.fileMoveFailed(src, error) }
            completionHandler(error)
        }
    }
}

/// An invisible view in the window for drags to start from.
struct DragAnchor: NSViewRepresentable {
    let drag: FileDrag
    func makeNSView(context: Context) -> NSView {
        let v = NSView()
        drag.anchor = v
        return v
    }
    func updateNSView(_ v: NSView, context: Context) { drag.anchor = v }
}
