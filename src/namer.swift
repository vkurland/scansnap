// File names and PDF metadata from what a document says, using Apple's
// on-device language model (Foundation Models). The recognized text never
// leaves the Mac.
//
// Used by the app directly and by the scansnap command (C) through
// doc_describe().

import Foundation
import FoundationModels
import NaturalLanguage

enum DocumentNamer {
    /// Characters of recognized text given to the model. Its context is about
    /// 4000 tokens; the start of a document is where it says what it is.
    static let maxInput = 3000

    static var available: Bool { SystemLanguageModel.default.availability == .available }

    private static let instructions = """
        You read the text recognized from a scanned paper document and say \
        who it is from, what kind of document it is and what date it carries, \
        so it can be given a short file name. Use only what the text says; \
        never take a name from these instructions. Use normal capitalization, \
        not all capitals.
        """

    @Generable
    struct Parts {
        @Guide(description: """
            Who sent or issued the document, 1 to 3 words, shortened to what \
            people would say: drop words like Company, Inc, Corporation, \
            Medical Center, Department. Not the person it is addressed to. \
            Empty if the text does not say.
            """)
        var sender: String
        @Guide(description: """
            What kind of document it is, 1 to 4 words, as specific as the text \
            allows, for example Electric Bill, Hearing Test, Lipid Panel, Pay \
            Stub, Order Cancellation, Lease. Never the words document, scan or page.
            """)
        var kind: String
        @Guide(description: """
            The document's own date exactly as written in the text: the \
            statement, invoice, letter or notice date, or the date of the test \
            or visit. Not a birth date, due date or payment date. Empty if \
            there is none.
            """)
        var date: String
    }

    /// What a scan is, from its text: who it is from, what kind of document
    /// it is and the date it carries.
    struct Description {
        var sender: String      // "PG&E", or "" when the text doesn't say
        var kind: String        // "Electric Bill"
        var date: Date?         // the document's date, nil when it has none

        /// "2026-11-14 PG&E Electric Bill"; the scan date stands in when the
        /// document has no date
        func fileName(scanDate: Date = Date()) -> String {
            "\(Self.iso(date ?? scanDate)) \([sender, kind].filter { !$0.isEmpty }.joined(separator: " "))"
        }

        /// For the PDF's Keywords: sender, kind, "2026-11-14", "November 2026"
        var keywords: [String] {
            var k = [sender, kind].filter { !$0.isEmpty }
            if let date {
                let df = DateFormatter()
                df.locale = Locale(identifier: "en_US_POSIX")
                df.dateFormat = "MMMM yyyy"
                k += [Self.iso(date), df.string(from: date)]
            }
            return k
        }

        static func iso(_ d: Date) -> String {
            let df = DateFormatter()
            df.locale = Locale(identifier: "en_US_POSIX")
            df.dateFormat = "yyyy-MM-dd"
            return df.string(from: d)
        }
    }

    /// nil when there is too little text, the model is not available (no
    /// Apple Intelligence) or it takes longer than `timeout` seconds. Blocks
    /// the calling thread; don't call it on the main thread.
    static func describe(_ text: String, timeout: TimeInterval = 20) -> Description? {
        let input = String(text.prefix(maxInput)).trimmingCharacters(in: .whitespacesAndNewlines)
        guard input.count >= 20, available else { return nil }

        final class Box: @unchecked Sendable { var parts: Parts? }
        let box = Box()
        let done = DispatchSemaphore(value: 0)
        let language = language(of: input)
        Task.detached(priority: .userInitiated) {
            defer { done.signal() }
            let session = LanguageModelSession(
                instructions: instructions + " Write the sender and the kind of document in \(language).")
            let options = GenerationOptions(samplingMode: .greedy, maximumResponseTokens: 120)
            let prompt = "Text of the scan:\n\n\(input)"
            box.parts = try? await session.respond(to: prompt, generating: Parts.self, options: options).content
        }
        guard done.wait(timeout: .now() + timeout) == .success, let parts = box.parts else { return nil }

        let sender = mentioned(parts.sender, in: input)
            ? sanitize(shortSender(parts.sender)).map { titleCased($0, as: input) } ?? "" : ""
        guard let kind = sanitize(parts.kind).map({ titleCased($0, as: input) }) else { return nil }
        return Description(sender: sender, kind: kind, date: documentDate(parts.date, in: input))
    }

    /// The date the model picked, if the text really has it. Otherwise a date
    /// labelled like a document date ("Statement Date: ..."), or nil.
    static func documentDate(_ picked: String, in text: String) -> Date? {
        guard let detector = try? NSDataDetector(types: NSTextCheckingResult.CheckingType.date.rawValue) else {
            return nil
        }
        let cal = Calendar.current
        func dates(in s: String) -> [(Date, NSRange)] {
            detector.matches(in: s, range: NSRange(s.startIndex..., in: s)).compactMap { m in
                m.date.map { ($0, m.range) }
            }
        }
        let ns = text as NSString
        let time = try? NSRegularExpression(pattern: "\\d{1,2}:\\d{2}(:\\d{2})?\\s*([AaPp]\\.?[Mm]\\.?)?")
        let found = dates(in: text).filter { (d, r) in
            // dates, not a time alone ("3:42 PM" reads as today)
            let m = ns.substring(with: r)
            let rest = time?.stringByReplacingMatches(in: m, range: NSRange(location: 0, length: (m as NSString).length),
                                                      withTemplate: "") ?? m
            let y = cal.component(.year, from: d)
            return rest.contains(where: \.isNumber) && y > 1900 && d < Date().addingTimeInterval(400 * 86400)
        }
        if let p = dates(in: picked).first?.0,
           found.contains(where: { cal.isDate($0.0, inSameDayAs: p) }) {
            return p
        }
        let good = ["date", "dated", "statement", "invoice", "issued", "test", "visit", "notice", "datum", "fecha"]
        let bad = ["birth", "born", "dob", "due", "pay by", "expir", "geboren", "naissance"]
        for (d, r) in found {
            let from = max(0, r.location - 30)
            let before = ns.substring(with: NSRange(location: from, length: r.location - from)).lowercased()
            if good.contains(where: before.contains) && !bad.contains(where: before.contains) { return d }
        }
        return nil
    }

    /// "San Jose Ear & Sinus Medical Center" -> "San Jose Ear & Sinus",
    /// "Acme Manufacturing Inc." -> "Acme Manufacturing"
    static func shortSender(_ sender: String) -> String {
        let tail: Set<String> = ["company", "co", "inc", "incorporated", "corp", "corporation", "llc", "llp",
                                 "ltd", "limited", "plc", "gmbh", "ag", "sa", "sas", "bv", "medical", "center",
                                 "centre", "department", "dept", "group", "of", "the", "and", "&"]
        var words = sender.split(separator: " ").map(String.init)
        while words.count > 1,
              tail.contains(words.last!.lowercased().trimmingCharacters(in: .punctuationCharacters)) {
            words.removeLast()
        }
        return words.joined(separator: " ")
    }

    /// Words take the capitals the text gives them (EDF, PG&E, eBay); words
    /// in capitals only longer than four letters are softened (PACIFIC ->
    /// Pacific); the rest get a capital ("certificate of completion" ->
    /// "Certificate of Completion") except short joining words.
    static func titleCased(_ s: String, as text: String) -> String {
        let small: Set<String> = ["a", "an", "and", "as", "at", "by", "for", "from", "in", "of", "on", "or", "the",
                                  "to", "with", "de", "du", "des", "la", "le", "et", "der", "die", "das", "und",
                                  "von", "für", "y", "del"]
        let lines = text.components(separatedBy: .newlines).filter { $0 != $0.uppercased() }
        return s.split(separator: " ").enumerated().map { i, w in
            var word = String(w)
            // the word as written in a line that is not all capitals, so
            // EDF stays EDF but a heading in capitals says nothing
            if !small.contains(word.lowercased()),
               let re = try? NSRegularExpression(pattern: "\\b\(NSRegularExpression.escapedPattern(for: word))\\b",
                                                 options: .caseInsensitive) {
                for line in lines {
                    let ns = line as NSString
                    if let m = re.firstMatch(in: line, range: NSRange(location: 0, length: ns.length)) {
                        word = ns.substring(with: m.range)
                        break
                    }
                }
            }
            let letters = word.filter(\.isLetter)
            if letters.count > 4 && letters == letters.uppercased() && letters != letters.lowercased() {
                word = word.capitalized
            }
            guard word == word.lowercased(), i == 0 || !small.contains(word) else { return word }
            return word.prefix(1).uppercased() + word.dropFirst()
        }.joined(separator: " ")
    }

    /// Whether the sender comes from the text: one of its words appears in
    /// it, or it abbreviates words that do ("PG&E" for "Pacific Gas and
    /// Electric"). The model sometimes makes up a plausible company.
    static func mentioned(_ sender: String, in text: String) -> Bool {
        let lower = text.lowercased()
        let words = sender.split(whereSeparator: { !$0.isLetter && !$0.isNumber }).map(String.init)
        if words.contains(where: { $0.count >= 3 && lower.contains($0.lowercased()) }) { return true }
        let initials = sender.filter(\.isLetter).uppercased()
        guard initials.count >= 2, initials.count <= 6 else { return false }
        let capitalized = text.split(whereSeparator: { !$0.isLetter })
            .filter { $0.first!.isUppercase }.map { String($0.first!).uppercased() }.joined()
        return capitalized.contains(initials)
    }

    /// English name of the text's language, so the name is written in it.
    /// Short or abbreviation-heavy text (lab results, receipts) can fool the
    /// recognizer, so anything but a clear result counts as English.
    static func language(of text: String) -> String {
        let r = NLLanguageRecognizer()
        r.processString(text)
        guard let (lang, p) = r.languageHypotheses(withMaximum: 1).first, p >= 0.9,
              let name = Locale(identifier: "en").localizedString(forLanguageCode: lang.rawValue) else {
            return "English"
        }
        return name
    }

    /// Something safe to use as a file name: one line, no path separators or
    /// quotes, at most 80 characters, cut at a word.
    static func sanitize(_ raw: String) -> String? {
        var s = raw.components(separatedBy: .newlines).first { !$0.trimmingCharacters(in: .whitespaces).isEmpty } ?? ""
        for prefix in ["File name:", "Filename:", "Name:"] where s.lowercased().hasPrefix(prefix.lowercased()) {
            s = String(s.dropFirst(prefix.count))
        }
        if s.lowercased().hasSuffix(".pdf") { s = String(s.dropLast(4)) }
        s = String(s.map { "/\\:\"*?<>|`\u{201C}\u{201D}".contains($0) || $0.isNewline ? " " : $0 })
        s = s.split(whereSeparator: \.isWhitespace).joined(separator: " ")
        s = s.trimmingCharacters(in: CharacterSet(charactersIn: " .,;-_'\u{2018}\u{2019}"))
        if s.count > 80 {
            let cut = s.prefix(80)
            s = String(cut.lastIndex(of: " ").map { cut[..<$0] } ?? cut)
        }
        let words = s.split(separator: " ")
        guard !words.isEmpty, words.count <= 12, s.count >= 3 else { return nil }
        return s
    }

    /// `folder/base.ext`, or `folder/base 2.ext`, `base 3.ext`, ... when taken.
    static func uniqueURL(in folder: URL, base: String, ext: String) -> URL {
        let fm = FileManager.default
        var url = folder.appendingPathComponent("\(base).\(ext)")
        var n = 2
        while fm.fileExists(atPath: url.path) {
            url = folder.appendingPathComponent("\(base) \(n).\(ext)")
            n += 1
        }
        return url
    }
}

/// C entry point. Fills `name` ("2026-11-14 PG&E Electric Bill"), `sender`,
/// `kind` and `keywords` (comma separated), each a buffer of `n` bytes, and
/// returns 0; or returns -1 to keep the default name.
@_cdecl("doc_describe")
public func doc_describe(_ text: UnsafePointer<CChar>, _ name: UnsafeMutablePointer<CChar>,
                         _ sender: UnsafeMutablePointer<CChar>, _ kind: UnsafeMutablePointer<CChar>,
                         _ keywords: UnsafeMutablePointer<CChar>, _ n: Int) -> Int32 {
    guard n > 1, let d = DocumentNamer.describe(String(cString: text)) else { return -1 }
    func put(_ s: String, _ out: UnsafeMutablePointer<CChar>) {
        var s = Substring(s)
        while s.utf8.count >= n { s = s.dropLast() } // whole characters only
        let bytes = Array(s.utf8)
        for (i, b) in bytes.enumerated() { out[i] = CChar(bitPattern: b) }
        out[bytes.count] = 0
    }
    put(d.fileName(), name)
    put(d.sender, sender)
    put(d.kind, kind)
    put(d.keywords.joined(separator: ", "), keywords)
    return 0
}
