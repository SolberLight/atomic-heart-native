# liblsfg.so: frame generation (lsfg-vk 1.0.0, MIT) with the shaders of the player's own Lossless.dll.
# A separate shared library, loaded by libmain only when frame generation is on: volk's global vk*
# function pointers stay inside it (hidden visibility, only hp_lsfg_setup/hp_lsfg_next_gipa exported).
cmake_minimum_required(VERSION 3.18)
project(hp_lsfg CXX C)
set(LSFG_SRC "" CACHE PATH "Source prepared by gfx/lsfg/prepare.py")
if(NOT EXISTS "${LSFG_SRC}/sources.cmake")
  message(FATAL_ERROR "Run gfx/lsfg/prepare.py first (LSFG_SRC=${LSFG_SRC})")
endif()
file(READ "${LSFG_SRC}/PREPARE_SHA256" HAVE_SHA)
string(STRIP "${HAVE_SHA}" HAVE_SHA)
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/prepare.py" WANT_SHA)
if(NOT WANT_SHA STREQUAL HAVE_SHA)
  message(FATAL_ERROR "lsfg-vk source is stale: rerun gfx/lsfg/prepare.py")
endif()
include("${LSFG_SRC}/sources.cmake")
add_library(lsfg SHARED ${HP_LSFG_SOURCES} hp_lsfg.cpp)
set_target_properties(lsfg PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON
  C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(lsfg PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
  "${LSFG_SRC}/include" "${LSFG_SRC}/framegen/include" "${LSFG_SRC}/framegen/public"
  "${LSFG_SRC}/thirdparty/volk" "${LSFG_SRC}/thirdparty/pe-parse/pe-parser-library/include"
  "${DXVK_SOURCE}/include/vulkan/include")
# the backend's two LSFG variants each see only their own headers
foreach(f ${HP_LSFG_SOURCES})
  if(f MATCHES "/framegen/v3\\.1_src/")
    set_source_files_properties(${f} PROPERTIES INCLUDE_DIRECTORIES "${LSFG_SRC}/framegen/v3.1_include")
  elseif(f MATCHES "/framegen/v3\\.1p_src/")
    set_source_files_properties(${f} PROPERTIES INCLUDE_DIRECTORIES "${LSFG_SRC}/framegen/v3.1p_include")
  endif()
endforeach()
target_compile_definitions(lsfg PRIVATE VK_USE_PLATFORM_ANDROID_KHR)
target_compile_options(lsfg PRIVATE -O2 -w -fexceptions -frtti)
target_link_libraries(lsfg PRIVATE dl log)
target_link_options(lsfg PRIVATE "-Wl,--exclude-libs,ALL" "-Wl,-Bsymbolic" "-Wl,-z,max-page-size=16384")
