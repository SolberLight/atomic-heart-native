package dev.ahport.atomicheart;

import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.SecureRandom;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.zip.GZIPInputStream;

import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;

/**
 * A minimal Steam connection-manager (CM) client over WebSocket (wss://&lt;cm&gt;/cmsocket/), as the Steam client
 * uses: it logs on with a Steam-client refresh token and calls unified service methods such as
 * "Cloud.ClientFileDownload#1". Only what the Steam Cloud sync needs (no encryption handshake: the WebSocket
 * transport is TLS; no friends, no apps, no game sessions).
 */
final class SteamCM implements Closeable {
    /** A Steam call that returned an EResult other than OK (1). */
    static final class Failure extends IOException {
        final int eresult;
        Failure(String what, int eresult) { super(what + " failed (Steam error " + eresult + ")"); this.eresult = eresult; }
    }

    static final int EResult_OK = 1, EResult_Fail = 2, EResult_InvalidPassword = 5, EResult_AccessDenied = 15,
            EResult_DuplicateRequest = 29, EResult_Expired = 27, EResult_Revoked = 26;

    private static final int PROTO = 0x80000000;
    private static final int EMSG_MULTI = 1, EMSG_SVC_RESP = 147, EMSG_SVC_CALL = 151, EMSG_HEARTBEAT = 703,
            EMSG_LOGOFF = 706, EMSG_LOGON_RESP = 751, EMSG_LOGGED_OFF = 757, EMSG_LOGON = 5514, EMSG_HELLO = 9805;
    private static final int PROTOCOL_VERSION = 65580;
    private static final int OS_WINDOWS_10 = 16;
    private static final int MAX_MESSAGE = 64 << 20;

    private final Socket sock;
    private final InputStream in;
    private final OutputStream out;
    private long steamId = 0x0110000100000000L;   // individual account, public universe, desktop instance
    private int session;
    private long job;
    private long lastBeat = System.currentTimeMillis();
    private int beatMs = 25_000;
    private final ArrayDeque<Msg> pending = new ArrayDeque<>();

    private static final class Msg {
        int emsg;
        Fields hdr;
        byte[] body;
    }

    // ------------------------------------------------------------------ connect / logon

    /** Connects to one of the CMs Steam's directory lists for WebSocket clients. */
    static SteamCM connect() throws IOException {
        List<String> servers = webSocketServers();
        IOException last = null;
        for (int i = 0; i < Math.min(5, servers.size()); i++) {
            String ep = servers.get(i);
            int colon = ep.lastIndexOf(':');
            if (colon <= 0) continue;
            try {
                return new SteamCM(ep.substring(0, colon), Integer.parseInt(ep.substring(colon + 1)));
            } catch (IOException | NumberFormatException e) {
                last = e instanceof IOException ? (IOException) e : new IOException(e.getMessage());
            }
        }
        throw last != null ? last : new IOException("Steam listed no servers");
    }

    private static List<String> webSocketServers() throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(
                "https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0&cmtype=websockets").openConnection();
        c.setConnectTimeout(15_000);
        c.setReadTimeout(20_000);
        try (InputStream s = c.getInputStream()) {
            JSONArray list = new JSONObject(new String(readAll(s), StandardCharsets.UTF_8))
                    .getJSONObject("response").getJSONArray("serverlist");
            List<String> out = new ArrayList<>();
            for (int i = 0; i < list.length(); i++) {
                JSONObject o = list.getJSONObject(i);
                if ("websockets".equals(o.optString("type"))) out.add(o.getString("endpoint"));
            }
            return out;
        } catch (JSONException e) {
            throw new IOException("unexpected Steam server list");
        } finally {
            c.disconnect();
        }
    }

    private SteamCM(String host, int port) throws IOException {
        Socket raw = new Socket();
        raw.connect(new InetSocketAddress(host, port), 15_000);
        SSLSocket s = (SSLSocket) ((SSLSocketFactory) SSLSocketFactory.getDefault()).createSocket(raw, host, port, true);
        SSLParameters p = s.getSSLParameters();
        p.setEndpointIdentificationAlgorithm("HTTPS");
        s.setSSLParameters(p);
        s.setSoTimeout(30_000);
        s.startHandshake();
        if (!certificateNames(s).contains(host.toLowerCase(java.util.Locale.ROOT)) && !wildcardMatch(certificateNames(s), host)) {
            s.close();
            throw new IOException("certificate does not match " + host);
        }
        sock = s;
        in = s.getInputStream();
        out = s.getOutputStream();
        upgrade(host, port);
    }

    /** The DNS names of the server certificate (in addition to the TLS stack's own endpoint identification). */
    private static List<String> certificateNames(SSLSocket s) throws IOException {
        List<String> names = new ArrayList<>();
        try {
            java.security.cert.Certificate[] chain = s.getSession().getPeerCertificates();
            if (chain.length == 0 || !(chain[0] instanceof java.security.cert.X509Certificate)) return names;
            java.util.Collection<List<?>> sans = ((java.security.cert.X509Certificate) chain[0]).getSubjectAlternativeNames();
            if (sans != null) for (List<?> san : sans)
                if (san.size() >= 2 && Integer.valueOf(2).equals(san.get(0)) && san.get(1) instanceof String)
                    names.add(((String) san.get(1)).toLowerCase(java.util.Locale.ROOT));
        } catch (java.security.cert.CertificateParsingException | javax.net.ssl.SSLPeerUnverifiedException e) {
            throw new IOException("unreadable server certificate");
        }
        return names;
    }

    /** "*.example.com" matches exactly one extra label. */
    private static boolean wildcardMatch(List<String> names, String host) {
        String h = host.toLowerCase(java.util.Locale.ROOT);
        int dot = h.indexOf('.');
        if (dot <= 0) return false;
        for (String n : names) if (n.startsWith("*.") && n.substring(1).equals(h.substring(dot))) return true;
        return false;
    }

    /** Logs on with a Steam-client refresh token; returns the account's SteamID64. */
    long logon(String account, String refreshToken, String machineName, int logonId) throws IOException {
        send(EMSG_HELLO, new PB().varint(1, PROTOCOL_VERSION).bytes(), null);
        PB body = new PB()
                .varint(1, PROTOCOL_VERSION)
                .message(11, new PB().fixed32(1, logonId))   // obfuscated private IP: a per-install logon id
                .varint(3, 0)
                .varint(5, 1771)
                .string(6, "english")
                .varint(7, OS_WINDOWS_10)
                .bool(8, true)
                .varint(33, 2)
                .string(50, account == null ? "" : account)
                .string(96, machineName)
                .bool(102, true)
                .string(108, refreshToken);
        send(EMSG_LOGON, body.bytes(), null);
        long deadline = System.currentTimeMillis() + 30_000;
        while (System.currentTimeMillis() < deadline) {
            Msg m = recv();
            if (m.emsg == EMSG_LOGON_RESP) {
                Fields r = Fields.parse(m.body);
                int er = (int) r.num(1, EResult_Fail);
                if (er != EResult_OK) throw new Failure("Steam sign-in", er);
                steamId = m.hdr.num(1, steamId);
                session = (int) m.hdr.num(2, 0);
                beatMs = Math.max(5, (int) r.num(3, 30) - 5) * 1000;
                return steamId;
            }
        }
        throw new IOException("Steam did not answer the sign-in");
    }

    /** Calls a unified service method ("Cloud.ClientFileDownload#1") and returns its response body. */
    Fields call(String method, PB request) throws IOException {
        long jid = ++job;
        send(EMSG_SVC_CALL, request.bytes(), new PB().fixed64(10, jid).string(12, method));
        long deadline = System.currentTimeMillis() + 60_000;
        while (System.currentTimeMillis() < deadline) {
            Msg m = recv();
            if (m.emsg == EMSG_SVC_RESP && m.hdr.num(11, -1) == jid) {
                int er = (int) m.hdr.num(13, EResult_Fail);
                if (er != EResult_OK) throw new Failure(method, er);
                return Fields.parse(m.body);
            }
            if (m.emsg == EMSG_LOGGED_OFF) throw new IOException("Steam ended the session");
        }
        throw new IOException(method + " timed out");
    }

    /** Keeps the session alive during long work outside the CM connection (file transfers). */
    void heartbeat() throws IOException {
        if (System.currentTimeMillis() - lastBeat > beatMs) {
            send(EMSG_HEARTBEAT, new byte[0], null);
            lastBeat = System.currentTimeMillis();
        }
    }

    @Override public void close() {
        try { send(EMSG_LOGOFF, new byte[0], null); } catch (IOException ignored) { }
        try { frame(8, new byte[0]); } catch (IOException ignored) { }
        try { sock.close(); } catch (IOException ignored) { }
    }

    // ------------------------------------------------------------------ CM messages

    private void send(int emsg, byte[] body, PB extraHeader) throws IOException {
        PB h = new PB().fixed64(1, steamId).varint(2, session);
        if (extraHeader != null) h.append(extraHeader);
        byte[] hdr = h.bytes();
        ByteBuffer b = ByteBuffer.allocate(8 + hdr.length + body.length).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(emsg | PROTO).putInt(hdr.length).put(hdr).put(body);
        frame(2, b.array());
    }

    private Msg recv() throws IOException {
        if (!pending.isEmpty()) return pending.poll();
        heartbeat();
        List<Msg> msgs = new ArrayList<>();
        expand(message(), msgs);
        if (msgs.isEmpty()) return recv();
        Msg first = msgs.remove(0);
        pending.addAll(msgs);
        return first;
    }

    private static void expand(byte[] data, List<Msg> outList) throws IOException {
        if (data.length < 8) throw new IOException("short Steam message");
        ByteBuffer b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        int raw = b.getInt(0);
        if ((raw & PROTO) == 0) return;   // legacy (non-protobuf) message: nothing the cloud sync needs
        int hl = b.getInt(4);
        if (hl < 0 || 8 + hl > data.length) throw new IOException("bad Steam message header");
        Msg m = new Msg();
        m.emsg = raw & ~PROTO;
        m.hdr = Fields.parse(java.util.Arrays.copyOfRange(data, 8, 8 + hl));
        m.body = java.util.Arrays.copyOfRange(data, 8 + hl, data.length);
        if (m.emsg != EMSG_MULTI) { outList.add(m); return; }
        Fields multi = Fields.parse(m.body);
        byte[] payload = multi.bytes(2);
        if (payload == null) return;
        if (multi.num(1, 0) > 0) {
            try (GZIPInputStream z = new GZIPInputStream(new ByteArrayInputStream(payload))) { payload = readAll(z); }
        }
        ByteBuffer p = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN);
        while (p.remaining() >= 4) {
            int n = p.getInt();
            if (n < 0 || n > p.remaining()) throw new IOException("bad Steam multi-message");
            byte[] sub = new byte[n];
            p.get(sub);
            expand(sub, outList);
        }
    }

    // ------------------------------------------------------------------ WebSocket (RFC 6455, client side)

    private void upgrade(String host, int port) throws IOException {
        byte[] nonce = new byte[16];
        new SecureRandom().nextBytes(nonce);
        String key = Base64.encodeToString(nonce, Base64.NO_WRAP);
        String req = "GET /cmsocket/ HTTP/1.1\r\nHost: " + host + ":" + port + "\r\nUpgrade: websocket\r\n"
                + "Connection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
        out.write(req.getBytes(StandardCharsets.US_ASCII));
        out.flush();
        ByteArrayOutputStream head = new ByteArrayOutputStream();
        int tail = 0;   // last four bytes read, to find the blank line that ends the HTTP headers
        while (tail != 0x0d0a0d0a) {
            int c = readByte();
            head.write(c);
            if (head.size() > 16384) throw new IOException("bad WebSocket handshake");
            tail = (tail << 8) | c;
        }
        String[] lines = head.toString("US-ASCII").split("\r\n");
        if (lines.length == 0 || !lines[0].contains(" 101 ")) throw new IOException("WebSocket refused: " + (lines.length > 0 ? lines[0] : ""));
        String expect;
        try {
            byte[] d = MessageDigest.getInstance("SHA-1").digest((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").getBytes(StandardCharsets.US_ASCII));
            expect = Base64.encodeToString(d, Base64.NO_WRAP);
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e.getMessage());
        }
        boolean ok = false;
        for (String l : lines) {
            int i = l.indexOf(':');
            if (i > 0 && l.substring(0, i).trim().equalsIgnoreCase("Sec-WebSocket-Accept") && l.substring(i + 1).trim().equals(expect)) ok = true;
        }
        if (!ok) throw new IOException("bad WebSocket handshake answer");
    }

    private void frame(int opcode, byte[] data) throws IOException {
        ByteArrayOutputStream f = new ByteArrayOutputStream(data.length + 14);
        f.write(0x80 | opcode);
        int n = data.length;
        if (n < 126) f.write(0x80 | n);
        else if (n < 65536) { f.write(0x80 | 126); f.write(n >>> 8); f.write(n & 0xff); }
        else { f.write(0x80 | 127); for (int i = 7; i >= 0; i--) f.write(i >= 4 ? 0 : (n >>> (8 * i)) & 0xff); }
        byte[] mask = new byte[4];
        new SecureRandom().nextBytes(mask);
        f.write(mask, 0, 4);
        byte[] masked = new byte[n];
        for (int i = 0; i < n; i++) masked[i] = (byte) (data[i] ^ mask[i & 3]);
        f.write(masked, 0, n);
        synchronized (out) {
            out.write(f.toByteArray());
            out.flush();
        }
    }

    /** Reads one complete (possibly fragmented) data message, answering pings on the way. */
    private byte[] message() throws IOException {
        ByteArrayOutputStream msg = new ByteArrayOutputStream();
        while (true) {
            int b0 = readByte(), b1 = readByte();
            int op = b0 & 0x0f;
            long n = b1 & 0x7f;
            if (n == 126) n = (readByte() << 8) | readByte();
            else if (n == 127) { n = 0; for (int i = 0; i < 8; i++) n = (n << 8) | readByte(); }
            if (n < 0 || n + msg.size() > MAX_MESSAGE) throw new IOException("Steam message too large");
            byte[] mask = (b1 & 0x80) != 0 ? readFully(4) : null;
            byte[] payload = readFully((int) n);
            if (mask != null) for (int i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
            if (op == 9) { frame(10, payload); continue; }   // ping -> pong
            if (op == 10) continue;
            if (op == 8) throw new IOException("Steam closed the connection");
            msg.write(payload, 0, payload.length);
            if ((b0 & 0x80) != 0) return msg.toByteArray();
        }
    }

    private int readByte() throws IOException {
        int c = in.read();
        if (c < 0) throw new IOException("Steam closed the connection");
        return c;
    }

    private byte[] readFully(int n) throws IOException {
        byte[] b = new byte[n];
        int off = 0;
        while (off < n) {
            int r = in.read(b, off, n - off);
            if (r < 0) throw new IOException("Steam closed the connection");
            off += r;
        }
        return b;
    }

    static byte[] readAll(InputStream s) throws IOException {
        ByteArrayOutputStream o = new ByteArrayOutputStream();
        byte[] buf = new byte[16384];
        int n;
        while ((n = s.read(buf)) > 0) {
            o.write(buf, 0, n);
            if (o.size() > MAX_MESSAGE) throw new IOException("response too large");
        }
        return o.toByteArray();
    }

    // ------------------------------------------------------------------ protobuf (just what Steam's messages need)

    /** Protobuf writer. */
    static final class PB {
        private final ByteArrayOutputStream o = new ByteArrayOutputStream();

        PB varint(int no, long v) { key(no, 0); raw(v); return this; }
        PB bool(int no, boolean v) { return varint(no, v ? 1 : 0); }
        PB bytes(int no, byte[] b) { key(no, 2); raw(b.length); o.write(b, 0, b.length); return this; }
        PB string(int no, String s) { return bytes(no, s.getBytes(StandardCharsets.UTF_8)); }
        PB message(int no, PB m) { return bytes(no, m.bytes()); }
        PB fixed64(int no, long v) { key(no, 1); for (int i = 0; i < 8; i++) o.write((int) (v >>> (8 * i)) & 0xff); return this; }
        PB fixed32(int no, int v) { key(no, 5); for (int i = 0; i < 4; i++) o.write((v >>> (8 * i)) & 0xff); return this; }
        PB append(PB other) { byte[] b = other.bytes(); o.write(b, 0, b.length); return this; }
        byte[] bytes() { return o.toByteArray(); }

        private void key(int no, int wireType) { raw(((long) no << 3) | wireType); }
        private void raw(long v) {
            while ((v & ~0x7fL) != 0) { o.write((int) ((v & 0x7f) | 0x80)); v >>>= 7; }
            o.write((int) v);
        }
    }

    /** Parsed protobuf message: field number -> values (Long for numbers, byte[] for length-delimited). */
    static final class Fields {
        private final Map<Integer, List<Object>> m = new HashMap<>();

        static Fields parse(byte[] b) throws IOException {
            Fields f = new Fields();
            int[] pos = { 0 };
            try {
                while (pos[0] < b.length) {
                    long key = varint(b, pos);
                    int no = (int) (key >>> 3), wt = (int) (key & 7);
                    Object v;
                    if (wt == 0) v = varint(b, pos);
                    else if (wt == 1) { v = ByteBuffer.wrap(b, pos[0], 8).order(ByteOrder.LITTLE_ENDIAN).getLong(); pos[0] += 8; }
                    else if (wt == 5) { v = ByteBuffer.wrap(b, pos[0], 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xffffffffL; pos[0] += 4; }
                    else if (wt == 2) {
                        long n = varint(b, pos);
                        if (n < 0 || pos[0] + n > b.length) throw new IOException("bad Steam data");
                        v = java.util.Arrays.copyOfRange(b, pos[0], pos[0] + (int) n);
                        pos[0] += (int) n;
                    } else throw new IOException("bad Steam data");
                    f.m.computeIfAbsent(no, k -> new ArrayList<>()).add(v);
                }
            } catch (IndexOutOfBoundsException e) {
                throw new IOException("truncated Steam data");
            }
            return f;
        }

        private static long varint(byte[] b, int[] pos) throws IOException {
            long v = 0;
            for (int shift = 0; shift < 70; shift += 7) {
                if (pos[0] >= b.length) throw new IOException("truncated Steam data");
                int c = b[pos[0]++] & 0xff;
                v |= (long) (c & 0x7f) << shift;
                if ((c & 0x80) == 0) return v;
            }
            throw new IOException("bad Steam data");
        }

        boolean has(int no) { return m.containsKey(no); }

        long num(int no, long def) {
            List<Object> l = m.get(no);
            return l != null && l.get(0) instanceof Long ? (Long) l.get(0) : def;
        }

        byte[] bytes(int no) {
            List<Object> l = m.get(no);
            return l != null && l.get(0) instanceof byte[] ? (byte[]) l.get(0) : null;
        }

        String str(int no) {
            byte[] b = bytes(no);
            return b == null ? null : new String(b, StandardCharsets.UTF_8);
        }

        List<byte[]> all(int no) {
            List<Object> l = m.get(no);
            if (l == null) return Collections.emptyList();
            List<byte[]> out = new ArrayList<>();
            for (Object o : l) if (o instanceof byte[]) out.add((byte[]) o);
            return out;
        }
    }
}
