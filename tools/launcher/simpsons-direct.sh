#!/bin/sh
# Launch the packaged game directly from RecompLauncher. Resolve libraries
# and the relative Linux shader path from the installation, even from another cwd.
set -eu
cd "$(dirname "$0")"
export LD_LIBRARY_PATH="$PWD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec ./simpsons "$@"
