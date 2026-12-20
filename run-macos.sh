#!/bin/sh
# Runs the D3D12 Test Harness cross-built on macOS (cmake/mingw-w64-x86_64.cmake, build directory out/macos)
# through Apple's Game Porting Toolkit (Wine with D3DMetal). The argument is a scene config, e.g.
#   ./run-macos.sh samples/test-harness/config/cornell.ini
# WINE picks another D3DMetal Wine (default: Game Porting Toolkit.app), BUILD_DIR another build,
# WINEPREFIX another prefix (default: a private one inside the build directory).
set -e
cd "$(dirname "$0")"
ROOT="$PWD"
BUILD_DIR="${BUILD_DIR:-out/macos}"
EXE="$ROOT/$BUILD_DIR/samples/bin/d3d12/Release/TestHarness-D3D12.exe"
CONFIG="${1:-samples/test-harness/config/cornell.ini}"
if [ -z "$WINE" ]; then
    for candidate in "/Applications/Game Porting Toolkit.app/Contents/Resources/wine/bin/wine64" \
                     "$(brew --prefix game-porting-toolkit 2>/dev/null)/bin/wine64"; do
        if [ -x "$candidate" ]; then WINE="$candidate"; break; fi
    done
fi
if [ -z "$WINE" ] || [ ! -x "$WINE" ]; then
    echo "No D3DMetal Wine found: install Apple's Game Porting Toolkit or set WINE to its wine64." >&2
    exit 1
fi
if [ ! -f "$EXE" ]; then
    echo "$EXE not found: build it first with" >&2
    echo "  cmake -B $BUILD_DIR -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake ... && cmake --build $BUILD_DIR" >&2
    exit 1
fi
export WINEPREFIX="${WINEPREFIX:-$ROOT/$BUILD_DIR/wineprefix}"
export WINEDEBUG="${WINEDEBUG:--all}"
if [ ! -d "$WINEPREFIX/drive_c" ]; then
    echo "Creating Wine prefix in $WINEPREFIX"
    "$WINE" wineboot --init >/dev/null 2>&1
fi
# The configs name the sample's root as ../../../samples/test-harness/ from the working directory,
# which is three folders below the repository, as samples/bin/d3d12/Release is in an MSVC build.
mkdir -p "$ROOT/out/run/d3d12"
cd "$ROOT/out/run/d3d12"
exec "$WINE" "$EXE" "../../../$CONFIG"
