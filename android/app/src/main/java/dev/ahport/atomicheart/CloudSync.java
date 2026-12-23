package dev.ahport.atomicheart;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.SecureRandom;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipInputStream;

/**
 * Two-way Steam Cloud sync of the game's Auto-Cloud saves, the way the Steam client does it around a game
 * session, through a Steam CM connection signed in with the Steam-client token from the QR sign-in (SteamCM).
 *
 * Every file is planned from three SHA-1s: this device's copy, the cloud's copy and the copy both had at the
 * last sync (kept in user/steam_cloud_state.json). A side that changed alone wins; when both changed (or there is
 * no earlier sync to compare with) the file is a conflict and is left alone until the player picks a side.
 * Whatever gets replaced is backed up first (user/save_backups/&lt;time&gt;/device|cloud/...), downloads are
 * checked against the cloud's SHA-1, and uploads are checked by reading the cloud's file list back.
 */
final class CloudSync {
    private CloudSync() {}

    static final String MACHINE = "Atomic Heart Port (Android)";
    /** Steam build the importer accepts (GameImporter.KNOWN_TEXT_SHA256); reported with uploads like the client does. */
    private static final long APP_BUILD = 24534183L;
    /** Where Atomic Heart keeps its Auto-Cloud saves, used when the cloud has none yet. */
    private static final String[] DEFAULT_PREFIXES = { "%WinAppDataLocal%AtomicHeart/Saved/SaveGames/" };
    private static final String DEFAULT_EXT = ".sav";
    /**
     * Kept per device: the game's options (resolution, frame cap, quality) suit this handheld and a PC or
     * DroidDeck differently, so they are neither uploaded nor replaced by the cloud's copy.
     */
    static final Set<String> DEVICE_ONLY = new HashSet<>(java.util.Collections.singletonList("SavedSettings.sav"));
    private static final String STATE = "steam_cloud_state.json";
    private static final String PREF_CLIENT_ID = "cloud_client_id";

    /** Steam Auto-Cloud roots mapped into the port's C: drive (GameInstall and others are never touched). */
    private static final Map<String, String> ROOTS = new LinkedHashMap<>();
    static {
        ROOTS.put("WinAppDataLocal", "C/Users/Player/AppData/Local");
        ROOTS.put("WinAppDataLocalLow", "C/Users/Player/AppData/LocalLow");
        ROOTS.put("WinAppDataRoaming", "C/Users/Player/AppData/Roaming");
        ROOTS.put("WinMyDocuments", "C/Users/Player/Documents");
        ROOTS.put("WinSavedGames", "C/Users/Player/Saved Games");
    }
    private static final Pattern ROOTED = Pattern.compile("^%([A-Za-z]+)%(.*)$");

    enum Action { IN_SYNC, DOWNLOAD, UPLOAD, CONFLICT }

    static final class Entry {
        final String name;   // cloud name: "%Root%path/file"
        final File local;
        String localSha, cloudSha, stateSha;
        long localMs, cloudSec;
        int platforms = 1;   // ERemoteStoragePlatform: Windows, as the game's files have
        Action action;

        Entry(String name, File local) { this.name = name; this.local = local; }

        String shortName() { return name.substring(name.lastIndexOf('/') + 1); }
        /** For conflicts: whether this device's copy was written after the cloud's. */
        boolean deviceNewer() { return localSha != null && (cloudSha == null || localMs / 1000 > cloudSec); }
    }

    static final class Result {
        int downloaded, uploaded, inSync;
        final List<Entry> conflicts = new ArrayList<>();
        File backup;
        long newestCloudSec;
    }

    interface Progress { void update(String what, int done, int total); }

    /**
     * Syncs both ways. resolve: null leaves conflicts untouched (they come back in Result.conflicts);
     * DOWNLOAD or UPLOAD settles every conflict that way.
     */
    static Result sync(Context ctx, String account, String refreshToken, int appId, File userDir, Action resolve, Progress p)
            throws IOException {
        return sync(ctx, account, refreshToken, appId, userDir, resolve, false, p);
    }

    /**
     * uploadOnly: send this device's changes but download nothing and leave conflicts for the launcher. The
     * background upload (CloudSyncJob) uses it, as the game's process may still be alive with its saves loaded.
     * One sync at a time: the launcher and the background job share this lock.
     */
    static synchronized Result sync(Context ctx, String account, String refreshToken, int appId, File userDir, Action resolve,
                                    boolean uploadOnly, Progress p) throws IOException {
        p.update(null, 0, 0);
        try (SteamCM cm = SteamCM.connect()) {
            long clientId = clientId(ctx);
            long steamId = cm.logon(account, refreshToken, MACHINE, (int) clientId | 1);
            Map<String, String> state = loadState(userDir, steamId);
            Listing cloud = list(cm, appId);
            List<Entry> plan = plan(userDir, cloud, state);

            Result r = new Result();
            for (Entry e : cloud.files.values()) r.newestCloudSec = Math.max(r.newestCloudSec, e.cloudSec);
            List<Entry> downloads = new ArrayList<>(), uploads = new ArrayList<>();
            for (Entry e : plan) {
                if (e.action == Action.CONFLICT) {
                    if (resolve == Action.DOWNLOAD && e.cloudSha != null) e.action = Action.DOWNLOAD;
                    else if (resolve == Action.UPLOAD && e.localSha != null) e.action = Action.UPLOAD;
                    else { r.conflicts.add(e); continue; }
                }
                if (e.action == Action.DOWNLOAD) { if (!uploadOnly) downloads.add(e); }
                else if (e.action == Action.UPLOAD) uploads.add(e);
            }
            int total = downloads.size() + uploads.size(), done = 0;

            // 1. back up everything that is about to be replaced, on either side
            File stamp = new File(userDir, "save_backups/" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date()));
            for (Entry e : downloads) {
                if (!e.local.isFile()) continue;
                write(backupFile(stamp, "device", e), readAll(e.local));
                r.backup = stamp;
            }
            for (Entry e : uploads) {
                if (e.cloudSha == null) continue;
                p.update(e.shortName(), done, total);
                write(backupFile(stamp, "cloud", e), download(cm, appId, e));
                r.backup = stamp;
            }

            // 2. downloads
            for (Entry e : downloads) {
                p.update(e.shortName(), ++done, total);
                byte[] data = download(cm, appId, e);
                File dir = e.local.getParentFile();
                if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
                File part = new File(e.local.getPath() + ".part");
                write(part, data);
                if (!part.renameTo(e.local)) throw new IOException("cannot write " + e.local);
                if (e.cloudSec > 0) e.local.setLastModified(e.cloudSec * 1000L);
                state.put(e.name, e.cloudSha);
                r.downloaded++;
            }

            // 3. uploads, then read the cloud's list back to confirm each one
            if (!uploads.isEmpty()) {
                Map<Entry, byte[]> bytes = new HashMap<>();
                for (Entry e : uploads) {
                    byte[] d = readAll(e.local);
                    if (!hex(sha1(d)).equals(e.localSha)) throw new IOException(e.shortName() + " changed while syncing; try again");
                    bytes.put(e, d);
                }
                done = upload(cm, appId, clientId, uploads, bytes, p, done, total);
                Listing after = list(cm, appId);
                List<String> lost = new ArrayList<>();
                for (Entry e : uploads) {
                    Entry c = after.files.get(e.name);
                    if (c != null && e.localSha.equals(c.cloudSha)) { state.put(e.name, e.localSha); r.uploaded++; }
                    else lost.add(e.shortName());
                }
                saveState(userDir, steamId, state);
                if (!lost.isEmpty()) throw new IOException("Steam Cloud did not keep " + String.join(", ", lost));
            }

            for (Entry e : plan) if (e.action == Action.IN_SYNC) { state.put(e.name, e.localSha); r.inSync++; }
            saveState(userDir, steamId, state);
            return r;
        }
    }

    /** True if a save differs from what the last sync left (cheap check for an automatic sync). */
    static boolean deviceChangedSinceSync(File userDir) {
        return pendingUploads(userDir) > 0;
    }

    /** How many saves on this device differ from what the last sync left (waiting to be uploaded). */
    static int pendingUploads(File userDir) {
        Map<String, String> state = loadState(userDir, 0);
        if (state.isEmpty()) return 0;
        int n = 0;
        Set<String> prefixes = new HashSet<>();
        for (String name : state.keySet()) prefixes.add(name.substring(0, name.lastIndexOf('/') + 1));
        for (String prefix : prefixes) {
            File dir = resolve(userDir, prefix + "x");
            if (dir == null) continue;
            File[] files = dir.getParentFile().listFiles();
            if (files == null) continue;
            for (File f : files) {
                String name = prefix + f.getName();
                if (!f.isFile() || !f.getName().endsWith(DEFAULT_EXT) || DEVICE_ONLY.contains(f.getName())) continue;
                try {
                    if (!hex(sha1(readAll(f))).equals(state.get(name))) n++;
                } catch (IOException e) {
                    n++;
                }
            }
        }
        return n;
    }

    // ------------------------------------------------------------------ planning

    private static final class Listing {
        final Map<String, Entry> files = new TreeMap<>();
        final List<String> prefixes = new ArrayList<>();
    }

    private static Listing list(SteamCM cm, int appId) throws IOException {
        SteamCM.Fields r = cm.call("Cloud.GetAppFileChangelist#1", new SteamCM.PB().varint(1, appId).varint(2, 0));
        Listing l = new Listing();
        for (byte[] b : r.all(4)) l.prefixes.add(new String(b, StandardCharsets.UTF_8));
        for (byte[] b : r.all(2)) {
            SteamCM.Fields f = SteamCM.Fields.parse(b);
            if (f.num(5, 0) != 0) continue;   // forgotten or deleted
            String file = f.str(1);
            if (file == null) continue;
            long idx = f.has(7) ? f.num(7, -1) : -1;
            String name = (idx >= 0 && idx < l.prefixes.size() ? l.prefixes.get((int) idx) : "") + file;
            Entry e = new Entry(name, null);
            byte[] sha = f.bytes(2);
            e.cloudSha = sha == null ? null : hex(sha);
            e.cloudSec = f.num(3, 0);
            e.platforms = (int) f.num(6, 1);
            l.files.put(name, e);
        }
        return l;
    }

    private static List<Entry> plan(File userDir, Listing cloud, Map<String, String> state) throws IOException {
        Map<String, Entry> all = new TreeMap<>();
        Map<String, Set<String>> extByPrefix = new HashMap<>();
        for (Entry c : cloud.files.values()) {
            File local = resolve(userDir, c.name);
            if (local == null || DEVICE_ONLY.contains(c.shortName())) continue;
            Entry e = new Entry(c.name, local);
            e.cloudSha = c.cloudSha; e.cloudSec = c.cloudSec; e.platforms = c.platforms;
            all.put(e.name, e);
            String prefix = c.name.substring(0, c.name.lastIndexOf('/') + 1);
            String s = c.shortName();
            int dot = s.lastIndexOf('.');
            if (dot > 0) extByPrefix.computeIfAbsent(prefix, k -> new HashSet<>()).add(s.substring(dot).toLowerCase(Locale.ROOT));
        }
        Set<String> prefixes = new HashSet<>(cloud.prefixes);
        for (String d : DEFAULT_PREFIXES) prefixes.add(d);
        for (String prefix : prefixes) {
            File probe = resolve(userDir, prefix + "x");
            if (probe == null) continue;
            File[] files = probe.getParentFile().listFiles();
            if (files == null) continue;
            Set<String> exts = extByPrefix.getOrDefault(prefix, java.util.Collections.singleton(DEFAULT_EXT));
            for (File f : files) {
                String n = f.getName();
                int dot = n.lastIndexOf('.');
                if (!f.isFile() || n.startsWith(".") || dot <= 0 || !exts.contains(n.substring(dot).toLowerCase(Locale.ROOT))) continue;
                if (DEVICE_ONLY.contains(n)) continue;
                String name = prefix + n;
                if (!all.containsKey(name)) all.put(name, new Entry(name, f));
            }
        }
        for (Entry e : all.values()) {
            if (e.local.isFile()) {
                e.localSha = hex(sha1(readAll(e.local)));
                e.localMs = e.local.lastModified();
            }
            e.stateSha = state.get(e.name);
            String l = e.localSha, c = e.cloudSha, s = e.stateSha;
            if (l != null && l.equals(c)) e.action = Action.IN_SYNC;
            else if (l == null) e.action = Action.DOWNLOAD;                       // only in the cloud
            else if (c == null) e.action = s == null ? Action.UPLOAD : Action.CONFLICT;   // new here / deleted in the cloud
            else if (c.equals(s)) e.action = Action.UPLOAD;                       // only this device changed it
            else if (l.equals(s)) e.action = Action.DOWNLOAD;                     // only the cloud changed it
            else e.action = Action.CONFLICT;                                      // both changed, or never synced
        }
        return new ArrayList<>(all.values());
    }

    /** The local file for a cloud name, or null when its root is not one the port maps (or the path escapes it). */
    static File resolve(File userDir, String name) {
        Matcher m = ROOTED.matcher(name);
        if (!m.matches()) return null;
        String base = ROOTS.get(m.group(1));
        String rel = safeRel(m.group(2));
        if (base == null || rel == null) return null;
        File root = new File(userDir, base), f = new File(root, rel);
        try {
            if (!f.getCanonicalPath().startsWith(root.getCanonicalPath() + File.separator)) return null;
        } catch (IOException e) {
            return null;
        }
        return f;
    }

    /** A relative path with no empty, "." or ".." parts, using '/', or null. */
    static String safeRel(String p) {
        StringBuilder b = new StringBuilder();
        for (String part : p.split("[\\\\/]+")) {
            if (part.isEmpty() || part.equals(".")) continue;
            if (part.equals("..") || part.indexOf(':') >= 0) return null;
            if (b.length() > 0) b.append('/');
            b.append(part);
        }
        return b.length() == 0 ? null : b.toString();
    }

    // ------------------------------------------------------------------ transfers

    private static byte[] download(SteamCM cm, int appId, Entry e) throws IOException {
        SteamCM.Fields r = cm.call("Cloud.ClientFileDownload#1", new SteamCM.PB().varint(1, appId).string(2, e.name));
        if (r.num(11, 0) != 0) throw new IOException(e.shortName() + " is stored encrypted in Steam Cloud");
        String host = r.str(7), path = r.str(8);
        if (host == null || path == null) throw new IOException("Steam gave no download address for " + e.shortName());
        HttpURLConnection c = open("https://" + host + path, "GET", headers(r.all(10), host));
        byte[] data;
        try {
            int code = c.getResponseCode();
            if (code != 200) throw new IOException("download of " + e.shortName() + " failed (HTTP " + code + ")");
            try (InputStream in = c.getInputStream()) { data = SteamCM.readAll(in); }
        } finally {
            c.disconnect();
        }
        long size = r.num(2, data.length), raw = r.num(3, size);
        if (raw != size) data = unzipFirst(data);   // larger files come zipped
        if (e.cloudSha == null || !hex(sha1(data)).equals(e.cloudSha))
            throw new IOException("download of " + e.shortName() + " did not match Steam Cloud's checksum");
        cm.heartbeat();
        return data;
    }

    private static int upload(SteamCM cm, int appId, long clientId, List<Entry> ups, Map<Entry, byte[]> bytes,
                              Progress p, int done, int total) throws IOException {
        SteamCM.PB begin = new SteamCM.PB().varint(1, appId).string(2, MACHINE);
        for (Entry e : ups) begin.string(3, e.name);
        begin.varint(5, clientId).varint(6, APP_BUILD);
        long batch = cm.call("Cloud.BeginAppUploadBatch#1", begin).num(1, 0);
        boolean ok = false;
        try {
            for (Entry e : ups) {
                p.update(e.shortName(), ++done, total);
                byte[] d = bytes.get(e), sha = sha1(d);
                SteamCM.Fields u;
                try {
                    u = cm.call("Cloud.ClientBeginFileUpload#1", new SteamCM.PB()
                            .varint(1, appId).varint(2, d.length).varint(3, d.length).bytes(4, sha)
                            .varint(5, Math.max(1, e.localMs / 1000)).string(6, e.name)
                            .varint(7, e.platforms & 0xffffffffL).varint(9, 0).bool(10, false).bool(11, false)
                            .varint(13, batch));
                } catch (SteamCM.Failure f) {
                    if (f.eresult == SteamCM.EResult_DuplicateRequest) continue;   // the cloud already has these bytes
                    throw f;
                }
                boolean sent = false;
                try {
                    for (byte[] b : u.all(2)) {
                        putBlock(SteamCM.Fields.parse(b), d, e);
                        cm.heartbeat();
                    }
                    sent = true;
                } finally {
                    SteamCM.PB commit = new SteamCM.PB().bool(1, sent).varint(2, appId).bytes(3, sha).string(4, e.name);
                    if (sent) {
                        if (cm.call("Cloud.ClientCommitFileUpload#1", commit).num(1, 0) == 0)
                            throw new IOException("Steam Cloud did not accept " + e.shortName());
                    } else {
                        try { cm.call("Cloud.ClientCommitFileUpload#1", commit); } catch (IOException ignored) { }
                    }
                }
            }
            ok = true;
        } finally {
            SteamCM.PB complete = new SteamCM.PB().varint(1, appId).varint(2, batch)
                    .varint(3, ok ? SteamCM.EResult_OK : SteamCM.EResult_Fail);
            if (ok) cm.call("Cloud.CompleteAppUploadBatchBlocking#1", complete);
            else try { cm.call("Cloud.CompleteAppUploadBatchBlocking#1", complete); } catch (IOException ignored) { }
        }
        return done;
    }

    private static void putBlock(SteamCM.Fields b, byte[] data, Entry e) throws IOException {
        String host = b.str(1), path = b.str(2);
        if (host == null || path == null) throw new IOException("Steam gave no upload address for " + e.shortName());
        byte[] body = b.bytes(8);
        if (body == null) {
            long off = b.num(6, 0), len = b.num(7, data.length);
            if (off < 0 || len < 0 || off + len > data.length) throw new IOException("bad upload block for " + e.shortName());
            body = java.util.Arrays.copyOfRange(data, (int) off, (int) (off + len));
        }
        String method;
        switch ((int) b.num(4, 4)) {
            case 1: method = "GET"; break;
            case 3: method = "POST"; break;
            case 4: method = "PUT"; break;
            default: throw new IOException("unexpected upload method for " + e.shortName());
        }
        HttpURLConnection c = open("https://" + host + path, method, headers(b.all(5), host));
        try {
            if (!method.equals("GET")) {
                c.setDoOutput(true);
                c.setFixedLengthStreamingMode(body.length);
                try (OutputStream o = c.getOutputStream()) { o.write(body); }
            }
            int code = c.getResponseCode();
            if (code < 200 || code >= 300) throw new IOException("upload of " + e.shortName() + " failed (HTTP " + code + ")");
        } finally {
            c.disconnect();
        }
    }

    private static Map<String, String> headers(List<byte[]> list, String host) throws IOException {
        Map<String, String> h = new LinkedHashMap<>();
        for (byte[] b : list) {
            SteamCM.Fields f = SteamCM.Fields.parse(b);
            String k = f.str(1), v = f.str(2);
            if (k == null || v == null || k.equalsIgnoreCase("Content-Length")) continue;
            if (k.equalsIgnoreCase("Host") && v.equalsIgnoreCase(host)) continue;
            h.put(k, v);
        }
        return h;
    }

    private static HttpURLConnection open(String url, String method, Map<String, String> headers) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(20_000);
        c.setReadTimeout(60_000);
        c.setRequestMethod(method);
        c.setRequestProperty("User-Agent", "AtomicHeartPort/" + BuildConfig.VERSION_NAME);
        for (Map.Entry<String, String> h : headers.entrySet()) c.setRequestProperty(h.getKey(), h.getValue());
        return c;
    }

    private static byte[] unzipFirst(byte[] zip) throws IOException {
        try (ZipInputStream z = new ZipInputStream(new ByteArrayInputStream(zip))) {
            if (z.getNextEntry() == null) throw new IOException("empty archive from Steam Cloud");
            return SteamCM.readAll(z);
        }
    }

    // ------------------------------------------------------------------ state, ids, files

    private static Map<String, String> loadState(File userDir, long steamId) {
        Map<String, String> m = new HashMap<>();
        try {
            JSONObject o = new JSONObject(new String(readAll(new File(userDir, STATE)), StandardCharsets.UTF_8));
            if (steamId != 0 && !Long.toString(steamId).equals(o.optString("steamid"))) return m;   // another account
            JSONObject files = o.getJSONObject("files");
            for (Iterator<String> it = files.keys(); it.hasNext(); ) {
                String k = it.next();
                m.put(k, files.getString(k));
            }
        } catch (IOException | JSONException ignored) {
            // no earlier sync
        }
        return m;
    }

    private static void saveState(File userDir, long steamId, Map<String, String> state) throws IOException {
        try {
            JSONObject files = new JSONObject();
            for (Map.Entry<String, String> e : new TreeMap<>(state).entrySet()) files.put(e.getKey(), e.getValue());
            JSONObject o = new JSONObject().put("steamid", Long.toString(steamId)).put("files", files);
            File f = new File(userDir, STATE), part = new File(userDir, STATE + ".part");
            write(part, o.toString(1).getBytes(StandardCharsets.UTF_8));
            if (!part.renameTo(f)) throw new IOException("cannot write " + f);
        } catch (JSONException e) {
            throw new IOException(e.getMessage());
        }
    }

    /** A random id for this install (Steam's client id for upload batches; its low bits are the logon id). */
    private static long clientId(Context ctx) {
        SharedPreferences p = ctx.getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE);
        long id = p.getLong(PREF_CLIENT_ID, 0L);
        if (id == 0L) {
            id = new SecureRandom().nextLong() & 0x7fffffffffffffffL;
            if (id == 0L) id = 1L;
            p.edit().putLong(PREF_CLIENT_ID, id).commit();
        }
        return id;
    }

    private static File backupFile(File stamp, String side, Entry e) throws IOException {
        Matcher m = ROOTED.matcher(e.name);
        String rel = m.matches() ? m.group(1) + "/" + safeRel(m.group(2)) : e.shortName();
        File f = new File(new File(stamp, side), rel);
        if (!f.getParentFile().isDirectory() && !f.getParentFile().mkdirs()) throw new IOException("cannot create " + f.getParent());
        return f;
    }

    private static byte[] sha1(byte[] d) {
        try {
            return MessageDigest.getInstance("SHA-1").digest(d);
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    static String hex(byte[] b) {
        StringBuilder s = new StringBuilder(b.length * 2);
        for (byte x : b) s.append(Character.forDigit((x >> 4) & 15, 16)).append(Character.forDigit(x & 15, 16));
        return s.toString();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) { return SteamCM.readAll(in); }
    }

    private static void write(File f, byte[] data) throws IOException {
        try (FileOutputStream o = new FileOutputStream(f)) { o.write(data); o.getFD().sync(); }
    }
}
