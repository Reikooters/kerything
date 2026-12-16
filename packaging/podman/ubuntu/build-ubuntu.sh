#!/usr/bin/env bash
set -euo pipefail

REBUILD_IMAGE=false

while (( $# > 0 )); do
    case "$1" in
        --qt-only)
            ;;
        --rebuild-image)
            REBUILD_IMAGE=true
            ;;
        -h|--help)
            echo "Usage: $0 [--qt-only] [--rebuild-image]"
            echo "Build an Ubuntu 24.04 Qt-only release tarball."
            echo "OUTPUT_DIR defaults to <project-root>/releases."
            exit 0
            ;;
        *)
            echo "Error: Unknown argument: $1" >&2
            exit 1
            ;;
    esac
    shift
done

command -v podman >/dev/null || {
    echo "Error: podman is missing." >&2
    exit 1
}

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUTPUT_DIR="${OUTPUT_DIR:-$PROJECT_ROOT/releases}"
IMAGE_NAME="localhost/kerything-ubuntu2404-build"
VOLUME_NAME="kerything-ubuntu2404-build-$$"

VERSION="$(
    sed -nE \
        's/^[[:space:]]*inline[[:space:]]+constexpr[[:space:]]+auto[[:space:]]+Version[[:space:]]*=[[:space:]]*"([^"]+)";[[:space:]]*$/\1/p' \
        "$PROJECT_ROOT/shared/Version.h"
)"

if [[ -z "$VERSION" || "$VERSION" == *$'\n'* ]]; then
    echo "Error: Could not read one unambiguous application version." >&2
    exit 1
fi

mkdir -p "$OUTPUT_DIR"
OUTPUT_DIR="$(cd "$OUTPUT_DIR" && pwd)"

cleanup() {
    podman volume rm -f "$VOLUME_NAME" >/dev/null 2>&1 || true
}
trap cleanup EXIT

if [[ "$REBUILD_IMAGE" == true ]] ||
    ! podman image exists "$IMAGE_NAME"; then
    podman build \
        -f "$SCRIPT_DIR/Containerfile" \
        -t "$IMAGE_NAME" \
        "$SCRIPT_DIR"
fi

podman volume create "$VOLUME_NAME" >/dev/null

podman run --rm -i \
    --userns=keep-id \
    -e VERSION="$VERSION" \
    -v "$PROJECT_ROOT:/src:ro,Z" \
    -v "$VOLUME_NAME:/workspace:U,Z" \
    -v "$OUTPUT_DIR:/out:Z" \
    -w /workspace \
    "$IMAGE_NAME" \
    bash -s <<'EOF'
set -euo pipefail

ARCH="$(dpkg --print-architecture)"
ARTIFACT="kerything-qt-v${VERSION}-ubuntu24.04-${ARCH}.tar.gz"

cmake -S /src -B build \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DKERYTHING_SYSTEMD_SYSTEM_UNIT_DIR=/lib/systemd/system \
    -DKERYTHING_WITH_KF6=OFF

cmake --build build --parallel

for binary in build/kerything build/kerythingd; do
    dependencies="$(ldd "$binary")"
    printf '%s\n' "$dependencies"
    if [[ "$dependencies" == *"not found"* ]]; then
        echo "Error: Missing shared libraries for $binary" >&2
        exit 1
    fi
done

DESTDIR=/workspace/package cmake --install build --strip

tar -C /workspace/package -czf "/out/$ARTIFACT" .

echo "Built: $ARTIFACT"
EOF

echo "Artifacts are in: $OUTPUT_DIR"