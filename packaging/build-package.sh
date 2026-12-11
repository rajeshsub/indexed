#!/usr/bin/env bash
set -euo pipefail

# Builds the .rpm or .deb package (docs/adr/0018) into build/package.
# Build the .rpm on Fedora and the .deb on Debian or Ubuntu, so the package's
# library dependencies match that distribution.
#
# Usage: packaging/build-package.sh rpm|deb

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
case "${1:-}" in
    rpm) generator=RPM ;;
    deb) generator=DEB ;;
    *)
        echo "usage: $0 rpm|deb" >&2
        exit 2
        ;;
esac

cd "$ROOT_DIR"
cmake --preset linux-gcc-package
cmake --build --preset linux-gcc-package --target indexed indexed-helper --parallel
(cd build/package && cpack -G "$generator")
ls build/package/*."$1"
