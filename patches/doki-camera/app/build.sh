#!/bin/bash
# Run from the sources directory. Requires a built Android tree in ANDROID_BUILD_TOP.
set -euo pipefail
export JAVA_HOME="${ANDROID_BUILD_TOP:?}/prebuilts/jdk/jdk21/linux-x86"
export PATH="$JAVA_HOME/bin:$ANDROID_BUILD_TOP/out/host/linux-x86/bin:$PATH"
sdk="$ANDROID_BUILD_TOP/prebuilts/sdk/current/public/android.jar"
out=$(mktemp -d)
trap 'rm -r -- "$out"' EXIT
mkdir "$out/classes"
aapt2 compile --dir res -o "$out/res.zip"
aapt2 link -I "$sdk" --manifest AndroidManifest.xml -o "$out/Doki.apk" "$out/res.zip"
javac --release 11 -cp "$sdk" -d "$out/classes" DokiCamera.java
d8 --lib "$sdk" --min-api 33 --output "$out" "$out"/classes/dev/doki/stereo/*.class
(cd "$out" && zip -q Doki.apk classes.dex)
zipalign -f 4 "$out/Doki.apk" Doki-aligned.apk
