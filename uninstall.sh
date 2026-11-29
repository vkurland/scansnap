#!/bin/bash
# Remove what install.sh installed. Scans are kept.
#   ./uninstall.sh            remove the app, the scansnap command and the service
#   ./uninstall.sh --service  remove only the background service
set -uo pipefail
SUPPORT="$HOME/Library/Application Support/ScanSnap S1300"
LABEL="local.scansnap.s1300"
AGENT="$HOME/Library/LaunchAgents/$LABEL.plist"

launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null && echo "stopped the background service"
[ -f "$AGENT" ] && rm -f "$AGENT" && echo "removed $AGENT"
[ "${1:-}" = "--service" ] && exit 0

osascript -e 'tell application id "local.scansnap.S1300" to quit' >/dev/null 2>&1
for a in /Applications/ScanSnap.app "$HOME/Applications/ScanSnap.app"; do
    if [ -d "$a" ] && [ "$(defaults read "$a/Contents/Info" CFBundleIdentifier 2>/dev/null)" = local.scansnap.S1300 ]; then
        rm -rf "$a" && echo "removed $a"
    fi
done
for d in "$HOME/bin" "$HOME/.local/bin" /opt/homebrew/bin /usr/local/bin; do
    if [ -L "$d/scansnap" ] && [ "$(readlink "$d/scansnap")" = "$SUPPORT/scansnap" ]; then
        rm -f "$d/scansnap" && echo "removed $d/scansnap"
    fi
done
[ -d "$SUPPORT" ] && rm -rf "$SUPPORT" && echo "removed $SUPPORT"
echo "done (scans and ~/Library/Logs/scansnap.log were left in place)"
