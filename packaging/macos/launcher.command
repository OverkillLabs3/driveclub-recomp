#!/bin/bash
# Opens the settings launcher (experimental on macOS: start.command is the tested way to play).
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
export DRIVECLUB_APPDIR=$here
export DRIVECLUB_SHARE=$here/share/driveclub-recomp
export DRIVECLUB_DATA_DIR=${DRIVECLUB_DATA_DIR:-$here/data}
export DRIVECLUB_FONT=$DRIVECLUB_SHARE/fonts/001futura-webfont.ttf
mkdir -p "$DRIVECLUB_DATA_DIR/logs"
exec arch -x86_64 "$here/bin/driveclub-launcher" "$@"
