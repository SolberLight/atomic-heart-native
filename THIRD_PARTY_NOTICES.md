# Third-Party Notices

This repository contains clean-room runtime, launcher, build tooling, and JIT glue code licensed under the MIT License (see `LICENSE`). It contains **no** copyrighted game binaries or game assets from *Scarlet Nexus* (© BANDAI NAMCO Entertainment Inc.).

Building the Android APK fetches and links the following open-source third-party projects:

## Cranelift (`cranelift-codegen`, `cranelift-frontend`)
- **Project**: Bytecode Alliance / Wasmtime — <https://github.com/bytecodealliance/wasmtime>
- **License**: Apache License 2.0 with LLVM Exception
- **Usage**: On-device x86-64 → ARM64 / x86-64 code generation in the clean-room Lazy JIT (`jit/`).

## `iced-x86`
- **Project**: <https://github.com/icedland/iced>
- **License**: MIT License
- **Usage**: x86-64 instruction decoding in `jit/`.

## DXVK 2.7.1
- **Project**: <https://github.com/doitsujin/dxvk>, with its submodules Vulkan-Headers (Apache-2.0 / MIT),
  SPIRV-Headers (MIT) and mingw-directx-headers (public domain / MinGW-w64 license)
- **License**: zlib/libpng License
- **Usage**: Direct3D 11 & DXGI translation layer over Vulkan (Android WSI and patches in `gfx/dxvk2/`).

## DXVK Native 1.9.2b
- **Project**: <https://github.com/Joshua-Ashton/dxvk-native> (upstream <https://github.com/doitsujin/dxvk>)
- **License**: zlib/libpng License
- **Usage**: the same role, only in builds made with `DXVK_MAJOR=1` (Android WSI in `gfx/dxvk/`).

## lsfg-vk 1.0.0 (frame generation, off by default)
- **Project**: <https://github.com/PancakeTAS/lsfg-vk> (v1.0.0, the last MIT-licensed release), with its submodules
  pe-parse (<https://github.com/trailofbits/pe-parse>, MIT) and volk (<https://github.com/zeux/volk>, MIT)
- **License**: MIT License
- **Usage**: Vulkan layer and frame generation backend in `liblsfg.so` (patched for Android in `gfx/lsfg/`). The frame
  generation shaders are read at run time from the player's own copy of Lossless Scaling (`Lossless.dll`); no part
  of Lossless Scaling is included in this repository or in the APK.

## AMD FidelityFX Super Resolution 1.0
- **Project**: <https://github.com/GPUOpen-Effects/FidelityFX-FSR>
- **License**: MIT License
- **Usage**: `ffx_a.h` / `ffx_fsr1.h`, fetched at build time, for the FSR 1 upscaler of the present path
  (`gfx/dxvk2/upscale/`, `gfx/dxvk2/hp_upscale.cpp`).

## Snapdragon Game Super Resolution 1
- **Project**: <https://github.com/SnapdragonGameStudios/snapdragon-gsr>
- **License**: BSD 3-Clause License (Qualcomm Innovation Center, Inc.)
- **Usage**: `sgsr1_shader_mobile.frag`, fetched at build time and given DXVK's binding layout by
  `gfx/dxvk2/prepare.py`, for the Snapdragon GSR upscaler of the present path.

## SDL3 (3.2.12)
- **Project**: <https://github.com/libsdl-org/SDL>
- **License**: zlib License
- **Usage**: Android Activity/window lifecycle, touch/mouse/gamepad input, and audio playback (`android/`).

## libadrenotools and liblinkernsbypass
- **Project**: <https://github.com/bylaws/libadrenotools>, <https://github.com/bylaws/liblinkernsbypass>
- **License**: BSD 2-Clause License (Copyright (c) 2021, Billy Laws)
- **Usage**: Loads a Vulkan driver the player supplies (for example Mesa Turnip) instead of the system driver on Android, when one is selected. No driver is included in the APK.

## `stb_vorbis` / `stb`
- **Project**: <https://github.com/nothings/stb>
- **License**: MIT / Public Domain (Unlicense)
- **Usage**: Optional runtime utility headers.

## Game Trademarks & Copyright
*Scarlet Nexus* is a trademark and copyrighted work of BANDAI NAMCO Entertainment Inc. Unreal Engine is a trademark or registered trademark of Epic Games, Inc. This is an independent, unofficial open-source compatibility project and is not affiliated with or endorsed by BANDAI NAMCO Entertainment Inc., BANDAI NAMCO Studios Inc., or Epic Games, Inc. You must own a legal PC copy of the game to supply the game files. The game starts only after the player's Steam account has confirmed ownership of the game (Steam sign-in); the game files are never modified.
