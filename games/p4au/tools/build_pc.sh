#!/usr/bin/env bash
# Linux/macOS build of P4AU for debugging on the PC (the same as build_pc.cmd on Windows).
# Output: private/p4au/build/p4au. Needs the recompiled code in private/p4au/gen first
# (games/p4au/tools/prepare_pc.sh does import + recomp + shaders), clang, cmake, ninja, SDL3
# (find_package(SDL3 CONFIG); the distro's is fine) and Vulkan headers 1.4.357:
#   tools/setup_android_linux.sh --skip-sdk fetches them to private/third_party/Vulkan-Headers-1.4.357.
# Usage: games/p4au/tools/build_pc.sh [ninja args...]      (e.g. build_pc.sh -j8)
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$root"
tp="$root/private/third_party"
vk="${NX_VULKAN_INCLUDE:-$tp/Vulkan-Headers-1.4.357/include}"
if [ ! -d "$vk/vulkan" ]; then
    echo "Vulkan headers not found at $vk (run tools/setup_android_linux.sh --skip-sdk, or set NX_VULKAN_INCLUDE)" >&2
    exit 1
fi
if [ ! -f private/p4au/build/build.ninja ]; then
    CC=clang CXX=clang++ cmake -S . -B private/p4au/build -G Ninja -DNX_GAME=p4au -DCMAKE_BUILD_TYPE=Release \
        -DNX_VULKAN_INCLUDE="$vk"
fi
ninja -C private/p4au/build "$@"
