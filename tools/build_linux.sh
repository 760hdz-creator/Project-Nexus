#!/bin/sh
# Linux build (Ubuntu 24.04 / WSL2 tested target): Aurora into external/aurora/build_linux, then the game runtime
# into runtime/build_linux[_pplus|_rex]. Reuses generated*/ from the Windows recompiler run (plain C++).
# Usage: sh tools/build_linux.sh [vanilla|pplus|rex]   (default vanilla)
# One-time packages: sh tools/build_linux.sh deps
set -e
root="$(cd "$(dirname "$0")/.." && pwd)"
image="${1:-vanilla}"

if [ "$image" = deps ]; then
    sudo apt-get update
    # clang/cmake/ninja + SDL3 source-build deps (X11, Wayland, audio, udev) + Dawn runtime deps (Vulkan loader)
    sudo apt-get install -y clang lld cmake ninja-build git pkg-config python3 \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev \
        libwayland-dev wayland-protocols libdecor-0-dev libegl-dev libgl-dev \
        libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev libdbus-1-dev libusb-1.0-0-dev \
        libvulkan-dev mesa-vulkan-drivers vulkan-tools
    exit 0
fi

export CC=clang CXX=clang++
if [ ! -f "$root/external/aurora/build_linux/build.ninja" ] || [ -n "$AURORA_RECONFIGURE" ]; then
    cmake -S "$root/external/aurora" -B "$root/external/aurora/build_linux" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DAURORA_RVL=ON -DAURORA_ENABLE_DVD=OFF -DAURORA_ENABLE_CARD=OFF -DAURORA_ENABLE_THP=OFF \
        -DAURORA_ENABLE_EXAMPLES=OFF -DAURORA_ENABLE_TESTS=OFF -DAURORA_DAWN_PROVIDER=package -DAURORA_SDL3_PROVIDER=vendor
fi
cmake --build "$root/external/aurora/build_linux"

case "$image" in
    vanilla) dir=build_linux; opts= ;;
    pplus) dir=build_linux_pplus; opts=-DPM_PPLUS=ON ;;
    rex) dir=build_linux_rex; opts=-DPM_REX=ON ;;
    *) echo "unknown image $image"; exit 1 ;;
esac
cmake -S "$root/runtime" -B "$root/runtime/$dir" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo $opts
cmake --build "$root/runtime/$dir" --target projectm test_broadway
echo "built runtime/$dir/projectm"
