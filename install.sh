#!/bin/bash
# Install ScanSnap.app and the scansnap command for the current user.
#
#   ./install.sh            ScanSnap.app in /Applications and the `scansnap` command
#   ./install.sh --service  also a LaunchAgent that runs `scansnap serve` at login
#                           (Scan button and AirScan without opening the app)
#
# The command and firmware go to ~/Library/Application Support/ScanSnap S1300.
#
# Service settings (environment variables, only with --service):
#   SCAN_DIR=~/Documents/Scans   where Scan-button PDFs go
#   OPEN_AFTER=0                 1 = open each button scan in Preview
#   LOCAL_ONLY=0                 1 = only this Mac can scan (no network sharing)
#   EXTRA_ARGS="--dpi 300"       more options for `scansnap serve` (see scansnap --help)
set -euo pipefail

SERVICE=0
for a in "$@"; do
    case "$a" in
    --service) SERVICE=1 ;;
    -h | --help) sed -n '2,14p' "$0"; exit 0 ;;
    *) echo "unknown option $a"; exit 2 ;;
    esac
done

HERE="$(cd "$(dirname "$0")" && pwd)"
SUPPORT="$HOME/Library/Application Support/ScanSnap S1300"
LABEL="local.scansnap.s1300"
AGENT="$HOME/Library/LaunchAgents/$LABEL.plist"
LOG="$HOME/Library/Logs/scansnap.log"
SCAN_DIR="${SCAN_DIR:-$HOME/Documents/Scans}"
OPEN_AFTER="${OPEN_AFTER:-0}"
LOCAL_ONLY="${LOCAL_ONLY:-0}"
EXTRA_ARGS="${EXTRA_ARGS:-}"
FW=1300_0C26.nal

say() { printf '%s\n' "$*"; }

# --- find the pieces (dist folder or source tree) ---------------------------
BIN=""
for c in "$HERE/scansnap" "$HERE/build/scansnap"; do
    [ -x "$c" ] && { BIN="$c"; break; }
done
APPSRC=""
for c in "$HERE/ScanSnap.app" "$HERE/build/ScanSnap.app"; do
    [ -d "$c" ] && { APPSRC="$c"; break; }
done
[ -n "$BIN" ] || [ -n "$APPSRC" ] || { say "error: nothing to install (run 'make' first)"; exit 1; }

FWSRC=""
for c in "$HERE/$FW" "$HERE/firmware/$FW" "$SUPPORT/$FW" \
         "/Applications/ScanSnap/ScanSnap Manager.app/Contents/Resources/Firmware/$FW"; do
    [ -f "$c" ] && { FWSRC="$c"; break; }
done
if [ -z "$FWSRC" ]; then
    say "error: firmware $FW not found. Put it next to this script."
    say "It ships with Fujitsu's ScanSnap Manager (Contents/Resources/Firmware/$FW)."
    exit 1
fi

# the background service and the app can't both hold the scanner
launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true

# --- the app ----------------------------------------------------------------
if [ -n "$APPSRC" ]; then
    APPDIR=/Applications
    [ -w "$APPDIR" ] || { APPDIR="$HOME/Applications"; mkdir -p "$APPDIR"; }
    osascript -e 'tell application id "local.scansnap.S1300" to quit' >/dev/null 2>&1 || true
    rm -rf "$APPDIR/ScanSnap.app"
    ditto "$APPSRC" "$APPDIR/ScanSnap.app"
    [ -f "$APPDIR/ScanSnap.app/Contents/Resources/$FW" ] || cp "$FWSRC" "$APPDIR/ScanSnap.app/Contents/Resources/"
    # AirDrop and browsers mark copies as quarantined; the app is only ad-hoc signed
    xattr -dr com.apple.quarantine "$APPDIR/ScanSnap.app" 2>/dev/null || true
    say "installed $APPDIR/ScanSnap.app"
fi

# --- the command ------------------------------------------------------------
if [ -n "$BIN" ]; then
    mkdir -p "$SUPPORT"
    install -m 755 "$BIN" "$SUPPORT/scansnap"
    [ "$FWSRC" = "$SUPPORT/$FW" ] || install -m 644 "$FWSRC" "$SUPPORT/$FW"
    xattr -dr com.apple.quarantine "$SUPPORT" 2>/dev/null || true
    LINKED=""
    IFS=: read -ra PATHS <<< "$PATH"
    for d in "$HOME/bin" "$HOME/.local/bin" /opt/homebrew/bin /usr/local/bin; do
        for p in "${PATHS[@]}"; do
            if [ "$p" = "$d" ] && [ -d "$d" ] && [ -w "$d" ]; then
                ln -sf "$SUPPORT/scansnap" "$d/scansnap"
                LINKED="$d/scansnap"
                break 2
            fi
        done
    done
    if [ -n "$LINKED" ]; then
        say "installed the scansnap command: $LINKED"
    else
        say "installed $SUPPORT/scansnap; to run it as 'scansnap':"
        say "  sudo ln -sf \"$SUPPORT/scansnap\" /usr/local/bin/scansnap"
    fi
fi

# --- optional background service --------------------------------------------
if [ "$SERVICE" = 1 ]; then
    [ -n "$BIN" ] || { say "error: --service needs the scansnap command"; exit 1; }
    mkdir -p "$SCAN_DIR" "$(dirname "$AGENT")" "$(dirname "$LOG")"
    xml() { sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g' <<< "$1"; }
    {
        cat <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$(xml "$SUPPORT/scansnap")</string>
        <string>serve</string>
        <string>--dir</string>
        <string>$(xml "$SCAN_DIR")</string>
EOF
        [ "$OPEN_AFTER" = 1 ] && printf '        <string>--exec</string>\n        <string>open "$1"</string>\n'
        [ "$LOCAL_ONLY" = 1 ] && printf '        <string>--local-only</string>\n'
        for a in $EXTRA_ARGS; do printf '        <string>%s</string>\n' "$(xml "$a")"; done
        cat <<EOF
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>ProcessType</key>
    <string>Interactive</string>
    <key>StandardOutPath</key>
    <string>$(xml "$LOG")</string>
    <key>StandardErrorPath</key>
    <string>$(xml "$LOG")</string>
</dict>
</plist>
EOF
    } > "$AGENT"
    plutil -lint "$AGENT" >/dev/null
    launchctl bootstrap "gui/$(id -u)" "$AGENT"
    say "started the background service ($LABEL), log: $LOG"
    say "note: quit the service (./uninstall.sh --service) before using ScanSnap.app"
elif [ -f "$AGENT" ]; then
    rm -f "$AGENT"
    say "removed the old background service"
fi
say "done"
