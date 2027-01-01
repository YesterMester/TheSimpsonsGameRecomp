#!/usr/bin/env bash
set -euo pipefail

# Builds a standalone macOS Apple Silicon application bundle: "The Simpsons Game.app"
# - Bundles simpsons, librexruntimerd.dylib, extract-xiso, MoltenVK/Vulkan (if available),
#   a native pink-donut AppIcon.icns, and default simpsons.toml.
# - On launch, if game_data/default.xex is missing, prompts with a native macOS file picker
#   to select the Xbox 360 ISO, extracts it with extract-xiso, and boots straight into the game.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_DIR="${BUILD_DIR:-$REPO_DIR/simpsons/out/build/mac-arm64-relwithdebinfo}"
SDK_OUT_DIR="${SDK_OUT_DIR:-$REPO_DIR/tools/rexglue-sdk/out/mac-arm64}"
EXTRACT_XISO="${EXTRACT_XISO:-$REPO_DIR/tools/extract-xiso/build/extract-xiso}"
OUT_APP="${1:-$REPO_DIR/The Simpsons Game.app}"

SIMPSONS_BIN="$BUILD_DIR/simpsons"
RUNTIME_DYLIB="$SDK_OUT_DIR/librexruntimerd.dylib"
DEFAULT_TOML="$REPO_DIR/simpsons.toml"

if [[ ! -x "$SIMPSONS_BIN" ]]; then
  echo "Error: $SIMPSONS_BIN not found. Build simpsons first:"
  echo "  cd simpsons && cmake --build --preset mac-arm64-relwithdebinfo --target simpsons -j 6"
  exit 1
fi
if [[ ! -f "$RUNTIME_DYLIB" ]]; then
  echo "Error: $RUNTIME_DYLIB not found."
  exit 1
fi
if [[ ! -x "$EXTRACT_XISO" ]]; then
  echo "Building extract-xiso..."
  cmake -S "$REPO_DIR/tools/extract-xiso" -B "$REPO_DIR/tools/extract-xiso/build" -G Ninja \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0
  cmake --build "$REPO_DIR/tools/extract-xiso/build"
fi

echo "Creating bundle: $OUT_APP"
rm -rf "$OUT_APP"
CONTENTS="$OUT_APP/Contents"
MACOS_DIR="$CONTENTS/MacOS"
FRAMEWORKS_DIR="$CONTENTS/Frameworks"
RESOURCES_DIR="$CONTENTS/Resources"
ICD_DIR="$RESOURCES_DIR/vulkan/icd.d"

mkdir -p "$MACOS_DIR" "$FRAMEWORKS_DIR" "$RESOURCES_DIR" "$ICD_DIR"

# 1. Copy binaries and all SDK runtime dylibs (librexruntimerd.dylib, libTracyClientrd.dylib, etc.)
cp -f "$SIMPSONS_BIN" "$MACOS_DIR/simpsons"
cp -f "$EXTRACT_XISO" "$MACOS_DIR/extract-xiso"
for dylib in "$SDK_OUT_DIR"/*.dylib; do
  [[ -f "$dylib" ]] && cp -L "$dylib" "$FRAMEWORKS_DIR/"
done
chmod +x "$MACOS_DIR/simpsons" "$MACOS_DIR/extract-xiso"

# Update rpath on bundled simpsons binary so it finds Frameworks/librexruntimerd.dylib
install_name_tool -add_rpath "@executable_path/../Frameworks" "$MACOS_DIR/simpsons" 2>/dev/null || true

# Release builds provide a loader compiled for the app's deployment target.
if [[ -n "${MACOS_VULKAN_LOADER:-}" ]]; then
  cp -L "$MACOS_VULKAN_LOADER" "$FRAMEWORKS_DIR/libvulkan.1.dylib"
else
  for lib in \
    "/opt/homebrew/lib/libvulkan.1.dylib" \
    "/usr/local/lib/libvulkan.1.dylib"; do
    if [[ -f "$lib" ]]; then
      cp -L "$lib" "$FRAMEWORKS_DIR/libvulkan.1.dylib"
      break
    fi
  done
fi
for mvk in \
  "/opt/homebrew/lib/libMoltenVK.dylib" \
  "/usr/local/lib/libMoltenVK.dylib"; do
  if [[ -f "$mvk" ]]; then
    cp -L "$mvk" "$FRAMEWORKS_DIR/libMoltenVK.dylib"
    cat > "$ICD_DIR/MoltenVK_icd.json" <<'EOF'
{
    "file_format_version" : "1.0.0",
    "ICD": {
        "library_path": "../../../Frameworks/libMoltenVK.dylib",
        "api_version" : "1.2.0",
        "is_portability_driver" : true
    }
}
EOF
    break
  fi
done

# 2. Copy default config template
if [[ -f "$DEFAULT_TOML" ]]; then
  cp -f "$DEFAULT_TOML" "$RESOURCES_DIR/simpsons.toml"
fi

# 3. Generate native macOS pink-donut AppIcon.icns using Swift + iconutil
TMP_ICONSET="$(mktemp -d)/AppIcon.iconset"
mkdir -p "$TMP_ICONSET"
swift - "$TMP_ICONSET/icon_1024x1024.png" <<'SWIFT'
import AppKit
import CoreGraphics

let outPath = CommandLine.arguments[1]
let size = 1024
let cs = CGColorSpaceCreateDeviceRGB()
guard let ctx = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8,
                          bytesPerRow: size * 4, space: cs,
                          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else {
  exit(1)
}
let s = CGFloat(size)

// Rounded squircle blue sky background
let bgRect = CGRect(x: 48, y: 48, width: s - 96, height: s - 96)
let bgPath = CGPath(roundedRect: bgRect, cornerWidth: 210, cornerHeight: 210, transform: nil)
ctx.saveGState()
ctx.addPath(bgPath)
ctx.clip()
let grad = CGGradient(colorsSpace: cs,
                      colors: [CGColor(red: 0.24, green: 0.67, blue: 0.96, alpha: 1),
                               CGColor(red: 0.48, green: 0.83, blue: 0.99, alpha: 1)] as CFArray,
                      locations: [0.0, 1.0])!
ctx.drawLinearGradient(grad, start: CGPoint(x: 0, y: 0), end: CGPoint(x: 0, y: s), options: [])
ctx.restoreGState()

// Soft shadow under donut
ctx.setFillColor(CGColor(red: 0.08, green: 0.22, blue: 0.38, alpha: 0.28))
ctx.fillEllipse(in: CGRect(x: 170, y: 145, width: 684, height: 684))

// Donut dough (golden tan)
let center = CGPoint(x: s / 2, y: s / 2 + 12)
let outerR: CGFloat = 345
let innerR: CGFloat = 115
ctx.setFillColor(CGColor(red: 0.91, green: 0.72, blue: 0.41, alpha: 1))
ctx.addArc(center: center, radius: outerR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
ctx.fillPath()
ctx.setStrokeColor(CGColor(red: 0.12, green: 0.08, blue: 0.05, alpha: 1))
ctx.setLineWidth(20)
ctx.addArc(center: center, radius: outerR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
ctx.strokePath()

// Pink frosting with scalloped edge
let frostingPath = CGMutablePath()
let lobes = 14
for i in 0..<(lobes * 8) {
  let t = CGFloat(i) / CGFloat(lobes * 8) * .pi * 2
  let r = outerR - 34 + 18 * sin(t * CGFloat(lobes))
  let pt = CGPoint(x: center.x + cos(t) * r, y: center.y + sin(t) * r)
  if i == 0 { frostingPath.move(to: pt) } else { frostingPath.addLine(to: pt) }
}
frostingPath.closeSubpath()
ctx.addPath(frostingPath)
ctx.setFillColor(CGColor(red: 0.96, green: 0.44, blue: 0.67, alpha: 1))
ctx.fillPath()
ctx.addPath(frostingPath)
ctx.setStrokeColor(CGColor(red: 0.12, green: 0.08, blue: 0.05, alpha: 1))
ctx.setLineWidth(14)
ctx.strokePath()

// Glossy highlight arc on frosting
ctx.setStrokeColor(CGColor(red: 1, green: 0.76, blue: 0.87, alpha: 0.75))
ctx.setLineWidth(26)
ctx.setLineCap(.round)
ctx.addArc(center: center, radius: 225, startAngle: 1.9, endAngle: 2.85, clockwise: false)
ctx.strokePath()

// Colorful sprinkles
let sprinkles: [(CGFloat, CGFloat, CGFloat, CGColor)] = [
  (320, 670, 0.4,  CGColor(red: 1.0, green: 0.90, blue: 0.18, alpha: 1)),
  (450, 755, -0.5, CGColor(red: 0.25, green: 0.82, blue: 0.42, alpha: 1)),
  (610, 740, 0.7,  CGColor(red: 0.22, green: 0.68, blue: 1.0, alpha: 1)),
  (720, 630, -0.3, CGColor(red: 1.0, green: 0.97, blue: 0.92, alpha: 1)),
  (735, 470, 0.9,  CGColor(red: 1.0, green: 0.86, blue: 0.16, alpha: 1)),
  (650, 325, -0.6, CGColor(red: 0.25, green: 0.82, blue: 0.42, alpha: 1)),
  (495, 290, 0.2,  CGColor(red: 1.0, green: 0.97, blue: 0.92, alpha: 1)),
  (345, 345, -0.8, CGColor(red: 0.22, green: 0.68, blue: 1.0, alpha: 1)),
  (285, 495, 0.5,  CGColor(red: 1.0, green: 0.35, blue: 0.22, alpha: 1)),
  (560, 695, -0.2, CGColor(red: 1.0, green: 0.35, blue: 0.22, alpha: 1)),
  (375, 580, 1.1,  CGColor(red: 1.0, green: 0.97, blue: 0.92, alpha: 1)),
  (675, 540, -1.0, CGColor(red: 1.0, green: 0.35, blue: 0.22, alpha: 1)),
]
for (x, y, ang, col) in sprinkles {
  ctx.saveGState()
  ctx.translateBy(x: x, y: y)
  ctx.rotate(by: ang)
  let rect = CGRect(x: -28, y: -11, width: 56, height: 22)
  let p = CGPath(roundedRect: rect, cornerWidth: 11, cornerHeight: 11, transform: nil)
  ctx.addPath(p)
  ctx.setFillColor(col)
  ctx.fillPath()
  ctx.addPath(p)
  ctx.setStrokeColor(CGColor(red: 0.12, green: 0.08, blue: 0.05, alpha: 1))
  ctx.setLineWidth(6)
  ctx.strokePath()
  ctx.restoreGState()
}

// Cut out donut hole (fill with sky blue + outline)
ctx.setFillColor(CGColor(red: 0.35, green: 0.74, blue: 0.97, alpha: 1))
ctx.addArc(center: center, radius: innerR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
ctx.fillPath()
ctx.setStrokeColor(CGColor(red: 0.12, green: 0.08, blue: 0.05, alpha: 1))
ctx.setLineWidth(18)
ctx.addArc(center: center, radius: innerR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
ctx.strokePath()

guard let cgImg = ctx.makeImage() else { exit(1) }
let rep = NSBitmapImageRep(cgImage: cgImg)
guard let png = rep.representation(using: .png, properties: [:]) else { exit(1) }
try! png.write(to: URL(fileURLWithPath: outPath))
SWIFT

for sz in 16 32 64 128 256 512; do
  sips -z "$sz" "$sz" "$TMP_ICONSET/icon_1024x1024.png" --out "$TMP_ICONSET/icon_${sz}x${sz}.png" >/dev/null
  sz2=$((sz * 2))
  sips -z "$sz2" "$sz2" "$TMP_ICONSET/icon_1024x1024.png" --out "$TMP_ICONSET/icon_${sz}x${sz}@2x.png" >/dev/null
done
rm -f "$TMP_ICONSET/icon_1024x1024.png"
iconutil -c icns "$TMP_ICONSET" -o "$RESOURCES_DIR/AppIcon.icns"
rm -rf "$(dirname "$TMP_ICONSET")"

# 4. Write Info.plist
cat > "$CONTENTS/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleDisplayName</key>
  <string>The Simpsons Game</string>
  <key>CFBundleExecutable</key>
  <string>TheSimpsonsGame</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundleIdentifier</key>
  <string>com.simpsonsrecomp.macos</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>The Simpsons Game</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>0.0.7</string>
  <key>CFBundleVersion</key>
  <string>1</string>
  <key>LSMinimumSystemVersion</key>
  <string>14.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key>
  <false/>
</dict>
</plist>
EOF

# 5. Write the .app launcher executable
cat > "$MACOS_DIR/TheSimpsonsGame" <<'LAUNCHER'
#!/usr/bin/env bash
set -euo pipefail

MACOS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CONTENTS_DIR="$(cd "$MACOS_DIR/.." && pwd)"
APP_DIR="$(cd "$CONTENTS_DIR/.." && pwd)"
PARENT_DIR="$(cd "$APP_DIR/.." && pwd)"
FRAMEWORKS_DIR="$CONTENTS_DIR/Frameworks"
RESOURCES_DIR="$CONTENTS_DIR/Resources"

APP_SUPPORT_DIR="$HOME/Library/Application Support/simpsons"
mkdir -p "$APP_SUPPORT_DIR"

# Locate existing game_data: prefer sibling game_data/ (repo layout), else Application Support
GAME_DATA_DIR=""
if [[ -f "$PARENT_DIR/game_data/default.xex" ]]; then
  GAME_DATA_DIR="$PARENT_DIR/game_data"
elif [[ -f "$APP_SUPPORT_DIR/game_data/default.xex" ]]; then
  GAME_DATA_DIR="$APP_SUPPORT_DIR/game_data"
fi

# If game_data is missing, prompt the user to select their Xbox 360 ISO and extract it
if [[ -z "$GAME_DATA_DIR" ]]; then
  TARGET_DATA_DIR="$APP_SUPPORT_DIR/game_data"
  ISO_PATH="$(osascript <<'OSA' 2>/dev/null || true
set dialogResult to display dialog "Game data was not found.\n\nSelect your Xbox 360 copy of The Simpsons Game (.iso) to extract and install it." with title "The Simpsons Game" buttons {"Cancel", "Select ISO..."} default button "Select ISO..."
if button returned of dialogResult is "Select ISO..." then
  set chosenFile to choose file with prompt "Select your Xbox 360 The Simpsons Game (.iso) file:" of type {"iso", "public.iso-image"}
  return POSIX path of chosenFile
end if
OSA
)"
  if [[ -z "$ISO_PATH" || ! -f "$ISO_PATH" ]]; then
    exit 0
  fi

  osascript -e 'display notification "Extracting Xbox 360 ISO... this takes about 20–40 seconds." with title "The Simpsons Game"' >/dev/null 2>&1 || true

  EXTRACT_LOG="$APP_SUPPORT_DIR/extract-xiso.log"
  mkdir -p "$TARGET_DATA_DIR"
  if ! "$MACOS_DIR/extract-xiso" -d "$TARGET_DATA_DIR" -s -x "$ISO_PATH" >"$EXTRACT_LOG" 2>&1; then
    osascript -e 'display alert "ISO Extraction Failed" message "Could not extract the selected ISO. Please make sure it is a valid Xbox 360 copy of The Simpsons Game." as critical' >/dev/null 2>&1 || true
    exit 1
  fi

  if [[ ! -f "$TARGET_DATA_DIR/default.xex" ]]; then
    osascript -e 'display alert "Invalid ISO" message "default.xex was not found in the extracted ISO. Please select a valid Xbox 360 copy of The Simpsons Game." as critical' >/dev/null 2>&1 || true
    rm -rf "$TARGET_DATA_DIR"
    exit 1
  fi

  osascript -e 'display notification "Game data installed! Launching The Simpsons Game..." with title "The Simpsons Game"' >/dev/null 2>&1 || true
  GAME_DATA_DIR="$TARGET_DATA_DIR"
fi

# Resolve persistent simpsons.toml (prefer sibling repo simpsons.toml, else Application Support)
if [[ -f "$PARENT_DIR/simpsons.toml" ]]; then
  CONFIG_FILE="$PARENT_DIR/simpsons.toml"
else
  CONFIG_FILE="$APP_SUPPORT_DIR/simpsons.toml"
  if [[ ! -f "$CONFIG_FILE" && -f "$RESOURCES_DIR/simpsons.toml" ]]; then
    cp "$RESOURCES_DIR/simpsons.toml" "$CONFIG_FILE"
  fi
fi
if [[ -f "$CONFIG_FILE" ]]; then
  export REX_CONFIG_PATH="$CONFIG_FILE"
fi

# Configure Vulkan / MoltenVK ICD (bundled first, then Homebrew fallback)
for icd in \
  "$RESOURCES_DIR/vulkan/icd.d/MoltenVK_icd.json" \
  "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json" \
  "/opt/homebrew/share/vulkan/icd.d/MoltenVK_icd.json" \
  "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json" \
  "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json"; do
  if [[ -f "$icd" ]]; then
    export VK_DRIVER_FILES="$icd"
    export VK_ICD_FILENAMES="$icd"
    break
  fi
done

export DYLD_LIBRARY_PATH="$FRAMEWORKS_DIR:/opt/homebrew/lib:/usr/local/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
export MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS="${MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS:-0}"
export MVK_CONFIG_LOG_LEVEL="${MVK_CONFIG_LOG_LEVEL:-1}"
export MVK_CONFIG_DEBUG="${MVK_CONFIG_DEBUG:-0}"
export MVK_CONFIG_PERFORMANCE_TRACKING="${MVK_CONFIG_PERFORMANCE_TRACKING:-0}"
export MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS="${MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS:-0}"
export MVK_CONFIG_FAST_MATH_ENABLED="${MVK_CONFIG_FAST_MATH_ENABLED:-1}"

# Finder / LaunchServices sets CWD to / (read-only) and may pass -psn_* arguments.
cd "$APP_SUPPORT_DIR"
CLEAN_ARGS=()
for arg in "$@"; do
  case "$arg" in
    -psn_*) ;;
    *) CLEAN_ARGS+=("$arg") ;;
  esac
done

exec "$MACOS_DIR/simpsons" --game_data_root="$GAME_DATA_DIR" ${CLEAN_ARGS[@]+"${CLEAN_ARGS[@]}"}
LAUNCHER

chmod +x "$MACOS_DIR/TheSimpsonsGame"

# Ad-hoc codesign so macOS launches the bundle smoothly without quarantine complaints
codesign --force --deep --sign - "$OUT_APP" >/dev/null 2>&1 || true

echo "Built: $OUT_APP"
