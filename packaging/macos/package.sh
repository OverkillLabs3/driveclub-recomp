#!/usr/bin/env bash
# Builds the macOS player package: release/driveclub-recomp-<version>-macos.dmg
#
#   bash packaging/macos/package.sh [version]
#
# It builds the runtime first (build-macos.sh, after packaging/macos/fetch-deps.sh) unless SKIP_BUILD=1, then makes
# DriveClub.app (the launcher, the programs, every non-system library they need, the MoltenVK ICD), signs it ad hoc
# and puts it in a disk image.
#
# The package is x86_64: the game's own code is x86-64 and runs on the host CPU, which on Apple silicon is Rosetta 2.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
version=${1:-${PACKAGE_VERSION:-dev}}
deps=${DC_DEPS_DIR:-$PWD/out/deps-macos}
[ -f "$deps/deps.env" ] || { echo "Run packaging/macos/fetch-deps.sh first." >&2; exit 1; }
if [ "${SKIP_BUILD:-0}" != 1 ]; then
    bash build-macos.sh
fi
for f in out/driveclub-probe out/driveclub-prepare out/driveclub-launcher out/gpu/libdcgpu.dylib \
         out/libMoltenVK.dylib out/MoltenVK_icd.json; do
    [ -f "$f" ] || { echo "Missing $f (bash build-macos.sh)." >&2; exit 1; }
done

name=driveclub-recomp-$version-macos
stage=$PWD/out/macos-package
app=$stage/DriveClub.app
pkg=$app/Contents/Resources
share=$pkg/usr/share/driveclub-recomp
rm -rf -- "$stage"
mkdir -p "$app/Contents/MacOS" "$pkg/usr/bin/gpu" "$pkg/usr/Frameworks" "$share/patches" "$share/fonts" "$share/docs"

install -m755 out/driveclub-probe out/driveclub-prepare out/driveclub-launcher "$pkg/usr/bin/"
install -m755 out/gpu/libdcgpu.dylib "$pkg/usr/bin/gpu/"
# The video core points the Vulkan loader at the executable's folder: the ICD and MoltenVK sit beside it.
install -m755 out/libMoltenVK.dylib "$pkg/usr/bin/"
install -m644 out/MoltenVK_icd.json "$pkg/usr/bin/"
install -m644 launcher/assets/fonts/001futura-webfont.ttf "$share/fonts/"
install -m644 packaging/release/trophies.tsv "$share/"
install -m644 patches/DriveClub.xml "$share/patches/"
printf '%s\n' "$version" > "$share/version.txt"
install -m755 packaging/macos/AppRun "$pkg/AppRun"
install -m644 packaging/release/THIRD_PARTY_NOTICES.txt LICENSE README.md "$share/docs/"

printf '#!/bin/bash\nexec "$(cd -- "$(dirname -- "$0")/../Resources" && pwd)/AppRun" "$@"\n' > "$app/Contents/MacOS/DriveClub"
chmod 755 "$app/Contents/MacOS/DriveClub"
cat > "$app/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>DriveClub Recomp</string>
<key>CFBundleIdentifier</key><string>io.github.overkilllabs3.driveclub-recomp</string>
<key>CFBundleExecutable</key><string>DriveClub</string>
<key>CFBundleIconFile</key><string>DriveClub</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>$version</string>
<key>CFBundleVersion</key><string>$version</string>
<key>LSMinimumSystemVersion</key><string>13.3</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
PLIST
sips -s format icns launcher/driveclub.ico --out "$pkg/DriveClub.icns" >/dev/null 2>&1 || echo 'No icon made.'

macho_files() {
    find "$pkg" -type f | while IFS= read -r f; do
        if grep -q 'Mach-O' <<<"$(file -b "$f")"; then printf '%s\n' "$f"; fi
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
            if [ ! -f "$pkg/usr/Frameworks/$base" ] && [ ! -f "$pkg/usr/bin/$base" ] && [ ! -f "$pkg/usr/bin/gpu/$base" ]; then
                src=$(find -L "$deps" -name "$base" -type f 2>/dev/null | head -1 || true)
                [ -n "$src" ] || { echo "Cannot find $dep (needed by ${f#"$pkg"/})." >&2; exit 1; }
                cp -L "$src" "$pkg/usr/Frameworks/$base"
                chmod u+w "$pkg/usr/Frameworks/$base"
                install_name_tool -id "@rpath/$base" "$pkg/usr/Frameworks/$base"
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
    grep -qxF "$2" <<<"$(rpaths_of "$1")" || install_name_tool -add_rpath "$2" "$1"
}
while IFS= read -r f; do
    while IFS= read -r rp; do
        case $rp in @*) ;; *) install_name_tool -delete_rpath "$rp" "$f" ;; esac
    done < <(rpaths_of "$f")
    # A file that loads no bundled library needs no rpath (MoltenVK has no header room for one).
    [ -n "$(deps_of "$f" | grep '^@rpath/' | grep -vxF "@rpath/${f##*/}" || true)" ] || continue
    case $f in
        "$pkg"/usr/bin/gpu/*) add_rpath "$f" "@loader_path/../../Frameworks"; add_rpath "$f" "@loader_path/.." ;;
        "$pkg"/usr/bin/*)     add_rpath "$f" "@executable_path/../Frameworks"; add_rpath "$f" "@executable_path/gpu" ;;
        "$pkg"/usr/Frameworks/*) add_rpath "$f" "@loader_path" ;;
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
                [ -f "$pkg/usr/Frameworks/$base" ] || [ -f "$pkg/usr/bin/$base" ] || [ -f "$pkg/usr/bin/gpu/$base" ] \
                    || { echo "  ${f#"$pkg"/}: $dep has no file in the package" >&2; bad=1; } ;;
        esac
    done < <(deps_of "$f")
done < <(macho_files)
[ "$bad" = 0 ] || exit 1

# 4. Ad hoc signatures (install_name_tool invalidated the old ones; Apple silicon refuses unsigned code).
echo 'Signing ...'
while IFS= read -r f; do codesign --force --sign - "$f" >/dev/null; done < <(macho_files)

codesign --force --sign - "$app"
codesign --verify --strict "$app"

echo 'Making the disk image ...'
ln -s /Applications "$stage/Applications"
cp packaging/macos/README-macOS.txt "$stage/READ ME.txt"
mkdir -p release
rm -f "release/$name.dmg"
hdiutil create -volname 'DriveClub Recomp' -srcfolder "$stage" -format UDZO -ov "release/$name.dmg" >/dev/null
shasum -a 256 "release/$name.dmg" > "release/$name.dmg.sha256"
echo "Package: release/$name.dmg ($(du -h "release/$name.dmg" | cut -f1))"
cut -d' ' -f1 "release/$name.dmg.sha256" | sed 's/^/SHA-256: /'
