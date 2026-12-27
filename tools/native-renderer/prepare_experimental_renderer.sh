#!/usr/bin/env bash
set -euo pipefail

renderer=$1
codec=tools/rexglue-sdk/thirdparty/FFmpeg/libavcodec

# These are the same FFmpeg revisions as in the stable engine before the
# palette, JPEG 2000 parser, and rav1e length checks were corrected.
while read -r expected name; do
    actual=$(git -C "$renderer" rev-parse "HEAD:$codec/$name")
    if [[ "$actual" != "$expected" ]]; then
        echo "Review the experimental renderer's updated $name before packaging it." >&2
        exit 1
    fi
    cp "$codec/$name" "$renderer/$codec/$name"
done <<'FILES'
40010ac46f5a4e74b2000fba6c470e624fb21f5a bmp.c
5923e8f4336d67a17f7ad0a522e4a6c04049dd83 jpeg2000_parser.c
37c3007d812fcf8287dc731992e36e2832eeac5e librav1e.c
FILES
