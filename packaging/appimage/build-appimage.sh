#!/usr/bin/env bash
set -euo pipefail

# Builds indexed-x86_64.AppImage from a release build, using linuxdeploy +
# linuxdeploy-plugin-qt (indexed-plan.md §14.2). Fetches its tools on first
# run (cached under packaging/appimage/tools/, gitignored) and requires
# network access for that; nothing else here touches the network.
#
# Usage: packaging/appimage/build-appimage.sh [build-dir]
#   build-dir defaults to build/release; configured with linux-gcc-release
#   if not already configured there.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${1:-$ROOT_DIR/build/release}"
APPIMAGE_DIR="$ROOT_DIR/packaging/appimage"
TOOLS_DIR="$APPIMAGE_DIR/tools"
APPDIR="$APPIMAGE_DIR/AppDir"
OUTPUT="$APPIMAGE_DIR/indexed-x86_64.AppImage"

mkdir -p "$TOOLS_DIR"

# Every tool runs on the machine that builds a release, so each is pinned to a
# dated release and its SHA-256: upstream's "continuous" releases are replaced
# in place. To update one, change its version and hash together.
LINUXDEPLOY_VERSION=1-alpha-20251107-1
PLUGIN_QT_VERSION=1-alpha-20250213-1
RUNTIME_VERSION=20251108
PATCHELF_VERSION=0.19.1

fetch() {
    local name="$1" sha256="$2" url="$3"
    local dest="$TOOLS_DIR/$name"
    if ! sha256sum --check --status <<<"$sha256  $dest" 2>/dev/null; then
        echo "Fetching $name..."
        curl -fL --retry 3 -o "$dest.part" "$url"
        sha256sum --check --quiet <<<"$sha256  $dest.part" ||
            { rm -f "$dest.part"; echo "$name does not match its pinned SHA-256" >&2; exit 1; }
        mv "$dest.part" "$dest"
    fi
}

fetch linuxdeploy \
    c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d \
    "https://github.com/linuxdeploy/linuxdeploy/releases/download/$LINUXDEPLOY_VERSION/linuxdeploy-x86_64.AppImage"
fetch linuxdeploy-plugin-qt \
    15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724 \
    "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/$PLUGIN_QT_VERSION/linuxdeploy-plugin-qt-x86_64.AppImage"
chmod +x "$TOOLS_DIR/linuxdeploy" "$TOOLS_DIR/linuxdeploy-plugin-qt"

# The small program at the front of the AppImage that mounts the rest. Without
# this, linuxdeploy downloads the newest one while it builds.
fetch runtime-x86_64 \
    2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d \
    "https://github.com/AppImage/type2-runtime/releases/download/$RUNTIME_VERSION/runtime-x86_64"
export LDAI_RUNTIME_FILE="$TOOLS_DIR/runtime-x86_64"

# linuxdeploy's bundled patchelf (0.15.0) predates RELR (.relr.dyn) sections
# and silently corrupts every library it rewrites on distros built with a
# modern binutils (same era of problem as the strip issue below) -- the
# resulting AppImage segfaults in random library constructors at startup.
# Fetch a RELR-aware patchelf and point linuxdeploy at it via $PATCHELF.
# (0.18.0 still corrupts RELR libs; 0.19.1 is the first release verified to
# produce loadable output on Fedora 44 -- keep this pinned >= 0.19.1.)
fetch patchelf.tar.gz \
    a6818fef80128fb354423234ecacdcca3e993913d774e5d8346bc63f70fed4cf \
    "https://github.com/NixOS/patchelf/releases/download/$PATCHELF_VERSION/patchelf-$PATCHELF_VERSION-x86_64.tar.gz"
tar -xzf "$TOOLS_DIR/patchelf.tar.gz" -C "$TOOLS_DIR" --strip-components=2 ./bin/patchelf
export PATCHELF="$TOOLS_DIR/patchelf"

if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    cmake --preset linux-gcc-release
fi
cmake --build "$BUILD_DIR" --target indexed --parallel

# The GUI only. Root can't run a helper from inside a mounted AppImage, so the
# helper ships in the .rpm and .deb packages instead (docs/adr/0018).
rm -rf "$APPDIR"
cmake --install "$BUILD_DIR" --prefix "$APPDIR/usr" --component gui

export QMAKE="${QMAKE:-$(command -v qmake6 || command -v qmake)}"
# linuxdeploy's bundled `strip` predates RELR (.relr.dyn) sections and rejects
# libs built on a newer distro's binutils; skip stripping rather than fail.
export NO_STRIP=1

rm -f "$APPIMAGE_DIR"/indexed-*.AppImage
(
    cd "$APPIMAGE_DIR"
    "$TOOLS_DIR/linuxdeploy" \
        --appdir "$APPDIR" \
        --desktop-file "$APPDIR/usr/share/applications/indexed.desktop" \
        --icon-file "$ROOT_DIR/packaging/icons/indexed.png" \
        --plugin qt \
        --output appimage
)

for f in "$APPIMAGE_DIR"/indexed-*.AppImage; do
    [[ "$f" == "$OUTPUT" ]] || mv "$f" "$OUTPUT"
done
echo "Built $OUTPUT"
