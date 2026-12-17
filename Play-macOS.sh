#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/simpsons/out/build/mac-arm64-relwithdebinfo"
SDK_OUT_DIR="$SCRIPT_DIR/tools/rexglue-sdk/out/mac-arm64"
GAME_DATA_DIR="$SCRIPT_DIR/game_data"

if [[ ! -x "$BUILD_DIR/simpsons" ]]; then
  echo "Error: $BUILD_DIR/simpsons not found. Build with:"
  echo "  cd simpsons && cmake --build --preset mac-arm64-relwithdebinfo --target simpsons"
  exit 1
fi

if [[ ! -f "$GAME_DATA_DIR/default.xex" ]]; then
  echo "Error: $GAME_DATA_DIR/default.xex not found. Extract your Xbox 360 ISO into game_data/ first."
  exit 1
fi

for icd in \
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

export DYLD_LIBRARY_PATH="$SDK_OUT_DIR:/opt/homebrew/lib:/usr/local/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"

CONFIG_FILE="$SCRIPT_DIR/simpsons.toml"
CONFIG_ARGS=()
if [[ -f "$CONFIG_FILE" ]]; then
  CONFIG_ARGS=(--config="$CONFIG_FILE")
fi

exec "$BUILD_DIR/simpsons" "${CONFIG_ARGS[@]}" --game_data_root="$GAME_DATA_DIR" "$@"
