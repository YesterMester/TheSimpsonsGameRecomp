#!/usr/bin/env bash
set -euo pipefail

renderer=$1
ffmpeg=tools/rexglue-sdk/thirdparty/FFmpeg

# These are the same FFmpeg revisions as in the stable engine before the
# media parsing and image sizes were corrected.
while read -r expected name; do
    actual=$(git -C "$renderer" rev-parse "HEAD:$ffmpeg/$name")
    if [[ "$actual" != "$expected" ]]; then
        echo "Review the experimental renderer's updated $name before packaging it." >&2
        exit 1
    fi
    cp "$ffmpeg/$name" "$renderer/$ffmpeg/$name"
done <<'FILES'
40010ac46f5a4e74b2000fba6c470e624fb21f5a libavcodec/bmp.c
5923e8f4336d67a17f7ad0a522e4a6c04049dd83 libavcodec/jpeg2000_parser.c
37c3007d812fcf8287dc731992e36e2832eeac5e libavcodec/librav1e.c
695f37e9724ae95dcc9c7bfc115609bc301e5866 libavcodec/vp56.c
bd1333170acea85e46cdb20f1fecaed8031468bb libavutil/imgutils.c
FILES
