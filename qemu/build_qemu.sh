#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ ! -d "$ROOT/src" ]; then
    echo "Cloning espressif/qemu (esp-develop) into $ROOT/src ..."
    git clone --depth 1 -b esp-develop https://github.com/espressif/qemu.git "$ROOT/src"
fi

if ! docker image inspect vocat-qemu-builder >/dev/null 2>&1; then
    echo "Building vocat-qemu-builder Docker image ..."
    docker build -t vocat-qemu-builder -f "$ROOT/Dockerfile.build" "$ROOT"
fi

python3 "$ROOT/apply_vocat_hw.py"

mkdir -p "$ROOT/build"
docker run --rm --user "$(id -u):$(id -g)" -v "$ROOT:/work" vocat-qemu-builder bash -c '
set -euo pipefail
cd /work/build
if [ ! -f build.ninja ] || ! grep -q "slirp" build.ninja 2>/dev/null; then
    ../src/configure --target-list=xtensa-softmmu --enable-gcrypt --enable-slirp \
        --disable-docs --disable-gtk --disable-sdl --disable-vnc \
        --disable-curses --disable-capstone \
        --disable-user --disable-linux-user
fi
ninja -j"$(nproc)" qemu-system-xtensa
'

echo "Built: $ROOT/build/qemu-system-xtensa"
