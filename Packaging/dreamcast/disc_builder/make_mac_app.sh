#!/bin/sh
# make_mac_app.sh - the disc builder as a Mac app (Apple Silicon), with the game's files and the
# two tools inside it. Run on a Mac:
#     sh make_mac_app.sh <kit folder> <python with pyinstaller and numpy> <flac> <unpack_and_minify_mpq> <version>
# <kit folder> is a built kit (make_kit.py): game/, CREDITS.md, LICENSE-GPL-3.0.txt, tools/*.txt.
# Makes dist/DevilutionX-DC-Ultimate-Builder-Mac/ and its zip beside this script's working folder.
# The app is signed ad hoc only (no Apple Developer ID): README-Mac.txt tells how to open it.
set -e
KIT=$1; PY=$2; FLAC=$3; UNPACK=$4; VERSION=$5
HERE=$(cd "$(dirname "$0")" && pwd)
NAME="DevilutionX DC Disc Builder"
OUT="DevilutionX-DC-Ultimate-Builder-Mac"
export MACOSX_DEPLOYMENT_TARGET=11.0
rm -rf build dist stage
mkdir -p stage/tools
cp "$FLAC" stage/tools/flac
cp "$UNPACK" stage/tools/unpack_and_minify_mpq
strip stage/tools/flac stage/tools/unpack_and_minify_mpq
"$PY" -m PyInstaller --noconfirm --windowed --name "$NAME" \
    --osx-bundle-identifier com.gamblingames.devilutionx-dc-builder \
    --paths "$HERE" \
    --add-data "$KIT/game:game" \
    --add-binary "stage/tools/flac:tools" \
    --add-binary "stage/tools/unpack_and_minify_mpq:tools" \
    "$HERE/build_disc.py" > pyinstaller.log 2>&1
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VERSION" "dist/$NAME.app/Contents/Info.plist"
codesign --force --deep --sign - "dist/$NAME.app"
codesign --verify --deep --strict "dist/$NAME.app"
mkdir -p "dist/$OUT/licenses"
mv "dist/$NAME.app" "dist/$OUT/"
cp "$KIT/CREDITS.md" "$KIT/LICENSE-GPL-3.0.txt" "dist/$OUT/"
cp "$HERE/README-Mac.txt" "dist/$OUT/README.txt"
cp "$KIT"/tools/*.txt "dist/$OUT/licenses/"
(cd dist && ditto -c -k --keepParent "$OUT" "$OUT-v$VERSION.zip")
ls -l "dist/$OUT-v$VERSION.zip"
shasum -a 256 "dist/$OUT-v$VERSION.zip"
