#!/bin/sh
# Fetch the pinned third-party sources used by the build into third_party/ (never committed):
#   - dxvk-native (zlib, Direct3D 11 -> Vulkan) at tag native-1.9.2b
#   - DXVK 2.7.1 (zlib) with its Vulkan-Headers, SPIRV-Headers and mingw-directx-headers submodules
#     (EXP build, DXVK_MAJOR=2)
#   - SDL 3.2.12 (zlib, Android window/input/gamepad/audio)
#   - stb_vorbis.c (public domain / MIT) at a pinned nothings/stb commit, used by runtime/src/vorbis.c
#   - libadrenotools + liblinkernsbypass (BSD-2-Clause), to load a player-supplied Vulkan driver on Android
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TP=$ROOT/third_party

DXVK_REPO=https://github.com/Joshua-Ashton/dxvk-native.git
DXVK_TAG=native-1.9.2b
STB_COMMIT=033efa1bcb750136ac98e997d53833b758e0089b
ADRENOTOOLS_COMMIT=8fae8ce254dfc1344527e05301e43f37dea2df80
LINKERNSBYPASS_COMMIT=aa3975893d83ef1bc84c321ec60c65fbf1287887
DXVK2_TAG=v2.7.1
DXVK2_DIRECTX=9df86f2341616ef1888ae59919feaa6d4fad693d   # the submodule commits of v2.7.1
DXVK2_VULKAN=234c4b7370a8ea3239a214c9e871e4b17c89f4ab
DXVK2_SPIRV=8b246ff75c6615ba4532fe4fde20f1be090c3764

mkdir -p "$TP/dl"
cd "$TP"
get() { [ -s "$2" ] || curl -fsSL -o "$2" "$1"; }

if [ ! -d dxvk-native/.git ]; then
  git clone -q --depth 1 --branch "$DXVK_TAG" "$DXVK_REPO" dxvk-native
  echo "dxvk-native $DXVK_TAG"
fi

[ -f dxvk-2.7.1/include/vulkan/include/vulkan/vulkan.h ] || {
  rm -rf dxvk-2.7.1 && mkdir -p dxvk-2.7.1
  get "https://codeload.github.com/doitsujin/dxvk/tar.gz/refs/tags/$DXVK2_TAG" dl/dxvk-2.7.1.tar.gz
  get "https://codeload.github.com/Joshua-Ashton/mingw-directx-headers/tar.gz/$DXVK2_DIRECTX" dl/dxvk2-directx.tar.gz
  get "https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/$DXVK2_VULKAN" dl/dxvk2-vulkan.tar.gz
  get "https://codeload.github.com/KhronosGroup/SPIRV-Headers/tar.gz/$DXVK2_SPIRV" dl/dxvk2-spirv.tar.gz
  tar xzf dl/dxvk-2.7.1.tar.gz -C dxvk-2.7.1 --strip-components=1
  for s in directx:include/native/directx vulkan:include/vulkan spirv:include/spirv; do
    mkdir -p "dxvk-2.7.1/${s#*:}" && tar xzf "dl/dxvk2-${s%%:*}.tar.gz" -C "dxvk-2.7.1/${s#*:}" --strip-components=1
  done
  echo "dxvk $DXVK2_TAG"
}

[ -d SDL3-3.2.12 ] || {
  get https://github.com/libsdl-org/SDL/releases/download/release-3.2.12/SDL3-3.2.12.tar.gz dl/SDL3-3.2.12.tar.gz
  tar xzf dl/SDL3-3.2.12.tar.gz
}

[ -s stb/stb_vorbis.c ] || {
  mkdir -p stb
  get "https://raw.githubusercontent.com/nothings/stb/$STB_COMMIT/stb_vorbis.c" stb/stb_vorbis.c
  echo "stb_vorbis $STB_COMMIT"
}

[ -f libadrenotools/lib/linkernsbypass/CMakeLists.txt ] || {
  rm -rf libadrenotools
  get "https://github.com/bylaws/libadrenotools/archive/$ADRENOTOOLS_COMMIT.tar.gz" dl/libadrenotools.tar.gz
  get "https://github.com/bylaws/liblinkernsbypass/archive/$LINKERNSBYPASS_COMMIT.tar.gz" dl/liblinkernsbypass.tar.gz
  tar xzf dl/libadrenotools.tar.gz && mv "libadrenotools-$ADRENOTOOLS_COMMIT" libadrenotools
  rm -rf libadrenotools/lib/linkernsbypass
  tar xzf dl/liblinkernsbypass.tar.gz && mv "liblinkernsbypass-$LINKERNSBYPASS_COMMIT" libadrenotools/lib/linkernsbypass
  echo "libadrenotools $ADRENOTOOLS_COMMIT, liblinkernsbypass $LINKERNSBYPASS_COMMIT"
}

echo "third_party ready"
