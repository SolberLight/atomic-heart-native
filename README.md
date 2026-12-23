# Atomic Heart Port for Android (Clean-Room Lazy JIT)

An unofficial, work-in-progress compatibility port that runs the PC release of *Atomic Heart*
(Unreal Engine 4.27, Win64, Direct3D 11) on Android `arm64-v8a` devices, using your own Steam copy of the game.

It is a fork of [Scarlet Nexus Port for Android](https://github.com/SolberLight/scarlet-nexus-android), itself
built on [The Cabin Factory for Android](https://github.com/zwaetschge/the-cabin-factory-android) (MIT). It uses
a clean-room Windows runtime, an on-device x86-64 → ARM64 Cranelift lazy JIT, DXVK 2.7 over Vulkan (with graphics
pipeline libraries), and an SDL3 launcher.

> **Status (v0.0.7): playable, work in progress.** It was tested on an AYN Thor (Snapdragon 8 Gen 2, Adreno 740,
> Android 13) with the in-game Low preset and the Mainline Turnip v32 (Mesa) driver. The main menu, the Steam Cloud
> save, the opening areas, audio, controller input and rumble all work.
>
> | Render size | Frame rate (indoor scene) | Limit |
> |---|---|---|
> | 1280×720 | ~44 fps | CPU (game and render threads) |
> | 1600×900 | ~36 fps | GPU |
> | 1920×1080 | ~34 fps | GPU (99% busy) |
>
> On a 60 Hz screen, a 30 fps cap gives the most even frame pacing. The first time new areas and effects appear,
> the JIT and shader compilation cause short hitches. Both are cached for later runs.

## Your own copy, and Steam ownership

The APK contains **no** game code, symbols or assets. You supply the files from your own Steam copy. The game
only starts after **your Steam account has confirmed that it owns Atomic Heart** (app 668580):

1. **Build check.** The launcher hashes the executable's code section and only accepts the known Steam build
   (24534183). It refuses other builds and modified executables.
2. **Steam sign-in.** "Sign in with Steam" shows a QR code for the Steam mobile app. This is Steam's own sign-in,
   so the app never sees your password. With the resulting session, the launcher asks Steam whether the account
   owns app 668580. The confirmation is kept for 30 days. The session token stays on this device only, in the
   app's private storage, and is used for Steam Cloud saves.
3. **Start.** Steam's DRM wrapper (SteamStub, entry point in `.bind`) normally checks ownership through a running
   Steam client, which does not exist on Android. Once ownership is confirmed, the runtime enters the game's own
   entry point in memory instead. The files on disk are never changed. Without a confirmed owner the runtime
   refuses to start. DLC is reported as owned only when Steam says the account owns it.

This is for players running their own copy on their own device.

## Steam Cloud saves

Saves sync two ways with Steam Cloud, as the Steam client does:

- **Before Play**, newer cloud saves are downloaded.
- **When the game exits**, new or changed saves are uploaded. The game runs in its own process (`:game`); the
  launcher waits for that process to end before it syncs.
- **When you leave the game** without coming back to the launcher (Home, the recent-apps screen, a crash), a
  background job uploads the session's saves as soon as the Thor is online (`CloudSyncJob`). It retries while there
  is no connection, and only uploads: anything that changed in the cloud too is left for the launcher to ask about.
  The launcher shows how many saves are still waiting to upload.
- **"Sync saves with Steam Cloud"** runs the same sync by hand.

Before anything is replaced, the replaced copy is kept in `files/user/save_backups/<time>/`. If a save changed
both on the device and in the cloud since the last sync, the launcher asks which one to keep. Game options
(`SavedSettings.sav`) stay on each device. The sync talks to Steam's connection manager over a WebSocket
(`SteamCM.java`, `CloudSync.java`), because Steam's Web API does not serve Steam Cloud files.

## Requirements

- Android 10+ (`minSdk 29`), `arm64-v8a`. 12 GB RAM or more recommended.
- A Vulkan 1.3 driver with `VK_KHR_maintenance5` and `VK_KHR_pipeline_library`, which DXVK 2.7 requires. On Adreno,
  a recent Mesa Turnip such as Mainline Turnip v32 works. The Thor's Qualcomm system driver (1.3.128) and Balemuni
  Apex v2 lack them. If the selected driver can't run the game, the launcher says which features are missing.
- An ARMv8.2-A CPU with LSE atomics, RCpc, dot product and FP16: Snapdragon 8 Gen 1 or newer recommended. The
  launcher checks `/proc/cpuinfo` and won't start the game on older CPUs.
- Your own Steam installation of *Atomic Heart* (about 157 GB), containing:
  - `AtomicHeart/Binaries/Win64/AtomicHeart-Win64-Shipping.exe` (Steam build 24534183, as installed by Steam)
  - `AtomicHeart/Content/Paks/` and `Engine/`

## Installation

1. Install the APK from the [Releases](../../releases) page, or build it (see below).
2. Open **Atomic Heart Port** and point it at your copy:
   - **Choose folder** or **Choose data pack (ZIP)**, or
   - move or copy the folder to `Android/data/dev.ahport.atomicheart/files/game/` (internal storage or SD card).
     On the same SD card, a move is instant.
3. Tap **Sign in with Steam** and scan the QR code with the Steam mobile app.
4. Tap **Play**. The first launch compiles the game's functions on the device and caches them in
   `files/user/jit_cache/`. Expect a black screen for a few minutes. While you play, three low-priority threads
   compile the rest of the game's code (about 8 minutes on the Thor), so areas you haven't visited yet don't
   hitch on the JIT; the cache then holds about 700 MB. Shaders are cached in `files/user/dxvk2_pipeline.cache`.
   Later launches load both caches and start quickly.

## Launcher settings

| Setting | What it does |
|---|---|
| **GPU driver** | Picks the Vulkan driver: the system driver, or an adrenotools package (`meta.json` plus the driver `.so`). Copy packages into `Android/data/dev.ahport.atomicheart/files/gpu_drivers/`, or import a ZIP from the menu. No driver ships in the APK. The driver needs the Vulkan features listed under Requirements. |
| **Render resolution** | 50% to 83% of the screen (960×540, 1152×648, 1280×720, 1440×810, 1600×900) or its native size. The game renders at this size; its menus and HUD scale with it. |
| **Upscaler** | How frames reach the screen's native size: AMD FSR 1 (EASU + RCAS, the default), Snapdragon Game Super Resolution 1 (one pass, lighter on Adreno), or Android's bilinear stretch. FSR 1 and Snapdragon GSR run in the present path; the surface keeps the native size. |
| **Sharpening** | Off, low, medium (default) or high: RCAS strength for FSR 1, edge sharpness for Snapdragon GSR. |
| **Frame cap** | Leave it to the game, or cap at 30 or 40 fps. The port spaces frames evenly. A 40 fps cap asks for a 120 Hz display mode, which Android only grants when the system refresh-rate setting allows 120 Hz. |
| **Frame generation** | Off (default), 2× or 3×: lsfg-vk 1.0.0 generates frames in between with the shaders of your own Lossless Scaling copy. The launcher asks for its `Lossless.dll` (Steam: `steamapps/common/Lossless Scaling`) the first time; nothing of Lossless Scaling ships with the port. It adds input delay and works best from a steady 30 fps. |
| **Compile indicator** | A small spinner in the bottom-left corner. A cream ring means the JIT is compiling game code it hasn't run before; a red ring means DXVK is compiling new shaders. It tells you whether a hitch comes from compiling. Both results are cached, so a second visit to an area is smoother. On by default. |
| **Controller rumble** | Strength of the game's rumble on the controller's own motors (this covers built-in controls such as the AYN Thor/Odin): off, or 50–200%. |

## Building from source

No game files are needed to build:

```sh
./build.sh --lazy        # Docker (linux/amd64); writes out/AtomicHeart-Android-Lazy-<version>.apk
```

Without `AHPORT_KEYSTORE` the build signs with a local key it creates in `work/release.keystore`. Keep that file:
an APK signed with a different key cannot be installed over an existing one. Gradle and Cargo caches persist in
the Docker volumes `ahport-gradle` and `ahport-cargo-registry`. `AHPORT_PROXY=host:port` sends the build's
downloads through an HTTP proxy.

`tools/thor.sh` holds adb helpers used during development. One example is `game-in`/`game-out`, which moves a Steam
library copy on the SD card into the app's folder and back.

## Debug switches

These are read at game start from `adb shell setprop debug.ahport.env "KEY=VALUE;KEY2=VALUE2"` (91 characters
at most):

| Switch | Effect |
|---|---|
| `HP_STUTTER=1` | Frame-time summaries every 150 frames, plus each slow frame with its pipeline compiles. |
| `W64_PROF=1` | Sampling profiler: every 20 s, the busiest threads with their hottest game functions. |
| `W64_JIT_PRECOMPILE=0` | No background precompile. A number sets its thread count (default 3). |
| `HP_DXVK_COMPILER_THREADS=4` | DXVK's shader compiler threads (default 6). |
| `HP_DXVK_LOG=2` | Lowest DXVK log level written to `runtime.log`: 1 debug, 2 info, 3 warnings (default). |
| `HP_LSFG_TRACE=1` | Logs each step of frame generation's start-up and its first frames. |
| `W64_PIN=0` | No thread placement. By default the busiest thread is pinned to the fastest cores. |
| `W64_FILES=1` | Logs every file lookup to `files/user/files.log`. |
| `W64_FPS_CAP=40` | Frame cap at present time (the launcher's Frame cap sets this). |
| `W64_RUMBLE=150` | Rumble strength in percent (the launcher's setting sets this). |
| `W64_AUDIO_QUEUE=3366` | Audio frames kept queued for Android (default: two device buffers plus 10 ms, 70 ms on the Thor). |
| `SN_VK_DRIVER=0` | Uses the system Vulkan driver even when a custom one is selected. |
| `SN_CVARS=r.X=1,r.Y=0` | Extra `[SystemSettings]` lines for `Engine.ini`. |

## License & credits

MIT (see [LICENSE](LICENSE)). The upstream runtime, JIT and launcher are by zwaetschge, and the Scarlet Nexus
port by SolberLight. Third-party components (Cranelift, iced-x86, DXVK, SDL3, libadrenotools, lsfg-vk, FSR 1, Snapdragon GSR) are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The app icon is original artwork for this port.
*Atomic Heart* is a trademark of Mundfish; this project is not affiliated with or endorsed by Mundfish or its
publishers.
