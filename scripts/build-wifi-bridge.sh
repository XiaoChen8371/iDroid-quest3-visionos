#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the standalone Quest 3 shell-UID Wi-Fi & DNS bridge into build/android/wifi-bridge.
set -e
cd "$(dirname "$0")/.."
SDK="${ANDROID_HOME:-$HOME/dev/env/android-sdk}"
NDK="${ANDROID_NDK:-$SDK/ndk/29.0.14206865}"
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)/bin"
CXX="$TOOLCHAIN/aarch64-linux-android29-clang++"

mkdir -p build/android
"$CXX" -std=c++20 -O2 -Wall -Wextra -fPIE -pie -static-libstdc++ \
  vr/tools/wifi_bridge.cpp \
  -o build/android/wifi-bridge
ls -lh build/android/wifi-bridge
