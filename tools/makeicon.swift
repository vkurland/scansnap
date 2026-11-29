// Render the app icon: a scanner symbol on a rounded tile, 1024x1024 PNG.
//   swift tools/makeicon.swift out.png
import AppKit

let size = 1024.0
let out = CommandLine.arguments[1]
let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size), pixelsHigh: Int(size),
                           bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                           colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
NSGraphicsContext.saveGraphicsState()
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)

// macOS icon grid: 824 pt tile centred in 1024 with ~185 pt corner radius
let tile = NSRect(x: 100, y: 100, width: 824, height: 824)
let path = NSBezierPath(roundedRect: tile, xRadius: 185, yRadius: 185)
NSGradient(colors: [NSColor(calibratedRed: 0.16, green: 0.45, blue: 0.86, alpha: 1),
                    NSColor(calibratedRed: 0.05, green: 0.22, blue: 0.55, alpha: 1)])!
    .draw(in: path, angle: -90)

// a white sheet coming out of the scanner
let sheet = NSBezierPath(roundedRect: NSRect(x: 352, y: 470, width: 320, height: 330), xRadius: 18, yRadius: 18)
NSColor.white.setFill()
sheet.fill()
NSColor(calibratedWhite: 0.78, alpha: 1).setFill()
for i in 0..<4 {
    NSBezierPath(roundedRect: NSRect(x: 392, y: 720 - Double(i) * 52, width: i == 3 ? 150 : 240, height: 18),
                 xRadius: 9, yRadius: 9).fill()
}

if let sym = NSImage(systemSymbolName: "scanner.fill", accessibilityDescription: nil)?
    .withSymbolConfiguration(.init(pointSize: 420, weight: .regular)) {
    let tinted = NSImage(size: sym.size, flipped: false) { r in
        sym.draw(in: r)
        NSColor.white.set()
        r.fill(using: .sourceAtop)
        return true
    }
    let w = 560.0, h = w * sym.size.height / sym.size.width
    tinted.draw(in: NSRect(x: (size - w) / 2, y: 190, width: w, height: h))
}
NSGraphicsContext.restoreGraphicsState()
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: out))
