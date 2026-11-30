# ScanSnap S1300 on macOS

A scanning app and command-line tool that talk to the Fujitsu ScanSnap S1300
directly over USB, without Fujitsu's software or a system driver.

Fujitsu stopped shipping macOS software for the S1300 long ago, and current
macOS has no driver for it. This project does not add one: macOS still does
not know the scanner, and only the programs here talk to it (no kernel
extension, no SANE install). They are:

- **ScanSnap.app**, a window for scanning documents and photos into searchable
  PDFs or image files. While it is open, the blue Scan button on the scanner
  starts a scan too.
- **`scansnap`**, a command-line tool for the same scans, plus a few diagnostic
  commands.
- An optional background service (`scansnap serve`) that handles the Scan
  button without the app and makes the scanner available to Image Capture,
  Preview and other Macs by presenting it as an AirScan network scanner.

The code that controls the scanner (firmware upload, calibration and the scan
protocol, in `src/s1300.c`) is called the driver below. It runs inside these
programs, the way a SANE backend runs inside a SANE frontend.

Text recognition and page orientation use macOS's Vision framework, and file
names come from Apple's on-device language model. Both run on the Mac; no page
or text is sent anywhere.

## What it does

- Scans every sheet in the feeder, both sides in one pass, into one PDF or
  into one JPEG, PNG or TIFF file per page.
- Makes PDFs searchable: the text of each page is recognized on the Mac and
  added invisibly, so Finder, Spotlight and Preview can search it and text can
  be copied.
- Names each PDF after its content, date first, such as
  `2026-11-14 PG&E Electric Bill.pdf`, and records the sender and kind of
  document for Get Info and Spotlight.
- Crops each page to the paper, straightens sheets that went in at an angle,
  turns sideways and upside-down pages upright, whitens off-white paper and
  drops blank pages.
- Has a photo profile: 600 dpi, front side only, and a tone curve that matches
  the original print.
- Adds pages to the file saved last, for documents longer than the feeder
  holds.
- Starts a scan from the blue Scan button on the scanner while the app is open.
- Lists the files saved in the session. Dragging one to a Finder folder moves
  it there; dragging it to another app, such as Mail, gives that app a copy.
- Optionally makes the scanner available to Image Capture, Preview and other
  Macs on the network as an AirScan scanner.

## Firmware

The scanner needs Fujitsu's firmware file `1300_0C26.nal` (64 KiB plus a
256-byte header) every time it powers on. It ships inside Fujitsu's ScanSnap
Manager and is not part of this repository. Put a copy in the `firmware/`
folder before building: the app carries it in
`ScanSnap.app/Contents/Resources`, so a Mac without ScanSnap Manager needs
nothing else.

The copy used here came from ScanSnap Manager 7.2 for Mac, at
`ScanSnap Manager.app/Contents/Resources/Firmware/1300_0C26.nal`. Its SHA-256
is `d693c9150fb00442d3f33f103ffb028410cd3cc53cf3d6df0817fb9d596b17f3`.

If you don't have ScanSnap Manager, the Internet Archive keeps Fujitsu's signed
installer for that series: the item
[mac-manager-v-72-l-50-ww](https://archive.org/details/mac-manager-v-72-l-50-ww)
("Fujistu Software Downloads: ScanSnap") contains `MacManagerV72L50WW.dmg`
(1.3 GB, MD5 `2814298d2e652fdee4bb80fb915c1f31`, SHA-1
`231b967f1c1e20e06f54ac27f71b4de57723dcf0`). The
[ScanSlap](https://github.com/jameswagar/ScanSlap) project pointed to it and
took the S300M firmware from it. That image has not been checked for
`1300_0C26.nal` here; compare the SHA-256 above after extracting it.

The file is Fujitsu's copyrighted work, so it is not committed (`.gitignore`
excludes `*.nal`). The zip from `make dist` and the built app contain it: keep
those private.

The command-line tool looks for the firmware in this order: `$SCANSNAP_FIRMWARE`,
next to the `scansnap` binary, `../firmware/` and `../Resources/` relative to it,
`~/Library/Application Support/ScanSnap S1300/`,
`/Library/Application Support/ScanSnap S1300/`, `/usr/local/share/scansnap/`,
`/opt/homebrew/share/scansnap/`, then ScanSnap Manager.

## Building and installing

You need the Xcode command line tools and Homebrew's `libusb` to build. libusb
is linked statically, so the results only depend on system frameworks and run
on a Mac without Homebrew. They are built for Apple silicon and macOS 26 or
later.

    brew install libusb
    cp /path/to/1300_0C26.nal firmware/
    make              # build/scansnap and build/ScanSnap.app
    make install      # ScanSnap.app to /Applications, scansnap onto your PATH

`make install` runs `install.sh`. It copies the app to `/Applications` (or
`~/Applications` if that is not writable), puts the `scansnap` command and the
firmware in `~/Library/Application Support/ScanSnap S1300/`, and links
`scansnap` into the first writable folder on your `PATH` (`~/bin`,
`~/.local/bin`, `/opt/homebrew/bin` or `/usr/local/bin`). `make uninstall`
removes all of it and leaves your scans alone.

### Installing on another Mac

    make dist

produces `dist/ScanSnap-S1300.zip` with the app, the command, the firmware, the
install scripts and this file. Copy it to the other Mac, unzip it, and run
`./install.sh` in the unzipped folder. The app and the command are only ad-hoc
signed, so macOS refuses to open copies that arrive by AirDrop or a browser;
`install.sh` clears that quarantine flag. If you drag the app into
Applications yourself instead, run
`xattr -dr com.apple.quarantine /Applications/ScanSnap.app` once.

## ScanSnap.app

Load the sheets face down, top edge first, and click Scan (or press ⌘R, or the
blue button on the scanner). Pages appear in the window as they come out of the
scanner, and the files are saved to the folder chosen in the sidebar,
`~/Documents/Scans` by default. The first time, macOS asks whether ScanSnap may
use that folder.

The sidebar has two profiles. Each remembers its own changes, and "Restore
Defaults" returns to these values:

| | Document | Photo |
|---|---|---|
| Resolution | 300 dpi | 600 dpi |
| Sides | both, blank pages removed | front only, nothing removed |
| Straighten pages | on | on |
| Turn pages upright | on | off |
| Whiten paper | 10 | off |
| Photo tone curve | off | on |
| Saved as | one PDF per batch, JPEG quality 80 | one JPEG per photo, quality 95 |
| Searchable text | on | off (applies to PDF only) |
| Name files after their content | on | off (applies to searchable PDF only) |
| File names | `2026-11-14 PG&E Electric Bill.pdf` | `Photo 2026-11-28 at 20.16.30-001.jpg` |

Other settings: colour, gray or black & white; a fixed paper size instead of
detection (this turns cropping and straightening off); brightness and contrast;
PNG or TIFF output; opening the result after scanning; and whether the hardware
button starts a scan.

**Searchable PDFs.** With "Make text searchable" on, Vision recognizes the
text of each page while the next sheet is scanning, and every word is written
invisibly at its place on the page. The PDF can then be searched in Finder and
Preview, and text can be selected and copied. The page images are stored as
the original JPEG data. Recognition takes about 0.3 s per page, except the
very first time on a Mac, when macOS prepares its text model (about 25 s); the
app does that in the background when it starts. The `scansnap` command and the
background service make searchable PDFs the same way.

**File names from the content.** With "Name files after their content" on,
the recognized text of the first pages goes to Apple's on-device language
model (Foundation Models, part of Apple Intelligence), which says who the
document is from, what kind of document it is and which date it carries.
The PDF is named from that, date first so that a folder sorted by name is
sorted by date: `2026-11-14 PG&E Electric Bill.pdf`,
`2026-10-06 San Jose Ear & Sinus Hearing Test.pdf`. The date is the
document's own (the statement, letter or test date, not a birth or due date)
and is used only if it really appears in the text; a document without a date
gets the scan date. A sender that does not appear in the text is left out,
because the small model sometimes makes one up. A name that is taken gets
" 2", " 3" and so on. Naming takes about a second. The sender, the kind and
the date also go into the PDF's Author, Subject and Keywords, so Finder's Get
Info shows them and Spotlight finds the file by them, wherever the file is
copied. It needs searchable text and Apple Intelligence turned on; without
them, or for pages with too little text, the file keeps the
`Scan <date> at <time>.pdf` name. Nothing leaves the Mac. Pages added later
with "Add More Pages" keep the name.

**Adding pages.** The feeder holds about 10 sheets. After a scan is saved, the
message bar offers "Add More Pages". Click it, load the next sheets and scan
again (from the window or the scanner's button): the pages go into the same
file, which is rewritten with all of them. PDFs are written to a `.partial`
file first and renamed when complete.

**Files saved this session.** The strip at the bottom of the window lists
each file saved since the app started. Double-click opens it. Drag a file to a
Finder folder or the Desktop to move it out of the save folder; drag it to
another app, such as Mail or Messages, and the app gets a copy while the file
stays where it was saved. ⌘-click selects several files to drag together.
"Clear" empties the list and leaves the files on disk. A file that was moved
can no longer get pages from "Add More Pages".

Quitting during a scan stops after the current sheet and saves what was
scanned. The app and the background service cannot hold the scanner at the
same time.

## Command line

    scansnap status                     model, power source, sensors
    scansnap scan -o letter.pdf         every sheet in the feeder into one PDF
    scansnap scan -m gray -r 200 -s     gray, 200 dpi, front side only
    scansnap scan --photo               photos at 600 dpi into "Photo <date>-001.jpg", ...
    scansnap scan -o page.png           one PNG per page: page-001.png, page-002.png, ...
    scansnap watch                      wait for the Scan button, save each batch to --dir
    scansnap sensors                    print sensor changes as they happen
    scansnap --help                     all options

Without `-o`, scans go to `~/Documents/Scans`. PDFs get a searchable text
layer, pages are turned upright and the PDF is named after its content (as in
the app) unless `--no-ocr`, `--no-rotate` or `--no-auto-name` is given (or
`--photo`, which turns off the first two and makes JPEGs). A name given with
`-o` is always kept. `watch` and the background service name their PDFs the
same way, and `--exec` gets the final name.

| option | meaning |
|---|---|
| `-r`, `--dpi N` | 50 to 600, default 300 |
| `-m`, `--mode` | `color`, `gray` or `bw` |
| `-s`, `--simplex` | front side only |
| `-P`, `--photo` | photo preset: colour, 600 dpi, front only, photo tone curve, no whitening, no blank-page removal, no text recognition or rotation, JPEG quality 95, one file per photo. Options given with it override the preset |
| `--tone` | `document` (as scanned) or `photo` (sRGB curve) |
| `-p`, `--paper` | `auto` (default) or `letter`, `legal`, `a4`, `a5`, `a6`, `b5`, `card`, or `WxH` in mm. A fixed size turns off cropping |
| `--keep-blank` | keep blank pages |
| `--no-crop` | keep the full 8.64 in width and the gray margins |
| `--no-deskew` | do not straighten sheets that went in at an angle |
| `--no-rotate` | do not turn sideways or upside-down pages upright |
| `--no-ocr` | PDFs without a searchable text layer (and so without content names) |
| `--no-auto-name` | name PDFs `Scan <date> at <time>.pdf` instead of after their content |
| `--whiten N` | paper whitening, 0 to 30, default 10. It also removes faint show-through from the other side |
| `-q N` | JPEG quality, default 80 |
| `--brightness N`, `--contrast N` | -127 to 127, applied in the scanner |
| `--threshold N` | black & white threshold, default 120 |

## Optional background service

    make install-service      # or ./install.sh --service

installs the LaunchAgent `local.scansnap.s1300`, which runs `scansnap serve` at
login (log: `~/Library/Logs/scansnap.log`). The service:

- saves a PDF to `~/Documents/Scans` when the Scan button is pressed, without
  the app running;
- serves eSCL (the protocol behind AirScan) on TCP port 52130 and advertises
  `_uscan._tcp` with Bonjour while the scanner is connected. Image Capture,
  Preview ("File > Import from Scanner") and "System Settings > Printers &
  Scanners" then list it as "ScanSnap S1300 @ <computer name>", on this Mac and
  on other Macs on the network. Image Capture's "Photo" kind gets photo
  processing; other scans get straightening, rotation and, for PDF requests,
  a searchable text layer.

While it runs, `scansnap scan` and `scansnap status` go through it, because it
holds the USB connection. Settings for `install.sh --service` are environment
variables: `SCAN_DIR`, `OPEN_AFTER=1`, `LOCAL_ONLY=1` (no network access) and
`EXTRA_ARGS` (more `scansnap serve` options). `./uninstall.sh --service`
removes only the service.

The network service has no authentication: anyone on the local network can
start a scan of whatever is in the feeder and receive the images. Use
`LOCAL_ONLY=1` if that matters.

## What the scanner can do

The S1300 is a sheet-fed duplex scanner built around an Epson engine. The
driver found the following by talking to it.

| | |
|---|---|
| USB | 04c5:11ed, USB 2.0, one vendor-specific interface, bulk endpoints 0x02 (out) and 0x81 (in) |
| Firmware | lives in RAM and has to be uploaded at every power-on (see "Firmware" above) |
| Sides | both sides in a single pass, so duplex costs no time |
| Resolutions | 150, 200, 300 and 600 dpi in hardware; anything from 50 to 600 is scaled from the next higher one |
| Colour | the hardware always scans 24-bit colour; gray and black & white are made in software |
| Scan width | 8.64 in (2592 pixels at 300 dpi), sheets are centred |
| Sheet length | detected per sheet, up to about 17.7 in in one pass |
| Feeder | about 10 sheets |
| Sensors | paper in the feeder, paper at the feed rollers, ADF top section open, Scan button, power saving |
| Power | AC adapter or USB bus power. The firmware reports which, and the driver uses the matching timing tables |
| Tone | a 12-bit lookup table in the scanner, used for brightness, contrast and the photo curve |

Measured on AC power with a Letter sheet: about 1.4 s of calibration at the
start of a batch, then about 10 s per sheet at 300 dpi with both sides, and
39 s per sheet at 600 dpi. A program that stays open (the app, `watch`, the
service) re-sends the first calibration on later batches instead of measuring
again, until the scanner is switched off.

A few behaviours worth knowing:

- Until the firmware is uploaded the scanner identifies itself as
  "EPSON SCANNER 1.00". After the upload it reports
  "FUJITSU ScanSnap S1300 0C26".
- The Scan button is momentary. It reads as pressed for less than 100 ms, so the
  software polls it about 12 times a second.
- The scanner drops into power saving after 25 to 60 s without activity. A
  feed command alone does not wake it: the feed then takes more than 10 s and
  fails. Fujitsu's driver turns the lamp on and sends four one-byte settings
  (`b2 01`, `b3 03`, `b4 88`, `b0 00`) plus a query (`b5`) before feeding, and
  on the S1300 that wakes it. The driver does the same, and a sheet left in a
  sleeping scanner now feeds in under a second. What the individual settings
  mean is not known; the values are Fujitsu's.
- The first feed attempt sometimes answers "no paper" while still moving the
  sheet, so the driver retries up to five times like the vendor driver does.
  At the end of a batch it sends an eject command, as the vendor driver does.
- Where there is no paper the scanner sees a mid-gray background (around 178
  behind the front sensor and 145 behind the back on a 0..255 scale). The driver
  crops each page to whatever differs from that gray, which works for white
  paper and for dark photos alike.
- The back sensor sees the sheet about half an inch before the front sensor.
  The back side also arrives mirrored. The driver corrects both.
- The values the scanner returns are linear in light, with black lifted to
  about 15 by the offset calibration. Text looks crisp that way, but photos
  come out too dark, so photo mode loads the sRGB curve into the scanner's
  12-bit tone table. Compared against the original print, the sRGB rendering
  matched; the raw values, a gentler curve and Fujitsu's own S1300 colour
  profile did not. The same finding was made independently on the fi-70F,
  where Fujitsu's driver was seen loading a gamma curve and SANE a straight
  line (see Credits).
- Sheets that go in at an angle are straightened. The driver fits a line to
  each edge of the sheet against the gray background, takes the median angle,
  and rotates by it when it is between 0.15 and 8 degrees. The back side
  measures the opposite angle of the front because it arrives mirrored.
- Pages fed upside down or sideways are turned upright. Vision's accurate text
  recognizer reads text in any of the four orientations and reports character
  positions in the image as given, so the direction from the first to the last
  character of each line shows how the page is turned. The driver rotates when
  at least 30 characters were read and 70% of them agree. Lines in Arabic,
  Hebrew, Chinese and Japanese are not counted, because their character order
  or vertical setting says nothing about orientation. Vision's fast recognizer
  is not used for this: it reads upside-down Latin text as plausible-looking
  letters, so its scores for upright and inverted pages are too close.
- Command `0x24` returns a 256-byte block that ends in the firmware version
  ("0C26"). Fujitsu's driver reads it when it connects; its other contents are
  not decoded.

## How it fits together

| file | role |
|---|---|
| `src/s1300.c` | USB protocol: firmware upload, calibration, feeding, reading both sides |
| `src/s1300_tables.h` | per-resolution command tables |
| `src/imgproc.c` | crop, whitening, tone curve, blank detection, gray and black & white conversion |
| `src/output.c` | JPEG/PNG/TIFF through ImageIO |
| `src/ocr.m` | text recognition, page orientation and searchable PDFs (Vision, Core Graphics), used by the command, the service and the app |
| `src/namer.swift` | file name, sender, kind and date from the text (Foundation Models, NaturalLanguage, NSDataDetector), used by the app and, through `doc_describe()`, by the command and the service |
| `src/batch.c`, `src/main.c` | the `scansnap` command |
| `src/serve.c`, `src/escl_client.c` | the background service and the CLI's way of scanning through it |
| `app/` | ScanSnap.app (SwiftUI); `ScannerEngine.swift` owns the scanner on its own thread |
| `tools/ictest.swift` | scans through macOS's ImageCaptureCore, the path Image Capture uses (`make build/ictest`) |
| `tools/makeicon.swift`, `tools/iconset.sh` | draw the app icon |

The scanner protocol is a set of ESC-prefixed commands over the bulk
endpoints, each answered with 0x06 (ACK) or 0x15 (NAK). At the start of a batch
the driver finds the analog offset with the lamp off and the gain with the lamp
on, then tunes a gain value for every sensor pixel so the white reference reads
evenly across the width. It then sends the tone table and the scan window and
reads the sheet in blocks. Each block carries both sides interleaved in
blue, red, green planes. After each block the scanner reports how many lines
the sheet really has, which is how the end of the sheet is found.

Diagnostics that are not in `--help`: `scansnap calibrate [-r dpi]` runs the
calibration without paper, and `scansnap process IN OUT` runs the page cleanup
on an existing image (with `-v` it logs the skew angle and the orientation
vote; with a `.pdf` output it also runs text recognition). For the app, `SCANSNAP_LOG=2` (or 3, 4) sends the driver
log to its standard error, and `SCANSNAP_SNAPSHOT=/path/prefix` makes it save
pictures of its own window every 3 s; start it with
`open --env SCANSNAP_LOG=2 --stderr /tmp/scansnap.log build/ScanSnap.app`.

## Limitations

- Pages without enough readable text (photos, forms with little print, pages
  only in Chinese, Japanese, Arabic or Hebrew) are not turned automatically.
- The app does not yet let you rotate, reorder or delete pages before saving.
- File names for documents in other languages sometimes come out in English
  ("Elektro Müller Order Cancellation"), and dates written with month names
  in languages other than English ("15 octobre 2026") are not found, so such
  files get the scan date.
- Only AC power has been tested. The USB bus power tables come from the SANE
  project and are untested here.

## Credits and license

The driver, the app, the tools and this README were written by Claude (Claude
Opus 5.5, an AI model made by Anthropic) working in Claude Code, with the
scanner connected to the Mac. The scanner's owner loaded the paper, pressed
the Scan button and compared the scans against the originals; every hardware
behaviour described above was observed in those sessions.

The command set, the calibration method and the per-resolution tables come
from the [SANE project](http://www.sane-project.org/)'s `epjitsu` backend
([backend/epjitsu.c](https://gitlab.com/sane-project/backends/-/blob/master/backend/epjitsu.c)
in [sane-project/backends](https://gitlab.com/sane-project/backends)) by
m. allan noah and contributors, which worked them out from USB traces of the
vendor driver. This code is therefore under the GNU General Public License,
version 2 or later. The structure of the eSCL capabilities document follows the
[AirSane](https://github.com/SimulPiscator/AirSane) project, which is known to
work with Apple's AirScan client.

Other projects this one learned from, without using their code:

- [bchallenor/epjitsu-analyzer-logs](https://github.com/bchallenor/epjitsu-analyzer-logs):
  decoded USB captures of Fujitsu's Windows driver with an S1300i. They show
  the wake-up sequence before feeding, the eject at the end of a batch and the
  `0x24` read.
- [Devin-Cooper/sane-fi70f](https://github.com/Devin-Cooper/sane-fi70f): a
  comparison of SANE and the Windows driver on the fi-70F that traced the tone
  difference to the scanner's tone table.
- [mikeyoon/MyScan](https://github.com/mikeyoon/MyScan): a Windows app for the
  S1300i that re-uses calibration between batches and straightens pages.
- [jameswagar/ScanSlap](https://github.com/jameswagar/ScanSlap): a macOS app for
  the S300M that makes searchable PDFs with Apple's Vision framework, and the
  pointer to the Internet Archive copy of ScanSnap Manager.
