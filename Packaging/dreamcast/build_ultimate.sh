#!/bin/sh
# build_ultimate.sh - build DevilutionX Dreamcast Ultimate and its disc builder kit with DreamSDK
# (Windows, https://dreamsdk.org, KallistiOS 2.2). Run it in the DreamSDK shell from anywhere:
#     sh Packaging/dreamcast/build_ultimate.sh
# Output: build-dreamcast-ultimate/kit/ (no game data). Then make the disc from your copy of Diablo:
#     python build-dreamcast-ultimate/kit/build_disc.py --game "path/to/Diablo" --out devilutionx-dc.cdi
# Needs git, curl and Python 3 with numpy on the PATH.
#   LINK=1     with the Broadband Adapter (LAN and online play)
#   KOS_ROOT   DreamSDK's toolchain folder, default C:/DreamSDK/opt/toolchains/dc
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="$ROOT/build-dreamcast-ultimate"
DEPS="$OUT/deps"
B="$OUT/game"
# the build's deepest paths run 150 characters and more below the source folder (CMake's
# downloads), and ninja cannot go past Windows' 260
if [ "$(printf %s "$(cygpath -m "$ROOT")" | wc -c)" -gt 60 ]; then
    echo "The source folder's path is too long for the build ($(cygpath -m "$ROOT")): use a short one such as C:/dcdev/diablo"
    exit 1
fi
export KOS_ROOT="${KOS_ROOT:-C:/DreamSDK/opt/toolchains/dc}"
export DC_DEPS="$(cygpath -m "$DEPS")"
export PATH=/mingw64/bin:$PATH
mkdir -p "$DEPS/lib" "$DEPS/include/bzlib" "$DEPS/include/SDL" "$DEPS/src" "$OUT/tools"

# bzip2 1.0.8 (kos-ports has the recipe but no built library)
if [ ! -f "$DEPS/lib/libbz2.a" ]; then
    cd "$DEPS/src"
    if [ ! -d bzip2-1.0.8 ]; then
        curl -sSL -o bzip2.tar.gz https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
        echo "ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269  bzip2.tar.gz" | sha256sum -c -
        tar xzf bzip2.tar.gz
    fi
    cd bzip2-1.0.8
    for f in blocksort huffman crctable randtable compress decompress bzlib; do
        kos-cc -O2 -D_FILE_OFFSET_BITS=64 -c $f.c -o $f.o
    done
    sh-elf-gcc-ar rcs "$DEPS/lib/libbz2.a" blocksort.o huffman.o crctable.o randtable.o compress.o decompress.o bzlib.o
    cp bzlib.h "$DEPS/include/bzlib/"
fi

# GPF's SDL 1.2 (PVR DMA video, hardware palette) at the tested commit, with this port's changes
# (built again when those changes are not the ones the library here was made with)
SDL_PATCH="$HERE/SDL-gpf-kos-2025-11.patch"
if [ ! -f "$DEPS/lib/libSDL.a" ] || ! cmp -s "$SDL_PATCH" "$DEPS/SDL-made-with.patch"; then
    cd "$DEPS/src"
    if [ ! -d SDL-gpf ]; then
        # long paths: the SDL tree has deep Xcode template folders
        git -c core.longpaths=true -c core.autocrlf=false clone -q -b SDL-dreamhal--GLDC https://github.com/GPF/SDL-1.2 SDL-gpf
        git -C SDL-gpf config core.longpaths true
        git -C SDL-gpf config core.autocrlf false
    fi
    # (whatever was changed by hand in there is kept as a patch beside it)
    git -C SDL-gpf diff > "$DEPS/SDL-before-rebuild.patch"
    git -C SDL-gpf checkout -q -f f162f95a6855ef955fd45d1cdb261b8f814c508c
    git -C SDL-gpf apply "$SDL_PATCH"
    # Makefile.dc does not quote its install paths: stage in a path without spaces
    STAGE=/tmp/diablo-gpfsdl
    rm -rf $STAGE
    make -C SDL-gpf -f Makefile.dc -j8 INSTALL_LIB_DIR=$STAGE/lib INSTALL_INCLUDE_DIR=$STAGE/include/SDL
    cp $STAGE/lib/libSDL.a "$DEPS/lib/"
    cp $STAGE/include/SDL/*.h "$DEPS/include/SDL/"
    cp "$SDL_PATCH" "$DEPS/SDL-made-with.patch"
fi

# the game (unpacked data layout, the default)
LK=OFF; [ -n "$LINK" ] && LK=ON
if [ ! -f "$B/build.ninja" ]; then
    cmake -S "$ROOT" -B "$B" -G Ninja -DCMAKE_MAKE_PROGRAM=C:/DreamSDK/mingw64/bin/ninja.exe \
        -DCMAKE_TOOLCHAIN_FILE="$(cygpath -m "$ROOT/CMake/platforms/dreamcast.win.toolchain.cmake")" \
        -DDEVILUTIONX_SYSTEM_LUA=OFF
fi
cmake -DDC_LINK=$LK "$B" > /dev/null
cmake --build "$B" -j8

# boot sector; the product number lets emulators give the game its network port (6112)
"$KOS_ROOT/kos/utils/makeip/makeip.exe" -f -g "DIABLO" -c "DIABLO" -n "T-DIABLODC" "$OUT/IP.BIN" > /dev/null

# the players' tools (Windows), at the tested versions
T="$OUT/tools"
if [ ! -f "$T/unpack_and_minify_mpq.exe" ]; then
    curl -sSL -o "$T/unpack_and_minify_mpq.exe" \
        https://github.com/diasurgical/devilutionx-asset-optimizer/releases/download/1.5.2/unpack_and_minify_mpq_x86_64.exe
    echo "d6f9964b902f3e8f7873ca2eab673df612983aa123702721f6c7c09aacfe52a9  $T/unpack_and_minify_mpq.exe" | sha256sum -c -
    curl -sSL -o "$T/unpack_and_minify_mpq-LICENSE.txt" \
        https://raw.githubusercontent.com/diasurgical/devilutionx-asset-optimizer/1.5.2/LICENSE
fi
if [ ! -f "$T/flac.exe" ]; then
    curl -sSL -o "$DEPS/src/flac.zip" https://ftp.osuosl.org/pub/xiph/releases/flac/flac-1.4.3-win.zip
    echo "c4558cf79fc1365d1822f7945a20bdbf55f99642cee95a823d44f3a61fb748c6  $DEPS/src/flac.zip" | sha256sum -c -
    rm -rf "$DEPS/src/flac"
    # isolated mode: nothing imported from the current folder (downloaded sources)
    python -I -c "import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "$DEPS/src/flac.zip" "$DEPS/src/flac"
    F="$DEPS/src/flac/flac-1.4.3-win"
    cp "$F/Win64/flac.exe" "$F/Win64/libFLAC.dll" "$T/"
    for l in COPYING.GPL COPYING.Xiph COPYING.LGPL COPYING.FDL; do cp "$F/$l" "$T/flac-$l.txt"; done
fi

cd "$HERE"
python "$HERE/disc_builder/make_kit.py" --build "$B" --ip "$OUT/IP.BIN" --tools "$T" --out "$OUT/kit"
