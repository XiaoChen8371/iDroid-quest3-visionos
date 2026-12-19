#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the immersive OpenXR + Vulkan Quest 3 VR host APK (vr/) into build/vr/visiondroid-vr.apk
# using Android SDK command-line tools and NDK 29 (no Gradle).
set -e
cd "$(dirname "$0")/.."
SDK="${ANDROID_HOME:-$HOME/dev/env/android-sdk}"
NDK="${ANDROID_NDK:-$SDK/ndk/29.0.14206865}"
BT="$SDK/build-tools/$(ls "$SDK/build-tools" | sort -V | tail -1)"
JAR="$SDK/platforms/android-37.0/android.jar"
[ -f "$JAR" ] || JAR="$SDK/platforms/android-37/android.jar"
[ -f "$JAR" ] || { echo "Install Android SDK Platform 37" >&2; exit 1; }

OPENXR_SDK="${OPENXR_SDK:-work/openxr/sdk}"
[ -f "$OPENXR_SDK/lib/arm64-v8a/libopenxr_loader.so" ] || {
  echo "build-vr-apk.sh: missing OpenXR SDK at $OPENXR_SDK" >&2
  exit 1
}

O=build/vr
rm -rf "$O" && mkdir -p "$O/classes" "$O/dex" "$O/gen" "$O/lib/arm64-v8a"

"$BT/aapt2" link --debug-mode -o "$O/base.apk" -I "$JAR" --manifest vr/AndroidManifest.xml \
  --java "$O/gen" --version-code 1 --version-name "0.1-vr"

javac --release 8 -Xlint:-options -cp "$JAR" -d "$O/classes" $(find vr/src "$O/gen" -name '*.java')
find "$O/classes" -name '*.class' > "$O/dex-args.txt"
"$BT/d8" --lib "$JAR" --min-api 29 --output "$O/dex" "@$O/dex-args.txt"
(cd "$O/dex" && zip -q -j ../base.apk classes.dex)

TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)/bin"
CC="$TOOLCHAIN/aarch64-linux-android29-clang"
CXX="$TOOLCHAIN/aarch64-linux-android29-clang++"
"$CXX" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -shared -fPIC \
  -I "$OPENXR_SDK/include" -I kernel \
  vr/jni/xr_host.cpp \
  -L "$OPENXR_SDK/lib/arm64-v8a" -lopenxr_loader \
  -lvulkan -landroid -llog -static-libstdc++ \
  -o "$O/lib/arm64-v8a/libvrhost.so"
"$CC" -O2 -Wall -Wextra -fPIE -pie -o "$O/lib/arm64-v8a/libidroidrelay.so" tools/display-relay.c
cp "$OPENXR_SDK/lib/arm64-v8a/libopenxr_loader.so" "$O/lib/arm64-v8a/"

(cd "$O" && zip -q base.apk lib/arm64-v8a/libvrhost.so lib/arm64-v8a/libopenxr_loader.so lib/arm64-v8a/libidroidrelay.so)

KS="build/debug.keystore"
if [ ! -f "$KS" ]; then
  keytool -genkeypair -keystore "$KS" -storepass android -keypass android \
    -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi
"$BT/zipalign" -f -p 4 "$O/base.apk" "$O/aligned.apk"
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
  --out "$O/visiondroid-vr.apk" "$O/aligned.apk"
rm -f "$O/base.apk" "$O/aligned.apk"
ls -lh "$O/visiondroid-vr.apk"
