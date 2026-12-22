/*
 * game.h - everything the runtime needs to know about the game it hosts (Atomic Heart, Steam app 668580).
 *
 * The runtime is game-agnostic otherwise; the Scarlet Nexus values this port started from are kept in
 * comments where they differ in behaviour, not just in name.
 */
#pragma once

#define GAME_TITLE          "Atomic Heart"
#define GAME_PROJECT        "AtomicHeart"                      /* Unreal project name (folder, Saved/ path) */
#define GAME_STEAM_APPID    668580u                            /* Scarlet Nexus: 775500 */
#define GAME_MODULE         "AtomicHeart-Win64-Shipping"
#define GAME_EXE_REL        GAME_PROJECT "/Binaries/Win64/" GAME_MODULE ".exe"

/* The Windows view of the game folder (C:\Game = the player's copy). */
#define GAME_WIN_BINDIR     "C:\\Game\\" GAME_PROJECT "\\Binaries\\Win64"
#define GAME_WIN_EXE        GAME_WIN_BINDIR "\\" GAME_MODULE ".exe"

/* Android: property prefix for debug switches (debug.ahport.env, debug.ahport.pin) and the app package. */
#define GAME_PROP_PREFIX    "debug.ahport"
#define GAME_ANDROID_PKG    "dev.ahport.atomicheart"

/* Default game arguments. Atomic Heart defaults to D3D12; this runtime presents through DXVK (D3D11). */
/* -nothreadtimeout: while the app is paused (screen off, lid closed) the render thread waits in Present
 * for a surface, and without it Unreal's GameThread-waits-for-RenderThread check declares a fatal error
 * after a few minutes of sleep and leaves the engine broken for when the device wakes. */
#define GAME_DEFAULT_ARGS   "-dx11 -nosplash -windowed -nothreadtimeout"
