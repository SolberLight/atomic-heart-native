package dev.ahport.atomicheart;

import android.content.Context;
import android.os.Bundle;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Display;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.RelativeLayout;

import org.libsdl.app.SDLActivity;

/**
 * Runs Atomic Heart via Clean-Room Cranelift Lazy JIT:
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 JIT, XAudio2.9 mixer, and Direct3D 11 via DXVK Native.
 */
public class GameActivity extends SDLActivity {
    @Override protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }

    @Override protected String[] getArguments() {
        // The third argument tells the runtime that this Steam account was confirmed to own the game
        // (SteamOwnership); without it the runtime will not start the Steam release.
        String owner = SteamOwnership.verified(this) ? "owner=" + SteamOwnership.APP_ID : "owner=0";
        return new String[] { Launcher.gameDir(this).getAbsolutePath(), Launcher.userDir(this).getAbsolutePath(), owner };
    }

    static native void nativeSetPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    static native void nativeTap(float x, float y);
    static native void nativeLook(float dx, float dy);
    static native long nativeJitCompiles();
    static native long nativePipelineCompiles();

    /** Bottom-left spinner while the JIT or DXVK compiles (Launcher's "Compile indicator" setting). */
    private CompileIndicator compiling;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (mSurface == null) return;
        if (mLayout != null)
            mLayout.addView(new PadView(this), new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        if (mLayout != null && Launcher.compileIndicator(this)) {
            compiling = new CompileIndicator(this);
            int size = Math.round(26 * getResources().getDisplayMetrics().density);
            int margin = Math.round(10 * getResources().getDisplayMetrics().density);
            RelativeLayout.LayoutParams lp = new RelativeLayout.LayoutParams(size, size);
            lp.addRule(RelativeLayout.ALIGN_PARENT_BOTTOM);
            lp.addRule(RelativeLayout.ALIGN_PARENT_LEFT);
            lp.setMargins(margin, 0, 0, margin);
            mLayout.addView(compiling, lp);
        }
        // Vulkan driver picked in the launcher (GpuDrivers); "0" keeps android_main.c from auto-picking files/driver/.
        String drv = GpuDrivers.libraryForLaunch(this);
        nativeSetenv("SN_VK_DRIVER", "0");
        if (drv != null) nativeSetenv("SN_VK_DRIVER_PATH", drv);
        String sid = SteamOwnership.steamId(this);
        if (sid != null && sid.matches("7656\\d{13}")) nativeSetenv("W64_STEAMID", sid);
        nativeSetenv("W64_RUMBLE", Integer.toString(Launcher.rumble(this)));
        int cap = Launcher.fpsCap(this);
        if (cap > 0) {
            nativeSetenv("W64_FPS_CAP", Integer.toString(cap));
            requestRefreshFor(cap);
        }
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
        int rw = Launcher.renderWidth(this);
        // Native size still pins the surface to the panel's real size: the view is measured before the
        // immersive mode hides the system bars, which would otherwise give e.g. 1920x970 instead of 1920x1080.
        int sw = rw == 0 || rw >= w ? w : rw;
        int sh = sw == w ? h : Math.round((float) h * sw / w / 2f) * 2;
        Log.i("AtomicHeartPort", "render surface " + sw + "x" + sh + " (display " + w + "x" + h + "), frame cap " + cap);
        mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        // Upscaling: the surface keeps the display's size and the present path scales the game's frames up with
        // FSR 1 or Snapdragon GSR 1 (gfx/dxvk2/hp_upscale.cpp); without it Android stretches the smaller surface.
        int up = Launcher.upscaler(this);
        if (up != 0 && sw < w) {
            mSurface.getHolder().setFixedSize(w, h);
            nativeSetenv("HP_OUTPUT_SIZE", w + "x" + h);
            nativeSetenv("HP_UPSCALER", up == 2 ? "sgsr" : "fsr1");
            nativeSetenv("HP_SHARPNESS", Integer.toString(Launcher.sharpness(this)));
        } else {
            mSurface.getHolder().setFixedSize(sw, sh);
        }
        nativeSetenv("W64_RENDER_SIZE", sw + "x" + sh);
        // Frame generation (off by default): lsfg-vk with the player's own Lossless.dll (gfx/lsfg)
        int fg = Launcher.frameGen(this);
        if (fg >= 2 && Launcher.losslessDll(this).isFile()) {
            nativeSetenv("HP_LSFG", Integer.toString(fg));
            nativeSetenv("HP_LSFG_FLOW", "0.5");
        }
    }

    /**
     * Asks for the slowest display mode whose refresh rate is a whole multiple of the frame cap
     * (120 Hz for 40 fps), so every frame is shown for the same number of refreshes. Android only
     * grants it within the system's own refresh-rate setting (see highRefreshAllowed).
     */
    @Override protected void onResume() {
        super.onResume();
        if (compiling != null) compiling.start();
        // in front: the background upload waits (CloudSyncJob)
        try { new java.io.File(Launcher.userDir(this), CloudSyncJob.GAME_ACTIVE).createNewFile(); } catch (java.io.IOException ignored) { }
    }

    @Override protected void onPause() {
        if (compiling != null) compiling.stop();
        // The session pauses or ends: upload its saves once the Thor is online, whether or not the launcher
        // comes back (10 s for the game to finish writing them).
        new java.io.File(Launcher.userDir(this), CloudSyncJob.GAME_ACTIVE).delete();
        CloudSyncJob.schedule(this, 10_000);
        super.onPause();
    }

    private void requestRefreshFor(int cap) {
        Display d = getWindowManager().getDefaultDisplay();
        Display.Mode cur = d.getMode(), best = null;
        for (Display.Mode m : d.getSupportedModes()) {
            if (m.getPhysicalWidth() != cur.getPhysicalWidth() || m.getPhysicalHeight() != cur.getPhysicalHeight()) continue;
            float k = m.getRefreshRate() / cap;
            if (k < 0.99f || Math.abs(k - Math.round(k)) > 0.01f) continue;
            if (best == null || m.getRefreshRate() < best.getRefreshRate()) best = m;
        }
        if (best == null) return;
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(lp);
        Log.i("AtomicHeartPort", "display mode " + best.getRefreshRate() + " Hz requested for a " + cap + " fps cap");
    }

    /** A short pulse on every controller with a motor, at what a strong hit feels like with this strength. */
    static void rumblePreview(int percent) {
        if (percent <= 0) return;
        int level = Math.min(255, Math.max(1, 190 * percent / 100));
        for (int id : android.view.InputDevice.getDeviceIds()) {
            android.view.InputDevice d = android.view.InputDevice.getDevice(id);
            if (d == null || (d.getSources() & (android.view.InputDevice.SOURCE_GAMEPAD | android.view.InputDevice.SOURCE_JOYSTICK)) == 0) continue;
            try {
                android.os.VibratorManager vm = d.getVibratorManager();
                int[] ids = vm.getVibratorIds();
                if (ids.length == 0) continue;
                android.os.CombinedVibration.ParallelCombination all = android.os.CombinedVibration.startParallel();
                for (int v : ids) all.addVibrator(v, android.os.VibrationEffect.createOneShot(250, level));
                vm.vibrate(all.combine());
            } catch (RuntimeException e) {
                Log.w("AtomicHeartPort", "rumble preview failed on " + d.getName(), e);
            }
        }
    }

    /** False when the system refresh-rate setting keeps the screen at 60 Hz, which apps cannot override. */
    static boolean highRefreshAllowed(Context c) {
        try {
            return Settings.System.getFloat(c.getContentResolver(), "peak_refresh_rate", 120f) > 100f;
        } catch (RuntimeException e) {
            return true;   // unreadable on this system: assume the request may be granted
        }
    }
}
