#!/bin/sh
# Fetch the pinned third-party sources used by the build into third_party/ (never committed):
#   - dxvk-native (zlib, Direct3D 11 -> Vulkan) at tag native-1.9.2b
#   - DXVK 2.7.1 (zlib) with its Vulkan-Headers, SPIRV-Headers and mingw-directx-headers submodules
#     (EXP build, DXVK_MAJOR=2)
#   - SDL 3.2.12 (zlib, Android window/input/gamepad/audio)
#   - stb_vorbis.c (public domain / MIT) at a pinned nothings/stb commit, used by runtime/src/vorbis.c
#   - libadrenotools + liblinkernsbypass (BSD-2-Clause), to load a player-supplied Vulkan driver on Android
#   - lsfg-vk 1.0.0 (MIT, the last MIT release) with pe-parse (MIT) and volk (MIT): frame generation from the
#     player's own Lossless Scaling copy (gfx/lsfg). Its dxbc submodule repository no longer exists; the port
#     translates the shaders with DXVK 2.7.1's DXBC compiler instead.
#   - AMD FidelityFX FSR 1.0 (MIT) and Qualcomm Snapdragon Game Super Resolution 1 (BSD-3-Clause): the spatial
#     upscalers of the present path (gfx/dxvk2/hp_upscale.cpp), shaders compiled at build time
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
LSFG_COMMIT=7113d7d02da9fc9df5cb3b03230d1f7de86f7056      # lsfg-vk v1.0.0
LSFG_PEPARSE=31ac5966503689d5693cd9fb520bd525a8710e17     # its submodule commits
LSFG_VOLK=be3dbd49bf77052665e96b6c7484af855e7e5f67
FSR1_COMMIT=a21ffb8f6c13233ba336352bdff293894c706575      # GPUOpen-Effects/FidelityFX-FSR (last commit)
SGSR_COMMIT=d926f074bcb9d714e179f1ce0fcb9ee2eeb5074e      # SnapdragonGameStudios/snapdragon-gsr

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

[ -f lsfg-vk-1.0.0/framegen/public/lsfg_3_1.hpp ] && [ -f lsfg-vk-1.0.0/thirdparty/volk/volk.h ] || {
  rm -rf lsfg-vk-1.0.0 && mkdir -p lsfg-vk-1.0.0/thirdparty/pe-parse lsfg-vk-1.0.0/thirdparty/volk
  get "https://codeload.github.com/PancakeTAS/lsfg-vk/tar.gz/$LSFG_COMMIT" dl/lsfg-vk-1.0.0.tar.gz
  get "https://codeload.github.com/trailofbits/pe-parse/tar.gz/$LSFG_PEPARSE" dl/lsfg-pe-parse.tar.gz
  get "https://codeload.github.com/zeux/volk/tar.gz/$LSFG_VOLK" dl/lsfg-volk.tar.gz
  tar xzf dl/lsfg-vk-1.0.0.tar.gz -C lsfg-vk-1.0.0 --strip-components=1
  tar xzf dl/lsfg-pe-parse.tar.gz -C lsfg-vk-1.0.0/thirdparty/pe-parse --strip-components=1
  tar xzf dl/lsfg-volk.tar.gz -C lsfg-vk-1.0.0/thirdparty/volk --strip-components=1
  echo "$LSFG_COMMIT" > lsfg-vk-1.0.0/PINNED_REVISION
  echo "lsfg-vk 1.0.0"
}

[ -s upscalers/fsr1/ffx_fsr1.h ] && [ -s upscalers/sgsr1/sgsr1_shader_mobile.frag ] || {
  mkdir -p upscalers/fsr1 upscalers/sgsr1
  F=https://raw.githubusercontent.com/GPUOpen-Effects/FidelityFX-FSR/$FSR1_COMMIT
  get "$F/ffx-fsr/ffx_a.h" upscalers/fsr1/ffx_a.h
  get "$F/ffx-fsr/ffx_fsr1.h" upscalers/fsr1/ffx_fsr1.h
  get "$F/license.txt" upscalers/fsr1/LICENSE.txt
  G=https://raw.githubusercontent.com/SnapdragonGameStudios/snapdragon-gsr/$SGSR_COMMIT
  get "$G/sgsr/v1/include/glsl/sgsr1_shader_mobile.frag" upscalers/sgsr1/sgsr1_shader_mobile.frag
  get "$G/LICENSE" upscalers/sgsr1/LICENSE
  echo "fsr1 $FSR1_COMMIT, sgsr1 $SGSR_COMMIT" > upscalers/PINNED
  echo "upscalers: FSR 1, Snapdragon GSR 1"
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
