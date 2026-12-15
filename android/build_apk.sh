#!/usr/bin/env bash
# Build a game's Android APK on Linux/macOS (the same steps as build_apk.ps1): cmake (NDK) -> lib<game>.so ->
# aapt2 -> javac/d8 -> zipalign -> apksigner. Needs the Android SDK (ANDROID_HOME, default
# private/third_party/android-sdk) with NDK 28.2.13676358 and build-tools 35.0.0, a JDK (JAVA_HOME, default
# private/third_party/jdk), Vulkan headers 1.4.357 (VULKAN_SDK with Include/, default
# private/third_party/vk-android), cmake and ninja.
# Usage: android/build_apk.sh [--game <game>] [--abis arm64-v8a[,x86_64]] [--nce] [--install]
#   --game    a folder under games/, default hades
#   --abis    default arm64-v8a; add x86_64 for the emulator (build dirs ba_<abi>; --nce is arm64-only)
#   --nce     native execution (CMake NX_NCE=ON): the APK holds no game code, it runs the exefs of the player's
#             dump (build in private/<game>/ba_nce, APK in private/<game>/apk_nce)
#   --install install with adb
#
# Two launcher layouts:
#   android/<game>/AndroidManifest.xml (wonder): the launcher lives in android/<game>/ (java/, res/, assets/,
#     importer/ -> libnximport.so) and the translated shaders (private/<game>/spirv -> assets/spirv.zip) go in
#     the APK. The APK carries shaders derived from the player's dump: for private use only.
#   games/<game>/ (p4au, p5r, ...): manifest games/<game>/AndroidManifest.xml, Java in games/<game>/java,
#     icon in games/<game>/icon/res, and the CMake target <game>import -> lib<game>import.so (on-device import,
#     e.g. p4au's ImportActivity). libspirvharness.so (private/build/spirv_harness_android/) is packed when
#     present, so shaders can be translated on the phone. On arm64-v8a the Turnip hook libraries from the
#     adrenotools build are packed next to lib<game>.so.
# LAUNCHER_ONLY=1 builds without lib<game>.so (the UI and the import can be tried, Play cannot start the game).
# No game data, keys or dump content goes into the APK.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
game=hades
abis="arm64-v8a"
install=0
nce=0
while [ $# -gt 0 ]; do
    case "$1" in
        --game) game="$2"; shift 2 ;;
        --abis) abis="$2"; shift 2 ;;
        --nce) nce=1; shift ;;
        --install) install=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
# Hades keeps the layout from before there were other games (private/apk, private/ba).
if [ "$game" = hades ]; then priv="$root/private"; else priv="$root/private/$game"; fi
tp="$root/private/third_party"
sdk="${ANDROID_HOME:-$([ -d "$tp/android-sdk" ] && echo "$tp/android-sdk" || echo "$HOME/Android/Sdk")}"
[ -d "$sdk" ] || { echo "Android SDK not found (set ANDROID_HOME)" >&2; exit 1; }
ndk="$sdk/ndk/28.2.13676358"
bt="$sdk/build-tools/35.0.0"
jar="$sdk/platforms/android-35/android.jar"
if [ -z "${JAVA_HOME:-}" ] && [ -d "$tp/jdk" ]; then JAVA_HOME="$tp/jdk"; export JAVA_HOME; fi
[ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ] && export PATH="$JAVA_HOME/bin:$PATH"
out="$priv/apk"; [ "$nce" = 1 ] && out="$priv/apk_nce"
host="$(uname -s | tr '[:upper:]' '[:lower:]')-x86_64"
export VULKAN_SDK="${VULKAN_SDK:-$([ -d "$tp/vk-android" ] && echo "$tp/vk-android" || brew --prefix vulkan-headers 2>/dev/null || true)}"
[ -n "$VULKAN_SDK" ] && [ -d "$VULKAN_SDK/Include" ] || { echo "VULKAN_SDK/Include (Vulkan headers 1.4.357) not found" >&2; exit 1; }
llvm="$ndk/toolchains/llvm/prebuilt/$host/bin"
nceFlag=OFF; [ "$nce" = 1 ] && nceFlag=ON

# The launcher layout: android/<game>/ (wonder) or games/<game>/ (p4au, p5r, ...).
if [ -f "$root/android/$game/AndroidManifest.xml" ]; then la="$root/android/$game"; minapi=30
elif [ -f "$root/games/$game/AndroidManifest.xml" ]; then la="$root/games/$game"; minapi=29
else la=""; minapi=30; fi
manifest="$root/games/$game/AndroidManifest.xml"
[ -n "$la" ] && manifest="$la/AndroidManifest.xml"

# Native build, one build directory per ABI (like build_apk.ps1: ba_nce, ba, ba_<abi>).
IFS=',' read -ra abiList <<< "$abis"
buildOf() { # abi -> build dir
    if [ "$nce" = 1 ]; then echo "$priv/ba_nce"
    elif [ "$1" = arm64-v8a ]; then echo "$priv/ba"
    else echo "$priv/ba_$1"; fi
}
for abi in "${abiList[@]}"; do
    if [ "$nce" = 1 ] && [ "$abi" != arm64-v8a ]; then echo "--nce is arm64-only (NX_NCE needs an AArch64 host)" >&2; exit 2; fi
    build="$(buildOf "$abi")"
    if [ ! -f "$build/build.ninja" ]; then
        cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
            -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static \
            -DNX_GAME="$game" -DNX_NCE="$nceFlag"
    fi
    targets=("$game")
    if [ "$abi" = arm64-v8a ] && [ "$game" != hades ] && [ "$game" != wonder ] &&
       grep -q "add_library(${game}import" "$root/CMakeLists.txt"; then
        targets+=("${game}import")
    fi
    echo "== build $game ($abi, NX_NCE=$nceFlag): ${targets[*]}"
    cmake --build "$build" --target "${targets[@]}"
done

# Package.
rm -rf "$out"
for abi in "${abiList[@]}"; do
    build="$(buildOf "$abi")"
    mkdir -p "$out/lib/$abi"
    if [ "${LAUNCHER_ONLY:-0}" != 1 ]; then
        "$llvm/llvm-strip" --strip-unneeded -o "$out/lib/$abi/lib$game.so" "$build/lib$game.so"
    fi
done
# Extra native libraries (arm64-v8a): the game's import lib, the shader translator, the Turnip hooks.
if [ "${LAUNCHER_ONLY:-0}" != 1 ]; then
    build="$(buildOf arm64-v8a)"
    if [ -f "$build/lib${game}import.so" ]; then
        "$llvm/llvm-strip" --strip-unneeded -o "$out/lib/arm64-v8a/lib${game}import.so" "$build/lib${game}import.so"
    fi
    harness="$root/private/build/spirv_harness_android/libspirvharness.so"
    if [ -f "$harness" ]; then
        "$llvm/llvm-strip" --strip-unneeded -o "$out/lib/arm64-v8a/libspirvharness.so" "$harness"
    elif [ "$game" != hades ] && [ "$game" != wonder ]; then
        echo "WARNING: no $harness: on-device shader translation is unavailable (PC-side SPIR-V still works)"
    fi
    if [ -d "$build/adrenotools/src/hook" ]; then
        for h in libhook_impl.so libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so; do
            [ -f "$build/adrenotools/src/hook/$h" ] && \
                "$llvm/llvm-strip" --strip-unneeded -o "$out/lib/arm64-v8a/$h" "$build/adrenotools/src/hook/$h"
        done
    fi
fi

# Resources: the shared android/res plus the game's own icon (games/<game>/icon/res, else private/<game>/icon/res
# made from the player's dump); the manifest copy names the icon.
"$bt/aapt2" compile --dir "$root/android/res" -o "$out/res.zip"
resZips=("$out/res.zip")
iconRes=""
[ -d "$root/games/$game/icon/res" ] && iconRes="$root/games/$game/icon/res"
[ -z "$iconRes" ] && [ -d "$priv/icon/res" ] && iconRes="$priv/icon/res"
if [ -n "$iconRes" ]; then
    "$bt/aapt2" compile --dir "$iconRes" -o "$out/icon.zip"
    resZips+=("$out/icon.zip")
    sed 's/<application/<application android:icon="@mipmap\/ic_launcher"/' "$manifest" > "$out/AndroidManifest.xml"
    manifest="$out/AndroidManifest.xml"
fi
# Assets: the launcher's own (android/<game>/assets), plus the translated shaders as assets/spirv.zip with their
# id when private/<game>/spirv/results.tsv exists (never committed; derived from the player's dump).
st="$out/stage"; mkdir -p "$st/assets"
if [ -n "$la" ] && [ -d "$la/assets" ]; then cp -R "$la/assets/." "$st/assets/"; fi
spirv="$priv/spirv"
if [ -f "$spirv/results.tsv" ]; then
    python3 -I - "$spirv" "$st/assets/spirv.zip" "$st/assets/spirv.id" <<'PY'
import hashlib, os, sys, zipfile
src, dst, idf = sys.argv[1:4]
names = sorted(n for n in os.listdir(src) if n.endswith('.spv') or n == 'results.tsv')
h = hashlib.sha256()
with zipfile.ZipFile(dst, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
    for n in names:
        data = open(os.path.join(src, n), 'rb').read()
        h.update(n.encode() + b'\0' + data)
        z.writestr(n, data)
open(idf, 'w').write(h.hexdigest()[:16] + '\n')
print(f'spirv.zip: {len(names)} files, {os.path.getsize(dst) / 1e6:.1f} MB, id {h.hexdigest()[:16]}')
PY
fi
linkArgs=(--manifest "$manifest")
if [ -n "$la" ] && [ "$la" = "$root/android/$game" ]; then
    linkArgs+=(--min-sdk-version 30 --target-sdk-version 35)   # the manifest's own uses-sdk
fi
"$bt/aapt2" link -o "$out/base.apk" -I "$jar" "${linkArgs[@]}" -A "$st/assets" "${resZips[@]}"

# Java of the launcher (android/<game>/java or games/<game>/java): javac against android.jar, d8 to classes.dex.
javaDir=""
[ -n "$la" ] && [ -d "$la/java" ] && javaDir="$la/java"
if [ -n "$javaDir" ]; then
    command -v javac >/dev/null || { echo "a JDK is needed for $javaDir (set JAVA_HOME)" >&2; exit 1; }
    mkdir -p "$st/gen" "$st/classes" "$st/dex"
    find "$javaDir" "$st/gen" -name '*.java' > "$st/sources.txt"
    javac -nowarn -encoding UTF-8 --release 11 -cp "$jar" -d "$st/classes" @"$st/sources.txt"
    (cd "$st/classes" && find . -name '*.class' > ../classes.txt && "$bt/d8" --release --min-api "$minapi" --lib "$jar" --output "$st/dex" @../classes.txt)
    python3 - "$out/base.apk" "$st/dex/classes.dex" <<'PY'
import sys, zipfile
apk, dex = sys.argv[1:3]
with zipfile.ZipFile(apk, 'a', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(dex, 'classes.dex')
PY
fi
# The native libraries (zip is not assumed; python3 is already needed for spirv.zip above).
if [ -d "$out/lib" ]; then
    (cd "$out" && find lib -type f > libfiles.txt && python3 - base.apk libfiles.txt <<'PY'
import sys, zipfile
apk, lst = sys.argv[1:3]
with zipfile.ZipFile(apk, 'a', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for line in open(lst):
        p = line.strip()
        if p: z.write(p, p)
PY
    rm -f libfiles.txt)
fi

# Sign with the debug keystore (created on first use).
ks="$HOME/.android/debug.keystore"
if [ ! -f "$ks" ]; then
    mkdir -p "$HOME/.android"
    keytool -genkeypair -keystore "$ks" -storepass android -keypass android -alias androiddebugkey \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null
fi
"$bt/zipalign" -f -p 4 "$out/base.apk" "$out/aligned.apk"
"$bt/apksigner" sign --ks "$ks" --ks-pass pass:android --key-pass pass:android --out "$out/$game.apk" "$out/aligned.apk"
"$bt/apksigner" verify "$out/$game.apk"
echo "APK: $out/$game.apk ($(du -h "$out/$game.apk" | cut -f1))"

if [ "$install" = 1 ]; then "$sdk/platform-tools/adb" install -r "$out/$game.apk"; fi
