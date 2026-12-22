/*
 * modules_lazy.c - Clean-room module layout table for the Atomic Heart Lazy JIT build.
 * Every module is loaded from the player's own PC copy at runtime; nothing here contains game code.
 *
 * The executable comes first (it is required). The DLLs after it ship with the game and are mapped and
 * JIT-compiled like the executable, so its imports and LoadLibrary calls resolve to them. DLLs the runtime
 * implements natively are not listed: steam_api64.dll (steam.c), XAudio2_9Redist.dll (xaudio2.c),
 * dbghelp.dll, and GFSDK_Aftermath_Lib.x64.dll
 * (plus the NVIDIA DLSS/Streamline/GFN plugin DLLs, which Unreal only loads on NVIDIA hardware) (NVIDIA-only; Unreal skips it on other GPUs).
 * A listed DLL that is missing from the copy is skipped; only the executable is mandatory.
 */
#ifdef W64_LAZY_JIT
#include "w64_gen.h"

static const uint32_t k_zero_disp = 0;

#define PHYSX "Engine/Binaries/ThirdParty/PhysX3/Win64/VS2015/"
#define SNAPPERS "AtomicHeart/Plugins/SnappersFacialRigLogic/Source/ThirdParty/Snappers/x64/"
#define DLL(name, path, slot) { name, path, 0x180000000ull + 0x2000000ull * (slot), NULL, &k_zero_disp, NULL, 0 }

const w64_modspec_t w64_modspecs[] = {
    { "AtomicHeart-Win64-Shipping", "AtomicHeart/Binaries/Win64/AtomicHeart-Win64-Shipping.exe", 0x140000000ull, NULL, &k_zero_disp, NULL, 0 },
    DLL("PxFoundation_x64.dll",        PHYSX "PxFoundation_x64.dll", 1),
    DLL("PxPvdSDK_x64.dll",            PHYSX "PxPvdSDK_x64.dll", 2),
    DLL("PhysX3Common_x64.dll",        PHYSX "PhysX3Common_x64.dll", 3),
    DLL("PhysX3_x64.dll",              PHYSX "PhysX3_x64.dll", 4),
    DLL("PhysX3Cooking_x64.dll",       PHYSX "PhysX3Cooking_x64.dll", 5),
    DLL("NvCloth_x64.dll",             PHYSX "NvCloth_x64.dll", 6),
    DLL("ApexFramework_x64.dll",       PHYSX "ApexFramework_x64.dll", 7),
    DLL("APEX_Clothing_x64.dll",       PHYSX "APEX_Clothing_x64.dll", 8),
    DLL("APEX_Destructible_x64.dll",   PHYSX "APEX_Destructible_x64.dll", 9),
    DLL("APEX_Legacy_x64.dll",         PHYSX "APEX_Legacy_x64.dll", 10),
    DLL("libogg_64.dll",               "Engine/Binaries/ThirdParty/Ogg/Win64/VS2015/libogg_64.dll", 11),
    DLL("libvorbis_64.dll",            "Engine/Binaries/ThirdParty/Vorbis/Win64/VS2015/libvorbis_64.dll", 12),
    DLL("libvorbisfile_64.dll",        "Engine/Binaries/ThirdParty/Vorbis/Win64/VS2015/libvorbisfile_64.dll", 13),
    DLL("Snappers_RigLogic_DLL.dll",   SNAPPERS "Snappers_RigLogic_DLL.dll", 14),
};

const int w64_nmodspecs = (int)(sizeof(w64_modspecs) / sizeof(w64_modspecs[0]));
#endif /* W64_LAZY_JIT */
