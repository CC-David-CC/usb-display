#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/.local/opt/android-sdk}"
BT="$SDK/build-tools/34.0.0"
PLATFORM="$SDK/platforms/android-34/android.jar"
BUILD="$ROOT/android/build"
mkdir -p "$BUILD/classes" "$BUILD/gen"
"$BT/aapt" package -f -m -J "$BUILD/gen" -M "$ROOT/android/app/src/main/AndroidManifest.xml" \
  -S "$ROOT/android/app/src/main/res" -I "$PLATFORM" -F "$BUILD/resources.apk"
find "$ROOT/android/app/src/main/java" "$BUILD/gen" -name '*.java' > "$BUILD/sources.txt"
javac -source 8 -target 8 -bootclasspath "$PLATFORM" -d "$BUILD/classes" @"$BUILD/sources.txt"
"$BT/d8" --lib "$PLATFORM" --output "$BUILD" $(find "$BUILD/classes" -name '*.class')
cp "$BUILD/resources.apk" "$BUILD/unsigned.apk"
(cd "$BUILD" && zip -q unsigned.apk classes.dex)
KEYSTORE="$ROOT/android/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -keystore "$KEYSTORE" -storepass android -keypass android \
    -alias usbdisplay -keyalg RSA -keysize 2048 -validity 10000 \
    -dname 'CN=USB Display Debug, OU=Local, O=Local, L=Local, ST=Local, C=US' >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --out "$ROOT/android/UsbDisplayReceiver.apk" "$BUILD/unsigned.apk"
"$BT/apksigner" verify "$ROOT/android/UsbDisplayReceiver.apk"
ls -lh "$ROOT/android/UsbDisplayReceiver.apk"
