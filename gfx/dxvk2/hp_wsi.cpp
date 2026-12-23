// hp_wsi.cpp - DXVK 2.7.1 window-system integration ("HP" WSI driver) for this port.
//
//   Android: presents to the activity's ANativeWindow.
//   Host:    presents to an X window (real, or virtual under Xvfb).
//
// The game's Win32 HWND (from user32 CreateWindowExW) is only a token; the real presentation
// target is set by the platform layer (hp_wsi_set_window on Android, hp_wsi_host_open on the host).
// The C entry points are the same as gfx/dxvk/hp_wsi.cpp (DXVK 1.9), so android_main.c and
// gfx/hp_d3d11.cpp work with either.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>

#ifdef __ANDROID__
#include <android/native_window.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#else
#define VK_USE_PLATFORM_XLIB_KHR
#include <X11/Xlib.h>
#undef None
#undef Always
#undef Status
#undef Bool
#endif

#include "src/wsi/wsi_platform.h"
#include "src/wsi/wsi_monitor.h"
#include "src/wsi/wsi_window.h"
#include "src/wsi/wsi_edid.h"

namespace {
std::mutex g_mu;
uint32_t g_screen_w = 1280, g_screen_h = 720;
uint32_t g_buf_w = 0, g_buf_h = 0;
// Output size (0: the screen size): with upscaling the surface buffers keep the display's native size
// while the game renders at the screen size, and the present path scales up (hp_upscale.cpp).
uint32_t g_out_w = 0, g_out_h = 0;
HWND g_handle = nullptr;
uintptr_t g_generation = 0x1000;
#ifdef __ANDROID__
ANativeWindow* g_window = nullptr;
#else
Display* g_display = nullptr;
Window g_xwindow = 0;
#endif
// the same HMONITOR as runtime/src/user32.c (HMONITOR_1)
HMONITOR monitor() { return reinterpret_cast<HMONITOR>(uintptr_t{0x10001}); }
bool have_target() {
#ifdef __ANDROID__
    return g_window != nullptr;
#else
    return g_display != nullptr && g_xwindow != 0;
#endif
}
}

extern "C" {
void hp_wsi_get_screen(uint32_t* w, uint32_t* h) { std::lock_guard<std::mutex> l(g_mu); if (w) *w = g_screen_w; if (h) *h = g_screen_h; }
void* hp_wsi_window_handle(void) { std::lock_guard<std::mutex> l(g_mu); return g_handle; }

// Changes whenever the ANativeWindow changes: the presenter then creates a new VkSurfaceKHR
// (patched in by gfx/dxvk2/prepare.py). The host has one window for the whole run.
static std::atomic<uint64_t> g_surface_gen{1};
uint64_t hp_wsi_surface_gen(void) { return g_surface_gen.load(std::memory_order_acquire); }

#ifdef __ANDROID__
// The game's screen (render size): DXGI's output modes and the window size come from it, and
// the surface buffers are given that size, or the output size when one is set.
static bool g_screen_fixed = false;
static int32_t buf_w() { return int32_t(g_out_w ? g_out_w : g_screen_w); }
static int32_t buf_h() { return int32_t(g_out_h ? g_out_h : g_screen_h); }
static void hp_wsi_notify_gate(void);
int hp_wsi_has_window(void) { std::lock_guard<std::mutex> l(g_mu); return g_window != nullptr; }
void hp_wsi_set_screen(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> l(g_mu);
    g_screen_w = w; g_screen_h = h; g_screen_fixed = true;
    if (g_window) ANativeWindow_setBuffersGeometry(g_window, buf_w(), buf_h(), 0);
}
void hp_wsi_set_output(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> l(g_mu);
    g_out_w = w; g_out_h = h;
    if (g_window) ANativeWindow_setBuffersGeometry(g_window, buf_w(), buf_h(), 0);
}
void* hp_wsi_set_window(ANativeWindow* window) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (window == g_window) return g_handle;
        if (window) {
            ANativeWindow_acquire(window);
            if (g_screen_fixed) ANativeWindow_setBuffersGeometry(window, buf_w(), buf_h(), 0);
            else { g_screen_w = (uint32_t)ANativeWindow_getWidth(window); g_screen_h = (uint32_t)ANativeWindow_getHeight(window); }
        }
        if (g_window) ANativeWindow_release(g_window);
        g_window = window;
        g_buf_w = g_buf_h = 0;
        g_surface_gen.fetch_add(1, std::memory_order_release);
        // The HWND token stays the same for the life of the process: the swap chain keeps
        // it, and a new surface after a pause must still be "its" window.
        if (window && !g_handle) g_handle = reinterpret_cast<HWND>(++g_generation);
    }
    if (window) hp_wsi_notify_gate();
    return g_handle;
}
#else
void* hp_wsi_host_open(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_display) {
        XInitThreads();
        g_display = XOpenDisplay(nullptr);
        if (!g_display) return nullptr;
    }
    if (!g_xwindow) {
        int s = DefaultScreen(g_display);
        g_xwindow = XCreateSimpleWindow(g_display, RootWindow(g_display, s), 0, 0, w, h, 0,
                                        BlackPixel(g_display, s), BlackPixel(g_display, s));
        XMapWindow(g_display, g_xwindow);
        XSync(g_display, 0);
    }
    g_screen_w = w; g_screen_h = h;
    g_handle = reinterpret_cast<HWND>(++g_generation);
    return g_handle;
}
void hp_wsi_host_display(void** dpy, unsigned long* win) {
    std::lock_guard<std::mutex> l(g_mu);
    if (dpy) *dpy = g_display;
    if (win) *win = (unsigned long)g_xwindow;
}
#endif
}  // extern "C"

// ---- present gate ------------------------------------------------------------
// While the app is paused or has no surface, the game's Present call waits here
// (with the machine lock released by the caller) instead of presenting to a window
// that is going away. hp_wsi_pause(1, ms) returns once no Present is in flight, or
// after ms milliseconds.
namespace {
std::mutex g_gate_mu;
std::condition_variable g_gate_cv;
bool g_paused = false, g_presenting = false;
bool target_now() { std::lock_guard<std::mutex> l(g_mu); return have_target(); }
}
extern "C" {
void hp_wsi_present_begin(void) {
    std::unique_lock<std::mutex> l(g_gate_mu);
    while (g_paused || !target_now()) g_gate_cv.wait_for(l, std::chrono::milliseconds(100));
    g_presenting = true;
}
void hp_wsi_present_end(void) {
    std::lock_guard<std::mutex> l(g_gate_mu);
    g_presenting = false;
    g_gate_cv.notify_all();
}
void hp_wsi_pause(int paused, int wait_ms) {
    std::unique_lock<std::mutex> l(g_gate_mu);
    g_paused = paused != 0;
    g_gate_cv.notify_all();
    if (paused && wait_ms > 0) g_gate_cv.wait_for(l, std::chrono::milliseconds(wait_ms), [] { return !g_presenting; });
}
}
#ifdef __ANDROID__
static void hp_wsi_notify_gate(void) {
    std::lock_guard<std::mutex> l(g_gate_mu);
    g_gate_cv.notify_all();
}
#endif

extern "C" int w64_user32_mode(int i, int* w, int* h);   // runtime/src/user32.c: the same list as EnumDisplaySettings

namespace dxvk::wsi {

  // No EDID here: DXGI then reports the default (SDR) display metadata. This replaces wsi_edid.cpp,
  // so libdisplay-info is not needed.
  std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) {
    return std::nullopt;
  }

  class HpWsiDriver : public WsiDriver {
  public:
    std::vector<const char*> getInstanceExtensions() override {
#ifdef __ANDROID__
      return { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME };
#else
      return { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_EXTENSION_NAME };
#endif
    }

    HMONITOR getDefaultMonitor() override { return monitor(); }
    HMONITOR enumMonitors(uint32_t index) override { return index ? nullptr : monitor(); }
    HMONITOR enumMonitors(const LUID*[], uint32_t, uint32_t index) override { return enumMonitors(index); }

    bool getDisplayName(HMONITOR h, WCHAR (&name)[32]) override {
      if (h != monitor()) return false;
      const wchar_t d[] = L"\\\\.\\DISPLAY1";
      std::fill(std::begin(name), std::end(name), 0);
      std::copy(std::begin(d), std::end(d), name);
      return true;
    }

    bool getDesktopCoordinates(HMONITOR h, RECT* r) override {
      if (h != monitor() || !r) return false;
      std::lock_guard<std::mutex> l(g_mu);
      *r = { 0, 0, LONG(g_screen_w), LONG(g_screen_h) };
      return true;
    }

    bool getDisplayMode(HMONITOR h, uint32_t i, WsiMode* m) override {
      if (h != monitor() || !m) return false;
      int w = 0, hh = 0;
      if (!w64_user32_mode(int(i), &w, &hh)) return false;
      *m = { uint32_t(w), uint32_t(hh), { 60, 1 }, 32, false };
      return true;
    }

    bool getCurrentDisplayMode(HMONITOR h, WsiMode* m) override {
      if (h != monitor() || !m) return false;
      std::lock_guard<std::mutex> l(g_mu);
      *m = { g_screen_w, g_screen_h, { 60, 1 }, 32, false };
      return true;
    }

    bool getDesktopDisplayMode(HMONITOR h, WsiMode* m) override { return getCurrentDisplayMode(h, m); }

    WsiEdidData getMonitorEdid(HMONITOR) override { return { }; }

    void getWindowSize(HWND window, uint32_t* w, uint32_t* h) override {
      std::lock_guard<std::mutex> l(g_mu);
      bool ok = have_target() && window != nullptr;   // any game HWND: the runtime has one surface
      if (w) *w = ok ? (g_buf_w ? g_buf_w : g_screen_w) : 0;
      if (h) *h = ok ? (g_buf_h ? g_buf_h : g_screen_h) : 0;
    }

    void resizeWindow(HWND window, DxvkWindowState*, uint32_t w, uint32_t h) override {
      std::lock_guard<std::mutex> l(g_mu);
#ifdef __ANDROID__
      // with an output size the buffers stay at it; the game's window size still follows its request
      if (g_out_w) { if (window) { g_buf_w = w; g_buf_h = h; } }
      else if (g_window && window && ANativeWindow_setBuffersGeometry(g_window, int32_t(w), int32_t(h), 0) == 0) { g_buf_w = w; g_buf_h = h; }
#else
      (void)window; (void)w; (void)h;
#endif
    }

    bool setWindowMode(HMONITOR h, HWND window, DxvkWindowState*, const WsiMode&) override { return h == monitor() && isWindow(window); }
    bool enterFullscreenMode(HMONITOR h, HWND window, DxvkWindowState*, bool) override { return h == monitor() && isWindow(window); }
    bool leaveFullscreenMode(HWND window, DxvkWindowState*, bool) override { return isWindow(window); }
    bool restoreDisplayMode() override { return true; }
    HMONITOR getWindowMonitor(HWND window) override { return isWindow(window) ? monitor() : nullptr; }
    bool isWindow(HWND window) override { std::lock_guard<std::mutex> l(g_mu); return have_target() && window != nullptr; }
    bool isMinimized(HWND) override { return false; }
    bool isOccluded(HWND) override { return false; }
    void updateFullscreenWindow(HMONITOR, HWND, bool) override { }

    VkResult createSurface(HWND, PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkSurfaceKHR* surface) override {
      std::lock_guard<std::mutex> l(g_mu);
      if (!have_target()) return VK_ERROR_SURFACE_LOST_KHR;
#ifdef __ANDROID__
      auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(gipa(instance, "vkCreateAndroidSurfaceKHR"));
      if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
      VkAndroidSurfaceCreateInfoKHR info = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
      info.window = g_window;
      return create(instance, &info, nullptr, surface);
#else
      auto create = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(gipa(instance, "vkCreateXlibSurfaceKHR"));
      if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
      VkXlibSurfaceCreateInfoKHR info = { VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR };
      info.dpy = g_display;
      info.window = g_xwindow;
      return create(instance, &info, nullptr, surface);
#endif
    }
  };

  static bool createHpDriver(WsiDriver** driver) {
    *driver = new HpWsiDriver();
    return true;
  }

  WsiBootstrap HpWSI = { "HP", createHpDriver };

}
