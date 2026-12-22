package dev.ahport.atomicheart;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;

/**
 * Confirms that the player's Steam account owns Atomic Heart before the port runs the Steam release.
 *
 * Sign-in uses Steam's own QR flow (IAuthenticationService): the player scans a code with the Steam mobile
 * app, so this app never sees a password. The access token it gets back is used once, to read whether the
 * account owns app 668580, and is then dropped. Only the result (SteamID, account name, time) is kept, in
 * app-private preferences, and it stays valid for {@link #VALID_MS}.
 */
final class SteamOwnership {
    static final int APP_ID = 668580;
    static final long VALID_MS = 30L * 24 * 60 * 60 * 1000;

    private static final String API = "https://api.steampowered.com/";
    private static final String PREF_ID = "steam_owner_id";
    private static final String PREF_NAME = "steam_owner_name";
    private static final String PREF_AT = "steam_owner_verified_at";
    /** The sign-in's refresh token, kept (app-private) only to read the account's Steam Cloud saves. */
    private static final String PREF_RT = "steam_refresh_token", PREF_RT_EXP = "steam_refresh_token_exp";

    private SteamOwnership() {}

    /** A pending QR sign-in. */
    static final class QrSession {
        String clientId, requestId, url;
        int intervalSeconds;
        /** Set by {@link #poll} when Steam rotated the QR challenge: the code on screen must be redrawn. */
        boolean urlChanged;
    }

    /** What a finished sign-in found. */
    static final class Outcome {
        final boolean owned; final String steamId, account, refreshToken;
        Outcome(boolean owned, String steamId, String account, String refreshToken) {
            this.owned = owned; this.steamId = steamId; this.account = account; this.refreshToken = refreshToken;
        }
    }

    /** Thrown when Steam says the QR code is no longer valid. */
    static final class ExpiredException extends IOException {
        ExpiredException() { super("expired"); }
    }

    // ------------------------------------------------------------------ cached result

    static boolean verified(Context ctx) {
        SharedPreferences p = prefs(ctx);
        long at = p.getLong(PREF_AT, 0L);
        return p.getString(PREF_ID, null) != null && at > 0L && System.currentTimeMillis() - at < VALID_MS;
    }

    static String account(Context ctx) { return prefs(ctx).getString(PREF_NAME, ""); }

    /** The verified account's SteamID64, or null. Handed to the game (offline Steam layer) so its saves keep the
     * account's own folder; it never leaves the device. */
    static String steamId(Context ctx) { return verified(ctx) ? prefs(ctx).getString(PREF_ID, null) : null; }

    static void remember(Context ctx, Outcome o) {
        SharedPreferences.Editor e = prefs(ctx).edit().putString(PREF_ID, o.steamId).putString(PREF_NAME, o.account)
                .putLong(PREF_AT, System.currentTimeMillis());
        if (o.refreshToken != null && !o.refreshToken.isEmpty())
            e.putString(PREF_RT, o.refreshToken).putLong(PREF_RT_EXP, jwtExp(o.refreshToken));
        e.apply();
    }

    static void forget(Context ctx) {
        prefs(ctx).edit().remove(PREF_ID).remove(PREF_NAME).remove(PREF_AT).remove(PREF_RT).remove(PREF_RT_EXP).apply();
    }

    /** The saved sign-in for Steam Cloud, or null when there is none or it has expired. */
    static String refreshToken(Context ctx) {
        SharedPreferences p = prefs(ctx);
        String t = p.getString(PREF_RT, null);
        long exp = p.getLong(PREF_RT_EXP, 0L);
        return t != null && (exp == 0L || exp * 1000L > System.currentTimeMillis() + 60_000L) ? t : null;
    }

    /** Whether a token is a Steam-client sign-in (audience "client"), which Steam Cloud's CM calls require. */
    static boolean isClientToken(String jwt) {
        String[] parts = jwt.split("\\.");
        if (parts.length < 2) return false;
        try {
            byte[] b = Base64.decode(parts[1], Base64.URL_SAFE | Base64.NO_PADDING | Base64.NO_WRAP);
            JSONArray aud = new JSONObject(new String(b, StandardCharsets.UTF_8)).optJSONArray("aud");
            if (aud != null) for (int i = 0; i < aud.length(); i++) if ("client".equals(aud.optString(i))) return true;
        } catch (IllegalArgumentException | JSONException e) {
            return false;
        }
        return false;
    }

    static void forgetRefreshToken(Context ctx) { prefs(ctx).edit().remove(PREF_RT).remove(PREF_RT_EXP).apply(); }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE);
    }

    // ------------------------------------------------------------------ Steam web API

    /** Starts a QR sign-in; show {@link QrSession#url} as a QR code. */
    static QrSession begin() throws IOException {
        JSONObject r = call("IAuthenticationService/BeginAuthSessionViaQR/v1/",
                "device_friendly_name", "Atomic Heart Port (Android)", "platform_type", "1");   // Steam client: needed for Steam Cloud
        try {
            QrSession s = new QrSession();
            s.clientId = r.getString("client_id");
            s.requestId = r.getString("request_id");
            s.url = r.getString("challenge_url");
            s.intervalSeconds = Math.max(1, r.optInt("interval", 5));
            return s;
        } catch (JSONException e) {
            throw new IOException("unexpected sign-in reply");
        }
    }

    /**
     * Polls a QR sign-in once. Returns null while the player has not approved it yet; otherwise checks
     * ownership with the access token it received and returns the result.
     */
    static Outcome poll(QrSession s) throws IOException {
        JSONObject r = call("IAuthenticationService/PollAuthSessionStatus/v1/",
                "client_id", s.clientId, "request_id", s.requestId);
        String fresh = r.optString("new_client_id", "");
        if (!fresh.isEmpty()) s.clientId = fresh;
        // Steam rotates the challenge every ~30 s; the old QR then no longer resolves in the Steam app.
        String freshUrl = r.optString("new_challenge_url", "");
        if (!freshUrl.isEmpty() && !freshUrl.equals(s.url)) { s.url = freshUrl; s.urlChanged = true; }
        String access = r.optString("access_token", "");
        if (access.isEmpty()) return null;
        String account = r.optString("account_name", "");
        String steamId = steamIdOf(access);
        if (steamId == null) throw new IOException("Steam returned no account id");
        return new Outcome(owns(steamId, access), steamId, account, r.optString("refresh_token", ""));
    }

    /** Whether the signed-in account owns {@link #APP_ID}: its own library first, then the store's view. */
    private static boolean owns(String steamId, String access) throws IOException {
        String url = API + "IPlayerService/GetOwnedGames/v1/?access_token=" + enc(access) + "&steamid=" + enc(steamId)
                + "&include_played_free_games=1&appids_filter%5B0%5D=" + APP_ID;
        try {
            JSONObject r = new JSONObject(get(url, null)).optJSONObject("response");
            JSONArray games = r == null ? null : r.optJSONArray("games");
            if (games != null) {
                for (int i = 0; i < games.length(); i++)
                    if (games.getJSONObject(i).optInt("appid") == APP_ID) return true;
                if (r.has("game_count")) return false;
            }
        } catch (IOException | JSONException ignored) {
            // fall through to the store check
        }
        try {
            String cookie = "steamLoginSecure=" + enc(steamId + "||" + access);
            JSONArray apps = new JSONObject(get("https://store.steampowered.com/dynamicstore/userdata/", cookie))
                    .optJSONArray("rgOwnedApps");
            if (apps == null) throw new IOException("Steam did not return the account's games");
            for (int i = 0; i < apps.length(); i++) if (apps.optInt(i) == APP_ID) return true;
            return false;
        } catch (JSONException e) {
            throw new IOException("unexpected store reply");
        }
    }

    /** A JWT's "exp" (seconds since 1970), or 0. */
    static long jwtExp(String jwt) {
        String[] parts = jwt.split("\\.");
        if (parts.length < 2) return 0L;
        try {
            byte[] b = Base64.decode(parts[1], Base64.URL_SAFE | Base64.NO_PADDING | Base64.NO_WRAP);
            return new JSONObject(new String(b, StandardCharsets.UTF_8)).optLong("exp", 0L);
        } catch (IllegalArgumentException | JSONException e) {
            return 0L;
        }
    }

    /** The SteamID64 in an access token (a JWT whose "sub" is the SteamID). */
    static String steamIdOf(String jwt) {
        String[] parts = jwt.split("\\.");
        if (parts.length < 2) return null;
        try {
            byte[] b = Base64.decode(parts[1], Base64.URL_SAFE | Base64.NO_PADDING | Base64.NO_WRAP);
            String sub = new JSONObject(new String(b, StandardCharsets.UTF_8)).optString("sub", "");
            return sub.matches("\\d{17}") ? sub : null;
        } catch (IllegalArgumentException | JSONException e) {
            return null;
        }
    }

    // ------------------------------------------------------------------ HTTP

    private static JSONObject call(String method, String... kv) throws IOException {
        StringBuilder body = new StringBuilder();
        for (int i = 0; i + 1 < kv.length; i += 2) {
            if (body.length() > 0) body.append('&');
            body.append(enc(kv[i])).append('=').append(enc(kv[i + 1]));
        }
        HttpURLConnection c = open(API + method);
        c.setRequestMethod("POST");
        c.setDoOutput(true);
        c.setRequestProperty("Content-Type", "application/x-www-form-urlencoded");
        try (OutputStream o = c.getOutputStream()) { o.write(body.toString().getBytes(StandardCharsets.UTF_8)); }
        int code = c.getResponseCode();
        String eresult = c.getHeaderField("x-eresult");
        String text = read(c, code);
        if (eresult != null && !"1".equals(eresult)) {
            if ("9".equals(eresult) || "27".equals(eresult)) throw new ExpiredException();   // FileNotFound / Expired
            throw new IOException("Steam error " + eresult);
        }
        if (code != 200) throw new IOException("HTTP " + code);
        try {
            JSONObject r = new JSONObject(text).optJSONObject("response");
            return r != null ? r : new JSONObject();
        } catch (JSONException e) {
            throw new IOException("unexpected reply");
        }
    }

    private static String get(String url, String cookie) throws IOException {
        HttpURLConnection c = open(url);
        if (cookie != null) c.setRequestProperty("Cookie", cookie);
        int code = c.getResponseCode();
        String text = read(c, code);
        if (code != 200) throw new IOException("HTTP " + code);
        return text;
    }

    private static HttpURLConnection open(String url) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(15000);
        c.setReadTimeout(20000);
        c.setRequestProperty("User-Agent", "AtomicHeartPort/" + BuildConfig.VERSION_NAME);
        return c;
    }

    private static String read(HttpURLConnection c, int code) throws IOException {
        InputStream in = code >= 400 ? c.getErrorStream() : c.getInputStream();
        if (in == null) return "";
        try (InputStream s = in) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] b = new byte[8192];
            for (int n; (n = s.read(b)) > 0; ) out.write(b, 0, n);
            return out.toString("UTF-8");
        }
    }

    private static String enc(String s) {
        try { return URLEncoder.encode(s, "UTF-8"); } catch (java.io.UnsupportedEncodingException e) { throw new AssertionError(e); }
    }
}
