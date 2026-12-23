import SwiftUI

struct ContentView: View {
    @EnvironmentObject var m: ScannerModel

    var body: some View {
        NavigationSplitView {
            SettingsPane()
                .navigationSplitViewColumnWidth(min: 300, ideal: 320, max: 380)
        } detail: {
            VStack(spacing: 0) {
                StatusHeader()
                Divider()
                PagesView()
                if !m.history.isEmpty {
                    Divider()
                    HistoryStrip()
                }
            }
            .navigationTitle("ScanSnap")
            .navigationSubtitle(m.profile == .document ? "Documents" : "Photos")
        }
        .toolbar {
            ToolbarItemGroup(placement: .primaryAction) {
                if m.isScanning {
                    Button {
                        m.stop()
                    } label: {
                        Label("Stop", systemImage: "stop.fill")
                    }
                    .disabled(m.stopping)
                    .help("Stop after the sheet that is in the scanner now")
                }
                Button {
                    m.scan()
                } label: {
                    Label(m.appendArmed ? "Scan More Pages" : "Scan",
                          systemImage: m.appendArmed ? "doc.badge.plus" : "doc.viewfinder")
                        .labelStyle(.titleAndIcon)
                }
                .buttonStyle(.borderedProminent)
                .disabled(!m.canScan)
                .help("Scan every sheet in the feeder (⌘R)")
            }
        }
    }
}

// MARK: - status

struct StatusHeader: View {
    @EnvironmentObject var m: ScannerModel

    private var dotColor: Color {
        switch m.connection {
        case .connected: m.isScanning ? .blue : .green
        case .connecting: .orange
        case .searching: .secondary
        case .failed: .red
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 10) {
                if m.isScanning {
                    ProgressView().controlSize(.small)
                } else {
                    Circle().fill(dotColor).frame(width: 9, height: 9)
                }
                Text(m.statusText)
                    .lineLimit(2)
                Spacer()
                if m.connection == .connected && !m.isScanning {
                    Label(m.paperLoaded ? "Paper loaded" : "Feeder empty",
                          systemImage: m.paperLoaded ? "doc.fill" : "tray")
                        .foregroundStyle(m.paperLoaded ? .primary : .secondary)
                        .font(.callout)
                }
            }
            if m.appendArmed, let last = m.lastSaved {
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    Image(systemName: "doc.badge.plus").foregroundStyle(.blue)
                    Text("The next scan adds pages to \(last.title).")
                    Spacer()
                    Button("Cancel") { m.cancelAddMorePages() }
                }
                .font(.callout)
            } else if let msg = m.message {
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    Image(systemName: m.messageIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                        .foregroundStyle(m.messageIsError ? .orange : .green)
                    Text(msg).textSelection(.enabled)
                    Spacer()
                    if m.canAddMorePages {
                        Button("Add More Pages") { m.addMorePages() }
                            .help("Load the next sheets, then scan: they go into the same file")
                    }
                    Button {
                        m.message = nil
                    } label: {
                        Image(systemName: "xmark")
                    }
                    .buttonStyle(.borderless)
                }
                .font(.callout)
            }
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 12)
    }
}

// MARK: - pages of the current scan

struct PagesView: View {
    @EnvironmentObject var m: ScannerModel

    var body: some View {
        if m.pages.isEmpty {
            if m.isScanning {
                VStack(spacing: 12) {
                    ProgressView()
                    Text(m.currentSheet <= 1 ? "Feeding and calibrating…" : "Scanning…")
                        .foregroundStyle(.secondary)
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                ContentUnavailableView {
                    Label("Ready to scan", systemImage: "doc.viewfinder")
                } description: {
                    Text(m.buttonEnabled
                         ? "Load paper face down, top edge first, then click Scan or press the blue Scan button on the scanner."
                         : "Load paper face down, top edge first, then click Scan.")
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        } else {
            ScrollViewReader { proxy in
                ScrollView {
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 180, maximum: 280), spacing: 20)],
                              spacing: 24) {
                        ForEach(m.pages) { page in
                            PageCell(page: page).id(page.id)
                        }
                    }
                    .padding(20)
                }
                .onChange(of: m.pages.count) {
                    if let last = m.pages.last { withAnimation { proxy.scrollTo(last.id, anchor: .bottom) } }
                }
            }
        }
    }
}

struct PageCell: View {
    let page: ScannedPage

    var body: some View {
        VStack(spacing: 6) {
            Image(decorative: page.thumbnail, scale: 1)
                .resizable()
                .aspectRatio(contentMode: .fit)
                .frame(maxHeight: 300)
                .background(.white)
                .clipShape(RoundedRectangle(cornerRadius: 3))
                .shadow(color: .black.opacity(0.25), radius: 3, y: 1)
            Text(page.side.isEmpty ? "Page \(page.number)" : "Page \(page.number) · \(page.side)")
                .font(.callout)
            Text(page.pixelSize)
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }
}

// MARK: - files saved in this session

struct HistoryStrip: View {
    @EnvironmentObject var m: ScannerModel

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Saved this session")
                    .font(.headline)
                Spacer()
                Button("Clear") { m.clearHistory() }
                    .buttonStyle(.link)
                    .help("Remove these from the list. The files stay on disk.")
            }
            .padding(.horizontal, 20)
            ScrollView(.horizontal) {
                HStack(spacing: 14) {
                    ForEach(m.history) { s in
                        HStack(spacing: 10) {
                            if let t = s.thumbnail {
                                Image(decorative: t, scale: 1)
                                    .resizable()
                                    .aspectRatio(contentMode: .fit)
                                    .frame(width: 44, height: 56)
                                    .shadow(radius: 1)
                            }
                            VStack(alignment: .leading, spacing: 2) {
                                Text(s.title).lineLimit(1).truncationMode(.middle)
                                Text("\(s.pages) page\(s.pages == 1 ? "" : "s")\(s.searchable ? " · searchable" : "") · \(s.date.formatted(date: .omitted, time: .shortened))")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                                HStack(spacing: 10) {
                                    Button("Open") { m.open(s) }
                                    Button("Show in Finder") { m.reveal(s) }
                                }
                                .buttonStyle(.link)
                                .font(.caption)
                            }
                            .frame(maxWidth: 260, alignment: .leading)
                        }
                        .padding(10)
                        .background(m.selection.contains(s.id) ? AnyShapeStyle(Color.accentColor.opacity(0.18))
                                                               : AnyShapeStyle(.quaternary.opacity(0.5)),
                                    in: RoundedRectangle(cornerRadius: 8))
                        .overlay {
                            if m.selection.contains(s.id) {
                                RoundedRectangle(cornerRadius: 8).strokeBorder(Color.accentColor, lineWidth: 2)
                            }
                        }
                        .contentShape(RoundedRectangle(cornerRadius: 8))
                        .onHover { inside in
                            if inside { m.hovered = s.id } else if m.hovered == s.id { m.hovered = nil }
                        }
                        .onTapGesture(count: 2) { m.open(s) }
                        .onTapGesture { m.click(s, command: NSEvent.modifierFlags.contains(.command)) }
                        // drag to Finder to move the files, to another app to copy them
                        .simultaneousGesture(DragGesture(minimumDistance: 4).onChanged { _ in m.beginDrag(from: s) })
                        .help("Drag to a Finder folder to move the files there, or to another app to attach a copy. ⌘-click to select several.")
                    }
                }
                .padding(.horizontal, 20)
            }
            .background(DragAnchor(drag: m.fileDrag))
        }
        .padding(.vertical, 12)
    }
}

// MARK: - settings

struct SettingsPane: View {
    @EnvironmentObject var m: ScannerModel

    var body: some View {
        Form {
            Section {
                Picker("Profile", selection: $m.profile) {
                    ForEach(Profile.allCases) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            } footer: {
                Text(m.profile == .document
                     ? "Letters, forms and receipts: crisp text, white paper, blank pages dropped."
                     : "Prints and photos: natural tones, nothing whitened or dropped. Glossy prints feed best in a carrier sheet.")
                    .foregroundStyle(.secondary)
            }

            Section("Scan") {
                Picker("Color", selection: $m.settings.colorMode) {
                    ForEach(ColorMode.allCases) { Text($0.title).tag($0) }
                }
                Picker("Resolution", selection: $m.settings.dpi) {
                    Text("150 dpi (fastest)").tag(150)
                    Text("200 dpi").tag(200)
                    Text("300 dpi (documents)").tag(300)
                    Text("600 dpi (photos, slow)").tag(600)
                }
                Picker("Sides", selection: $m.settings.duplex) {
                    Text("Both sides").tag(true)
                    Text("Front only").tag(false)
                }
                Picker("Paper size", selection: $m.settings.paper) {
                    ForEach(Paper.allCases) { Text($0.title).tag($0) }
                }
            }

            Section("Clean up") {
                Toggle("Crop to the sheet", isOn: $m.settings.crop)
                    .disabled(m.settings.paper != .auto)
                Toggle("Straighten pages", isOn: $m.settings.straighten)
                    .disabled(m.settings.paper != .auto || !m.settings.crop)
                    .help("Turns sheets that went in at an angle (up to 8°) back to straight")
                Toggle("Turn pages upright", isOn: $m.settings.autorotate)
                    .help("Reads the text direction and turns pages that were fed sideways or upside down")
                Toggle("Remove blank pages", isOn: $m.settings.removeBlank)
                Toggle("Photo tone curve", isOn: $m.settings.photoTone)
                    .help("Converts the scanner's linear values to normal display brightness. Best for photos; documents look crisper without it.")
                SliderRow(title: "Whiten paper", value: $m.settings.whiten, range: 0...30,
                          display: { $0 == 0 ? "Off" : "\($0)" })
                    .help("Turns off-white paper white and hides faint show-through from the other side")
                DisclosureGroup("Brightness and contrast") {
                    SliderRow(title: "Brightness", value: $m.settings.brightness, range: -127...127,
                              display: { "\($0)" })
                    SliderRow(title: "Contrast", value: $m.settings.contrast, range: -127...127,
                              display: { "\($0)" })
                }
            }

            Section("Save") {
                Picker("Format", selection: $m.settings.format) {
                    ForEach(OutputFormat.allCases) { Text($0.title).tag($0) }
                }
                Toggle("Make text searchable", isOn: $m.settings.ocr)
                    .disabled(m.settings.format != .pdf)
                    .help("Recognizes the text with macOS and adds it to the PDF invisibly, so it can be searched and copied")
                Toggle("Name files after their content", isOn: $m.settings.autoName)
                    .disabled(m.settings.format != .pdf || !m.settings.ocr || !DocumentNamer.available)
                    .help(DocumentNamer.available
                          ? "Names the PDF after its date, sender and kind, such as \u{201C}2026-11-14 PG&E Electric Bill\u{201D}, and records the sender and kind for Get Info and Spotlight. Uses Apple Intelligence on this Mac. When off, files are named \u{201C}Scan\u{201D} with the date and time."
                          : "Needs Apple Intelligence, which is turned off or not available on this Mac.")
                if m.settings.format.usesQuality {
                    SliderRow(title: "JPEG quality", value: $m.settings.quality, range: 40...100,
                              display: { "\($0)" })
                }
                LabeledContent("Folder") {
                    Button(m.folder.lastPathComponent) { m.chooseFolder() }
                        .help(m.folder.path)
                }
                Toggle("Open after scanning", isOn: $m.openAfter)
            }

            Section {
                Toggle("Scanner's Scan button starts a scan", isOn: $m.buttonEnabled)
                Button("Restore \(m.profile.title) Defaults") { m.resetProfile() }
            } header: {
                Text("Scanner")
            } footer: {
                Text("The button works while this app is open.")
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .disabled(m.isScanning)
    }
}

struct SliderRow: View {
    let title: String
    @Binding var value: Int
    let range: ClosedRange<Int>
    let display: (Int) -> String

    var body: some View {
        LabeledContent(title) {
            HStack {
                Slider(value: Binding(get: { Double(value) }, set: { value = Int($0.rounded()) }),
                       in: Double(range.lowerBound)...Double(range.upperBound))
                Text(display(value))
                    .monospacedDigit()
                    .frame(width: 34, alignment: .trailing)
                    .foregroundStyle(.secondary)
            }
        }
    }
}
