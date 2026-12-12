#!/bin/bash
# Starts DriveClub Recomp on macOS: asks for the two game folders the first time, prepares the game files and plays.
# Double click this file, or run it from Terminal. Settings: edit settings.env next to this file (BB_* lines).
#   ./start.command                 play
#   ./start.command --repair        prepare the game files again, then play
#   ./start.command --folders       choose the game folders again
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
bindir=$here/bin
share=$here/share/driveclub-recomp
data=${DRIVECLUB_DATA_DIR:-$here/data}
config=$data/config

if ! arch -x86_64 /usr/bin/true 2>/dev/null; then
    echo 'DriveClub Recomp runs as an x86_64 program. Install Rosetta 2 first:'
    echo '  softwareupdate --install-rosetta --agree-to-license'
    read -r -p 'Press Return to close.' _ || true
    exit 1
fi

mkdir -p "$data/logs" "$data/prep" "$data/user" "$data/mods"

choose_folder() { # choose_folder PROMPT -> prints a POSIX path
    osascript -e "POSIX path of (choose folder with prompt \"$1\")" 2>/dev/null | sed 's:/$::'
}

repair=0
case ${1:-} in
    --repair) repair=1 ;;
    --folders) rm -f "$config" ;;
esac

update_dir=${DRIVECLUB_UPDATE_DIR:-}
base_dir=${DRIVECLUB_BASE_DIR:-}
if [ -z "$update_dir" ] && [ -f "$config" ]; then
    while IFS='=' read -r key value; do
        case $key in
            update) update_dir=$value ;;
            base) base_dir=$value ;;
        esac
    done < "$config"
fi
if [ -z "$update_dir" ] || [ ! -f "$update_dir/eboot.bin" ]; then
    echo 'Choose the DriveClub 1.28 UPDATE folder (it contains eboot.bin).'
    update_dir=$(choose_folder 'DriveClub 1.28 update folder (contains eboot.bin)') || { echo 'Cancelled.'; exit 1; }
    base_dir=
fi
if [ -f "$update_dir/game000.dat" ] && [ -z "$base_dir" ]; then base_dir=$update_dir; fi
if [ -z "$base_dir" ] || [ ! -f "$base_dir/game000.dat" ]; then
    echo 'Choose the DriveClub BASE GAME folder (it contains game000.dat).'
    base_dir=$(choose_folder 'DriveClub base game folder (contains game000.dat)') || { echo 'Cancelled.'; exit 1; }
fi
[ -f "$update_dir/eboot.bin" ] || { echo "No eboot.bin in $update_dir"; exit 1; }
[ -f "$base_dir/game000.dat" ] || { echo "No game000.dat in $base_dir"; exit 1; }
printf '# Written by start.command. Delete this file or run ./start.command --folders to choose again.\nupdate=%s\nbase=%s\n' \
    "$update_dir" "$base_dir" > "$config"

stamp="$update_dir|$base_dir|$(stat -f '%z:%m' "$update_dir/eboot.bin" 2>/dev/null || echo 0)"
if [ "$repair" = 1 ] || [ ! -f "$data/prep/boot-linked.bin" ] || [ ! -f "$data/prep/content.bin" ] || \
   [ ! -f "$data/prep/patches.bin" ] || [ "$(cat "$data/prep/.source" 2>/dev/null || true)" != "$stamp" ]; then
    echo 'Preparing the game files (the first start takes a few minutes) ...'
    "$bindir/driveclub-prepare" --update "$update_dir" --base "$base_dir" --work "$data" \
        --patches "$share/patches/DriveClub.xml"
    printf '%s' "$stamp" > "$data/prep/.source"
fi

export BB_GPU_USER_DIR=${BB_GPU_USER_DIR:-$data/user}
export BB_CRASH_DIR=${BB_CRASH_DIR:-$data/logs}
export BB_CONFIG=${BB_CONFIG:-$data/user/driveclub.ini}
export BB_TOGGLE_FILE=${BB_TOGGLE_FILE:-$data/user/toggles.txt}
# Settings the player edits: one KEY=value per line, for example BB_FPS_LIMIT=30 (see the README).
if [ -f "$here/settings.env" ]; then
    set -a
    # shellcheck disable=SC1091
    . "$here/settings.env"
    set +a
fi

log=$data/logs/last-run.log
exec > >(tee "$log") 2>&1
echo "DriveClub Recomp - $(date '+%Y-%m-%d %H:%M:%S')"
echo "update $update_dir"
echo "base   $base_dir"
echo "data   $data"

# trophies.tsv is read from the working directory.
cd "$share"
args=("$data/prep/boot-linked.bin" --content-profile "$data/prep/content.bin"
      --patches "$data/prep/patches.bin" --app0 "$update_dir" --user "$data/user"
      --mods "$data/mods" --stub-unresolved --timeout 0)
if [ "$base_dir" != "$update_dir" ]; then args+=(--app0-base "$base_dir"); fi
exec arch -x86_64 "$bindir/driveclub-probe" "${args[@]}"
