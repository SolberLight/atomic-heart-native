package dev.ahport.atomicheart;

import android.app.Activity;
import android.util.DisplayMetrics;
import android.app.AlertDialog;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.util.Locale;

/** Start screen: locates or imports Atomic Heart PC data and launches the game. */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, PICK_LSFG = 4;
    static final String PREFS = "ahport";
    /** Old on/off render setting (true = native size), still honoured until a size is picked. */
    static final String PREF_FULL_RES = "full_res";
    /** Render width; 0 = the display's native size. */
    static final String PREF_RENDER_W = "render_width";
    static final int[] RENDER_WIDTHS = { 960, 1152, 1280, 1440, 1600, 0 };
    /** Frame cap applied by the runtime at present time; 0 = leave it to the game's own setting. */
    static final String PREF_FPS_CAP = "fps_cap";
    static final int[] FPS_CAPS = { 0, 30, 40 };

    static int renderWidth(android.content.Context c) {
        android.content.SharedPreferences p = c.getSharedPreferences(PREFS, MODE_PRIVATE);
        return p.getInt(PREF_RENDER_W, p.getBoolean(PREF_FULL_RES, false) ? 0 : 1280);
    }

    /** Rumble strength in percent of what the game asks for; 0 = off. */
    static final String PREF_RUMBLE = "rumble";
    static final int[] RUMBLE_LEVELS = { 100, 150, 200, 0, 50 };

    static int rumble(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getInt(PREF_RUMBLE, 100);
    }

    /** Show the bottom-left spinner while the JIT or the shader compiler works (on by default). */
    static final String PREF_COMPILE_HUD = "compile_indicator";

    static boolean compileIndicator(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(PREF_COMPILE_HUD, true);
    }

    static int fpsCap(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getInt(PREF_FPS_CAP, 0);
    }

    /** Upscaler when rendering below the display's size: 1 = FSR 1, 2 = Snapdragon GSR 1, 0 = Android's bilinear stretch. */
    static final String PREF_UPSCALER = "upscaler";
    static final int[] UPSCALERS = { 1, 2, 0 };

    static int upscaler(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getInt(PREF_UPSCALER, 1);
    }

    /** Sharpening after upscaling: 0 = off .. 3 = high. */
    static final String PREF_SHARPNESS = "sharpness";
    static final int[] SHARPNESS_LEVELS = { 0, 1, 2, 3 };

    static int sharpness(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getInt(PREF_SHARPNESS, 2);
    }

    /** Frame generation (lsfg-vk with the player's own Lossless.dll): 0 = off, 2 or 3 frames shown per rendered frame. */
    static final String PREF_FRAMEGEN = "frame_gen";
    static final int[] FRAMEGEN_LEVELS = { 0, 2, 3 };

    static int frameGen(android.content.Context c) {
        return c.getSharedPreferences(PREFS, MODE_PRIVATE).getInt(PREF_FRAMEGEN, 0);
    }

    static File losslessDll(Activity a) { return new File(userDir(a), "Lossless.dll"); }
    private TextView status;
    private ProgressBar bar;
    private Button play, importBtn, packBtn, clearJitBtn, steamBtn, cloudBtn, driverBtn, fgBtn;
    /** Frame generation level chosen while Lossless.dll was missing: applied once it is imported. */
    private int pendingFrameGen;
    /** A cloud sync asked for before signing in: runs once the sign-in succeeds. */
    private boolean syncAfterSignIn;
    /** The game was started from here: when the launcher comes back and the game's process is gone, saves are synced. */
    private boolean gameLaunched;
    private volatile boolean syncing;
    /** The launcher came back while the game's process was still shutting down: sync once it has exited. */
    private boolean waitingForGameExit;
    /** While the launcher is in front: retries waiting uploads when the Thor gets a connection back. */
    private android.net.ConnectivityManager.NetworkCallback netCallback;
    /** True once the executable in gameDir is a Steam build this port supports (see GameImporter.KNOWN_TEXT_SHA256). */
    private volatile boolean buildOk;
    private volatile AlertDialog qrDialog;
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** Where the game data is imported to (Launcher import, USB copy). */
    static File importDir(Activity a) { return new File(a.getExternalFilesDir(null), "game"); }
    /** Where Plum Hub's store puts the app's companion files (its OBB folder). */
    static File obbDir(Activity a) { return a.getObbDir(); }
    /**
     * The game data the game runs from: the imported copy in internal storage, else a copy in this app's
     * folder on an SD card (Android/data/&lt;package&gt;/files/game, e.g. pushed over USB), else the OBB download.
     */
    static File gameDir(Activity a) {
        File imp = importDir(a);
        if (GameImporter.installed(imp)) return imp;
        File[] ext = a.getExternalFilesDirs(null);
        for (int i = 1; ext != null && i < ext.length; i++) {
            if (ext[i] == null) continue;
            File sd = new File(ext[i], "game");
            if (GameImporter.installed(sd)) return sd;
        }
        File obb = obbDir(a);
        if (obb != null && GameImporter.installed(obb)) return obb;
        return imp;
    }
    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(Activity a) { return new File(userDir(a), "jit_cache"); }

    /**
     * CPU features the native code is compiled for (tools/build_android_so.sh and jit/.cargo/config.toml:
     * ARMv8.2-A with FP16, RCpc and dot product), as /proc/cpuinfo names them. Without them the game
     * would crash with an illegal instruction, so the launcher won't start it.
     */
    private static final String[] CPU_FEATURES = { "atomics", "asimdrdm", "crc32", "fphp", "asimdhp", "lrcpc", "asimddp" };
    private static String missingCpu;

    /** The required CPU features this device lacks, space-separated; "" if none (or if /proc/cpuinfo can't be read). */
    static synchronized String missingCpuFeatures() {
        if (missingCpu != null) return missingCpu;
        java.util.Set<String> have = new java.util.HashSet<>();
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/cpuinfo"))) {
            for (String line; (line = r.readLine()) != null; ) {
                int c = line.indexOf(':');
                if (!line.startsWith("Features") || c < 0) continue;
                for (String f : line.substring(c + 1).trim().split("\\s+")) have.add(f);
            }
        } catch (java.io.IOException | RuntimeException e) {
            have.clear();
        }
        StringBuilder miss = new StringBuilder();
        if (!have.isEmpty()) {
            for (String f : CPU_FEATURES) if (!have.contains(f)) miss.append(miss.length() > 0 ? " " : "").append(f);
        }
        return missingCpu = miss.toString();
    }

    // ---- look: charcoal panels, warm cream text, one red accent (original palette for this port) ----
    static final int C_BG = 0xFF121114, C_PANEL = 0xFF1C1A1F, C_BUTTON = 0xFF27242B, C_LINE = 0xFF36313B,
            C_TEXT = 0xFFEFE6D2, C_MUTED = 0xFF9C948A, C_ACCENT = 0xFFD63A2F, C_ACCENT_DARK = 0xFF9E2620;

    private android.graphics.drawable.GradientDrawable rounded(int fill, int stroke, int strokeColor) {
        android.graphics.drawable.GradientDrawable g = new android.graphics.drawable.GradientDrawable();
        g.setColor(fill);
        g.setCornerRadius(dp(10));
        if (stroke > 0) g.setStroke(stroke, strokeColor);
        return g;
    }

    /** A flat rounded button; a controller's focus gets a cream outline, so the D-pad shows where it is. */
    private Button button(int textRes, boolean primary) {
        Button b = new Button(this);
        if (textRes != 0) b.setText(textRes);
        b.setAllCaps(false);
        android.graphics.drawable.StateListDrawable bg = new android.graphics.drawable.StateListDrawable();
        int fill = primary ? C_ACCENT : C_BUTTON;
        bg.addState(new int[] { -android.R.attr.state_enabled }, rounded(primary ? 0xFF4A2724 : 0xFF1F1D22, 0, 0));
        bg.addState(new int[] { android.R.attr.state_pressed }, rounded(primary ? C_ACCENT_DARK : C_LINE, 0, 0));
        bg.addState(new int[] { android.R.attr.state_focused }, rounded(fill, dp(3), C_TEXT));
        bg.addState(new int[0], rounded(fill, dp(1), primary ? C_ACCENT : C_LINE));
        b.setBackground(bg);
        b.setTextColor(new android.content.res.ColorStateList(
                new int[][] { { -android.R.attr.state_enabled }, new int[0] },
                new int[] { 0xFF6E6862, primary ? Color.WHITE : C_TEXT }));
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, primary ? 24 : 14);
        b.setTypeface(Typeface.create(primary ? "sans-serif-condensed" : "sans-serif-medium", primary ? Typeface.BOLD : Typeface.NORMAL));
        if (primary) b.setLetterSpacing(0.08f);
        b.setGravity(primary ? Gravity.CENTER : Gravity.CENTER_VERTICAL | Gravity.START);
        b.setPadding(dp(16), dp(primary ? 16 : 11), dp(16), dp(primary ? 16 : 11));
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setStateListAnimator(null);
        return b;
    }

    /** A titled panel added to [parent]. */
    private LinearLayout card(LinearLayout parent, int titleRes, boolean gapAbove) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(rounded(C_PANEL, dp(1), C_LINE));
        c.setPadding(dp(14), dp(10), dp(14), dp(14));
        TextView t = new TextView(this);
        t.setText(titleRes);
        t.setAllCaps(true);
        t.setLetterSpacing(0.14f);
        t.setTextColor(C_ACCENT);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        c.addView(t);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        if (gapAbove) lp.topMargin = dp(14);
        parent.addView(c, lp);
        return c;
    }

    private void addTo(LinearLayout card, View v) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(8);
        card.addView(v, lp);
    }

    /** The value after [cur] in [values], wrapping around (the first one if [cur] is not there). */
    private static int nextOf(int[] values, int cur) {
        for (int i = 0; i < values.length; i++) if (values[i] == cur) return values[(i + 1) % values.length];
        return values[0];
    }

    private int dp(int v) { return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()); }

    private static long dirSize(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        File[] list = f.listFiles();
        if (list == null) return 0L;
        long s = 0L;
        for (File c : list) s += dirSize(c);
        return s;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }

    private void updateJitCacheButton() {
        if (clearJitBtn == null) return;
        long bytes = dirSize(jitCacheDir(this));
        String sz = bytes <= 0L
                ? getString(R.string.status_jit_cache_empty)
                : String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
        clearJitBtn.setText(getString(R.string.btn_clear_jit_cache, sz));
        clearJitBtn.setEnabled(bytes > 0L);
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        importDir(this).mkdirs();
        userDir(this).mkdirs();
        boolean landscape = getResources().getDisplayMetrics().widthPixels > getResources().getDisplayMetrics().heightPixels;
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(landscape ? LinearLayout.HORIZONTAL : LinearLayout.VERTICAL);
        root.setPadding(dp(28), dp(22), dp(28), dp(22));
        root.setBackgroundColor(C_BG);

        // Left: who we are, what state the game is in, and the one big button.
        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        ImageView emblem = new ImageView(this);
        emblem.setImageResource(R.mipmap.ic_launcher);
        header.addView(emblem, new LinearLayout.LayoutParams(dp(64), dp(64)));
        LinearLayout names = new LinearLayout(this);
        names.setOrientation(LinearLayout.VERTICAL);
        names.setPadding(dp(14), 0, 0, 0);
        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(C_TEXT);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 28);
        title.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        title.setLetterSpacing(0.02f);
        names.addView(title);
        TextView sub = new TextView(this);
        sub.setText(getString(BuildConfig.LAZY_JIT ? R.string.subtitle_lazy : R.string.subtitle_aot, BuildConfig.VERSION_NAME));
        sub.setTextColor(C_MUTED);
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        names.addView(sub);
        header.addView(names);
        left.addView(header);

        LinearLayout statusCard = new LinearLayout(this);
        statusCard.setOrientation(LinearLayout.VERTICAL);
        statusCard.setBackground(rounded(C_PANEL, dp(1), C_LINE));
        statusCard.setPadding(dp(16), dp(14), dp(16), dp(14));
        status = new TextView(this);
        status.setTextColor(C_TEXT);
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        status.setLineSpacing(0, 1.15f);
        statusCard.addView(status);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setProgressTintList(android.content.res.ColorStateList.valueOf(C_ACCENT));
        bar.setVisibility(View.GONE);
        LinearLayout.LayoutParams bp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(12));
        bp.topMargin = dp(8);
        statusCard.addView(bar, bp);
        LinearLayout.LayoutParams scp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        scp.topMargin = dp(18);
        left.addView(statusCard, scp);

        play = button(R.string.btn_play, true);
        play.setOnClickListener(v -> startGame());
        LinearLayout.LayoutParams pp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        pp.topMargin = dp(16);
        left.addView(play, pp);

        TextView help = new TextView(this);
        help.setTextColor(C_MUTED);
        help.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        help.setLineSpacing(0, 1.1f);
        help.setPadding(0, dp(18), 0, 0);
        help.setText(getString(R.string.help_text,
                importDir(this).getAbsolutePath(),
                obbDir(this) != null ? obbDir(this).getAbsolutePath() : "Android/obb/dev.ahport.atomicheart",
                userDir(this).getAbsolutePath()));
        left.addView(help);

        // Right: settings, grouped.
        LinearLayout right = new LinearLayout(this);
        right.setOrientation(LinearLayout.VERTICAL);

        LinearLayout steam = card(right, R.string.section_steam, false);
        steamBtn = button(R.string.btn_steam_sign_in, false);
        steamBtn.setVisibility(View.GONE);
        steamBtn.setOnClickListener(v -> signInWithSteam());
        addTo(steam, steamBtn);
        cloudBtn = button(R.string.btn_steam_cloud_sync, false);
        cloudBtn.setVisibility(View.GONE);
        cloudBtn.setOnClickListener(v -> syncCloudSaves(true, null));
        addTo(steam, cloudBtn);

        LinearLayout perf = card(right, R.string.section_performance, true);
        driverBtn = button(0, false);
        driverBtn.setOnClickListener(v -> GpuDrivers.openMenu(this, this::updateDriverButton, this::pickDriverZip));
        addTo(perf, driverBtn);
        updateDriverButton();
        // Render size, frame cap and rumble are read by the game process, so they are written with commit().
        Button resBtn = button(0, false);
        DisplayMetrics dmRes = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dmRes);
        int nativeW = Math.max(dmRes.widthPixels, dmRes.heightPixels);
        Runnable showRes = () -> {
            int rw = renderWidth(this);
            resBtn.setText(rw == 0 || rw >= nativeW ? getString(R.string.btn_render_native)
                    : getString(R.string.btn_render_size, rw, rw * 9 / 16, Math.round(rw * 100f / nativeW)));
        };
        resBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_RENDER_W, nextOf(RENDER_WIDTHS, renderWidth(this))).commit();
            showRes.run();
        });
        showRes.run();
        addTo(perf, resBtn);
        Button upBtn = button(0, false);
        Runnable showUp = () -> {
            int u = upscaler(this);
            upBtn.setText(u == 1 ? R.string.btn_upscaler_fsr1 : u == 2 ? R.string.btn_upscaler_sgsr : R.string.btn_upscaler_android);
        };
        upBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_UPSCALER, nextOf(UPSCALERS, upscaler(this))).commit();
            showUp.run();
        });
        showUp.run();
        addTo(perf, upBtn);
        Button sharpBtn = button(0, false);
        Runnable showSharp = () -> {
            int[] sharpNames = { R.string.sharpness_off, R.string.sharpness_low, R.string.sharpness_medium, R.string.sharpness_high };
            sharpBtn.setText(getString(R.string.btn_sharpness, getString(sharpNames[sharpness(this)])));
        };
        sharpBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_SHARPNESS, nextOf(SHARPNESS_LEVELS, sharpness(this))).commit();
            showSharp.run();
        });
        showSharp.run();
        addTo(perf, sharpBtn);
        Button capBtn = button(0, false);
        Runnable showCap = () -> {
            int cap = fpsCap(this);
            capBtn.setText(cap == 0 ? getString(R.string.btn_fps_cap_game)
                    : cap == 40 ? getString(R.string.btn_fps_cap_40) : getString(R.string.btn_fps_cap, cap));
        };
        capBtn.setOnClickListener(v -> {
            int next = nextOf(FPS_CAPS, fpsCap(this));
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_FPS_CAP, next).commit();
            showCap.run();
            if (next == 40 && !GameActivity.highRefreshAllowed(this)) status.setText(R.string.status_fps_cap_needs_120hz);
        });
        showCap.run();
        addTo(perf, capBtn);
        fgBtn = button(0, false);
        fgBtn.setOnClickListener(v -> {
            int next = nextOf(FRAMEGEN_LEVELS, frameGen(this));
            if (next > 0 && !losslessDll(this).isFile()) { pendingFrameGen = next; pickLosslessDll(); return; }
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_FRAMEGEN, next).commit();
            updateFrameGenButton();
        });
        updateFrameGenButton();
        addTo(perf, fgBtn);
        Button rumbleBtn = button(0, false);
        Runnable showRumble = () -> {
            int r = rumble(this);
            rumbleBtn.setText(r == 0 ? getString(R.string.btn_rumble_off) : getString(R.string.btn_rumble, r));
        };
        rumbleBtn.setOnClickListener(v -> {
            int next = nextOf(RUMBLE_LEVELS, rumble(this));
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_RUMBLE, next).commit();
            showRumble.run();
            GameActivity.rumblePreview(next);
        });
        showRumble.run();
        addTo(perf, rumbleBtn);
        Button hudBtn = button(0, false);
        Runnable showHud = () -> hudBtn.setText(compileIndicator(this) ? R.string.btn_compile_hud_on : R.string.btn_compile_hud_off);
        hudBtn.setOnClickListener(v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(PREF_COMPILE_HUD, !compileIndicator(this)).commit();
            showHud.run();
        });
        showHud.run();
        addTo(perf, hudBtn);

        LinearLayout files = card(right, R.string.section_files, true);
        LinearLayout pick = new LinearLayout(this);
        pick.setOrientation(LinearLayout.HORIZONTAL);
        importBtn = button(R.string.btn_import_folder, false);
        importBtn.setOnClickListener(v -> pickFolder());
        packBtn = button(R.string.btn_import_pack, false);
        packBtn.setOnClickListener(v -> pickPack());
        pick.addView(importBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams pk = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        pk.leftMargin = dp(8);
        pick.addView(packBtn, pk);
        addTo(files, pick);
        if (BuildConfig.LAZY_JIT) {
            clearJitBtn = button(0, false);
            clearJitBtn.setOnClickListener(v -> {
                deleteRecursive(jitCacheDir(this));
                updateJitCacheButton();
                status.setText(R.string.status_jit_cache_cleared);
            });
            addTo(files, clearJitBtn);
            updateJitCacheButton();
        }

        if (landscape) {
            ScrollView ls = new ScrollView(this);
            ls.setFillViewport(true);
            ls.addView(left);
            root.addView(ls, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));
            ScrollView rs = new ScrollView(this);
            rs.setFillViewport(true);
            rs.setPadding(dp(24), 0, 0, 0);
            rs.setClipToPadding(false);
            rs.addView(right);
            root.addView(rs, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.1f));
            setContentView(root);
        } else {
            root.addView(left);
            root.addView(right);
            ScrollView sv = new ScrollView(this);
            sv.setFillViewport(true);
            sv.setBackgroundColor(C_BG);
            sv.addView(root);
            setContentView(sv);
        }
        getWindow().setStatusBarColor(C_BG);
        getWindow().setNavigationBarColor(C_BG);
        play.requestFocus();
        refresh();
        // Saves the last session left unsynced are uploaded from onResume (which also runs on a fresh start).
    }

    @Override protected void onResume() {
        super.onResume();
        updateJitCacheButton();
        if (play != null && importer == null) refresh();
        if (gameLaunched && !gameRunning()) {
            gameLaunched = false;
            explainDriverFailure();
            syncCloudSaves(false, null);   // the session ended: upload its saves, as Steam does on exit
        } else if (gameLaunched && !waitingForGameExit) {
            // The game's process is still shutting down (or the game was only put in the background): sync once
            // it has exited. If it stays alive, CloudSyncJob (scheduled by GameActivity) uploads the saves.
            waitingForGameExit = true;
            new Thread(() -> {
                for (int i = 0; i < 60 && gameRunning(); i++) {
                    try { Thread.sleep(500); } catch (InterruptedException e) { break; }
                }
                ui.post(() -> {
                    waitingForGameExit = false;
                    if (gameLaunched && !gameRunning() && !isFinishing()) {
                        gameLaunched = false;
                        explainDriverFailure();
                        syncCloudSaves(false, null);
                    }
                });
            }, "game-exit-wait").start();
        } else if (!gameLaunched && cloudToken() != null && !syncing) {
            // Any other return to the launcher (a fresh start, or after the game crashed or was killed while
            // this activity was gone): upload what changed since the last sync, unless a session still runs.
            File user = userDir(this);
            new Thread(() -> {
                if (!gameRunning() && CloudSync.deviceChangedSinceSync(user)) ui.post(() -> syncCloudSaves(false, null));
            }, "cloud-check").start();
        }
        android.net.ConnectivityManager cm = getSystemService(android.net.ConnectivityManager.class);
        if (cm != null && netCallback == null) {
            netCallback = new android.net.ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(android.net.Network network) {
                    if (cloudToken() == null || gameRunning() || !CloudSync.deviceChangedSinceSync(userDir(Launcher.this))) return;
                    ui.post(() -> { if (!syncing && !gameLaunched) syncCloudSaves(false, null); });
                }
            };
            try { cm.registerDefaultNetworkCallback(netCallback); } catch (RuntimeException e) { netCallback = null; }
        }
    }

    @Override protected void onPause() {
        android.net.ConnectivityManager cm = getSystemService(android.net.ConnectivityManager.class);
        if (cm != null && netCallback != null) {
            try { cm.unregisterNetworkCallback(netCallback); } catch (RuntimeException ignored) { }
        }
        netCallback = null;
        super.onPause();
    }

    /** Adds to the status line how many saves wait to be uploaded, or what the last background upload did. */
    private void showCloudNote() {
        File user = userDir(this);
        new Thread(() -> {
            int pending = CloudSync.pendingUploads(user);
            SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
            String bg = prefs.getString(CloudSyncJob.PREF_RESULT, null);
            long at = prefs.getLong(CloudSyncJob.PREF_RESULT_AT, 0);
            ui.post(() -> {
                if (syncing || status == null) return;
                if (pending > 0) status.append("\n" + getString(R.string.status_cloud_pending, pending));
                else if (bg != null && at > 0)
                    status.append("\n" + bg + " (" + java.text.DateFormat.getTimeInstance(java.text.DateFormat.SHORT).format(new java.util.Date(at)) + ")");
            });
        }, "cloud-note").start();
    }

    /**
     * The session that just ended stopped at start-up because DXVK found no Vulkan driver it can use
     * (runtime.log has "No adapters found"): say which features the selected driver lacks and offer the
     * driver menu, instead of leaving the player back at the launcher with no explanation.
     */
    private void explainDriverFailure() {
        File log = new File(userDir(this), "runtime.log");
        new Thread(() -> {
            StringBuilder why = new StringBuilder();
            boolean failed = false;
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(log))) {
                String l;
                for (int n = 0; (l = r.readLine()) != null && n < 5000; n++) {
                    int i = l.indexOf("Skipping: ");
                    if (i >= 0) why.append("• ").append(l.substring(i + 10).trim()).append('\n');
                    if (l.contains("No adapters found")) { failed = true; break; }
                }
            } catch (java.io.IOException ignored) { }
            if (!failed) return;
            String reasons = why.length() == 0 ? "" : "\n" + why.toString().trim() + "\n";
            ui.post(() -> {
                if (isFinishing()) return;
                new AlertDialog.Builder(this)
                        .setTitle(R.string.gpu_unsupported_title)
                        .setMessage(getString(R.string.gpu_unsupported_text, GpuDrivers.summary(this), reasons))
                        .setPositiveButton(R.string.gpu_unsupported_pick, (d, w) -> { if (driverBtn != null) driverBtn.performClick(); })
                        .setNegativeButton(android.R.string.ok, null)
                        .show();
            });
        }, "driver-check").start();
    }

    /** Whether the game's own process (GameActivity runs in ":game") is still alive. */
    private boolean gameRunning() {
        android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        java.util.List<android.app.ActivityManager.RunningAppProcessInfo> ps = am == null ? null : am.getRunningAppProcesses();
        if (ps != null) for (android.app.ActivityManager.RunningAppProcessInfo p : ps)
            if ((getPackageName() + ":game").equals(p.processName)) return true;
        return false;
    }

    private void refresh() {
        String missing = missingCpuFeatures();
        if (!missing.isEmpty()) {
            play.setEnabled(false);
            steamBtn.setVisibility(View.GONE);
            cloudBtn.setVisibility(View.GONE);
            status.setText(getString(R.string.status_cpu_unsupported, missing));
            return;
        }
        boolean ok = GameImporter.installed(gameDir(this));
        File pack = ok ? null : GameImporter.findPack(obbDir(this), GameImporter.HUB_FALLBACK);
        if (pack != null && importer == null) { unpack(pack, pack::delete); return; }
        play.setEnabled(false);
        if (!ok) {
            steamBtn.setVisibility(View.GONE);
            cloudBtn.setVisibility(View.GONE);
            status.setText(R.string.status_no_data);
            return;
        }
        status.setText(R.string.status_checking_files);
        File exe = new File(gameDir(this), GameImporter.MAIN_EXE);
        new Thread(() -> {
            boolean known = GameImporter.KNOWN_TEXT_SHA256.contains(cachedTextSha(exe));
            ui.post(() -> showReadiness(known));
        }, "build-check").start();
    }

    /** The .text hash of [exe], cached by path, size and modification time (hashing 58 MB takes a moment). */
    private String cachedTextSha(File exe) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        String key = exe.getAbsolutePath() + "|" + exe.length() + "|" + exe.lastModified();
        if (key.equals(p.getString("text_sha_key", null))) return p.getString("text_sha", null);
        String sha = GameImporter.textSha256(exe);
        p.edit().putString("text_sha_key", key).putString("text_sha", sha).apply();
        return sha;
    }

    private void showReadiness(boolean known) {
        buildOk = known;
        if (!known) {
            steamBtn.setVisibility(View.GONE);
            cloudBtn.setVisibility(View.GONE);
            status.setText(R.string.status_build_unknown);
            return;
        }
        steamBtn.setVisibility(View.VISIBLE);
        cloudBtn.setVisibility(View.VISIBLE);
        // A cloud sync that is running keeps the status line for its progress and result.
        if (SteamOwnership.verified(this)) {
            steamBtn.setText(R.string.btn_steam_sign_in_again);
            if (!syncing) {
                status.setText(getString(R.string.status_ready_owned, SteamOwnership.account(this)));
                showCloudNote();
            }
            play.setEnabled(true);
        } else {
            steamBtn.setText(R.string.btn_steam_sign_in);
            if (!syncing) status.setText(R.string.status_need_steam);
        }
    }

    /** Steam QR sign-in: keeps whether the account owns the game, plus the sign-in for Steam Cloud syncs (see SteamOwnership). */
    private void signInWithSteam() {
        ImageView qr = new ImageView(this);
        TextView text = new TextView(this);
        text.setText(R.string.qr_text);
        text.setPadding(0, dp(12), 0, 0);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24), dp(16), dp(24), dp(8));
        box.addView(qr, new LinearLayout.LayoutParams(dp(220), dp(220)));
        box.addView(text);
        final boolean[] cancelled = { false };
        qrDialog = new AlertDialog.Builder(this)
                .setTitle(R.string.qr_title)
                .setView(box)
                .setNegativeButton(R.string.qr_cancel, (d, w) -> cancelled[0] = true)
                .setOnCancelListener(d -> cancelled[0] = true)
                .show();
        new Thread(() -> {
            String error = null;
            SteamOwnership.Outcome outcome = null;
            try {
                SteamOwnership.QrSession s = SteamOwnership.begin();
                final String firstUrl = s.url;
                ui.post(() -> qr.setImageBitmap(qrBitmap(firstUrl, dp(220))));
                long deadline = System.currentTimeMillis() + 5 * 60 * 1000L;
                int failures = 0;
                while (!cancelled[0] && outcome == null && System.currentTimeMillis() < deadline) {
                    Thread.sleep(s.intervalSeconds * 1000L);
                    try {
                        outcome = SteamOwnership.poll(s);
                        failures = 0;
                        if (outcome == null && s.urlChanged) {
                            s.urlChanged = false;
                            final String url = s.url;
                            ui.post(() -> qr.setImageBitmap(qrBitmap(url, dp(220))));
                        }
                    } catch (SteamOwnership.ExpiredException e) {
                        s = SteamOwnership.begin();
                        final String url = s.url;
                        ui.post(() -> qr.setImageBitmap(qrBitmap(url, dp(220))));
                    } catch (java.io.IOException e) {
                        if (++failures >= 5) throw e; // tolerate short network drops while waiting for the scan
                    }
                }
                if (outcome == null && !cancelled[0]) error = getString(R.string.qr_expired);
            } catch (java.io.IOException e) {
                error = String.valueOf(e.getMessage());
            } catch (InterruptedException e) {
                return;
            }
            final SteamOwnership.Outcome o = outcome;
            final String err = error;
            ui.post(() -> {
                if (qrDialog != null) qrDialog.dismiss();
                qrDialog = null;
                if (cancelled[0]) { syncAfterSignIn = false; return; }
                if (o != null && o.owned) {
                    SteamOwnership.remember(this, o);
                    refresh();
                    if (syncAfterSignIn) { syncAfterSignIn = false; syncCloudSaves(true, null); }
                } else if (o != null) {
                    syncAfterSignIn = false;
                    SteamOwnership.forget(this);
                    status.setText(getString(R.string.status_not_owned, o.account));
                    play.setEnabled(false);
                } else {
                    syncAfterSignIn = false;
                    status.setText(getString(R.string.status_steam_error, err));
                }
            });
        }, "steam-sign-in").start();
    }

    /** The saved sign-in if it can reach Steam Cloud (a Steam-client sign-in), else null. */
    private String cloudToken() {
        String t = SteamOwnership.refreshToken(this);
        return t != null && SteamOwnership.isClientToken(t) ? t : null;
    }

    /**
     * Two-way Steam Cloud sync (CloudSync). manual: started from the button (asks to sign in if needed).
     * then: runs afterwards (e.g. starting the game), also when the sync failed and the player chose to go on.
     */
    private void syncCloudSaves(boolean manual, Runnable then) {
        if (syncing) return;
        String token = cloudToken();
        if (token == null) {
            if (manual) {
                syncAfterSignIn = true;
                status.setText(R.string.status_cloud_sign_in);
                signInWithSteam();
            } else if (then != null) {
                then.run();
            }
            return;
        }
        runSync(token, null, then);
    }

    private void runSync(String token, CloudSync.Action resolve, Runnable then) {
        syncing = true;
        cloudBtn.setEnabled(false);
        play.setEnabled(false);
        status.setText(R.string.status_cloud_connecting);
        File user = userDir(this);
        String account = SteamOwnership.account(this);
        new Thread(() -> {
            CloudSync.Result r = null;
            String error = null;
            try {
                r = CloudSync.sync(this, account, token, SteamOwnership.APP_ID, user, resolve, (what, done, total) -> ui.post(() ->
                        status.setText(what == null ? getString(R.string.status_cloud_connecting) : getString(R.string.status_cloud_file, done, total, what))));
            } catch (java.io.IOException e) {
                if (e instanceof SteamCM.Failure) {
                    int er = ((SteamCM.Failure) e).eresult;
                    if (er == SteamCM.EResult_InvalidPassword || er == SteamCM.EResult_AccessDenied
                            || er == SteamCM.EResult_Revoked || er == SteamCM.EResult_Expired)
                        SteamOwnership.forgetRefreshToken(this);
                }
                error = String.valueOf(e.getMessage());
            }
            final CloudSync.Result res = r;
            final String err = error;
            ui.post(() -> {
                syncing = false;
                cloudBtn.setEnabled(true);
                play.setEnabled(buildOk && SteamOwnership.verified(this));
                if (res == null) {
                    status.setText(getString(R.string.status_cloud_error, err));
                    if (then != null) {
                        new AlertDialog.Builder(this)
                                .setTitle(R.string.cloud_failed_title)
                                .setMessage(getString(R.string.cloud_failed_text, err))
                                .setPositiveButton(R.string.cloud_play_anyway, (d, w) -> then.run())
                                .setNegativeButton(R.string.qr_cancel, null)
                                .show();
                    }
                    return;
                }
                status.setText(cloudSummary(res));
                if (!res.conflicts.isEmpty()) showConflicts(token, res, then);
                else if (then != null) then.run();
            });
        }, "steam-cloud").start();
    }

    private String cloudSummary(CloudSync.Result r) {
        if (r.downloaded + r.uploaded + r.inSync + r.conflicts.size() == 0) return getString(R.string.status_cloud_empty);
        String when = r.newestCloudSec > 0
                ? java.text.DateFormat.getDateTimeInstance(java.text.DateFormat.MEDIUM, java.text.DateFormat.SHORT).format(new java.util.Date(r.newestCloudSec * 1000L))
                : "-";
        String m = getString(R.string.status_cloud_done, r.downloaded, r.uploaded, r.inSync, when);
        if (!r.conflicts.isEmpty()) m += "\n" + getString(R.string.status_cloud_conflicts, r.conflicts.size());
        if (r.backup != null) m += "\n" + getString(R.string.status_cloud_backup, r.backup.getAbsolutePath());
        return m;
    }

    /** Saves changed on both sides: the player picks which copy to keep (the other one is backed up first). */
    private void showConflicts(String token, CloudSync.Result r, Runnable then) {
        java.text.DateFormat df = java.text.DateFormat.getDateTimeInstance(java.text.DateFormat.SHORT, java.text.DateFormat.SHORT);
        StringBuilder list = new StringBuilder();
        for (CloudSync.Entry e : r.conflicts) {
            String here = e.localSha == null ? "-" : df.format(new java.util.Date(e.localMs));
            String cloud = e.cloudSha == null ? "-" : df.format(new java.util.Date(e.cloudSec * 1000L));
            list.append(getString(e.deviceNewer() ? R.string.cloud_conflict_device_newer : R.string.cloud_conflict_cloud_newer,
                    e.shortName(), here, cloud)).append('\n');
        }
        new AlertDialog.Builder(this)
                .setTitle(R.string.cloud_conflict_title)
                .setMessage(getString(R.string.cloud_conflict_text, list.toString().trim()))
                .setPositiveButton(R.string.cloud_conflict_upload, (d, w) -> runSync(token, CloudSync.Action.UPLOAD, then))
                .setNegativeButton(R.string.cloud_conflict_download, (d, w) -> runSync(token, CloudSync.Action.DOWNLOAD, then))
                .setNeutralButton(R.string.cloud_conflict_later, (d, w) -> { if (then != null) then.run(); })
                .show();
    }

    private void updateFrameGenButton() {
        if (fgBtn == null) return;
        int fg = frameGen(this);
        fgBtn.setText(fg == 0 ? getString(R.string.btn_framegen_off) : getString(R.string.btn_framegen, fg));
    }

    /** Lossless.dll comes from the player's own Lossless Scaling installation: copied into the app, never shipped. */
    private void pickLosslessDll() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        status.setText(R.string.status_lsfg_pick);
        startActivityForResult(i, PICK_LSFG);
    }

    private void importLosslessDll(Uri doc) {
        File dst = losslessDll(this), tmp = new File(dst.getPath() + ".tmp");
        new Thread(() -> {
            boolean ok = false;
            try (java.io.InputStream in = getContentResolver().openInputStream(doc);
                 java.io.FileOutputStream out = new java.io.FileOutputStream(tmp)) {
                if (in == null) throw new java.io.IOException("unreadable");
                byte[] buf = new byte[1 << 16];
                long total = 0;
                for (int n; (n = in.read(buf)) > 0; total += n) {
                    if (total == 0 && (n < 2 || buf[0] != 'M' || buf[1] != 'Z')) throw new java.io.IOException("not a DLL");
                    out.write(buf, 0, n);
                }
                ok = total > (1 << 20) && tmp.renameTo(dst);
            } catch (java.io.IOException ignored) { }
            if (!ok) tmp.delete();
            final boolean done = ok;
            ui.post(() -> {
                if (done) getSharedPreferences(PREFS, MODE_PRIVATE).edit().putInt(PREF_FRAMEGEN, pendingFrameGen).commit();
                status.setText(done ? R.string.status_lsfg_imported : R.string.status_lsfg_invalid);
                updateFrameGenButton();
            });
        }, "lsfg-import").start();
    }

    private void updateDriverButton() {
        if (driverBtn != null) driverBtn.setText(getString(R.string.btn_gpu_driver, GpuDrivers.summary(this)));
    }

    private void pickDriverZip() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_DRIVER);
    }

    private void installDriverZip(Uri doc) {
        String name = "driver.zip";
        try (android.database.Cursor cur = getContentResolver().query(doc, new String[] { android.provider.OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (cur != null && cur.moveToFirst() && cur.getString(0) != null) name = cur.getString(0);
        } catch (RuntimeException ignored) { }
        final String fileName = name;
        GpuDrivers.runWithProgress(this, getString(R.string.gpu_installing, 1), () -> {
            try (java.io.InputStream in = getContentResolver().openInputStream(doc)) {
                if (in == null) throw new java.io.IOException(fileName);
                GpuDrivers.Driver d = GpuDrivers.install(this, in, fileName);
                GpuDrivers.select(this, d);
                return GpuDrivers.shortName(d);
            }
        }, r -> {
            if (r.startsWith("!")) GpuDrivers.error(this, r.substring(1));
            else android.widget.Toast.makeText(this, getString(R.string.gpu_selected, r), android.widget.Toast.LENGTH_LONG).show();
            updateDriverButton();
        });
    }

    private static Bitmap qrBitmap(String text, int size) {
        try {
            com.google.zxing.common.BitMatrix m = new com.google.zxing.qrcode.QRCodeWriter()
                    .encode(text, com.google.zxing.BarcodeFormat.QR_CODE, size, size);
            Bitmap b = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888);
            for (int y = 0; y < size; y++)
                for (int x = 0; x < size; x++) b.setPixel(x, y, m.get(x, y) ? Color.BLACK : Color.WHITE);
            return b;
        } catch (com.google.zxing.WriterException e) {
            return null;
        }
    }

    private void unpack(File pack, Runnable afterwards) {
        play.setEnabled(false);
        importBtn.setEnabled(false);
        packBtn.setEnabled(false);
        bar.setVisibility(View.VISIBLE);
        importer = new GameImporter(this, obbDir(this), (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_extracting, file, done / 1e9, total / 1e9, rate));
        }));
        final GameImporter imp = importer;
        final android.os.ParcelFileDescriptor pfd = packFd;
        new Thread(() -> {
            GameImporter.Result r;
            if (pfd != null) {
                try (java.io.FileInputStream fis = new java.io.FileInputStream(pfd.getFileDescriptor())) {
                    r = imp.extractPack(fis.getChannel(), afterwards);
                } catch (Exception e) {
                    r = new GameImporter.Result(false, getString(R.string.imp_extract_failed, String.valueOf(e.getMessage())));
                }
            } else {
                r = imp.extractPack(pack, afterwards);
            }
            final GameImporter.Result res = r;
            ui.post(() -> {
                importer = null;
                if (packFd != null) { try { packFd.close(); } catch (Exception ignored) { } packFd = null; }
                bar.setVisibility(View.GONE);
                importBtn.setEnabled(true);
                packBtn.setEnabled(true);
                boolean ok = GameImporter.installed(gameDir(this));
                play.setEnabled(ok);
                status.setText(ok ? getString(R.string.status_ready_to_play, res.message) : res.message);
            });
        }, "unpack").start();
    }

    private void startGame() {
        if (!buildOk || !SteamOwnership.verified(this)) { refresh(); return; }
        if (gameRunning()) { launchGame(); return; }   // back to a session that is still running
        syncCloudSaves(false, this::launchGame);         // like Steam: bring the cloud's newer saves down first
    }

    private void launchGame() {
        gameLaunched = true;
        startActivity(new Intent(this, GameActivity.class));
    }

    private void pickPack() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_PACK);
    }

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(i, PICK_FOLDER);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == PICK_DRIVER) {
            if (res == RESULT_OK && data != null && data.getData() != null) installDriverZip(data.getData());
            return;
        }
        if (req == PICK_LSFG) {
            if (res == RESULT_OK && data != null && data.getData() != null) importLosslessDll(data.getData());
            else refresh();
            return;
        }
        if (req == PICK_PACK && res == RESULT_OK && data != null && data.getData() != null) {
            Uri doc = data.getData();
            try {
                packFd = getContentResolver().openFileDescriptor(doc, "r");
                if (packFd == null) { status.setText(R.string.status_pack_unreadable); return; }
                unpack(null, () -> {
                    try { android.provider.DocumentsContract.deleteDocument(getContentResolver(), doc); } catch (Exception ignored) { }
                });
            } catch (Exception e) {
                status.setText(getString(R.string.status_pack_unreadable_err, String.valueOf(e.getMessage())));
            }
            return;
        }
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        play.setEnabled(false);
        importBtn.setEnabled(false);
        packBtn.setEnabled(false);
        bar.setVisibility(View.VISIBLE);
        importer = new GameImporter(this, importDir(this), (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            status.setText(getString(R.string.progress_copying, file, done / 1e9, total / 1e9, rate));
        }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                bar.setVisibility(View.GONE);
                importBtn.setEnabled(true);
                packBtn.setEnabled(true);
                refresh();
                if (!r.ok || !GameImporter.installed(gameDir(this))) status.setText(r.message);
                else status.setText(getString(R.string.status_ready_to_play, r.message));
            });
        }, "import").start();
    }
}
