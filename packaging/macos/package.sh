#!/usr/bin/env bash
# Builds the macOS player package: release/driveclub-recomp-<version>-macos.zip
#
#   bash packaging/macos/package.sh [version]
#
# It builds the runtime first (build-macos.sh, after packaging/macos/fetch-deps.sh) unless SKIP_BUILD=1, then stages a
# folder with the programs, every non-system library they need (found by otool and copied next to them, with
# relative install names), the MoltenVK ICD, the start scripts and the notes, signs every Mach-O file ad hoc and
# zips the folder with ditto (which keeps the permissions).
#
# The package is x86_64: the game's own code is x86-64 and runs on the host CPU, which on Apple silicon is Rosetta 2.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
version=${1:-${PACKAGE_VERSION:-dev}}
deps=${BB_DEPS_DIR:-$PWD/out/deps-macos}
[ -f "$deps/deps.env" ] || { echo "Run packaging/macos/fetch-deps.sh first." >&2; exit 1; }
if [ "${SKIP_BUILD:-0}" != 1 ]; then
    bash build-macos.sh
fi
for f in out/driveclub-probe out/driveclub-prepare out/driveclub-launcher out/gpu/libbbgpu.dylib \
         out/libMoltenVK.dylib out/MoltenVK_icd.json; do
    [ -f "$f" ] || { echo "Missing $f (bash build-macos.sh)." >&2; exit 1; }
done

name=driveclub-recomp-$version-macos
stage=$PWD/out/macos-package
pkg=$stage/$name
share=$pkg/share/driveclub-recomp
rm -rf -- "$stage"
mkdir -p "$pkg/bin/gpu" "$pkg/Frameworks" "$share/patches" "$share/fonts" "$pkg/docs"

install -m755 out/driveclub-probe out/driveclub-prepare out/driveclub-launcher "$pkg/bin/"
install -m755 out/gpu/libbbgpu.dylib "$pkg/bin/gpu/"
# The video core points the Vulkan loader at the executable's folder: the ICD and MoltenVK sit in bin/.
install -m755 out/libMoltenVK.dylib "$pkg/bin/"
install -m644 out/MoltenVK_icd.json "$pkg/bin/"
install -m644 launcher/assets/fonts/001futura-webfont.ttf "$share/fonts/"
install -m644 packaging/release/trophies.tsv "$share/"
install -m644 patches/DriveClub.xml "$share/patches/"
printf '%s\n' "$version" > "$share/version.txt"
install -m755 packaging/macos/start.command packaging/macos/launcher.command "$pkg/"
install -m644 packaging/macos/README-macOS.txt "$pkg/"
install -m644 packaging/release/THIRD_PARTY_NOTICES.txt LICENSE "$pkg/docs/"
install -m644 README.md "$pkg/docs/README.md"

macho_files() {
    find "$pkg" -type f | while IFS= read -r f; do
        if file -b "$f" | grep -q 'Mach-O'; then printf '%s\n' "$f"; fi
    done
}
deps_of() { otool -L "$1" | tail -n +2 | awk '{print $1}'; }

# 1. Bundle every library that is not part of macOS, until nothing new turns up.
echo 'Bundling libraries ...'
changed=1
while [ "$changed" = 1 ]; do
    changed=0
    while IFS= read -r f; do
        while IFS= read -r dep; do
            case $dep in
                /usr/lib/*|/System/*|@loader_path/*|@executable_path/*) continue ;;
            esac
            base=${dep##*/}
            [ "$base" = "${f##*/}" ] && continue
            if [ ! -f "$pkg/Frameworks/$base" ] && [ ! -f "$pkg/bin/$base" ]; then
                src=$(find -L "$deps" -name "$base" -type f 2>/dev/null | head -1 || true)
                [ -n "$src" ] || { echo "Cannot find $dep (needed by ${f#"$pkg"/})." >&2; exit 1; }
                cp -L "$src" "$pkg/Frameworks/$base"
                chmod u+w "$pkg/Frameworks/$base"
                install_name_tool -id "@rpath/$base" "$pkg/Frameworks/$base"
                changed=1
            fi
            install_name_tool -change "$dep" "@rpath/$base" "$f" 2>/dev/null || true
        done < <(deps_of "$f")
    done < <(macho_files)
done

# 2. Rpaths: drop every absolute one (the build tree), add the relative ones.
echo 'Fixing rpaths ...'
rpaths_of() { otool -l "$1" | awk '/cmd LC_RPATH/{getline; getline; print $2}'; }
add_rpath() { # file rpath
    rpaths_of "$1" | grep -qxF "$2" || install_name_tool -add_rpath "$2" "$1"
}
while IFS= read -r f; do
    while IFS= read -r rp; do
        case $rp in @*) ;; *) install_name_tool -delete_rpath "$rp" "$f" ;; esac
    done < <(rpaths_of "$f")
    case $f in
        "$pkg"/bin/gpu/*) add_rpath "$f" "@loader_path/../../Frameworks"; add_rpath "$f" "@loader_path/.." ;;
        "$pkg"/bin/*)     add_rpath "$f" "@executable_path/../Frameworks"; add_rpath "$f" "@executable_path/gpu" ;;
        "$pkg"/Frameworks/*) add_rpath "$f" "@loader_path" ;;
    esac
done < <(macho_files)

# 3. Nothing may point outside the package or macOS.
echo 'Checking the library paths ...'
bad=0
while IFS= read -r f; do
    while IFS= read -r dep; do
        case $dep in
            /usr/lib/*|/System/*|@rpath/*|@loader_path/*|@executable_path/*) ;;
            *) echo "  ${f#"$pkg"/}: $dep"; bad=1 ;;
        esac
    done < <(deps_of "$f")
    while IFS= read -r rp; do
        case $rp in @*) ;; *) echo "  ${f#"$pkg"/}: rpath $rp"; bad=1 ;; esac
    done < <(rpaths_of "$f")
done < <(macho_files)
[ "$bad" = 0 ] || { echo 'The package still points outside itself.' >&2; exit 1; }
# every @rpath/name must be a file the loader can find: in Frameworks/ or next to the program
while IFS= read -r f; do
    while IFS= read -r dep; do
        case $dep in
            @rpath/*)
                base=${dep#@rpath/}
                [ -f "$pkg/Frameworks/$base" ] || [ -f "$pkg/bin/$base" ] || [ -f "$pkg/bin/gpu/$base" ] \
                    || { echo "  ${f#"$pkg"/}: $dep has no file in the package" >&2; bad=1; } ;;
        esac
    done < <(deps_of "$f")
done < <(macho_files)
[ "$bad" = 0 ] || exit 1

# 4. Ad hoc signatures (install_name_tool invalidated the old ones; Apple silicon refuses unsigned code).
echo 'Signing ...'
while IFS= read -r f; do codesign --force --sign - "$f" >/dev/null; done < <(macho_files)

echo 'Zipping ...'
mkdir -p release
rm -f "release/$name.zip"
(cd "$stage" && ditto -c -k --keepParent "$name" "$OLDPWD/release/$name.zip")
shasum -a 256 "release/$name.zip" > "release/$name.zip.sha256"
echo "Package: release/$name.zip ($(du -h "release/$name.zip" | cut -f1))"
cut -d' ' -f1 "release/$name.zip.sha256" | sed 's/^/SHA-256: /'
