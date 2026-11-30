import AppKit
import CoreGraphics
import Foundation

/// What the engine reports to the UI. Delivered on the main queue, in order.
enum EngineEvent {
    case searching
    case connecting
    case connected(model: String, usbPower: Bool)
    case disconnected
    case failed(String)
    case sensors(paper: Bool, cover: Bool)
    case scanStarted(fromButton: Bool, appendingTo: UUID?)
    case sheet(Int)
    case page(ScannedPage)
    case finishing(String)
    case scanFinished(SavedScan?, dropped: Int, error: String?)
    case appendArmed(Bool)
}

struct ScannedPage: Identifiable {
    let id = UUID()
    let number: Int
    let side: String
    let thumbnail: CGImage
    let pixelSize: String
}

struct SavedScan: Identifiable {
    let id: UUID          // the document; stays the same when pages are added
    var files: [URL]      // updated when a file is dragged out to another folder
    let pages: Int
    let date: Date
    let thumbnail: CGImage?
    let searchable: Bool
    var title: String {
        files.count == 1 ? files[0].lastPathComponent
            : "\(files[0].deletingPathExtension().lastPathComponent) (\(files.count) files)"
    }
}

/// Owns the scanner. All driver calls happen on its own thread: connect and
/// upload firmware when the scanner appears, poll the sensors and the Scan
/// button, and run scans.
final class ScannerEngine: @unchecked Sendable {
    var onEvent: ((EngineEvent) -> Void)?

    private let cond = NSCondition()
    private var pendingJob: ScanJob?   // Scan clicked in the window
    private var buttonJob: ScanJob?    // what the hardware button should do
    private var appendNext = false     // next scan adds to lastDocument
    private var cancelRequested = false
    private var stopRequested = false
    private var thread: Thread?
    private let done = DispatchSemaphore(value: 0)
    private var lastDocument: ScanDocument? // engine thread only

    func start() {
        let t = Thread { [weak self] in self?.loop() }
        t.name = "scanner"
        t.qualityOfService = .userInitiated
        thread = t
        t.start()
    }

    /// Stop the thread and release the scanner (lamp off). Blocks briefly.
    func stop() {
        cond.lock()
        stopRequested = true
        cancelRequested = true
        cond.signal()
        cond.unlock()
        if thread != nil { _ = done.wait(timeout: .now() + 3) }
    }

    func requestScan(_ job: ScanJob) {
        cond.lock()
        pendingJob = job
        cancelRequested = false
        cond.signal()
        cond.unlock()
    }

    /// nil disables the hardware button
    func setButtonJob(_ job: ScanJob?) {
        cond.lock()
        buttonJob = job
        cond.unlock()
    }

    /// The next scan (button or window) adds its pages to the last file.
    func armAppend(_ on: Bool) {
        cond.lock()
        appendNext = on
        cond.unlock()
        post(.appendArmed(on))
    }

    func cancel() {
        cond.lock()
        cancelRequested = true
        cond.unlock()
    }

    // MARK: - thread

    private func post(_ e: EngineEvent) {
        DispatchQueue.main.async { [weak self] in self?.onEvent?(e) }
    }

    private func sleep(ms: Int) {
        cond.lock()
        if !stopRequested && pendingJob == nil {
            _ = cond.wait(until: Date(timeIntervalSinceNow: Double(ms) / 1000))
        }
        cond.unlock()
    }

    private var stopping: Bool {
        cond.lock(); defer { cond.unlock() }
        return stopRequested
    }

    private var cancelled: Bool {
        cond.lock(); defer { cond.unlock() }
        return cancelRequested || stopRequested
    }

    private func takeJob() -> ScanJob? {
        cond.lock(); defer { cond.unlock() }
        let j = pendingJob
        pendingJob = nil
        if j != nil { cancelRequested = false }
        return j
    }

    private func takeAppend() -> Bool {
        cond.lock(); defer { cond.unlock() }
        let a = appendNext
        appendNext = false
        return a
    }

    private func loop() {
        if let level = ProcessInfo.processInfo.environment["SCANSNAP_LOG"].flatMap(Int32.init) {
            ss_set_log_level(level)
        } else {
            ss_set_log_level(1)
        }
        let firmware = Bundle.main.path(forResource: "1300_0C26", ofType: "nal")
        var dev: OpaquePointer?
        var lastSensors: (Bool, Bool)?
        var buttonWasDown = false
        var announcedSearching = false

        while !stopping {
            if dev == nil {
                if ss_present() == 0 {
                    if !announcedSearching { post(.searching) }
                    announcedSearching = true
                    _ = takeJob() // nothing to scan with
                    sleep(ms: 1500)
                    continue
                }
                post(.connecting)
                var d: OpaquePointer?
                let r = firmware.map { ss_open(&d, $0) } ?? ss_open(&d, nil)
                if r != 0 {
                    let msg = Int(r) == SS_ERR_BUSY
                        ? "The scanner is in use by another program (is the scansnap service running?)"
                        : String(cString: ss_strerror(r))
                    post(.failed(msg))
                    announcedSearching = false
                    sleep(ms: 3000)
                    continue
                }
                dev = d
                announcedSearching = false
                lastSensors = nil
                buttonWasDown = true // ignore a press that was already held
                post(.connected(model: "\(String(cString: ss_vendor(d))) \(String(cString: ss_model(d)))",
                                usbPower: ss_usb_powered(d) != 0))
            }
            guard let d = dev else { continue }

            if let job = takeJob() {
                if !runScan(d, job, fromButton: false) { ss_close(d); dev = nil; post(.disconnected) }
                continue
            }

            var st = ss_hw_status()
            if ss_get_hw_status(d, &st) != 0 {
                ss_close(d)
                dev = nil
                post(.disconnected)
                continue
            }
            let sensors = (st.paper_in_hopper != 0 || st.paper_at_top != 0, st.cover_open != 0)
            if lastSensors == nil || lastSensors! != sensors {
                lastSensors = sensors
                post(.sensors(paper: sensors.0, cover: sensors.1))
            }
            let down = st.button != 0
            if down && !buttonWasDown {
                cond.lock()
                let job = buttonJob
                cond.unlock()
                if let job {
                    if !runScan(d, job, fromButton: true) { ss_close(d); dev = nil; post(.disconnected); continue }
                    lastSensors = nil
                }
            }
            buttonWasDown = down
            sleep(ms: 80)
        }
        if let d = dev { ss_close(d) }
        done.signal()
    }

    // MARK: - scanning

    /// Returns false when the scanner stopped answering and must be reopened.
    private func runScan(_ d: OpaquePointer, _ job: ScanJob, fromButton: Bool) -> Bool {
        let s = job.settings

        // a new file, or more pages for the last one
        var doc: ScanDocument
        if takeAppend(), let last = lastDocument, last.format == s.format {
            doc = last
        } else {
            let df = DateFormatter()
            df.dateFormat = "yyyy-MM-dd 'at' HH.mm.ss"
            doc = ScanDocument(folder: job.folder,
                               baseName: "\(job.profile == .photo ? "Photo" : "Scan") \(df.string(from: Date()))",
                               format: s.format, profile: job.profile, ocr: s.ocr && s.format == .pdf)
        }
        let appending = doc === lastDocument
        post(.scanStarted(fromButton: fromButton, appendingTo: appending ? doc.id : nil))

        var params = ss_scan_params()
        params.dpi = Int32(s.dpi)
        params.duplex = s.duplex ? 1 : 0
        if let (w, h) = s.paper.mm {
            params.page_width = Int32(w / 25.4 * 1200)
            params.page_height = Int32(h / 25.4 * 1200)
        }
        params.brightness = Int32(s.brightness)
        params.contrast = Int32(s.contrast)
        // the photo curve is applied in the scanner's 12-bit tone table
        params.tone = Int32(s.photoTone ? SS_TONE_SRGB : SS_TONE_LINEAR)
        var r = ss_begin(d, &params)
        if r != 0 {
            post(.scanFinished(nil, dropped: 0, error: String(cString: ss_strerror(r))))
            return true
        }
        do {
            try FileManager.default.createDirectory(at: doc.folder, withIntermediateDirectories: true)
        } catch {
            ss_end(d)
            post(.scanFinished(nil, dropped: 0, error: "Cannot create \(doc.folder.path): \(error.localizedDescription)"))
            return true
        }

        var po = proc_opts()
        po.mode = Int32(s.colorMode.rawValue)
        po.autocrop = s.crop && s.paper == .auto ? 1 : 0
        po.deskew = s.straighten ? 1 : 0
        po.autorotate = s.autorotate ? 1 : 0
        po.whiten = Int32(s.whiten)
        po.keep_blank = s.removeBlank ? 0 : 1
        po.threshold = 120
        po.tone = Int32(TONE_DOCUMENT)
        po.gamma = 1.0

        let front = UnsafeMutablePointer<ss_page>.allocate(capacity: 1)
        let back = UnsafeMutablePointer<ss_page>.allocate(capacity: 1)
        defer { front.deallocate(); back.deallocate() }
        let pagesBefore = doc.pageCount
        var sheet = 0, dropped = 0
        var failure: String?
        var deviceOK = true

        while !cancelled {
            post(.sheet(sheet + 1))
            r = ss_scan_sheet(d, front, s.duplex ? back : nil)
            if Int(r) == SS_ERR_NO_PAPER {
                if sheet == 0 { failure = "The feeder is empty. Load the paper face down, top edge first." }
                break
            }
            if r != 0 {
                failure = "Scanning stopped: \(String(cString: ss_strerror(r)))"
                deviceOK = Int(r) != SS_ERR_IO
                break
            }
            sheet += 1
            for (pg, side) in [(front, "front"), (back, "back")] where side == "front" || s.duplex {
                var im = image_t()
                var ink = 0.0
                let pr = process_page(pg, &po, &im, &ink)
                ss_page_free(pg)
                if pr > 0 { dropped += 1; continue }
                if pr < 0 { failure = "Out of memory"; continue }
                if let err = addPage(&im, to: doc, settings: s, side: s.duplex ? side : "") {
                    failure = err
                }
                image_free(&im)
            }
        }
        ss_end(d)

        // PDFs are written once all pages and their text are ready
        if doc.format == .pdf && doc.pageCount > pagesBefore, let pdf = doc.pdf {
            post(.finishing(doc.ocr ? "Recognizing text and saving…" : "Saving…"))
            // a new file is named after what its text says, and the PDF
            // records who it is from and what it is (Get Info, Spotlight);
            // pages added later keep that
            if pagesBefore == 0 && doc.ocr && s.autoName, let text = pdfdoc_text(pdf, 3000) {
                let about = DocumentNamer.describe(String(cString: text))
                free(text)
                if let about {
                    doc.baseName = DocumentNamer.uniqueURL(in: doc.folder, base: about.fileName(), ext: "pdf")
                        .deletingPathExtension().lastPathComponent
                    pdfdoc_set_info(pdf, about.sender, about.kind, about.keywords.joined(separator: ", "))
                }
            }
            if pdfdoc_write(pdf, doc.pdfURL.path, doc.baseName) == 0 {
                doc.files = [doc.pdfURL]
            } else {
                failure = "Could not write \(doc.pdfURL.path)"
            }
        }
        let added = doc.pageCount - pagesBefore
        var saved: SavedScan?
        if !doc.files.isEmpty && (added > 0 || appending) {
            lastDocument = doc
            saved = SavedScan(id: doc.id, files: doc.files, pages: doc.pageCount, date: Date(),
                              thumbnail: doc.firstThumbnail, searchable: doc.ocr)
            if job.openAfter && added > 0 {
                let files = doc.format == .pdf ? doc.files : Array(doc.files.suffix(added))
                DispatchQueue.main.async {
                    let ws = NSWorkspace.shared
                    if let app = ws.urlForApplication(toOpen: files[0]) {
                        ws.open(files, withApplicationAt: app, configuration: NSWorkspace.OpenConfiguration())
                    }
                }
            }
        }
        post(.scanFinished(added > 0 ? saved : nil, dropped: dropped, error: failure))
        return deviceOK
    }

    /// Thumbnail, then either add the page to the PDF or write it as an image
    /// file. Returns an error message.
    private func addPage(_ im: inout image_t, to doc: ScanDocument, settings s: ScanSettings,
                         side: String) -> String? {
        doc.pageCount += 1
        let number = doc.pageCount
        if let thumb = Self.thumbnail(im) {
            if doc.firstThumbnail == nil { doc.firstThumbnail = thumb }
            let inches = String(format: "%.2f × %.2f in", Double(im.width) / Double(im.dpi),
                                Double(im.height) / Double(im.dpi))
            post(.page(ScannedPage(number: number, side: side, thumbnail: thumb, pixelSize: inches)))
        }

        if doc.format != .pdf {
            let url = doc.folder.appendingPathComponent(String(format: "%@-%03d.%@", doc.baseName, number, doc.format.ext))
            if write_image_file(url.path, &im, Int32(s.quality)) != 0 {
                return "Could not write \(url.path)"
            }
            doc.files.append(url)
            return nil
        }

        // the page is encoded now; its text is recognized in the background
        if let pdf = doc.pdf, pdfdoc_add_page(pdf, &im, Int32(s.quality)) != 0 {
            return "Could not encode a page"
        }
        return nil
    }

    /// Full-resolution copy of a processed page.
    static func fullImage(_ im: image_t) -> CGImage? {
        guard let data = im.data, im.width > 0, im.height > 0 else { return nil }
        let w = Int(im.width), h = Int(im.height)
        guard let provider = CGDataProvider(data: Data(bytes: data, count: im.stride * h) as CFData) else {
            return nil
        }
        switch im.channels {
        case 3:
            return CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 24, bytesPerRow: im.stride,
                           space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGBitmapInfo(rawValue: 0),
                           provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        case 1:
            return CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 8, bytesPerRow: im.stride,
                           space: CGColorSpaceCreateDeviceGray(), bitmapInfo: CGBitmapInfo(rawValue: 0),
                           provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        default:
            let decode: [CGFloat] = [1, 0]
            return decode.withUnsafeBufferPointer {
                CGImage(width: w, height: h, bitsPerComponent: 1, bitsPerPixel: 1, bytesPerRow: im.stride,
                        space: CGColorSpaceCreateDeviceGray(), bitmapInfo: CGBitmapInfo(rawValue: 0),
                        provider: provider, decode: $0.baseAddress, shouldInterpolate: false,
                        intent: .defaultIntent)
            }
        }
    }

    /// Small preview of a processed page.
    static func thumbnail(_ im: image_t, maxSide: Int = 480) -> CGImage? {
        guard let src = fullImage(im) else { return nil }
        let w = Int(im.width), h = Int(im.height)
        let scale = min(1.0, Double(maxSide) / Double(max(w, h)))
        let tw = max(1, Int(Double(w) * scale)), th = max(1, Int(Double(h) * scale))
        guard let ctx = CGContext(data: nil, width: tw, height: th, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        ctx.interpolationQuality = .high
        ctx.draw(src, in: CGRect(x: 0, y: 0, width: tw, height: th))
        return ctx.makeImage()
    }
}
