#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
BT="$SDK/build-tools/35.0.0"
PLATFORM_JAR="$SDK/platforms/android-35/android.jar"

BUILD="$DIR/build"
rm -rf "$BUILD"
mkdir -p "$BUILD/res" "$BUILD/gen" "$BUILD/classes" "$BUILD/dex"

"$BT/aapt2" compile --dir "$DIR/res" -o "$BUILD/res.zip"
"$BT/aapt2" link \
  -I "$PLATFORM_JAR" \
  --manifest "$DIR/AndroidManifest.xml" \
  --java "$BUILD/gen" \
  -o "$BUILD/unsigned.apk" \
  "$BUILD/res.zip"

javac --release 11 \
  -cp "$PLATFORM_JAR" \
  -d "$BUILD/classes" \
  $(find "$BUILD/gen" "$DIR/src" -name '*.java')

"$BT/d8" --min-api 29 --lib "$PLATFORM_JAR" --output "$BUILD/dex" \
  $(find "$BUILD/classes" -name '*.class')

cp "$BUILD/unsigned.apk" "$BUILD/unaligned.apk"
(cd "$BUILD/dex" && zip -q -j "$BUILD/unaligned.apk" classes*.dex)

"$BT/zipalign" -f -p 4 "$BUILD/unaligned.apk" "$DIR/usblink-client.apk"

KEYSTORE="$DIR/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -v -keystore "$KEYSTORE" -storepass android \
    -alias usblink -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=USBLink,O=Local,C=VN" >/dev/null 2>&1
fi

"$BT/apksigner" sign \
  --ks "$KEYSTORE" \
  --ks-pass pass:android \
  --key-pass pass:android \
  "$DIR/usblink-client.apk"

ls -lh "$DIR/usblink-client.apk"
