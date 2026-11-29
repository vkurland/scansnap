import CoreGraphics
import Foundation

/// The file a scan goes into. Kept after the scan so "Add More Pages" can
/// append to it. PDFs are built by the driver's `pdfdoc` (src/ocr.m): pages
/// stay in memory, text recognition runs in the background as they arrive,
/// and the whole file is written (again) at the end of each scan.
final class ScanDocument {
    let id = UUID()
    let folder: URL
    var baseName: String       // chosen from the text when the PDF is first written
    let format: OutputFormat
    let profile: Profile
    let ocr: Bool
    let pdf: OpaquePointer?    // pdfdoc, PDF only
    var files: [URL] = []      // image formats: one per page; PDF: the file
    var pageCount = 0
    var firstThumbnail: CGImage?

    init(folder: URL, baseName: String, format: OutputFormat, profile: Profile, ocr: Bool) {
        self.folder = folder
        self.baseName = baseName
        self.format = format
        self.profile = profile
        self.ocr = ocr
        pdf = format == .pdf ? pdfdoc_new(ocr ? 1 : 0) : nil
    }

    deinit {
        if let pdf { pdfdoc_free(pdf) }
    }

    var pdfURL: URL { folder.appendingPathComponent(baseName + ".pdf") }
}
