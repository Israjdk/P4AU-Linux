#!/usr/bin/env bash
# Linux (x86-64) build setup for the P4AU port. Everything user-space goes under private/ (gitignored):
#   - Python venv with the recompiler / shader-tool dependencies (capstone lz4 zstandard fonttools)
#   - Vulkan-Headers 1.4.357 (needed by runtime/src/vk_gen.h)
#   - libopus 1.5.2 (hwopus audio decoder)
#   - .NET SDK 10.0.401 (Maxwell -> SPIR-V shader translator harness)
#   - Ryubing/Ryujinx shader translator source (commit a82350bb77, MIT)
#
# System packages (clang, cmake, ninja, pkg-config, SDL3, Vulkan loader, FFmpeg dev libs, patch, python3-venv,
# curl, tar) are checked at the end. Run `tools/setup_linux.sh --system` to install them with apt, pacman or dnf
# (asks for sudo only if not root), then prepare the private tools.
#
# Usage: tools/setup_linux.sh [--system]
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
tp="$root/private/third_party"
mkdir -p "$tp"
cd "$tp"
installSystem=0
[ "${1:-}" = "--system" ] && installSystem=1

run_as_root() {
    if [ "$(id -u)" -eq 0 ]; then
        "$@"
    elif command -v sudo >/dev/null 2>&1; then
        sudo "$@"
    else
        echo "Se necesitan permisos de root (sudo no está disponible). Instala estas dependencias manualmente:" >&2
        echo "  clang cmake ninja pkg-config patch git curl tar xz-utils python3-venv" >&2
        echo "  SDL3 (libsdl3-dev), Vulkan loader + headers, y FFmpeg dev (libavcodec/libavformat/libavutil/libswscale/libswresample)" >&2
        exit 1
    fi
}

if [ "$installSystem" = 1 ]; then
    echo "== Dependencias del sistema"
    if command -v apt-get >/dev/null 2>&1; then
        run_as_root apt-get update
        run_as_root apt-get install -y build-essential clang cmake ninja-build pkg-config patch git curl tar xz-utils \
            python3 python3-venv libsdl3-dev libvulkan1 libvulkan-dev \
            libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev spirv-tools
    elif command -v pacman >/dev/null 2>&1; then
        run_as_root pacman -S --needed --noconfirm base-devel clang cmake ninja pkgconf patch git curl tar xz \
            python sdl3 vulkan-icd-loader vulkan-headers ffmpeg spirv-tools
    elif command -v dnf >/dev/null 2>&1; then
        run_as_root dnf install -y clang cmake ninja-build pkgconf-pkg-config patch git curl tar xz \
            python3 SDL3-devel vulkan-loader vulkan-devel ffmpeg-free-devel spirv-tools
    else
        echo "No reconozco el gestor de paquetes (apt, pacman o dnf). Instala las dependencias a mano (ver README)." >&2
        exit 1
    fi
fi

echo "== Python venv (recomp / shaders)"
if [ ! -x "$root/private/venv/bin/python" ]; then
    python3 -m venv "$root/private/venv"
    "$root/private/venv/bin/pip" install -q --upgrade pip
fi
if ! "$root/private/venv/bin/python" -c "import capstone, lz4, zstandard, fonttools" >/dev/null 2>&1; then
    "$root/private/venv/bin/pip" install -q capstone lz4 zstandard fonttools
fi

echo "== Vulkan-Headers 1.4.357"
if [ ! -d Vulkan-Headers-1.4.357/include/vulkan ]; then
    curl -fsSL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz | tar -xz
fi

echo "== libopus 1.5.2"
if [ ! -f opus-1.5.2/CMakeLists.txt ]; then
    curl -fsSL -o opus.tar.gz https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
    tar -xzf opus.tar.gz
    rm -f opus.tar.gz
fi

echo "== .NET SDK 10.0.401"
if [ ! -x dotnet/dotnet ]; then
    mkdir -p dotnet
    curl -fsSL https://builds.dotnet.microsoft.com/dotnet/Sdk/10.0.401/dotnet-sdk-10.0.401-linux-x64.tar.gz | tar -xz -C dotnet
fi

echo "== Ryubing / Ryujinx shader translator (a82350bb77)"
if [ ! -f ryubing/src/Ryujinx.Graphics.Shader/Ryujinx.Graphics.Shader.csproj ]; then
    mkdir -p ryubing
    curl -fsSL https://codeberg.org/Software_arch/Ryubing/archive/a82350bb77.tar.gz | tar -xz -C ryubing --strip-components=1
fi

echo "== Comprobando dependencias del sistema"
missing=()
for tool in clang clang++ cmake ninja pkg-config patch curl tar python3; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
if ! command -v pkg-config >/dev/null 2>&1 || ! pkg-config --exists libavcodec libavformat libavutil libswscale libswresample; then
    missing+=("FFmpeg dev (libavcodec, libavformat, libavutil, libswscale, libswresample)")
fi
if command -v pkg-config >/dev/null 2>&1 && ! pkg-config --exists sdl3; then
    missing+=("SDL3 (libsdl3-dev / sdl3; o compílala y pasa -DCMAKE_PREFIX_PATH)")
fi
if ! (ldconfig -p 2>/dev/null | grep -q 'libvulkan\.so\.1') \
    && [ ! -f /usr/lib/libvulkan.so.1 ] && [ ! -f /usr/lib/x86_64-linux-gnu/libvulkan.so.1 ] \
    && ! (command -v pkg-config >/dev/null 2>&1 && pkg-config --exists vulkan); then
    missing+=("Vulkan loader/driver del sistema (libvulkan1 + driver Vulkan 1.3)")
fi

if [ "${#missing[@]}" -gt 0 ]; then
    echo "AVISO: faltan dependencias del sistema:"
    for m in "${missing[@]}"; do echo "  - $m"; done
    echo "Ejecuta: bash tools/setup_linux.sh --system"
    echo "(o instala los paquetes equivalentes de tu distribución; ver README)."
else
    echo "Dependencias del sistema OK (incluido FFmpeg)."
fi

echo "Listo. Siguientes pasos:"
echo "  bash games/p4au/tools/prepare_pc.sh <prod.keys> <title.keys> <game.nsp>"
echo "  bash games/p4au/tools/build_pc.sh"
echo "  bash games/p4au/tools/launcher_gui.sh"
