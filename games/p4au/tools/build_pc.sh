#!/usr/bin/env bash
# Linux build of P4AU.
# Output: private/p4au/build/p4au (plus p4au_launcher and netplay_relay). Needs the recompiled code in
# private/p4au/gen first (games/p4au/tools/prepare_pc.sh does import + recomp + shaders), clang, cmake,
# ninja, pkg-config, SDL3 (find_package(SDL3 CONFIG); the distro's is fine), Vulkan headers 1.4.357 and the
# FFmpeg development libraries (libavcodec, libavformat, libavutil, libswscale, libswresample):
#   bash tools/setup_linux.sh          fetches the private tools into private/third_party
#   bash tools/setup_linux.sh --system installs system packages (incl. FFmpeg dev) + private tools
# Usage: games/p4au/tools/build_pc.sh [ninja args...]      (e.g. build_pc.sh -j8)
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$root"
tp="$root/private/third_party"
vk="${NX_VULKAN_INCLUDE:-$tp/Vulkan-Headers-1.4.357/include}"
if [ ! -d "$vk/vulkan" ]; then
    for d in /usr/include /usr/local/include; do
        if [ -d "$d/vulkan" ]; then vk="$d"; break; fi
    done
fi
if [ ! -d "$vk/vulkan" ]; then
    echo "Vulkan headers not found at $vk (run bash tools/setup_linux.sh, or set NX_VULKAN_INCLUDE)" >&2
    exit 1
fi
if ! command -v pkg-config >/dev/null 2>&1; then
    echo "pkg-config not found. Install pkg-config/pkgconf (or run bash tools/setup_linux.sh --system)" >&2
    exit 1
fi
if ! pkg-config --exists libavcodec libavformat libavutil libswscale libswresample; then
    echo "FFmpeg development libraries not found (libavcodec, libavformat, libavutil, libswscale, libswresample)." >&2
    echo "Install FFmpeg dev packages (Debian/Ubuntu: libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev;" >&2
    echo "Arch: ffmpeg; Fedora: ffmpeg-free-devel/ffmpeg-devel) or run bash tools/setup_linux.sh --system" >&2
    exit 1
fi
if [ ! -f private/p4au/build/build.ninja ]; then
    CC=clang CXX=clang++ cmake -S . -B private/p4au/build -G Ninja -DNX_GAME=p4au -DCMAKE_BUILD_TYPE=Release \
        -DNX_VULKAN_INCLUDE="$vk"
fi
ninja -C private/p4au/build "$@"
