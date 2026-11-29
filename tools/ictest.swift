// Drive a scan through macOS's own scanner stack (ImageCaptureCore), the
// same path Image Capture and Preview use, to check the eSCL service end to end.
//
//   ictest list                      list scanners macOS can see
//   ictest scan OUTDIR [dpi] [duplex] scan the feeder through "ScanSnap S1300 @ ..."
import Foundation
import ImageCaptureCore

final class Tester: NSObject, ICDeviceBrowserDelegate, ICScannerDeviceDelegate {
    let browser = ICDeviceBrowser()
    let mode: String
    let outDir: URL?
    let dpi: Int
    let duplex: Bool
    var scanner: ICScannerDevice?
    var files: [URL] = []

    init(mode: String, outDir: URL?, dpi: Int, duplex: Bool) {
        self.mode = mode; self.outDir = outDir; self.dpi = dpi; self.duplex = duplex
        super.init()
        browser.delegate = self
        let mask = ICDeviceTypeMask.scanner.rawValue | ICDeviceLocationTypeMask.local.rawValue
            | ICDeviceLocationTypeMask.shared.rawValue | ICDeviceLocationTypeMask.bonjour.rawValue
        browser.browsedDeviceTypeMask = ICDeviceTypeMask(rawValue: mask)!
        browser.start()
    }

    func log(_ s: String) { print(s); fflush(stdout) }

    func deviceBrowser(_ browser: ICDeviceBrowser, didAdd device: ICDevice, moreComing: Bool) {
        log("found: \(device.name ?? "?") [\(device.transportType ?? "?")]")
        guard mode == "scan", scanner == nil, let s = device as? ICScannerDevice,
              (s.name ?? "").contains("ScanSnap") else { return }
        scanner = s
        s.delegate = self
        log("opening session")
        s.requestOpenSession()
    }
    func deviceBrowser(_ browser: ICDeviceBrowser, didRemove device: ICDevice, moreGoing: Bool) {}
    func didRemove(_ device: ICDevice) { log("device removed") }

    func device(_ device: ICDevice, didOpenSessionWithError error: Error?) {
        if let error { log("open session failed: \(error)"); exit(1) }
        let s = device as! ICScannerDevice
        log("session open; units: \(s.availableFunctionalUnitTypes.map { $0.intValue })")
        // the scanner selects a default unit on its own once its
        // capabilities are loaded; only ask for the feeder if that hasn't
        // happened after a moment
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            if !self.configured {
                self.log("units now: \(s.availableFunctionalUnitTypes.map { $0.intValue }), selected: \(String(describing: s.selectedFunctionalUnit))")
                s.requestSelect(.documentFeeder)
            }
        }
    }
    var configured = false
    func device(_ device: ICDevice, didCloseSessionWithError error: Error?) { log("session closed") }

    func scannerDevice(_ scanner: ICScannerDevice, didSelect functionalUnit: ICScannerFunctionalUnit, error: Error?) {
        if let error { log("select failed: \(error)"); exit(1) }
        guard let fu = functionalUnit as? ICScannerFunctionalUnitDocumentFeeder else {
            log("selected unit is not a feeder: \(functionalUnit), asking for feeder")
            scanner.requestSelect(.documentFeeder); return
        }
        if configured { return }
        configured = true
        log("feeder: resolutions \(Array(fu.supportedResolutions)), duplex \(fu.supportsDuplexScanning), docLoaded \(fu.documentLoaded)")
        fu.resolution = dpi
        let kind = ProcessInfo.processInfo.environment["IC_MODE"] ?? "color"
        fu.pixelDataType = kind == "bw" ? .BW : kind == "gray" ? .gray : .RGB
        fu.bitDepth = kind == "bw" ? .depth1Bit : .depth8Bits
        log("pixel types supported: \(Array(fu.supportedBitDepths)) mode \(kind)")
        if fu.supportsDuplexScanning { fu.duplexScanningEnabled = duplex }
        scanner.transferMode = .fileBased
        scanner.downloadsDirectory = outDir!
        scanner.documentName = "ictest"
        scanner.documentUTI = "public.jpeg"
        log("requesting scan (\(dpi) dpi, duplex \(duplex))")
        scanner.requestScan()
    }
    func scannerDevice(_ scanner: ICScannerDevice, didScanTo url: URL) {
        files.append(url); log("received \(url.lastPathComponent)")
    }
    func scannerDevice(_ scanner: ICScannerDevice, didCompleteScanWithError error: Error?) {
        if let error { log("scan failed: \(error)") } else { log("scan complete: \(files.count) file(s)") }
        scanner.requestCloseSession()
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { exit(error == nil ? 0 : 1) }
    }
    func device(_ device: ICDevice, didEncounterError error: Error?) { log("device error: \(String(describing: error))") }
    func scannerDeviceDidBecomeAvailable(_ scanner: ICScannerDevice) {}
}

let args = CommandLine.arguments
let mode = args.count > 1 ? args[1] : "list"
let out = args.count > 2 ? URL(fileURLWithPath: args[2]) : nil
let tester = Tester(mode: mode, outDir: out, dpi: args.count > 3 ? Int(args[3])! : 300,
                    duplex: args.count > 4 ? args[4] == "duplex" : true)
DispatchQueue.main.asyncAfter(deadline: .now() + (mode == "list" ? 6 : 180)) {
    print(mode == "list" ? "done" : "timed out"); exit(mode == "list" ? 0 : 2)
}
RunLoop.main.run()
