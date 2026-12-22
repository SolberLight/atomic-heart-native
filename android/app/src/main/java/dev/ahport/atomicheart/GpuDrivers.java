package dev.ahport.atomicheart;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Player-supplied Vulkan drivers (Qualcomm adrenotools packages such as APEX, or Mesa Turnip): a meta.json and
 * the driver library in a flat zip.
 *
 * Packages are unpacked to &lt;files&gt;/gpu_drivers/&lt;id&gt;/ (dlopen() only accepts app-private storage). Zips
 * dropped into the inbox, Android/data/&lt;package&gt;/files/gpu_drivers/ (adb push, a file manager), are installed
 * when the driver menu opens. The selection is a plain file; GameActivity hands the chosen library to the native
 * side (SN_VK_DRIVER_PATH), where gfx/hp_d3d11.cpp loads it through libadrenotools.
 */
final class GpuDrivers {
    private static final String TAG = "AtomicHeartPort";

    static final class Driver {
        final String id, name, version, vendor, library;
        final int minApi;
        final File dir;
        Driver(File dir, JSONObject meta) {
            this.dir = dir;
            id = dir.getName();
            name = meta.optString("name", id);
            String v = meta.optString("driverVersion", "");
            version = v.isEmpty() ? meta.optString("packageVersion", "") : v;
            vendor = meta.optString("vendor", "");
            library = meta.optString("libraryName", "");
            minApi = meta.optInt("minApi", 0);
        }
        File libraryFile() { return new File(dir, library); }
        boolean usable() { return !library.isEmpty() && !library.contains("/") && libraryFile().isFile(); }
        String label() { return version.isEmpty() ? name : name + "\n" + (vendor.isEmpty() ? "" : vendor + " · ") + version; }
    }

    private GpuDrivers() {}

    static File root(Context c) { return new File(c.getFilesDir(), "gpu_drivers"); }
    private static File selectionFile(Context c) { return new File(root(c), "selected"); }
    static File inbox(Context c) {
        File external = c.getExternalFilesDir(null);
        return external == null ? null : new File(external, "gpu_drivers");
    }

    static List<Driver> installed(Context c) {
        List<Driver> drivers = new ArrayList<>();
        File[] dirs = root(c).listFiles(File::isDirectory);
        if (dirs == null) return drivers;
        Arrays.sort(dirs, (a, b) -> a.getName().compareToIgnoreCase(b.getName()));
        for (File dir : dirs) {
            if (dir.getName().startsWith(".")) continue;
            try {
                Driver d = new Driver(dir, new JSONObject(read(new File(dir, "meta.json"))));
                if (d.usable()) drivers.add(d);
            } catch (IOException | JSONException ignored) {
            }
        }
        return drivers;
    }

    static Driver selected(Context c) {
        try {
            String id = read(selectionFile(c)).trim();
            if (id.isEmpty()) return null;
            for (Driver d : installed(c)) if (d.id.equals(id)) return d;
        } catch (IOException ignored) {
        }
        return null;
    }

    static void select(Context c, Driver d) throws IOException { write(selectionFile(c), d == null ? "" : d.id); }

    /** The selected driver library for this launch, or null for the system driver. */
    static String libraryForLaunch(Context c) {
        Driver d = selected(c);
        if (d == null) return null;
        if (d.minApi > Build.VERSION.SDK_INT) {
            Log.w(TAG, d.name + " needs API " + d.minApi + "; using the system driver");
            return null;
        }
        Log.i(TAG, "Vulkan driver: " + d.name + " " + d.version + " (" + d.libraryFile() + ")");
        return d.libraryFile().getAbsolutePath();
    }

    static String shortName(Driver d) {
        if (d == null) return "System (Qualcomm)";
        String n = d.name.replaceAll("\\s*[\\(\\[].*$", "").trim();
        return n.isEmpty() ? d.name : n;
    }

    static String summary(Context c) {
        Driver d = selected(c);
        return d == null ? shortName(null) : shortName(d) + (d.version.isEmpty() ? "" : " · " + d.version);
    }

    // ------------------------------------------------------------------ menu

    /** Installs zips waiting in the inbox, then shows the driver list. [importZip] opens the document picker. */
    static void openMenu(Activity a, Runnable changed, Runnable importZip) {
        File inbox = inbox(a);
        List<File> pending = new ArrayList<>();
        if (inbox != null) {
            inbox.mkdirs();
            File[] zips = inbox.listFiles((dir, name) -> name.toLowerCase(Locale.ROOT).endsWith(".zip"));
            if (zips != null) for (File zip : zips) if (!new File(root(a), idFor(zip.getName())).isDirectory()) pending.add(zip);
        }
        if (pending.isEmpty()) { showMenu(a, changed, importZip); return; }
        runWithProgress(a, a.getString(R.string.gpu_installing, pending.size()), () -> {
            StringBuilder errors = new StringBuilder();
            for (File zip : pending) {
                try (InputStream in = new FileInputStream(zip)) { install(a, in, zip.getName()); }
                catch (IOException e) { errors.append(zip.getName()).append(": ").append(e.getMessage()).append('\n'); }
            }
            return errors.toString();
        }, errors -> {
            if (!errors.isEmpty()) error(a, errors.trim());
            showMenu(a, changed, importZip);
        });
    }

    private static void showMenu(Activity a, Runnable changed, Runnable importZip) {
        List<Driver> drivers = installed(a);
        Driver current = selected(a);
        String[] items = new String[drivers.size() + 1];
        items[0] = a.getString(R.string.gpu_system_default);
        int checked = 0;
        for (int i = 0; i < drivers.size(); i++) {
            items[i + 1] = drivers.get(i).label();
            if (current != null && current.id.equals(drivers.get(i).id)) checked = i + 1;
        }
        AlertDialog.Builder b = new AlertDialog.Builder(a).setTitle(R.string.gpu_title)
                .setSingleChoiceItems(items, checked, (dialog, which) -> {
                    dialog.dismiss();
                    Driver choice = which == 0 ? null : drivers.get(which - 1);
                    if (choice != null && choice.minApi > Build.VERSION.SDK_INT) {
                        error(a, a.getString(R.string.gpu_needs_api, choice.name, choice.minApi, Build.VERSION.SDK_INT));
                        return;
                    }
                    try {
                        select(a, choice);
                        Toast.makeText(a, a.getString(R.string.gpu_selected, shortName(choice)), Toast.LENGTH_LONG).show();
                    } catch (IOException e) {
                        error(a, e.getMessage());
                    }
                    changed.run();
                })
                .setNeutralButton(R.string.gpu_import, (d, w) -> importZip.run())
                .setNegativeButton(R.string.gpu_close, null);
        if (!drivers.isEmpty()) b.setPositiveButton(R.string.gpu_remove, (d, w) -> removeMenu(a, drivers, changed));
        b.show();
    }

    private static void removeMenu(Activity a, List<Driver> drivers, Runnable changed) {
        String[] items = new String[drivers.size()];
        for (int i = 0; i < items.length; i++) items[i] = drivers.get(i).label();
        new AlertDialog.Builder(a).setTitle(R.string.gpu_remove_title).setItems(items, (dialog, which) -> {
            Driver d = drivers.get(which);
            Driver current = selected(a);
            try { if (current != null && current.id.equals(d.id)) select(a, null); } catch (IOException ignored) { }
            delete(d.dir);
            File inbox = inbox(a);
            File[] zips = inbox == null ? null : inbox.listFiles();
            if (zips != null) for (File zip : zips) if (idFor(zip.getName()).equals(d.id)) zip.delete();
            changed.run();
        }).setNegativeButton(R.string.gpu_close, null).show();
    }

    static void error(Activity a, String text) {
        if (a.isFinishing() || a.isDestroyed()) { Toast.makeText(a.getApplicationContext(), text, Toast.LENGTH_LONG).show(); return; }
        new AlertDialog.Builder(a).setTitle(R.string.gpu_title).setMessage(text).setPositiveButton(R.string.gpu_close, null).show();
    }

    interface Work { String run() throws Exception; }
    interface Done { void done(String result); }

    /** Runs [work] off the main thread behind a modal spinner; [done] gets its result ("!message" on failure). */
    static void runWithProgress(Activity a, String message, Work work, Done done) {
        int pad = Math.round(24 * a.getResources().getDisplayMetrics().density);
        LinearLayout row = new LinearLayout(a);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(pad, pad, pad, pad);
        ProgressBar spinner = new ProgressBar(a);
        spinner.setIndeterminate(true);
        row.addView(spinner);
        TextView text = new TextView(a);
        text.setText(message);
        text.setTextSize(16);
        text.setPadding(pad, 0, 0, 0);
        row.addView(text);
        AlertDialog progress = new AlertDialog.Builder(a).setView(row).setCancelable(false).show();
        Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            String result;
            try { result = work.run(); }
            catch (Exception e) { result = "!" + (e.getMessage() == null ? e.toString() : e.getMessage()); }
            final String r = result;
            main.post(() -> {
                try { progress.dismiss(); } catch (RuntimeException ignored) { }
                if (!a.isDestroyed()) done.done(r);
            });
        }, "gpu-driver-install").start();
    }

    // ------------------------------------------------------------------ installation

    static String idFor(String fileName) {
        String base = fileName.replaceAll("(?i)(\\.adpkg)?\\.zip$", "");
        String id = base.replaceAll("[^A-Za-z0-9._-]+", "_");
        if (id.startsWith(".")) id = "_" + id.substring(1);
        return id.isEmpty() ? "driver" : id;
    }

    /** Unpacks an adrenotools driver package (meta.json + library; a bare zip with one Vulkan library works too). */
    static Driver install(Context c, InputStream source, String fileName) throws IOException {
        File root = root(c);
        root.mkdirs();
        String id = idFor(fileName);
        File staging = new File(root, ".staging-" + id);
        delete(staging);
        if (!staging.mkdirs()) throw new IOException("cannot create " + staging);
        try {
            int files = 0;
            try (ZipInputStream zip = new ZipInputStream(source)) {
                byte[] buffer = new byte[1 << 16];
                for (ZipEntry e; (e = zip.getNextEntry()) != null; ) {
                    if (e.isDirectory()) continue;
                    String name = new File(e.getName()).getName();
                    if (name.isEmpty() || name.startsWith(".") || name.contains("..")) continue;
                    try (OutputStream o = new FileOutputStream(new File(staging, name))) {
                        for (int n; (n = zip.read(buffer)) > 0; ) o.write(buffer, 0, n);
                    }
                    files++;
                }
            }
            if (files == 0) throw new IOException(c.getString(R.string.gpu_not_a_zip));
            File metaFile = new File(staging, "meta.json");
            JSONObject meta;
            try {
                if (metaFile.isFile()) meta = new JSONObject(read(metaFile));
                else {
                    File[] libs = staging.listFiles((d, n) -> n.endsWith(".so") && n.contains("vulkan"));
                    if (libs == null || libs.length != 1) throw new IOException(c.getString(R.string.gpu_no_meta));
                    meta = new JSONObject().put("name", id).put("libraryName", libs[0].getName());
                    write(metaFile, meta.toString(2));
                }
            } catch (JSONException e) {
                throw new IOException("meta.json: " + e.getMessage());
            }
            String library = meta.optString("libraryName", "");
            if (library.isEmpty() || library.contains("/") || !new File(staging, library).isFile())
                throw new IOException(c.getString(R.string.gpu_no_library, library));
            File target = new File(root, id);
            delete(target);
            if (!staging.renameTo(target)) throw new IOException("cannot install the driver files");
            Driver d = new Driver(target, meta);
            Log.i(TAG, "Installed GPU driver " + d.name + " " + d.version + " in " + target);
            return d;
        } finally {
            delete(staging);
        }
    }

    // ------------------------------------------------------------------ files

    static String read(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        }
    }

    static void write(File f, String text) throws IOException {
        File parent = f.getParentFile();
        if (parent != null) parent.mkdirs();
        File tmp = new File(f.getPath() + ".tmp");
        try (OutputStream out = new FileOutputStream(tmp)) { out.write(text.getBytes(StandardCharsets.UTF_8)); }
        if (!tmp.renameTo(f)) throw new IOException("cannot write " + f);
    }

    static void delete(File f) {
        File[] children = f.listFiles();
        if (children != null) for (File child : children) delete(child);
        f.delete();
    }
}
