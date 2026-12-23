#!/bin/sh
# One-shot clean-room Android APK build for Atomic Heart (arm64-v8a, Lazy JIT):
#   tools/build.sh --lazy   -> out/AtomicHeart-Android-Lazy-<version>.apk
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

SDK=${ANDROID_SDK:-/sdk}
[ -d "$SDK/ndk/27.3.13750724" ] || { echo "ANDROID_SDK ($SDK) has no ndk/27.3.13750724"; exit 1; }

echo "== 1/6 third-party sources"
sh tools/fetch_deps.sh

echo "== 2/6 build clean-room Cranelift ARM64 JIT (libcfjit.a)"
if [ ! -f jit/target/aarch64-linux-android/release/libcfjit.a ] || [ -n "$FORCE" ]; then
  (cd jit && cargo build --release --target aarch64-linux-android)
fi

# DXVK_MAJOR=2 (this EXP branch's default): DXVK 2.7.1 with graphics pipeline libraries (gfx/dxvk2);
# DXVK_MAJOR=1: DXVK native 1.9.2b (gfx/dxvk), as in the stable releases.
DXVK_MAJOR=${DXVK_MAJOR:-2}
echo "== 3/6 prepare DXVK $DXVK_MAJOR D3D11 & compile built-in Vulkan shaders"
if [ "$DXVK_MAJOR" = 2 ]; then
  SRC=build/dxvk2-src
  WANT=$(cd gfx/dxvk2 && cat prepare.py hp_pipe.h hp_pipe.cpp hp_upscale.h hp_upscale.cpp upscale/hp_fsr_easu.frag upscale/hp_fsr_rcas.frag | sha256sum | cut -d' ' -f1)
  if [ ! -f "$SRC/PREPARE_SHA256" ] || [ "$(cat "$SRC/PREPARE_SHA256")" != "$WANT" ]; then
    python3 gfx/dxvk2/prepare.py third_party/dxvk-2.7.1 "$SRC"
    python3 gfx/dxvk2/shaders.py "$SRC"
  fi
  # frame generation (lsfg-vk 1.0.0 -> liblsfg.so)
  if [ ! -f build/lsfg-src/PREPARE_SHA256 ] || [ "$(cat build/lsfg-src/PREPARE_SHA256)" != "$(sha256sum gfx/lsfg/prepare.py | cut -d' ' -f1)" ]; then
    python3 gfx/lsfg/prepare.py third_party/lsfg-vk-1.0.0 build/lsfg-src
  fi
else
  SRC=build/dxvk-src
  if [ ! -f "$SRC/PREPARE_SHA256" ] || [ "$(cat "$SRC/PREPARE_SHA256")" != "$(sha256sum gfx/dxvk/prepare.py | cut -d' ' -f1)" ]; then
    git config --global --add safe.directory '*' 2>/dev/null || true
    python3 gfx/dxvk/prepare.py third_party/dxvk-native "$SRC"
    python3 gfx/dxvk/shaders.py "$SRC"
  fi
fi

echo "== 4/6 compile native Android libraries (arm64-v8a)"
W64_LAZY_JIT=1 HP_DXVK_MAJOR=$DXVK_MAJOR sh tools/build_android_so.sh

echo "== 5/6 generate procedural launcher icons"
if [ ! -f android/app/src/main/res/mipmap-xxxhdpi/ic_launcher.png ] || [ ! -f docs/icon_512.png ]; then
  python3 tools/make_icon.py android/app/src/main/res
fi

echo "== 6/6 build & sign APK"
if [ -z "$AHPORT_KEYSTORE" ]; then
  KS="$ROOT/work/release.keystore"
  mkdir -p "$ROOT/work"
  if [ ! -f "$KS" ]; then
    keytool -genkeypair -v -keystore "$KS" -storepass android -keypass android \
      -alias ahport -keyalg RSA -keysize 2048 -validity 10000 \
      -dname "CN=AtomicHeartPort, O=LocalBuild" >/dev/null 2>&1
  fi
  export AHPORT_KEYSTORE="$KS" AHPORT_KEYSTORE_PASSWORD=android AHPORT_KEY_ALIAS=ahport AHPORT_KEY_PASSWORD=android
fi
export AHPORT_LAZY_JIT=1
echo "sdk.dir=$SDK" > android/local.properties
(cd android && sh ./gradlew -q --no-daemon assembleRelease)
VER=$(grep -o 'versionName = "[^"]*"' android/app/build.gradle.kts | cut -d'"' -f2)
mkdir -p out
OUT="out/AtomicHeart-Android-Lazy-$VER.apk"
cp android/app/build/outputs/apk/release/app-release.apk "$OUT"
ls -lh "$OUT"
sha256sum "$OUT"
echo "done. Install with: adb install -r $OUT"
