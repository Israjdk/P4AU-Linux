#!/usr/bin/env bash
# Set up the Linux build environment for the Android APK (and the host tests) under private/ (gitignored):
#   - Python venv with the recomp/translator dependencies (capstone lz4 zstandard fonttools)
#   - JDK 17 (javac for the launcher, keytool for the debug keystore, java for sdkmanager)
#   - Android SDK: cmdline-tools, platform-tools (adb), build-tools 35.0.0, platforms;android-35,
#     NDK 28.2.13676358 (the exact version android/build_apk.sh expects)
#   - Vulkan-Headers 1.4.357 at private/third_party/vk-android/Include (VULKAN_SDK, capital I)
#   - libopus 1.5.2 (hwopus audio; without it the decoder gives silence)
# Usage: tools/setup_android_linux.sh [--skip-sdk]   (--skip-sdk: only the venv + headers + opus)
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
tp="$root/private/third_party"
mkdir -p "$tp"
cd "$tp"
skipSdk=0
[ "${1:-}" = "--skip-sdk" ] && skipSdk=1

# Python venv (host tests, recomp, shader tools).
if [ ! -x "$root/private/venv/bin/python" ]; then
    python3 -m venv "$root/private/venv"
    "$root/private/venv/bin/pip" install -q --upgrade pip
    "$root/private/venv/bin/pip" install -q capstone lz4 zstandard fonttools
fi

# JDK 17 (Temurin tarball, no root needed).
if [ ! -x jdk/bin/java ]; then
    echo "== JDK 17"
    curl -sSL -o jdk.tar.gz "https://api.adoptium.net/v3/binary/latest/17/ga/linux/x64/jdk/hotspot/normal/eclipse"
    mkdir -p jdk && tar -xzf jdk.tar.gz -C jdk --strip-components=1
    jdk/bin/java -version
fi

# Vulkan headers 1.4.357 with the capital-I Include/ layout the NDK build wants (VULKAN_SDK).
if [ ! -d vk-android/Include/vulkan ]; then
    echo "== Vulkan-Headers 1.4.357"
    curl -sSL -o vk.tar.gz https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz
    tar -xzf vk.tar.gz
    mkdir -p vk-android && cp -r Vulkan-Headers-1.4.357/include vk-android/Include
fi

# libopus 1.5.2 for hwopus (CMake adds it when private/third_party/opus-1.5.2 exists).
if [ ! -f opus-1.5.2/CMakeLists.txt ]; then
    echo "== libopus 1.5.2"
    curl -sSL -o opus.tar.gz https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
    tar -xzf opus.tar.gz
fi

if [ "$skipSdk" = 1 ]; then echo "done (venv, jdk, vulkan headers, opus)."; exit 0; fi

# Android SDK + NDK (needs java, from the JDK above).
export JAVA_HOME="$PWD/jdk"
export ANDROID_HOME="$PWD/android-sdk"
if [ ! -d android-sdk/cmdline-tools/latest/bin ]; then
    echo "== Android cmdline-tools"
    curl -sSL -o cmdtools.zip https://dl.google.com/android/repository/commandlinetools-linux-13114758_latest.zip
    mkdir -p android-sdk/cmdline-tools
    unzip -q -o cmdtools.zip -d android-sdk/cmdline-tools
    mv android-sdk/cmdline-tools/cmdline-tools android-sdk/cmdline-tools/latest
fi
sm=android-sdk/cmdline-tools/latest/bin/sdkmanager
yes | $sm --sdk_root="$ANDROID_HOME" --licenses > /dev/null
if [ ! -d android-sdk/ndk/28.2.13676358 ]; then
    echo "== NDK 28.2.13676358 (big download)"
    $sm --sdk_root="$ANDROID_HOME" "ndk;28.2.13676358"
fi
for p in platform-tools "build-tools;35.0.0" "platforms;android-35"; do
    $sm --sdk_root="$ANDROID_HOME" "$p"
done
echo "done. Build the APK with:"
echo "  ANDROID_HOME=$ANDROID_HOME JAVA_HOME=$JAVA_HOME VULKAN_SDK=$PWD/vk-android \\"
echo "    bash android/build_apk.sh --game p4au --nce"
