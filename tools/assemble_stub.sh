#!/bin/bash
# Assembla il bundle .vst3 del wrapper "stub" (passo 4).
#
# Uso:  tools/assemble_stub.sh bridge.meta "/percorso/Nome.vst3"
#
# Esempio:
#   build/bridge-helper meta "MODO BASS.vst3" > bridge.meta
#   tools/assemble_stub.sh bridge.meta "$HOME/Library/Audio/Plug-Ins/VST3/MODO BASS Bridge Stub.vst3"
set -euo pipefail

META="${1:?manca bridge.meta}"
OUT="${2:?manca il percorso di uscita .vst3}"
BIN="build/bridge-wrapper.so"

[ -f "$BIN" ]  || { echo "manca $BIN: compila prima (cmake --build build)"; exit 1; }
[ -f "$META" ] || { echo "manca $META"; exit 1; }

NAME="$(basename "$OUT" .vst3)"
ID="$(printf '%s' "$NAME" | tr -c 'A-Za-z0-9' '-')"

rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS" "$OUT/Contents/Resources"
cp "$BIN"  "$OUT/Contents/MacOS/$NAME"
cp "$META" "$OUT/Contents/Resources/bridge.meta"
printf 'BNDL????' > "$OUT/Contents/PkgInfo"

cat > "$OUT/Contents/Info.plist" << PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>$NAME</string>
  <key>CFBundleIdentifier</key><string>com.vst3bridge.stub.$ID</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>$NAME</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>0.1</string>
  <key>CFBundleSignature</key><string>????</string>
  <key>CFBundleVersion</key><string>0.1</string>
  <key>CSResourcesFileMapped</key><true/>
</dict>
</plist>
PLIST

# firma ad-hoc: su Apple Silicon il codice arm64 deve essere firmato
codesign --force --sign - "$OUT"
echo "creato: $OUT"
file "$OUT/Contents/MacOS/$NAME"
