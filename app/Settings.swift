import Foundation

enum Profile: String, CaseIterable, Codable, Identifiable {
    case document, photo
    var id: Self { self }
    var title: String { self == .document ? "Document" : "Photo" }
}

enum ColorMode: Int, CaseIterable, Codable, Identifiable {
    case color = 0, gray = 1, blackAndWhite = 2 // MODE_COLOR / MODE_GRAY / MODE_BW
    var id: Self { self }
    var title: String {
        switch self {
        case .color: "Color"
        case .gray: "Gray"
        case .blackAndWhite: "Black & White"
        }
    }
}

enum Paper: String, CaseIterable, Codable, Identifiable {
    case auto, letter, legal, a4, a5, a6, b5, card
    var id: Self { self }
    var title: String {
        switch self {
        case .auto: "Detect automatically"
        case .letter: "US Letter"
        case .legal: "US Legal"
        case .a4: "A4"
        case .a5: "A5"
        case .a6: "A6"
        case .b5: "B5"
        case .card: "Business card"
        }
    }
    /// size in millimetres, nil for auto
    var mm: (Double, Double)? {
        switch self {
        case .auto: nil
        case .letter: (215.9, 279.4)
        case .legal: (215.9, 355.6)
        case .a4: (210, 297)
        case .a5: (148, 210)
        case .a6: (105, 148)
        case .b5: (182, 257)
        case .card: (85.6, 54)
        }
    }
}

enum OutputFormat: String, CaseIterable, Codable, Identifiable {
    case pdf, jpeg, png, tiff
    var id: Self { self }
    var title: String {
        switch self {
        case .pdf: "PDF (all pages in one file)"
        case .jpeg: "JPEG (one file per page)"
        case .png: "PNG (one file per page)"
        case .tiff: "TIFF (one file per page)"
        }
    }
    var ext: String {
        switch self {
        case .pdf: "pdf"
        case .jpeg: "jpg"
        case .png: "png"
        case .tiff: "tif"
        }
    }
    var usesQuality: Bool { self == .pdf || self == .jpeg }
}

struct ScanSettings: Codable, Equatable {
    var colorMode: ColorMode
    var dpi: Int
    var duplex: Bool
    var paper: Paper
    var crop: Bool
    var straighten: Bool
    var autorotate: Bool
    var whiten: Int
    var removeBlank: Bool
    var photoTone: Bool
    var format: OutputFormat
    var ocr: Bool
    var autoName: Bool   // name PDFs after their text (needs ocr)
    var quality: Int
    var brightness: Int
    var contrast: Int

    static let document = ScanSettings(colorMode: .color, dpi: 300, duplex: true, paper: .auto, crop: true,
                                       straighten: true, autorotate: true, whiten: 10, removeBlank: true, photoTone: false,
                                       format: .pdf, ocr: true, autoName: true, quality: 80, brightness: 0, contrast: 0)
    static let photo = ScanSettings(colorMode: .color, dpi: 600, duplex: false, paper: .auto, crop: true,
                                    straighten: true, autorotate: false, whiten: 0, removeBlank: false, photoTone: true,
                                    format: .jpeg, ocr: false, autoName: false, quality: 95, brightness: 0, contrast: 0)

    static func defaults(for p: Profile) -> ScanSettings { p == .document ? .document : .photo }

    init(colorMode: ColorMode, dpi: Int, duplex: Bool, paper: Paper, crop: Bool, straighten: Bool,
         autorotate: Bool, whiten: Int,
         removeBlank: Bool, photoTone: Bool, format: OutputFormat, ocr: Bool, autoName: Bool, quality: Int, brightness: Int,
         contrast: Int) {
        self.colorMode = colorMode
        self.dpi = dpi
        self.duplex = duplex
        self.paper = paper
        self.crop = crop
        self.straighten = straighten
        self.autorotate = autorotate
        self.whiten = whiten
        self.removeBlank = removeBlank
        self.photoTone = photoTone
        self.format = format
        self.ocr = ocr
        self.autoName = autoName
        self.quality = quality
        self.brightness = brightness
        self.contrast = contrast
    }

    /// Settings saved by an older version may lack newer keys; those take the
    /// document defaults.
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let d = ScanSettings.document
        colorMode = try c.decodeIfPresent(ColorMode.self, forKey: .colorMode) ?? d.colorMode
        dpi = try c.decodeIfPresent(Int.self, forKey: .dpi) ?? d.dpi
        duplex = try c.decodeIfPresent(Bool.self, forKey: .duplex) ?? d.duplex
        paper = try c.decodeIfPresent(Paper.self, forKey: .paper) ?? d.paper
        crop = try c.decodeIfPresent(Bool.self, forKey: .crop) ?? d.crop
        straighten = try c.decodeIfPresent(Bool.self, forKey: .straighten) ?? d.straighten
        whiten = try c.decodeIfPresent(Int.self, forKey: .whiten) ?? d.whiten
        autorotate = try c.decodeIfPresent(Bool.self, forKey: .autorotate) ?? (whiten > 0)
        removeBlank = try c.decodeIfPresent(Bool.self, forKey: .removeBlank) ?? d.removeBlank
        photoTone = try c.decodeIfPresent(Bool.self, forKey: .photoTone) ?? d.photoTone
        format = try c.decodeIfPresent(OutputFormat.self, forKey: .format) ?? d.format
        ocr = try c.decodeIfPresent(Bool.self, forKey: .ocr) ?? (format == .pdf && !photoTone)
        autoName = try c.decodeIfPresent(Bool.self, forKey: .autoName) ?? (format == .pdf && !photoTone)
        quality = try c.decodeIfPresent(Int.self, forKey: .quality) ?? d.quality
        brightness = try c.decodeIfPresent(Int.self, forKey: .brightness) ?? d.brightness
        contrast = try c.decodeIfPresent(Int.self, forKey: .contrast) ?? d.contrast
    }
}

/// Everything the engine needs for one scan, captured when it starts.
struct ScanJob {
    var profile: Profile
    var settings: ScanSettings
    var folder: URL
    var openAfter: Bool
}

/// UserDefaults-backed preferences.
enum Prefs {
    static let d = UserDefaults.standard

    static func settings(for p: Profile) -> ScanSettings {
        if let data = d.data(forKey: "settings.\(p.rawValue)"),
           let s = try? JSONDecoder().decode(ScanSettings.self, from: data) {
            return s
        }
        return .defaults(for: p)
    }
    static func save(_ s: ScanSettings, for p: Profile) {
        if let data = try? JSONEncoder().encode(s) { d.set(data, forKey: "settings.\(p.rawValue)") }
    }

    static var profile: Profile {
        get { Profile(rawValue: d.string(forKey: "profile") ?? "") ?? .document }
        set { d.set(newValue.rawValue, forKey: "profile") }
    }
    static var folder: URL {
        get {
            if let p = d.string(forKey: "folder") { return URL(fileURLWithPath: p) }
            return FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Documents/Scans")
        }
        set { d.set(newValue.path, forKey: "folder") }
    }
    static var openAfter: Bool {
        get { d.object(forKey: "openAfter") as? Bool ?? false }
        set { d.set(newValue, forKey: "openAfter") }
    }
    static var buttonEnabled: Bool {
        get { d.object(forKey: "buttonEnabled") as? Bool ?? true }
        set { d.set(newValue, forKey: "buttonEnabled") }
    }
}
