#!/bin/bash
# iconset.sh icon1024.png out.icns : build a macOS .icns from one 1024 px PNG
set -euo pipefail
src="$1"
out="$2"
set_dir="${out%.icns}.iconset"
rm -rf "$set_dir"
mkdir -p "$set_dir"
for s in 16 32 128 256 512; do
    d=$((s * 2))
    sips -z "$s" "$s" "$src" --out "$set_dir/icon_${s}x${s}.png" >/dev/null
    sips -z "$d" "$d" "$src" --out "$set_dir/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$set_dir" -o "$out"
rm -rf "$set_dir"
