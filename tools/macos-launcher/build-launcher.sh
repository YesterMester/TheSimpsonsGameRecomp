#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
SRC_APP="${MACOS_BASE_APP:-$REPO_DIR/The Simpsons Game.app}"
OUT_APP="${1:-$REPO_DIR/The Simpsons Game Launcher.app}"

if [[ ! -d "$SRC_APP" ]]; then
  echo "Building base game bundle first..."
  "$REPO_DIR/tools/build_macos_app.sh" "$SRC_APP"
fi

echo "Compiling native SwiftUI launcher (arm64)..."
rm -rf "$OUT_APP"
CONTENTS="$OUT_APP/Contents"
MACOS="$CONTENTS/MacOS"
FRAMEWORKS="$CONTENTS/Frameworks"
RESOURCES="$CONTENTS/Resources"
mkdir -p "$MACOS" "$FRAMEWORKS" "$RESOURCES"

swiftc -O -target arm64-apple-macosx14.0 \
  -framework AppKit -framework SwiftUI -framework UniformTypeIdentifiers \
  "$SCRIPT_DIR/LauncherMain.swift" \
  -o "$MACOS/TheSimpsonsGameLauncher"

cp -f "$SRC_APP/Contents/MacOS/simpsons" "$MACOS/simpsons"
cp -f "$SRC_APP/Contents/MacOS/extract-xiso" "$MACOS/extract-xiso"
cp -R "$SRC_APP/Contents/Frameworks/"* "$FRAMEWORKS/"
cp -R "$SRC_APP/Contents/Resources/"* "$RESOURCES/"
chmod +x "$MACOS/TheSimpsonsGameLauncher" "$MACOS/simpsons" "$MACOS/extract-xiso"

cat > "$CONTENTS/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleDisplayName</key>
  <string>The Simpsons Game Launcher</string>
  <key>CFBundleExecutable</key>
  <string>TheSimpsonsGameLauncher</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundleIdentifier</key>
  <string>com.simpsonsrecomp.macos.launcher</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>The Simpsons Game Launcher</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>1.0</string>
  <key>CFBundleVersion</key>
  <string>1</string>
  <key>LSMinimumSystemVersion</key>
  <string>14.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>CFBundleDocumentTypes</key>
  <array>
    <dict>
      <key>CFBundleTypeName</key>
      <string>Xbox 360 ISO Image</string>
      <key>CFBundleTypeExtensions</key>
      <array>
        <string>iso</string>
      </array>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
    </dict>
  </array>
</dict>
</plist>
EOF

codesign --force --deep --sign - "$OUT_APP"
echo "Built: $OUT_APP"
