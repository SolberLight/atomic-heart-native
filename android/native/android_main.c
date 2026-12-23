/*
 * android_main.c - SDL3 entry on Android for Atomic Heart (Unreal Engine 4).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "game.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

void *hp_wsi_set_window(ANativeWindow *window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_set_output(uint32_t w, uint32_t h) __attribute__((weak));   /* DXVK 2 builds */
void hp_wsi_pause(int paused, int wait_ms);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
void w64_user32_set_screen(int w, int h);
void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
void w64_user32_key_state(int vk, int down);
void w64_user32_mouse_pos(int x, int y);
void w64_user32_raw_mouse(int dx, int dy, uint16_t buttons, int16_t wheel);
void w64_user32_key(int vk, int down);
void w64_user32_click(int x, int y);
void w64_user32_hold_frames(int n);
unsigned long hp_present_count(void);
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

void w64_shutdown(int code)
{
    w64_log("[android] exit %d", code);
    /* the game quits without destroying its D3D11 device: keep the pipelines compiled since the last save */
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
    _exit(code);
}

static void env_from_property(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get(GAME_PROP_PREFIX ".env", v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        __android_log_print(ANDROID_LOG_INFO, "ahport", "env %s=%s", t, eq + 1);
    }
}

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    if (w64_load(w64_gamedir)) { w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    g_rc = w64_run_entry();
    w64_log("[android] game returned %d", g_rc);
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

static void attach_surface(void)
{
    ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    hp_wsi_set_window(nw);
    w64_log("[android] surface %p", (void *)nw);
}

#define WM_ACTIVATEAPP 0x001C

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        if (g_astream) {
            SDL_PauseAudioStreamDevice(g_astream);
            SDL_ClearAudioStream(g_astream);
        }
        w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
        hp_wsi_pause(1, 2000);
        hp_wsi_set_window(NULL);
        if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
        w64_log("[android] paused (surface detached)");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        attach_surface();
        hp_wsi_pause(0, 0);
        if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    }
    return true;
}

/* ---- audio: XAudio2.9 / WASAPI -> single smooth SDL3 stereo float stream ---- */
static int g_dev_frames = 1024;
static atomic_int g_sink_gaps, g_sink_empty;
/* SDL asks for data: additional > 0 means the queue could not cover the device's request and SDL pads
 * the rest with silence - partly short is a gap in the sound, wholly empty is silence or a stall */
static void SDLCALL sink_get_cb(void *ud, SDL_AudioStream *st, int additional, int total)
{
    (void)ud; (void)st;
    if (additional <= 0) return;
    if (additional < total) atomic_fetch_add(&g_sink_gaps, 1);
    else atomic_fetch_add(&g_sink_empty, 1);
}
int w64_audio_sink_underruns(int *empty)
{
    if (empty) *empty = atomic_exchange(&g_sink_empty, 0);
    return atomic_exchange(&g_sink_gaps, 0);
}
int w64_audio_sink_open(int rate, int channels)
{
    pthread_mutex_lock(&g_audio_mu);
    if (g_astream) {
        pthread_mutex_unlock(&g_audio_mu);
        return 0;
    }
    const char *ll_env = getenv("W64_AUDIO_LL");
    int low_latency = (ll_env && *ll_env) ? atoi(ll_env) : 1;
    SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency ? "1" : "0");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, low_latency ? "512" : "1024");
    SDL_AudioSpec spec = { SDL_AUDIO_F32, channels, rate };
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!g_astream) {
        w64_log("[android] audio: %s", SDL_GetError());
        pthread_mutex_unlock(&g_audio_mu);
        return -1;
    }
    g_ach = channels;
    SDL_SetAudioStreamGetCallback(g_astream, sink_get_cb, NULL);
    SDL_AudioSpec dev_spec = { 0 };
    int dev_frames = 0;
    SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(g_astream);
    if (dev_id && SDL_GetAudioDeviceFormat(dev_id, &dev_spec, &dev_frames) && dev_frames > 0)
        g_dev_frames = dev_frames;
    w64_log("[android] audio opened: driver=%s dev=%dHz %dch frames=%d (req=%dHz %dch) ll=%d",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
            dev_spec.freq, dev_spec.channels, g_dev_frames, rate, channels, low_latency);
    SDL_ResumeAudioStreamDevice(g_astream);
    pthread_mutex_unlock(&g_audio_mu);
    return 0;
}
void w64_audio_sink_write(const float *frames, int n) { if (g_astream) SDL_PutAudioStreamData(g_astream, frames, n * g_ach * (int)sizeof(float)); }
int w64_audio_sink_queued(void) { return g_astream ? SDL_GetAudioStreamQueued(g_astream) / (g_ach * (int)sizeof(float)) : 0; }
int w64_audio_sink_dev_frames(void) { return g_dev_frames; }

/* ---- gamepads -> XInput pad 0 (SDL hardware gamepad + on-screen PadView) ---- */
static SDL_Gamepad *g_pad;
static struct { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } g_hw, g_vpad;
static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sw, g_sh;

static void pad_publish(void)
{
    pthread_mutex_lock(&g_pad_mu);
    #define PICK(f) (g_vpad.f ? g_vpad.f : g_hw.f)
    w64_xinput_set(0, 1, g_hw.buttons | g_vpad.buttons,
                   g_hw.lt > g_vpad.lt ? g_hw.lt : g_vpad.lt,
                   g_hw.rt > g_vpad.rt ? g_hw.rt : g_vpad.rt,
                   PICK(lx), PICK(ly), PICK(rx), PICK(ry));
    #undef PICK
    pthread_mutex_unlock(&g_pad_mu);
}

static uint16_t xbutton(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x1000; case SDL_GAMEPAD_BUTTON_EAST: return 0x2000;
    case SDL_GAMEPAD_BUTTON_WEST: return 0x4000; case SDL_GAMEPAD_BUTTON_NORTH: return 0x8000;
    case SDL_GAMEPAD_BUTTON_BACK: return 0x20; case SDL_GAMEPAD_BUTTON_START: return 0x10;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x40; case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x80;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0x100; case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0x200;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x1; case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x2;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x4; case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x8;
    }
    return 0;
}

static int16_t inv(int16_t v) { return v == -32768 ? 32767 : (int16_t)-v; }

static void gamepad_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!g_pad) { g_pad = SDL_OpenGamepad(e->gdevice.which); w64_log("[android] gamepad %s", g_pad ? SDL_GetGamepadName(g_pad) : "?"); }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (g_pad && SDL_GetGamepadID(g_pad) == e->gdevice.which) { SDL_CloseGamepad(g_pad); g_pad = NULL; memset(&g_hw, 0, sizeof g_hw); }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        uint16_t m = xbutton(e->gbutton.button);
        if (e->gbutton.down) g_hw.buttons |= m; else g_hw.buttons &= (uint16_t)~m;
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int16_t v = e->gaxis.value;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: g_hw.lx = v; break;
        case SDL_GAMEPAD_AXIS_LEFTY: g_hw.ly = inv(v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: g_hw.rx = v; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: g_hw.ry = inv(v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: g_hw.lt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: g_hw.rt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        }
        break;
    }
    default: return;
    }
    pad_publish();
}

JNIEXPORT void JNICALL Java_dev_ahport_atomicheart_GameActivity_nativeSetPad(JNIEnv *env, jclass cls, jint buttons, jint lt, jint rt,
                                                                            jint lx, jint ly, jint rx, jint ry)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_pad_mu);
    g_vpad.buttons = (uint16_t)buttons; g_vpad.lt = (uint8_t)lt; g_vpad.rt = (uint8_t)rt;
    g_vpad.lx = (int16_t)lx; g_vpad.ly = (int16_t)ly; g_vpad.rx = (int16_t)rx; g_vpad.ry = (int16_t)ry;
    pthread_mutex_unlock(&g_pad_mu);
    pad_publish();
}

/* ---- rumble: XInputSetState (xinput.c) -> the gamepad's motors ----
 * The game thread only records the two motor speeds; the SDL thread, which owns g_pad, applies them.
 * XInput motors run until the game changes them, while SDL rumble takes a duration: each update gets
 * one second and is extended only while the game keeps presenting frames, so a paused or stuck game
 * never leaves the motor running. SDL sends the speeds to the controller's own vibrators
 * (SDLControllerManager), which is how the AYN Thor/Odin's built-in motor is driven too. */
static atomic_uint g_rumble;               /* low << 16 | high */
static atomic_int g_rumble_posted;
static Uint32 g_rumble_event;

void w64_xinput_rumble(int idx, uint16_t low, uint16_t high)
{
    if (idx != 0) return;
    unsigned v = (unsigned)low << 16 | high;
    if (atomic_exchange(&g_rumble, v) == v) return;
    if (g_rumble_event && !atomic_exchange(&g_rumble_posted, 1)) {
        SDL_Event e;
        SDL_zero(e);
        e.type = g_rumble_event;
        if (!SDL_PushEvent(&e)) atomic_store(&g_rumble_posted, 0);
    }
}

static void rumble_apply(int changed)
{
    static unsigned applied;
    static unsigned long frame;
    unsigned v = atomic_load(&g_rumble);
    unsigned long f = hp_present_count();
    if (!changed && (!v || f == frame)) return;
    frame = f;
    if (!g_pad) return;
    static int percent = -1;                /* W64_RUMBLE: strength from the launcher, 0 = off */
    if (percent < 0) { const char *e = getenv("W64_RUMBLE"); percent = e && *e ? atoi(e) : 100; if (percent < 0) percent = 0; }
    unsigned lo = (v >> 16) * (unsigned)percent / 100, hi = (v & 0xffff) * (unsigned)percent / 100;
    if (lo > 0xffff) lo = 0xffff;
    if (hi > 0xffff) hi = 0xffff;
    bool ok = SDL_RumbleGamepad(g_pad, (Uint16)lo, (Uint16)hi, lo | hi ? 1000 : 0);
    static int logged;
    if (v && v != applied && logged < 3) {
        logged++;
        w64_log("[android] rumble %u/%u -> %s", v >> 16, v & 0xffff, ok ? "ok" : SDL_GetError());
    }
    applied = v;
}

static void *tap_thread(void *arg)
{
    uint64_t packed = (uint64_t)(uintptr_t)arg;
    int px = (int)(uint32_t)(packed & 0xFFFFFFFFu);
    int py = (int)(uint32_t)(packed >> 32);
    w64_user32_click(px, py);
    return NULL;
}

/* Compile counters for the on-screen compile indicator (CompileIndicator.java polls them a few times a
 * second): functions the JIT has compiled this session, and pipelines DXVK has compiled. Weak, so a
 * build without the lazy JIT reports 0. */
extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out) __attribute__((weak));
extern uint64_t hp_pipeline_compiles(void) __attribute__((weak));

JNIEXPORT jlong JNICALL Java_dev_ahport_atomicheart_GameActivity_nativeJitCompiles(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    uint64_t n = 0;
    if (w64_jit_stats) w64_jit_stats(&n, NULL);
    return (jlong)n;
}

JNIEXPORT jlong JNICALL Java_dev_ahport_atomicheart_GameActivity_nativePipelineCompiles(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return hp_pipeline_compiles ? (jlong)hp_pipeline_compiles() : 0;
}

JNIEXPORT void JNICALL Java_dev_ahport_atomicheart_GameActivity_nativeTap(JNIEnv *env, jclass cls, jfloat x, jfloat y)
{
    (void)env; (void)cls;
    int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
    int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
    uint64_t packed = (uint64_t)(uint32_t)px | ((uint64_t)(uint32_t)py << 32);
    pthread_t th;
    if (pthread_create(&th, NULL, tap_thread, (void *)(uintptr_t)packed) == 0) pthread_detach(th);
}

JNIEXPORT void JNICALL Java_dev_ahport_atomicheart_GameActivity_nativeLook(JNIEnv *env, jclass cls, jfloat dx, jfloat dy)
{
    (void)env; (void)cls;
    int mx = (int)(dx * (float)(g_sw > 0 ? g_sw : 1280) * 1.2f);
    int my = (int)(dy * (float)(g_sh > 0 ? g_sh : 720) * 1.2f);
    if (mx || my) w64_user32_raw_mouse(mx, my, 0, 0);
}

static int vk_from_scancode(int sc)
{
    if (sc >= 4 && sc <= 29) return 'A' + (sc - 4);
    if (sc >= 30 && sc <= 38) return '1' + (sc - 30);
    if (sc == 39) return '0';
    if (sc >= 58 && sc <= 69) return 0x70 + (sc - 58);
    switch (sc) {
    case 40: return 0x0D; case 41: return 0x1B; case 42: return 0x08; case 43: return 0x09; case 44: return 0x20;
    case 45: return 0xBD; case 46: return 0xBB; case 47: return 0xDB; case 48: return 0xDD; case 49: return 0xDC;
    case 51: return 0xBA; case 52: return 0xDE; case 53: return 0xC0; case 54: return 0xBC; case 55: return 0xBE;
    case 56: return 0xBF; case 57: return 0x14;
    case 73: return 0x2D; case 74: return 0x24; case 75: return 0x21; case 76: return 0x2E; case 77: return 0x23;
    case 78: return 0x22; case 79: return 0x27; case 80: return 0x25; case 81: return 0x28; case 82: return 0x26;
    case 224: case 228: return 0x11;
    case 225: case 229: return 0x10;
    case 226: case 230: return 0x12;
    }
    return 0;
}

static void key(const SDL_KeyboardEvent *k)
{
    int vk = vk_from_scancode(k->scancode);
    if (vk) w64_user32_key(vk, k->type == SDL_EVENT_KEY_DOWN);
}

static void mkdirs(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(buf, 0777); *p = '/'; }
    }
    mkdir(buf, 0777);
}

/* Refresh Engine.ini [SystemSettings] on every launch with mobile-friendly Unreal Engine 4.25
 * renderer settings (TAA, no motion blur/DoF/lens flare/fringe/SSAO), and seed Scalability.ini plus
 * GameUserSettings.ini defaults on first launch. The game's own files are never touched. */
static void write_scalability_ini(const char *dir)
{
    /* Unreal Engine 4.25: keep the game's own BaseScalability groups; only the shadow and
     * post-process tiers the defaults below select are made lighter for mobile GPUs. */
    char p[1500];
    snprintf(p, sizeof p, "%s/Scalability.ini", dir);
    FILE *sf = fopen(p, "w");
    if (!sf) return;
    fputs(
        "[ShadowQuality@1]\n"
        "r.Shadow.MaxResolution=1024\n"
        "r.Shadow.CSM.MaxCascades=2\n"
        "r.Shadow.DistanceScale=0.7\n"
        "\n"
        "[PostProcessQuality@1]\n"
        "r.MotionBlurQuality=0\n"
        "r.DepthOfFieldQuality=0\n"
        "r.LensFlareQuality=0\n"
        "r.SceneColorFringeQuality=0\n"
        "r.AmbientOcclusionLevels=0\n"
        "r.SSR.Quality=0\n", sf);
    fclose(sf);
}

static void write_default_gus(const char *gus_path, int sw, int sh)
{
    FILE *gf = fopen(gus_path, "w");
    if (!gf) return;
    fprintf(gf,
        "[ScalabilityGroups]\r\n"
        "sg.ResolutionQuality=67\r\n"
        "sg.ViewDistanceQuality=1\r\n"
        "sg.AntiAliasingQuality=2\r\n"
        "sg.ShadowQuality=1\r\n"
        "sg.PostProcessQuality=1\r\n"
        "sg.TextureQuality=1\r\n"
        "sg.EffectsQuality=1\r\n"
        "sg.FoliageQuality=1\r\n"
        "sg.ShadingQuality=1\r\n\r\n"
        "[/Script/Engine.GameUserSettings]\r\n"
        "bUseVSync=False\r\n"
        "ResolutionSizeX=%d\r\n"
        "ResolutionSizeY=%d\r\n"
        "LastUserConfirmedResolutionSizeX=%d\r\n"
        "LastUserConfirmedResolutionSizeY=%d\r\n"
        "FullscreenMode=2\r\n"
        "FrameRateLimit=60.000000\r\n",
        sw, sh, sw, sh);
    fclose(gf);
}

static void migrate_gus_perf(const char *gus_path, const char *dir, const char *userdir, int sw, int sh)
{
    char marker[1500];
    snprintf(marker, sizeof marker, "%s/.cfg_perf_v3", userdir);
    if (access(marker, F_OK) == 0) return;
    write_scalability_ini(dir);
    write_default_gus(gus_path, sw, sh);
    FILE *mf = fopen(marker, "w");
    if (mf) { fputs("1\n", mf); fclose(mf); }
}

static void seed_ue_config(const char *userdir, int sw, int sh)
{
    char dir[1400], p[1500];
    snprintf(dir, sizeof dir, "%s/C/Users/Player/AppData/Local/" GAME_PROJECT "/Saved/Config/WindowsNoEditor", userdir);
    mkdirs(dir);
    int aa = 2;                                    /* TAA, Unreal Engine 4's own default */
    const char *aa_env = getenv("W64_AA_METHOD");
    if (aa_env && *aa_env) aa = atoi(aa_env);
    snprintf(p, sizeof p, "%s/Engine.ini", dir);
    FILE *ef = fopen(p, "w");
    if (ef) {
        fprintf(ef, "[SystemSettings]\n");
        if (aa >= 0 && aa <= 3) fprintf(ef, "r.AntiAliasingMethod=%d\n", aa);
        fputs(
            "r.MotionBlurQuality=0\n"
            "r.DepthOfFieldQuality=0\n"
            "r.LensFlareQuality=0\n"
            "r.SceneColorFringeQuality=0\n"
            "r.AmbientOcclusionLevels=0\n", ef);
        /* SN_CVARS="r.A=0,r.B=1" (e.g. from the debug.snport.env property): extra renderer settings for testing. */
        const char *extra = getenv("SN_CVARS");
        if (extra && *extra) {
            char tmp[512]; snprintf(tmp, sizeof tmp, "%s", extra);
            char *save = NULL;
            for (char *t = strtok_r(tmp, ", ", &save); t; t = strtok_r(NULL, ", ", &save))
                if (strchr(t, '=')) fprintf(ef, "%s\n", t);
            w64_log("[android] extra Engine.ini settings: %s", extra);
        }
        fclose(ef);
    }
    snprintf(p, sizeof p, "%s/Scalability.ini", dir);
    if (access(p, F_OK) != 0) write_scalability_ini(dir);
    snprintf(p, sizeof p, "%s/GameUserSettings.ini", dir);
    if (access(p, F_OK) != 0) {
        write_default_gus(p, sw, sh);
        char marker[1500];
        snprintf(marker, sizeof marker, "%s/.cfg_perf_v3", userdir);
        FILE *mf = fopen(marker, "w");
        if (mf) { fputs("1\n", mf); fclose(mf); }
    } else {
        migrate_gus_perf(p, dir, userdir, sw, sh);
    }
}

/* Custom Vulkan driver (default when present; SN_VK_DRIVER=0 disables, =<file name> picks a .so): a driver the
 * player placed in <app files>/driver/, as an
 * adrenotools package (meta.json + .so), e.g. Mesa Turnip. dlopen() refuses files on shared storage, so the
 * .so is copied to internal storage; gfx/hp_d3d11.cpp (hp_vk_gipa) loads it from SN_VK_DRIVER_PATH. */
static void setup_custom_vk_driver(void)
{
    /* Unset: use <app files>/driver/meta.json automatically if the player put a driver there. "0": system driver. */
    const char *sel = getenv("SN_VK_DRIVER");
    if (sel && !strcmp(sel, "0")) return;
    int auto_mode = !sel || !*sel;
    if (auto_mode) sel = "1";
    char dir[1200], path[1500], name[256] = "";
    snprintf(dir, sizeof dir, "%s", w64_userdir);
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    snprintf(slash, sizeof dir - (size_t)(slash - dir), "/driver");          /* <app files>/driver */
    if (strcmp(sel, "1")) snprintf(name, sizeof name, "%s", sel);
    else {
        snprintf(path, sizeof path, "%s/meta.json", dir);
        FILE *f = fopen(path, "r");
        if (!f) { if (!auto_mode) w64_log("[android] Vulkan driver: no %s", path); return; }
        char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
        char *k = strstr(buf, "\"libraryName\"");
        char *q = k ? strchr(k + 13, '"') : NULL, *e = q ? strchr(q + 1, '"') : NULL;
        if (e && e - q - 1 > 0 && (size_t)(e - q - 1) < sizeof name) { memcpy(name, q + 1, (size_t)(e - q - 1)); name[e - q - 1] = 0; }
    }
    if (!name[0] || strchr(name, '/')) { w64_log("[android] Vulkan driver: no library name"); return; }
    const char *internal = SDL_GetAndroidInternalStoragePath();
    if (!internal) return;
    char dst[1500];
    snprintf(dst, sizeof dst, "%s/vkdriver", internal);
    mkdir(dst, 0700);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(dst, sizeof dst, "%s/vkdriver/%s", internal, name);
    FILE *in = fopen(path, "rb"), *out = in ? fopen(dst, "wb") : NULL;
    long total = 0;
    if (in && out) {
        static char cbuf[1 << 16]; size_t r;
        while ((r = fread(cbuf, 1, sizeof cbuf, in)) > 0) { fwrite(cbuf, 1, r, out); total += (long)r; }
    }
    if (in) fclose(in);
    if (out) fclose(out);
    if (!out || total <= 0) { w64_log("[android] Vulkan driver: could not copy %s", path); return; }
    setenv("SN_VK_DRIVER_PATH", dst, 1);
    w64_log("[android] Vulkan driver %s selected (%ld bytes)", name, total);
}

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(w64_gamedir, sizeof w64_gamedir, "%s", argc > 1 ? argv[1] : "/sdcard/Android/data/" GAME_ANDROID_PKG "/files/game");
    snprintf(w64_userdir, sizeof w64_userdir, "%s", argc > 2 ? argv[2] : "/sdcard/Android/data/" GAME_ANDROID_PKG "/files/user");
    mkdir(w64_userdir, 0777);
    /* argv[3] "owner=<appid>": the launcher confirmed through Steam sign-in that the account owns the game. */
    if (argc > 3 && !strncmp(argv[3], "owner=", 6)) w64_owner_appid = (uint32_t)strtoul(argv[3] + 6, NULL, 10);
    setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
    /* The template's async pipeline compiler skips draws while their pipeline compiles; in Scarlet Nexus that
     * left stale UI copies and flicker on screen. Off by default (debug.snport.env "DXVK_ASYNC=1" re-enables). */
    setenv("DXVK_ASYNC", "0", 0);
    setup_custom_vk_driver();
    if (!getenv("DXVK_CONFIG_FILE")) {
        char confp[1200];
        snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
        FILE *cf = fopen(confp, "w");
        if (cf) {
            /* No d3d11.relaxedBarriers: with it, UE4's compute passes (eye adaptation and others) race their
             * readers on Adreno and the sky/bloom brightness and UI flicker from frame to frame. */
            fputs(
                "d3d11.disableMsaa = True\n"
                "d3d11.constantBufferRangeCheck = False\n", cf);
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", confp, 0);
        }
    }
    char logp[1200];
    snprintf(logp, sizeof logp, "%s/runtime.log", w64_userdir);
    unlink(logp);
    setenv("W64_LOGFILE", logp, 0);
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
    if (chdir(w64_gamedir)) {}

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { w64_log("[android] SDL_Init: %s", SDL_GetError()); return 1; }
    g_win = SDL_CreateWindow(GAME_TITLE, 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!g_win) { w64_log("[android] SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    SDL_GetWindowSizeInPixels(g_win, &g_sw, &g_sh);
    const char *rs = getenv("W64_RENDER_SIZE");
    if (rs) sscanf(rs, "%dx%d", &g_sw, &g_sh);
    if (g_sw < g_sh) { int t = g_sw; g_sw = g_sh; g_sh = t; }
    seed_ue_config(w64_userdir, g_sw, g_sh);
    w64_user32_set_screen(g_sw, g_sh);
    hp_wsi_set_screen((uint32_t)g_sw, (uint32_t)g_sh);
    /* upscaling (launcher): the surface keeps the display's size, the present path scales the game up */
    { const char *os = getenv("HP_OUTPUT_SIZE"); int ow = 0, oh = 0;
      if (hp_wsi_set_output && os && sscanf(os, "%dx%d", &ow, &oh) == 2 && ow > g_sw && oh > g_sh) {
          hp_wsi_set_output((uint32_t)ow, (uint32_t)oh);
          w64_log("[android] output %dx%d, upscaler %s, sharpness %s", ow, oh, getenv("HP_UPSCALER") ? getenv("HP_UPSCALER") : "bilinear",
                  getenv("HP_SHARPNESS") ? getenv("HP_SHARPNESS") : "-");
      } }
    char scr[32];
    snprintf(scr, sizeof scr, "%dx%d", g_sw, g_sh);
    setenv("W64_SCREEN", scr, 1);
    if (!getenv("W64_ARGS")) {
        char args[128];
        snprintf(args, sizeof args, GAME_DEFAULT_ARGS " -ResX=%d -ResY=%d", g_sw, g_sh);
        setenv("W64_ARGS", args, 1);
    }
    w64_log("[android] game %s user %s screen %dx%d args=%s", w64_gamedir, w64_userdir, g_sw, g_sh, getenv("W64_ARGS"));
    attach_surface();
    SDL_AddEventWatch(app_lifecycle_watch, NULL);
    pad_publish();

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, NULL)) { w64_log("[android] pthread_create failed"); return 1; }

    g_rumble_event = SDL_RegisterEvents(1);
    for (;;) {
        SDL_Event e;
        int got = SDL_WaitEventTimeout(&e, 200);
        rumble_apply(0);
        if (!got) continue;
        if (g_rumble_event && e.type == g_rumble_event) {
            atomic_store(&g_rumble_posted, 0);
            rumble_apply(1);
            continue;
        }
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            key(&e.key);
            break;
        case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            gamepad_event(&e);
            break;
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_EXPOSED:
            if (!hp_wsi_has_window()) {
                attach_surface();
                if (hp_wsi_has_window()) {
                    hp_wsi_pause(0, 0);
                    w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
                }
            }
            break;
        case SDL_EVENT_TERMINATING:
        case SDL_EVENT_QUIT:
            w64_shutdown(0);
            break;
        default:
            break;
        }
    }
    return 0;
}
