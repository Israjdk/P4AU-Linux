#!/usr/bin/env bash
# Prepare P4AU's PC data from the player's own dump (Linux/macOS; the same steps as PROGRESO.md's commands on
# Windows): import the NSP/XCI with the keys, recompile main/sdk to C++, extract and translate the BNSH shaders
# to SPIR-V. Everything lands in private/p4au (gitignored; never share it or any build made from it).
#
# Usage: games/p4au/tools/prepare_pc.sh <prod.keys> <title.keys> <game.nsp|.xci> [--skip-import]
#   --skip-import   reuse the existing private/p4au (only recomp/shaders)
# Needs: the host importer built (cmake -S android/wonder/importer -B private/build/importer && ninja -C ...),
#   the Python venv, .NET SDK 10, Vulkan-Headers/libopus and the Ryubing checkout in private/third_party
#   (bash tools/setup_linux.sh downloads all of them), FFmpeg dev libs for the later build, and `patch`.
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$root"
P="$root/private/venv/bin/python"
keys="$1"; tkeys="$2"; nsp="$3"
skipImport=0; [ "${4:-}" = "--skip-import" ] && skipImport=1
title=010075A016A3A000   # P4AU US 1.0.0 (v0)

if [ "$skipImport" = 0 ]; then
    if [ ! -x private/build/importer/nximport ]; then
        cmake -S android/wonder/importer -B private/build/importer -G Ninja
        ninja -C private/build/importer
    fi
    echo "== import (~2.5 min for the NSP, 9,061 files, ~15.5 GB)"
    private/build/importer/nximport --exefs --title "$title" --out private/p4au "$keys" "$tkeys" "$nsp"
fi

echo "== recomp main (~25 s)"
$P -m recomp private/p4au/exefs/main private/p4au/gen/main --name main --base 0x4000000000
echo "== recomp sdk (~25 s)"
$P -m recomp private/p4au/exefs/sdk  private/p4au/gen/sdk  --name sdk  --base 0x4010000000

echo "== extract BNSH shaders"
$P games/p4au/tools/bnsh_shaders.py private/p4au/extract/romfs/data/shader private/p4au/shaders_extracted/bnsh

echo "== build the SPIR-V harness (.NET 10)"
export DOTNET_ROOT="$root/private/third_party/dotnet"
export PATH="$DOTNET_ROOT:$PATH" DOTNET_CLI_TELEMETRY_OPTOUT=1
dotnet build tools/maxwell/spirv_harness/SpirvHarness.csproj -c Release -m:2

echo "== translate shaders to SPIR-V (expect 336 blocks, 0 failures for P4AU 1.0.0)"
H="$root/private/build/spirv_harness/bin/Release/net10.0/spirv_harness.dll"
dotnet "$H" --batch private/p4au/shaders_extracted --out private/p4au/spirv --jobs "$(nproc)" --no-val

echo "done. Build the PC binary with: games/p4au/tools/build_pc.sh"
