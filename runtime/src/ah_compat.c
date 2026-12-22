/*
 * ah_compat.c - imports Atomic Heart (UE 4.27, Steam build 24534183) has that the Scarlet Nexus
 * runtime did not need. Found with tools/import_gap.py over the player's copy.
 *
 * Real implementations where the engine can reach them during normal play (CRT string/math/stdio,
 * locale formatting, SHLWAPI paths, QISearch, proxy config). Everything else belongs to code paths
 * that never run here and answers "not available" the way Windows does without the feature:
 *   fibers           - OpenSSL ASYNC jobs (crypto/async), never started by UE's SSL module
 *   WLDAP32          - libcurl's LDAP backend (left to the runtime's logging default)
 *   CRYPT32/CryptAPI - OpenSSL CAPI engine and the system root store (UE falls back to its bundle)
 *   Media Foundation - WmfMedia capture/playback sinks (returns MF_E_* / E_NOTIMPL)
 *   DSOUND           - voice capture (no capture device)
 *   SETUPAPI/IMM32   - GPU driver version probing and IME details
 */
#include "w64.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

const char *w64_current_hostfn(void);
FILE *w64_ucrt_fp(uint64_t a);
void w64_set_last_error(uint32_t e);

#define E_NOTIMPL      0x80004001u
#define E_NOINTERFACE  0x80004002u
#define E_FAIL         0x80004005u

/* logs each stubbed name once */
static void once(const char *what)
{
    static const char *seen[256];
    static int n;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    const char *nm = w64_current_hostfn();
    pthread_mutex_lock(&mu);
    for (int i = 0; i < n; i++) if (seen[i] == nm) { pthread_mutex_unlock(&mu); return; }
    if (n < 256) seen[n++] = nm;
    pthread_mutex_unlock(&mu);
    w64_log("[ah] %s -> %s", nm, what);
}
static void ret0_(CPU *c)        { once("0"); RET(0); }
/* CreateRoundRectRgn(l, t, r, b, w, h): the bounding rectangle, in the layout CreateRectRgn/PtInRegion use
 * (ue5_compat.c), so a hit test against it does not always miss. The corners are not cut. */
static void CreateRoundRectRgn_(CPU *c)
{
    int32_t *r = malloc(16);
    if (!r) RET(0);
    r[0] = AI(0); r[1] = AI(1); r[2] = AI(2); r[3] = AI(3);
    RET((uint64_t)(uintptr_t)r);
}
static void retv_(CPU *c)        { once("void"); RETV(); }
static void ret1_(CPU *c)        { once("1"); RET(1); }
static void ret_m1_(CPU *c)      { once("-1"); RET((uint64_t)-1); }
static void ret_notimpl_(CPU *c) { once("E_NOTIMPL"); RET(E_NOTIMPL); }
static void ret_fail_(CPU *c)    { once("E_FAIL"); RET(E_FAIL); }
/* BOOL FALSE with GetLastError() = ERROR_NOT_SUPPORTED / ERROR_CALL_NOT_IMPLEMENTED */
static void false_ns_(CPU *c)    { once("FALSE"); w64_set_last_error(50); RET(0); }
static void null_ns_(CPU *c)     { once("NULL"); w64_set_last_error(120); RET(0); }

static size_t w16n(const uint16_t *s, size_t max) { size_t n = 0; while (n < max && s[n]) n++; return n; }

/* ------------------------------------------------------------------ UCRT string */
static void c_isupper_(CPU *c) { int v = AI(0); RET((uint32_t)(v >= 0 && v < 256 ? isupper(v) != 0 : 0)); }
static void c_islower_(CPU *c) { int v = AI(0); RET((uint32_t)(v >= 0 && v < 256 ? islower(v) != 0 : 0)); }
static void c_isgraph_(CPU *c) { int v = AI(0); RET((uint32_t)(v >= 0 && v < 256 ? isgraph(v) != 0 : 0)); }
static __thread char *t_strtok;
static void c_strtok_(CPU *c) { RET((uint64_t)(uintptr_t)strtok_r(A(0) ? (char *)AP(0) : NULL, AS(1), &t_strtok)); }
static void c_wcsdup_(CPU *c)
{
    if (!A(0)) RET(0);
    size_t n = w16len(AW(0));
    uint16_t *d = malloc((n + 1) * 2);
    if (d) memcpy(d, AW(0), (n + 1) * 2);
    RET((uint64_t)(uintptr_t)d);
}
/* errno_t strncat_s(char *dst, rsize_t size, const char *src, rsize_t count); count _TRUNCATE = (size_t)-1 */
static void c_strncat_s_(CPU *c)
{
    char *d = AP(0); size_t sz = (size_t)A(1); const char *s = AS(2); size_t cnt = (size_t)A(3);
    if (!d || !sz) RET(22);
    size_t dl = strnlen(d, sz);
    if (dl == sz) { d[0] = 0; RET(22); }
    if (!s) { d[0] = 0; RET(22); }
    size_t sl = strnlen(s, cnt == (size_t)-1 ? (size_t)-1 >> 1 : cnt);
    if (dl + sl >= sz) {
        if (cnt != (size_t)-1) { d[0] = 0; RET(34); }
        sl = sz - dl - 1;
        memcpy(d + dl, s, sl); d[dl + sl] = 0;
        RET(80);   /* STRUNCATE */
    }
    memcpy(d + dl, s, sl); d[dl + sl] = 0;
    RET(0);
}
static void c_wcsncat_s_(CPU *c)
{
    uint16_t *d = AP(0); size_t sz = (size_t)A(1); const uint16_t *s = AW(2); size_t cnt = (size_t)A(3);
    if (!d || !sz) RET(22);
    size_t dl = w16n(d, sz);
    if (dl == sz || !s) { d[0] = 0; RET(22); }
    size_t sl = w16n(s, cnt == (size_t)-1 ? (size_t)-1 >> 2 : cnt);
    if (dl + sl >= sz) {
        if (cnt != (size_t)-1) { d[0] = 0; RET(34); }
        sl = sz - dl - 1;
        memcpy(d + dl, s, sl * 2); d[dl + sl] = 0;
        RET(80);
    }
    memcpy(d + dl, s, sl * 2); d[dl + sl] = 0;
    RET(0);
}

/* ------------------------------------------------------------------ UCRT convert */
static void c_strtoi64_(CPU *c)  { RET((uint64_t)strtoll(AS(0), (char **)AP(1), AI(2))); }
static void c_strtoui64_(CPU *c) { RET((uint64_t)strtoull(AS(0), (char **)AP(1), AI(2))); }
/* errno_t wcstombs_s(size_t *ret, char *dst, size_t dstsz, const wchar_t *src, size_t count) */
static void c_wcstombs_s_(CPU *c)
{
    uint64_t retp = A(0); char *dst = AP(1); size_t dsz = (size_t)A(2); const uint16_t *src = AW(3); size_t cnt = (size_t)A(4);
    if (!src) { if (retp) wr64(retp, 0); RET(22); }
    size_t n = w16n(src, cnt == (size_t)-1 ? (size_t)-1 >> 2 : cnt);
    uint16_t *tmp = malloc((n + 1) * 2);
    memcpy(tmp, src, n * 2); tmp[n] = 0;
    char *u = w16_to_utf8(tmp, -1);
    free(tmp);
    size_t ul = strlen(u);
    if (!dst) { if (retp) wr64(retp, ul + 1); free(u); RET(0); }
    int rc = 0;
    if (ul + 1 > dsz) {
        if (cnt == (size_t)-1 && dsz) { ul = dsz - 1; rc = 80; }
        else { if (dsz) dst[0] = 0; if (retp) wr64(retp, 0); free(u); RET(34); }
    }
    memcpy(dst, u, ul); dst[ul] = 0;
    if (retp) wr64(retp, ul + 1);
    free(u);
    RET((uint32_t)rc);
}

/* ------------------------------------------------------------------ UCRT math (float returns in xmm0) */
static void m_cbrtf_(CPU *c)     { RETF(cbrtf(AF(0))); }
static void m_copysignf_(CPU *c) { RETF(copysignf(AF(0), AF(1))); }
static void m_fmaxf_(CPU *c)     { RETF(fmaxf(AF(0), AF(1))); }
static void m_fmax_(CPU *c)      { RETD(fmax(AD(0), AD(1))); }

/* ------------------------------------------------------------------ UCRT stdio */
static void s_wfsopen_(CPU *c)
{
    if (!A(0) || !A(1)) RET(0);
    char *fn = w16_to_utf8(AW(0), -1), *mode = w16_to_utf8(AW(1), -1);
    char p[1024]; w64_host_path(fn, p, sizeof p);
    char hm[16]; int j = 0;
    for (int i = 0; mode[i] && j < 14; i++) if (mode[i] != 't' && mode[i] != 'S' && mode[i] != 'R' && mode[i] != 'N') hm[j++] = mode[i];
    hm[j] = 0;
    FILE *f = fopen(p, hm[0] ? hm : "rb");
    free(fn); free(mode);
    RET((uint64_t)(uintptr_t)f);
}
static void s_clearerr_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); if (f) clearerr(f); RETV(); }
/* the guest's BUFSIZ (512) buffer is too small for a host stdio buffer: let the host allocate one */
static void s_setbuf_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); if (f) setvbuf(f, NULL, A(1) ? _IOFBF : _IONBF, 0); RETV(); }
static void s_fgetpos_(CPU *c)
{
    FILE *f = w64_ucrt_fp(A(0));
    off_t o = f ? ftello(f) : -1;
    if (o < 0 || !A(1)) RET((uint32_t)-1);
    wr64(A(1), (uint64_t)o);
    RET(0);
}
static void s_fsetpos_(CPU *c)
{
    FILE *f = w64_ucrt_fp(A(0));
    if (!f || !A(1)) RET((uint32_t)-1);
    RET((uint32_t)fseeko(f, (off_t)(int64_t)rd64(A(1)), SEEK_SET));
}
static void s_filelengthi64_(CPU *c) { struct stat st; RET(fstat(AI(0), &st) ? (uint64_t)-1 : (uint64_t)st.st_size); }
/* struct _stat64i32: dev 0, ino 4, mode 6, nlink 8, uid 10, gid 12, rdev 16, size(i32) 20, atime 24, mtime 32, ctime 40 */
static void s_fstat64i32_(CPU *c)
{
    struct stat st;
    if (fstat(AI(0), &st)) RET((uint32_t)-1);
    uint8_t *b = AP(1);
    if (b) {
        memset(b, 0, 48);
        uint16_t mode = S_ISDIR(st.st_mode) ? 0040777 : S_ISCHR(st.st_mode) ? 0020666 : 0100666, nl = 1;
        memcpy(b + 6, &mode, 2); memcpy(b + 8, &nl, 2);
        int32_t sz = (int32_t)st.st_size; memcpy(b + 20, &sz, 4);
        int64_t at = st.st_atime, mt = st.st_mtime, ct = st.st_ctime;
        memcpy(b + 24, &at, 8); memcpy(b + 32, &mt, 8); memcpy(b + 40, &ct, 8);
    }
    RET(0);
}

/* ------------------------------------------------------------------ UCRT runtime / environment / time */
static int g_sys_nerr = 141;
static void r_sys_nerr_(CPU *c) { RET((uint64_t)(uintptr_t)&g_sys_nerr); }
/* errno_t _controlfp_s(unsigned *cur, unsigned new, unsigned mask): the x64 default control word */
static void r_controlfp_s_(CPU *c) { if (A(0)) wr32(A(0), 0x0009001Fu); RET(0); }
static void r_putenv_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    const char *s = AS(0), *eq = strchr(s, '=');
    if (!eq) RET((uint32_t)-1);
    char *k = strndup(s, (size_t)(eq - s));
    int r = eq[1] ? setenv(k, eq + 1, 1) : unsetenv(k);
    free(k);
    RET((uint32_t)(r ? -1 : 0));
}
static __thread char t_asc[32];
static void r_asctime_(CPU *c)
{
    const int32_t *w = AP(0);
    if (!w) RET(0);
    struct tm t = { .tm_sec = w[0], .tm_min = w[1], .tm_hour = w[2], .tm_mday = w[3], .tm_mon = w[4],
                    .tm_year = w[5], .tm_wday = w[6], .tm_yday = w[7], .tm_isdst = w[8] };
    strftime(t_asc, sizeof t_asc, "%a %b %d %H:%M:%S %Y\n", &t);
    RET((uint64_t)(uintptr_t)t_asc);
}

/* ------------------------------------------------------------------ KERNEL32 */
static void k_lstrcmpA_(CPU *c)
{
    const char *a = A(0) ? AS(0) : "", *b = A(1) ? AS(1) : "";
    int r = strcmp(a, b);
    RET((uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0));
}
/* No %VAR% expansion: the paths the engine expands this way are absolute already. */
static void k_ExpandEnvironmentStringsA_(CPU *c)
{
    const char *s = A(0) ? AS(0) : "";
    uint32_t need = (uint32_t)strlen(s) + 1, cap = AU(2);
    if (A(1) && cap >= need) memcpy(AP(1), s, need);
    RET(need);
}
static void k_WriteConsoleA_(CPU *c)
{
    uint32_t n = AU(2);
    if (A(1) && n) w64_log("[console] %.*s", (int)n, AS(1));
    if (A(3)) wr32(A(3), n);
    RET(1);
}
static void k_ReadConsoleA_(CPU *c) { if (A(3)) wr32(A(3), 0); RET(0); }
static void k_TerminateThread_(CPU *c) { w64_log("[ah] TerminateThread(%#llx) ignored", (unsigned long long)A(0)); RET(1); }
static void k_SwitchToFiber_(CPU *c) { w64_fatal(c, "SwitchToFiber: fibers are not supported (CreateFiber returned NULL)"); }

/* Locale formatting with en-US pictures. Returns characters written including the NUL, or the size
 * needed when cch is 0. */
static int put_w(const char *s, uint16_t *buf, int cch)
{
    int need = (int)strlen(s) + 1;
    if (!cch) return need;
    if (!buf || cch < need) { w64_set_last_error(122); return 0; }   /* ERROR_INSUFFICIENT_BUFFER */
    for (int i = 0; i < need; i++) buf[i] = (uint8_t)s[i];
    return need;
}
static void systime(const uint16_t *st, struct tm *t, int *ms)
{
    if (st) {
        memset(t, 0, sizeof *t);
        t->tm_year = st[0] - 1900; t->tm_mon = st[1] - 1; t->tm_wday = st[2]; t->tm_mday = st[3];
        t->tm_hour = st[4]; t->tm_min = st[5]; t->tm_sec = st[6];
        if (ms) *ms = st[7];
    } else {
        time_t now = time(NULL); localtime_r(&now, t);
        if (ms) *ms = 0;
    }
}
/* Windows date/time pictures: d dd ddd dddd M MM MMM MMMM y yy yyyy h hh H HH m mm s ss t tt, '...' literals */
static void picture(const char *pic, const struct tm *t, char *out, size_t cap)
{
    static const char *dn[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *mn[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                "September", "October", "November", "December" };
    size_t o = 0;
    for (const char *p = pic; *p && o + 16 < cap; ) {
        char ch = *p; int n = 1;
        if (ch == '\'') {
            p++;
            while (*p && *p != '\'' && o + 2 < cap) out[o++] = *p++;
            if (*p) p++;
            continue;
        }
        if (!strchr("dMyhHmst", ch)) { out[o++] = *p++; continue; }
        while (p[n] == ch) n++;
        p += n;
        int v = 0, wd = n >= 2 ? 2 : 1;
        switch (ch) {
        case 'd':
            if (n >= 4) { o += (size_t)snprintf(out + o, cap - o, "%s", dn[t->tm_wday % 7]); continue; }
            if (n == 3) { o += (size_t)snprintf(out + o, cap - o, "%.3s", dn[t->tm_wday % 7]); continue; }
            v = t->tm_mday; break;
        case 'M':
            if (n >= 4) { o += (size_t)snprintf(out + o, cap - o, "%s", mn[t->tm_mon % 12]); continue; }
            if (n == 3) { o += (size_t)snprintf(out + o, cap - o, "%.3s", mn[t->tm_mon % 12]); continue; }
            v = t->tm_mon + 1; break;
        case 'y':
            if (n >= 3) { o += (size_t)snprintf(out + o, cap - o, "%04d", t->tm_year + 1900); continue; }
            v = (t->tm_year + 1900) % 100; wd = n; break;
        case 'h': v = t->tm_hour % 12 ? t->tm_hour % 12 : 12; break;
        case 'H': v = t->tm_hour; break;
        case 'm': v = t->tm_min; break;
        case 's': v = t->tm_sec; break;
        case 't': o += (size_t)snprintf(out + o, cap - o, "%.*s", n >= 2 ? 2 : 1, t->tm_hour < 12 ? "AM" : "PM"); continue;
        }
        o += (size_t)snprintf(out + o, cap - o, wd == 2 ? "%02d" : "%d", v);
    }
    out[o] = 0;
}
/* int GetDateFormatEx(locale, flags, const SYSTEMTIME *, LPCWSTR fmt, LPWSTR buf, int cch, LPCWSTR cal) */
static void k_GetDateFormatEx_(CPU *c)
{
    struct tm t; systime(AP(2), &t, NULL);
    char pic[128] = "M/d/yyyy", out[256];
    if (A(3)) { char *u = w16_to_utf8(AW(3), -1); snprintf(pic, sizeof pic, "%s", u); free(u); }
    else if (AU(1) & 2) snprintf(pic, sizeof pic, "dddd, MMMM d, yyyy");   /* DATE_LONGDATE */
    picture(pic, &t, out, sizeof out);
    RET((uint32_t)put_w(out, AP(4), AI(5)));
}
/* int GetTimeFormatEx(locale, flags, const SYSTEMTIME *, LPCWSTR fmt, LPWSTR buf, int cch) */
static void k_GetTimeFormatEx_(CPU *c)
{
    struct tm t; systime(AP(2), &t, NULL);
    uint32_t fl = AU(1);
    char pic[128], out[256];
    if (A(3)) { char *u = w16_to_utf8(AW(3), -1); snprintf(pic, sizeof pic, "%s", u); free(u); }
    else snprintf(pic, sizeof pic, "%s", (fl & 8) ? ((fl & 2) ? "H:mm:ss" : "h:mm:ss") : ((fl & 2) ? "H:mm:ss" : "h:mm:ss tt"));
    picture(pic, &t, out, sizeof out);
    RET((uint32_t)put_w(out, AP(4), AI(5)));
}
/* GetNumberFormatEx / GetCurrencyFormatEx(locale, flags, LPCWSTR value, fmt, LPWSTR buf, int cch):
 * en-US grouping of the integer part, two decimals. */
static void fmt_number(CPU *c, int currency)
{
    char *u = A(2) ? w16_to_utf8(AW(2), -1) : strdup("0");
    char out[160]; size_t o = 0;
    const char *p = u; int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    const char *dot = strchr(p, '.');
    size_t il = dot ? (size_t)(dot - p) : strlen(p);
    if (neg) out[o++] = '-';
    if (currency) out[o++] = '$';
    for (size_t i = 0; i < il && o + 4 < sizeof out; i++) {
        out[o++] = p[i];
        if ((il - i - 1) % 3 == 0 && i + 1 < il) out[o++] = ',';
    }
    out[o++] = '.';
    for (int i = 0; i < 2; i++) out[o++] = (dot && dot[1 + i] >= '0' && dot[1 + i] <= '9' && (i == 0 || dot[1])) ? dot[1 + i] : '0';
    out[o] = 0;
    free(u);
    RET((uint32_t)put_w(out, AP(4), AI(5)));
}
static void k_GetNumberFormatEx_(CPU *c)   { fmt_number(c, 0); }
static void k_GetCurrencyFormatEx_(CPU *c) { fmt_number(c, 1); }

/* ------------------------------------------------------------------ SHELL32 / SHLWAPI */
static void sh_GetSpecialFolderPathW_(CPU *c)
{
    int csidl = AI(2) & 0xFF;
    const char *p = csidl == 0x1a ? "C:\\Users\\Player\\AppData\\Roaming" :
                    csidl == 0x1c ? "C:\\Users\\Player\\AppData\\Local" :
                    csidl == 0x05 ? "C:\\Users\\Player\\Documents" :
                    csidl == 0x28 ? "C:\\Users\\Player" :
                    csidl == 0x23 ? "C:\\ProgramData" : "C:\\Users\\Player\\AppData\\Roaming";
    if (!A(1)) RET(0);
    utf8_to_w16(p, AP(1), 260);
    RET(1);
}
static void sh_PathRemoveFileSpecW_(CPU *c)
{
    uint16_t *s = AP(0);
    if (!s) RET(0);
    size_t n = w16len(s), cut = (size_t)-1;
    for (size_t i = 0; i < n; i++) if (s[i] == '\\' || s[i] == '/') cut = i;
    if (cut == (size_t)-1) { if (!n) RET(0); s[0] = 0; RET(1); }
    if (cut == 0 || (cut == 2 && s[1] == ':')) cut++;     /* keep "\" and "C:\" */
    if (cut >= n) RET(0);
    s[cut] = 0;
    RET(1);
}
static void sh_PathAppendW_(CPU *c)
{
    uint16_t *d = AP(0); const uint16_t *m = AW(1);
    if (!d || !m) RET(0);
    while (*m == '\\' || *m == '/') m++;
    size_t dl = w16len(d), ml = w16len(m);
    if (dl && d[dl - 1] != '\\' && d[dl - 1] != '/' && ml) d[dl++] = '\\';
    if (dl + ml >= 260) RET(0);
    memcpy(d + dl, m, (ml + 1) * 2);
    RET(1);
}
/* HRESULT QISearch(void *that, const QITAB *tab, REFIID riid, void **ppv); QITAB = { const IID *piid; DWORD off; } */
static void sh_QISearch_(CPU *c)
{
    uint64_t that = A(0), tab = A(1), riid = A(2), ppv = A(3);
    static const uint8_t iid_unknown[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
    if (!ppv) RET(0x80004003u);   /* E_POINTER */
    wr64(ppv, 0);
    if (!tab || !riid) RET(E_NOINTERFACE);
    int unk = !memcmp((void *)(uintptr_t)riid, iid_unknown, 16);
    for (uint64_t e = tab; rd64(e); e += 16) {
        if (unk || !memcmp((void *)(uintptr_t)rd64(e), (void *)(uintptr_t)riid, 16)) {
            uint64_t obj = that + (uint64_t)(int32_t)rd32(e + 8);
            wr64(ppv, obj);
            w64_call(c, rd64(rd64(obj) + 8), 1, obj);   /* AddRef */
            RET(0);
        }
    }
    RET(E_NOINTERFACE);
}

/* ------------------------------------------------------------------ networking helpers */
/* BOOL WinHttpGetDefaultProxyConfiguration(WINHTTP_PROXY_INFO *): no proxy */
static void wh_GetDefaultProxyConfiguration_(CPU *c)
{
    if (!A(0)) RET(0);
    memset(AP(0), 0, 24);
    wr32(A(0), 1);   /* WINHTTP_ACCESS_TYPE_NO_PROXY */
    RET(1);
}
/* int IdnToAscii(DWORD flags, LPCWSTR src, int srclen, LPWSTR dst, int dstlen): ASCII host names only */
static void n_IdnToAscii_(CPU *c)
{
    const uint16_t *s = AW(1); int n = AI(2);
    if (!s) { w64_set_last_error(87); RET(0); }
    if (n < 0) n = (int)w16len(s) + 1;
    for (int i = 0; i < n; i++) if (s[i] > 0x7F) { w64_set_last_error(1113); RET(0); }   /* ERROR_NO_UNICODE_TRANSLATION */
    if (!A(3) || !AI(4)) RET((uint32_t)n);
    if (AI(4) < n) { w64_set_last_error(122); RET(0); }
    memcpy(AP(3), s, (size_t)n * 2);
    RET((uint32_t)n);
}
static void ws_ret_null_(CPU *c) { once("NULL (WSANO_DATA)"); w64_set_last_error(11004); RET(0); }   /* gethostbyaddr/byname, getprotobyname */
static void ws_socket_error_(CPU *c) { once("SOCKET_ERROR"); w64_set_last_error(10022); RET((uint32_t)-1); }

/* ------------------------------------------------------------------ OLEAUT32 / ole32 */
/* HRESULT VariantCopy(VARIANTARG *dst, const VARIANTARG *src): plain value copy (no BSTR/IUnknown owners
 * reach here: the UIAutomation provider that would pass them is never queried) */
static void oa_VariantCopy_(CPU *c) { if (A(0) && A(1) && A(0) != A(1)) memcpy(AP(0), AP(1), 24); RET(0); }

/* ------------------------------------------------------------------ DSOUND (no capture/render devices) */
static void ds_create_(CPU *c) { once("DSERR_NODRIVER"); if (A(1)) wr64(A(1), 0); RET(0x88780078u); }
static void ds_enumerate_(CPU *c) { RET(0); }   /* enumerates nothing */

/* ------------------------------------------------------------------ Media Foundation */
static void mf_notimpl_(CPU *c) { once("E_NOTIMPL"); RET(E_NOTIMPL); }

static void RegEnumKeyExW_(CPU *c) { RET(259); }      /* ERROR_NO_MORE_ITEMS */
static void CM_Get_Device_IDW_(CPU *c) { RET(0x13); }  /* CR_FAILURE */

static const w64_export_t ah_exports[] = {
    /* UCRT */
    { "api-ms-win-crt-string-l1-1-0.dll", "isupper", c_isupper_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "islower", c_islower_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isgraph", c_isgraph_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strtok", c_strtok_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "_wcsdup", c_wcsdup_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strncat_s", c_strncat_s_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "wcsncat_s", c_wcsncat_s_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "_strtoi64", c_strtoi64_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "_strtoui64", c_strtoui64_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "wcstombs_s", c_wcstombs_s_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "cbrtf", m_cbrtf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "copysignf", m_copysignf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "fmaxf", m_fmaxf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "fmax", m_fmax_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_wfsopen", s_wfsopen_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "clearerr", s_clearerr_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "setbuf", s_setbuf_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "fgetpos", s_fgetpos_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "fsetpos", s_fsetpos_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_filelengthi64", s_filelengthi64_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_fstat64i32", s_fstat64i32_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "__sys_nerr", r_sys_nerr_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_controlfp_s", r_controlfp_s_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_clearfp", ret0_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_crt_at_quick_exit", ret0_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_execute_onexit_table", ret0_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_dll", ret0_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_callnewh", ret0_ },
    { "api-ms-win-crt-environment-l1-1-0.dll", "_putenv", r_putenv_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "asctime", r_asctime_ },
    { "VCRUNTIME140.dll", "__std_type_info_destroy_list", retv_ },
    { "VCRUNTIME140.dll", "__telemetry_main_invoke_trigger", retv_ },
    { "VCRUNTIME140.dll", "__telemetry_main_return_trigger", retv_ },

    /* KERNEL32 */
    { "KERNEL32.dll", "lstrcmpA", k_lstrcmpA_ },
    { "KERNEL32.dll", "ExpandEnvironmentStringsA", k_ExpandEnvironmentStringsA_ },
    { "KERNEL32.dll", "WriteConsoleA", k_WriteConsoleA_ },
    { "KERNEL32.dll", "ReadConsoleA", k_ReadConsoleA_ },
    { "KERNEL32.dll", "SetConsoleTitleA", ret1_ },
    { "KERNEL32.dll", "TerminateThread", k_TerminateThread_ },
    { "KERNEL32.dll", "VerifyVersionInfoA", ret1_ },
    { "KERNEL32.dll", "K32GetModuleFileNameExA", ret0_ },
    { "KERNEL32.dll", "Process32FirstW", false_ns_ },
    { "KERNEL32.dll", "Process32NextW", false_ns_ },
    { "KERNEL32.dll", "GetDateFormatEx", k_GetDateFormatEx_ },
    { "KERNEL32.dll", "GetTimeFormatEx", k_GetTimeFormatEx_ },
    { "KERNEL32.dll", "GetNumberFormatEx", k_GetNumberFormatEx_ },
    { "KERNEL32.dll", "GetCurrencyFormatEx", k_GetCurrencyFormatEx_ },
    { "KERNEL32.dll", "CreateFiber", null_ns_ },
    { "KERNEL32.dll", "ConvertThreadToFiber", null_ns_ },
    { "KERNEL32.dll", "ConvertFiberToThread", false_ns_ },
    { "KERNEL32.dll", "DeleteFiber", retv_ },
    { "KERNEL32.dll", "SwitchToFiber", k_SwitchToFiber_ },

    /* ADVAPI32: privileges, event log, CryptoAPI (OpenSSL CAPI engine) */
    { "ADVAPI32.dll", "LookupPrivilegeValueA", false_ns_ },
    { "ADVAPI32.dll", "AdjustTokenPrivileges", false_ns_ },
    { "ADVAPI32.dll", "AllocateLocallyUniqueId", false_ns_ },
    { "ADVAPI32.dll", "RegEnumKeyExW", RegEnumKeyExW_ },
    { "ADVAPI32.dll", "RegisterEventSourceW", ret0_ },
    { "ADVAPI32.dll", "ReportEventW", ret1_ },
    { "ADVAPI32.dll", "DeregisterEventSource", ret1_ },
    { "ADVAPI32.dll", "CryptGetProvParam", false_ns_ },
    { "ADVAPI32.dll", "CryptEnumProvidersW", false_ns_ },
    { "ADVAPI32.dll", "CryptGetUserKey", false_ns_ },
    { "ADVAPI32.dll", "CryptExportKey", false_ns_ },
    { "ADVAPI32.dll", "CryptDecrypt", false_ns_ },
    { "ADVAPI32.dll", "CryptDestroyKey", ret1_ },
    { "ADVAPI32.dll", "CryptSetHashParam", false_ns_ },
    { "ADVAPI32.dll", "CryptSignHashW", false_ns_ },
    /* CRYPT32: empty system store */
    { "CRYPT32.dll", "CertOpenSystemStoreW", null_ns_ },
    { "CRYPT32.dll", "CertEnumCertificatesInStore", ret0_ },
    { "CRYPT32.dll", "CertFindCertificateInStore", ret0_ },
    { "CRYPT32.dll", "CertDuplicateCertificateContext", ret0_ },
    { "CRYPT32.dll", "CertGetCertificateContextProperty", false_ns_ },
    { "CRYPT32.dll", "CertGetNameStringW", ret0_ },

    /* USER32 / GDI32 / IMM32 / SETUPAPI */
    { "USER32.dll", "SetWindowRgn", ret1_ },
    { "USER32.dll", "GetTouchInputInfo", false_ns_ },
    { "USER32.dll", "CloseTouchInputHandle", ret1_ },
    { "USER32.dll", "CreateIconIndirect", ret0_ },
    { "GDI32.dll", "CreateBitmap", ret0_ },
    { "GDI32.dll", "CreateDIBSection", ret0_ },
    { "GDI32.dll", "CreateRoundRectRgn", CreateRoundRectRgn_ },
    { "GDI32.dll", "SetTextAlign", ret0_ },
    { "IMM32.dll", "ImmGetDescriptionW", ret0_ },
    { "IMM32.dll", "ImmGetIMEFileNameW", ret0_ },
    { "IMM32.dll", "ImmGetProperty", ret0_ },
    { "SETUPAPI.dll", "SetupDiOpenDevRegKey", ret_m1_ },              /* INVALID_HANDLE_VALUE */
    { "SETUPAPI.dll", "SetupDiGetDevicePropertyW", false_ns_ },
    { "SETUPAPI.dll", "SetupGetInfDriverStoreLocationW", false_ns_ },
    { "SETUPAPI.dll", "CM_Get_Device_IDW", CM_Get_Device_IDW_ },

    /* SHELL32 / SHLWAPI / ole32 / OLEAUT32 */
    { "SHELL32.dll", "SHGetSpecialFolderPathW", sh_GetSpecialFolderPathW_ },
    { "SHELL32.dll", "ShellExecuteExW", false_ns_ },
    { "SHLWAPI.dll", "PathRemoveFileSpecW", sh_PathRemoveFileSpecW_ },
    { "SHLWAPI.dll", "PathAppendW", sh_PathAppendW_ },
    { "SHLWAPI.dll", "#219", sh_QISearch_ },
    { "SHLWAPI.dll", "QISearch", sh_QISearch_ },
    { "ole32.dll", "ReleaseStgMedium", retv_ },
    { "OLEAUT32.dll", "#10", oa_VariantCopy_ }, { "OLEAUT32.dll", "VariantCopy", oa_VariantCopy_ },
    { "OLEAUT32.dll", "#26", ret_notimpl_ },    /* SafeArrayPutElement */
    { "OLEAUT32.dll", "#411", ret0_ },          /* SafeArrayCreateVector -> NULL */

    /* networking */
    { "WINHTTP.dll", "WinHttpGetDefaultProxyConfiguration", wh_GetDefaultProxyConfiguration_ },
    { "Normaliz.dll", "IdnToAscii", n_IdnToAscii_ },
    { "WS2_32.dll", "#51", ws_ret_null_ },  { "WS2_32.dll", "gethostbyaddr", ws_ret_null_ },
    { "WS2_32.dll", "#52", ws_ret_null_ },  { "WS2_32.dll", "gethostbyname", ws_ret_null_ },
    { "WS2_32.dll", "#53", ws_ret_null_ },  { "WS2_32.dll", "getprotobyname", ws_ret_null_ },
    { "WS2_32.dll", "WSAStringToAddressW", ws_socket_error_ },
    { "WS2_32.dll", "WSAAddressToStringW", ws_socket_error_ },

    /* graphics/video leftovers of the D3D9/DXVA paths UE only probes */
    { "d3d9.dll", "Direct3DCreate9", ret0_ },
    { "dxva2.dll", "DXVA2CreateDirect3DDeviceManager9", ret_fail_ },
    { "D3DCOMPILER_43.dll", "D3DDisassemble", ret_fail_ },

    /* DSOUND: #1 DirectSoundCreate, #6 DirectSoundCaptureCreate, #8 DirectSoundCaptureEnumerateW,
     * #11 DirectSoundCreate8, #12 DirectSoundCaptureCreate8 */
    { "DSOUND.dll", "#1", ds_create_ }, { "DSOUND.dll", "#6", ds_create_ },
    { "DSOUND.dll", "#11", ds_create_ }, { "DSOUND.dll", "#12", ds_create_ },
    { "DSOUND.dll", "#2", ds_enumerate_ }, { "DSOUND.dll", "#3", ds_enumerate_ },
    { "DSOUND.dll", "#7", ds_enumerate_ }, { "DSOUND.dll", "#8", ds_enumerate_ },

    /* Media Foundation pieces the WmfMedia player would use after a source resolved (it never does:
     * MFCreateSourceResolver is E_NOTIMPL in gms2_compat.c) */
    { "MFPlat.DLL", "MFCreateMemoryBuffer", mf_notimpl_ },
    { "MFPlat.DLL", "MFCreateAlignedMemoryBuffer", mf_notimpl_ },
    { "MFPlat.DLL", "MFCreateSample", mf_notimpl_ },
    { "MFPlat.DLL", "MFCreateDXGISurfaceBuffer", mf_notimpl_ },
    { "MFPlat.DLL", "MFCreateEventQueue", mf_notimpl_ },
    { "MFPlat.DLL", "MFCreateAsyncResult", mf_notimpl_ },
    { "MFPlat.DLL", "MFInvokeCallback", mf_notimpl_ },
    { "MFPlat.DLL", "MFPutWorkItem", mf_notimpl_ },
    { "MFPlat.DLL", "MFPutWaitingWorkItem", mf_notimpl_ },
    { "MF.dll", "MFCreateMediaSession", mf_notimpl_ },
    { "MF.dll", "MFCreateTopology", mf_notimpl_ },
    { "MF.dll", "MFCreateTopologyNode", mf_notimpl_ },
    { "MF.dll", "MFCreateAudioRendererActivate", mf_notimpl_ },
    { "MF.dll", "MFCreateSampleGrabberSinkActivate", mf_notimpl_ },
    { "MF.dll", "MFCreateDeviceSource", mf_notimpl_ },
    { "MF.dll", "MFEnumDeviceSources", mf_notimpl_ },
    { "MF.dll", "MFGetService", mf_notimpl_ },
    { "MFReadWrite.dll", "MFCreateSinkWriterFromURL", mf_notimpl_ },
    { 0 }
};

__attribute__((constructor(105))) static void ah_compat_init(void) { w64_register(ah_exports); }
