# DXVK 2.7.1 (d3d11 + dxgi + dxbc) for the EXP build of this port.
#   Android arm64: static archive linked into libmain.so
#   Linux host   : static archive for shader/device checks
cmake_minimum_required(VERSION 3.18)
project(hp_dxvk C CXX)
set(DXVK_SOURCE "" CACHE PATH "Source prepared by gfx/dxvk2/prepare.py + shaders.py")
if(NOT EXISTS "${DXVK_SOURCE}/PINNED_REVISION" OR NOT EXISTS "${DXVK_SOURCE}/generated/dxvk_present_frag.h")
  message(FATAL_ERROR "Run gfx/dxvk2/prepare.py and shaders.py first (DXVK_SOURCE=${DXVK_SOURCE})")
endif()
# prepare.py writes the digest of prepare.py + the files it copies (tools/build.sh checks the same)
file(READ "${DXVK_SOURCE}/PREPARE_SHA256" HAVE_SHA)
string(STRIP "${HAVE_SHA}" HAVE_SHA)
execute_process(COMMAND sh -c "cat prepare.py hp_pipe.h hp_pipe.cpp hp_upscale.h hp_upscale.cpp upscale/hp_fsr_easu.frag upscale/hp_fsr_rcas.frag | sha256sum | cut -d' ' -f1"
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" OUTPUT_VARIABLE WANT_SHA OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT WANT_SHA STREQUAL HAVE_SHA)
  message(FATAL_ERROR "DXVK source is stale: rerun gfx/dxvk2/prepare.py")
endif()
include("${DXVK_SOURCE}/sources.cmake")
# hp_lsfg_trans.cpp: DXBC translation for frame generation (gfx/lsfg), with this DXVK's compiler
add_library(hp_dxvk STATIC ${HP_DXVK_SOURCES} hp_wsi.cpp hp_lsfg_trans.cpp)
set_source_files_properties(hp_lsfg_trans.cpp PROPERTIES INCLUDE_DIRECTORIES "${DXVK_SOURCE}/src/dxvk")
target_compile_features(hp_dxvk PUBLIC cxx_std_17)
target_compile_definitions(hp_dxvk PUBLIC DXVK_WSI_HP NOMINMAX)
if(ANDROID)
  target_compile_definitions(hp_dxvk PUBLIC VK_USE_PLATFORM_ANDROID_KHR)
endif()
# src/util: meson adds each library's own folder, and util/com includes "../util/thread.h" through it
target_include_directories(hp_dxvk PUBLIC "${DXVK_SOURCE}" "${DXVK_SOURCE}/include" "${DXVK_SOURCE}/src/util"
  "${DXVK_SOURCE}/include/vulkan/include" "${DXVK_SOURCE}/include/spirv/include"
  "${DXVK_SOURCE}/include/native" "${DXVK_SOURCE}/include/native/windows"
  "${DXVK_SOURCE}/include/native/directx" "${DXVK_SOURCE}/generated")
target_compile_options(hp_dxvk PRIVATE -O2 -w -fvisibility=hidden)
set_property(TARGET hp_dxvk PROPERTY POSITION_INDEPENDENT_CODE ON)
