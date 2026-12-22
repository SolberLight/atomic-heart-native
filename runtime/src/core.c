/*
 * core.c - loader, dispatch, host-function registry, TEB/TLS, host->guest calls.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "game.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

int64_t g_image_delta;
__thread uint8_t *w64_teb;
uint64_t w64_image_base, w64_image_size, w64_entry;
int w64_trace;
extern uint64_t es3_eh_image_base;

/* ------------------------------------------------------------------ logging */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;

void w64_log(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "mew", buf);
#endif
    fputs(buf, stderr);
    if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', stderr);
    if (!g_logf) {
        const char *p = getenv("W64_LOGFILE");
        if (p && *p) g_logf = fopen(p, "a");
    }
    if (g_logf) { fputs(buf, g_logf); if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', g_logf); fflush(g_logf); }
    pthread_mutex_unlock(&g_log_mu);
}

/* Return addresses on the guest stack, filtered to the image: an approximate
 * guest call chain (no frame pointers needed). */
void w64_backtrace(CPU *c)
{
    if (!c) return;
    w64_log("  rip %#llx rsp %#llx rax %#llx rcx %#llx rdx %#llx r8 %#llx r9 %#llx",
            (unsigned long long)c->rip, (unsigned long long)c->rsp, (unsigned long long)c->rax,
            (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned long long)c->r8,
            (unsigned long long)c->r9);
    uint64_t base = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    int n = 0;
    for (uint64_t p = c->rsp; p + 8 <= base && n < 24 && p < c->rsp + 0x8000; p += 8) {
        uint64_t v = rd64(p);
        if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
            w64_log("  [rsp+%#llx] %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v);
            n++;
        }
    }
}

void w64_fatal(CPU *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    w64_log("FATAL: %s", buf);
    w64_backtrace(c);
    fflush(stderr);
    _exit(3);
}

static pthread_mutex_t g_todo_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_todo(uint64_t va, const char *text)
{
    static uint64_t seen[8192];
    pthread_mutex_lock(&g_todo_mu);
    int dup = 0;
    uint32_t h = (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> 51);
    for (uint32_t k = 0; k < 8192; k++, h = (h + 1) & 8191) {
        if (seen[h] == va) { dup = 1; break; }
        if (!seen[h]) { seen[h] = va; break; }
    }
    pthread_mutex_unlock(&g_todo_mu);
    if (!dup) w64_log("[todo] %#llx: %s", (unsigned long long)va, text);
    if (getenv("W64_TODO_FATAL")) w64_fatal(w64_cpu(), "untranslated instruction at %#llx", (unsigned long long)va);
}

/* ------------------------------------------------------------------ strings */
size_t w16len(const uint16_t *s) { size_t n = 0; if (s) while (s[n]) n++; return n; }

char *w16_to_utf8(const uint16_t *s, int len)
{
    if (!s) return strdup("");
    if (len < 0) len = (int)w16len(s);
    char *o = malloc((size_t)len * 3 + 1), *p = o;
    for (int i = 0; i < len; i++) {
        uint32_t u = s[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        if (u < 0x80) *p++ = (char)u;
        else if (u < 0x800) { *p++ = (char)(0xC0 | (u >> 6)); *p++ = (char)(0x80 | (u & 63)); }
        else if (u < 0x10000) { *p++ = (char)(0xE0 | (u >> 12)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
        else { *p++ = (char)(0xF0 | (u >> 18)); *p++ = (char)(0x80 | ((u >> 12) & 63)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
    }
    *p = 0;
    return o;
}

/* writes at most cap units (incl. NUL when it fits); returns units needed incl. NUL */
int utf8_to_w16(const char *s, uint16_t *out, int cap)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        uint32_t u = *p++;
        if (u >= 0xF0 && p[0] && p[1] && p[2]) { u = ((u & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (u >= 0xE0 && p[0] && p[1]) { u = ((u & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (u >= 0xC0 && p[0]) { u = ((u & 31) << 6) | (p[0] & 63); p += 1; }
        if (u >= 0x10000) {
            u -= 0x10000;
            if (out && n < cap) out[n] = (uint16_t)(0xD800 + (u >> 10));
            n++;
            if (out && n < cap) out[n] = (uint16_t)(0xDC00 + (u & 0x3FF));
            n++;
        } else {
            if (out && n < cap) out[n] = (uint16_t)u;
            n++;
        }
    }
    if (out && n < cap) out[n] = 0;
    return n + 1;
}

uint16_t *utf8_to_w16_dup(const char *s)
{
    int n = utf8_to_w16(s, NULL, 0);
    uint16_t *o = malloc((size_t)n * 2);
    utf8_to_w16(s, o, n);
    return o;
}

uint64_t w64_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ registry */
#define REG_MAX 4096
static const w64_export_t *g_reg[REG_MAX];
static int g_nreg;

void w64_register(const w64_export_t *tab)
{
    for (; tab->name; tab++) if (g_nreg < REG_MAX) g_reg[g_nreg++] = tab;
}

static int dll_eq(const char *a, const char *b)
{
    /* "KERNEL32.dll" == "kernel32" == "kernel32.DLL" */
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x == '.' ) x = 0;
        if (y == '.') y = 0;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

w64_fn w64_find(const char *dll, const char *name)
{
    for (int i = 0; i < g_nreg; i++)
        if (!strcmp(g_reg[i]->name, name) && (!dll || !g_reg[i]->dll || dll_eq(g_reg[i]->dll, dll)))
            return g_reg[i]->fn;
    if (dll && (!strncasecmp(dll, "api-ms-win-", 11) || !strncasecmp(dll, "ext-ms-win-", 11))) {
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll && dll_eq(g_reg[i]->dll, "kernel32.dll"))
                return g_reg[i]->fn;
    }
    return NULL;
}

typedef struct { w64_fn fn; const char *dll, *name; } slot_t;
static slot_t g_slots[W64_SENT_SLOTS];
static uint32_t g_nslots;
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;

static void unimpl_import(CPU *c);

uint64_t w64_hostfn(const char *name, w64_fn fn)
{
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == fn && g_slots[i].name == name) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = fn; g_slots[i].name = name; g_slots[i].dll = "host";
    pthread_mutex_unlock(&g_slot_mu);
    return HLE_SENTINEL(i);
}

/* An IAT slot of a lifted module that goes to the host: its own sentinel, named after the import
 * (fn NULL when the runtime does not implement it). */
uint32_t w64_import_slot(const char *dll, const char *name)
{
    pthread_mutex_lock(&g_slot_mu);
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = w64_find(dll, name); g_slots[i].name = name; g_slots[i].dll = dll;
    pthread_mutex_unlock(&g_slot_mu);
    return i;
}

uint64_t w64_hostfn_named(const char *dll, const char *name)
{
    w64_fn f = w64_find(dll, name);
    if (!f) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == f && g_slots[i].name && !strcmp(g_slots[i].name, name)) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    pthread_mutex_unlock(&g_slot_mu);
    char *nm = strdup(name);
    return w64_hostfn(nm, f);
}

const char *w64_hostfn_name(uint64_t va)
{
    if (!W64_IS_SENTINEL(va)) return NULL;
    uint64_t i = (va - HLE_BASE) / HLE_STRIDE;
    return i < g_nslots ? g_slots[i].name : NULL;
}

static __thread uint64_t t_cur_slot;
/* thread registry for the watchdog (W64_WATCH=<seconds>) */
typedef struct { CPU *c; uint8_t *teb; volatile int64_t slot; uint64_t tid; volatile int suspend, parked;
                 int ktid; uintptr_t hstk_lo, hstk_hi;   /* host thread id + host stack (W64_PROF) */ } treg_t;
static treg_t g_threads[256];
static int g_nthreads, g_live_threads;
static __thread treg_t *t_reg;
const char *w64_current_hostfn(void) { return g_slots[t_cur_slot].name ? g_slots[t_cur_slot].name : "?"; }
/* Not implemented: by default log it (once per import) and return 0 like a failed call, so a
 * bring-up run shows every missing function it reaches; W64_HARD_IMPORTS=1 stops instead. */
static void unimpl_import(CPU *c)
{
    slot_t *s = &g_slots[t_cur_slot];
    static int hard = -1;
    if (hard < 0) hard = getenv("W64_HARD_IMPORTS") != NULL;
    if (hard) w64_fatal(c, "unimplemented import %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?");
    static uint8_t seen[W64_SENT_SLOTS];
    if (!seen[t_cur_slot]) { seen[t_cur_slot] = 1; w64_log("[missing] %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?"); }
    c->rax = 0;
    c->rip = pop64(c);
}

/* ------------------------------------------------------------------ dispatch */
#define HT_BITS 20                     /* ~210k lifted functions over all modules */
#define HT_SIZE (1u << HT_BITS)
static struct { uint64_t va; void (*fn)(CPU *); } *g_ht;

static inline uint32_t ht_hash(uint64_t va) { return (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> (64 - HT_BITS)); }

/* Host replacements for guest functions (runtime/src/hle_libs.c). The address must also be
 * listed in config/keep_dispatch.txt so callers go through dispatch(). */
typedef struct { uint64_t va; w64_fn fn; const char *name; } override_t;
static override_t g_ovr[64];
static int g_novr;
void w64_add_override(uint64_t va, w64_fn fn, const char *name)
{
    if (g_novr < 64) { g_ovr[g_novr].va = va; g_ovr[g_novr].fn = fn; g_ovr[g_novr].name = name; g_novr++; }
}

static void ht_build(void)
{
    g_ht = calloc(HT_SIZE, sizeof *g_ht);
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        for (uint32_t i = 0; i < *w64_modspecs[m].ndisp; i++) {
            uint32_t h = ht_hash(t[i].va);
            while (g_ht[h].va) h = (h + 1) & (HT_SIZE - 1);
            g_ht[h].va = t[i].va;
            g_ht[h].fn = t[i].fn;
        }
    }
    int off = getenv("W64_NO_OVERRIDES") != NULL;
    for (int k = 0; k < g_novr && !off; k++) {
        uint32_t h = ht_hash(g_ovr[k].va);
        while (g_ht[h].va && g_ht[h].va != g_ovr[k].va) h = (h + 1) & (HT_SIZE - 1);
        g_ht[h].va = g_ovr[k].va;
        g_ht[h].fn = g_ovr[k].fn;
        w64_log("[ovr] %#llx -> host %s", (unsigned long long)g_ovr[k].va, g_ovr[k].name);
    }
}

static void (*ht_lookup(uint64_t va))(CPU *)
{
    uint32_t h = ht_hash(va);
    while (g_ht[h].va) {
        if (g_ht[h].va == va) return g_ht[h].fn;
        h = (h + 1) & (HT_SIZE - 1);
    }
    return NULL;
}

/* W64_GLSTAT=1: calls per import/host function, reported per frame from SDL_GL_SwapWindow */
static uint32_t *g_slot_calls;
static int g_slot_stat = -1;
void w64_slotstat_report(uint64_t frames)
{
    if (!g_slot_calls || !frames) return;
    int top[16] = { 0 }; uint32_t topn[16] = { 0 };
    for (int i = 0; i < (int)W64_SENT_SLOTS; i++) {
        uint32_t n = g_slot_calls[i];
        if (!n) continue;
        for (int k = 0; k < 16; k++)
            if (n > topn[k]) {
                memmove(&top[k + 1], &top[k], (15 - k) * sizeof top[0]); memmove(&topn[k + 1], &topn[k], (15 - k) * sizeof topn[0]);
                top[k] = i; topn[k] = n; break;
            }
    }
    char buf[1024]; size_t o = 0;
    for (int k = 0; k < 16 && topn[k]; k++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, " %s=%.1f", g_slots[top[k]].name ? g_slots[top[k]].name : "?", (double)topn[k] / (double)frames);
    w64_log("[glstat] calls/frame:%s", buf);
    memset(g_slot_calls, 0, W64_SENT_SLOTS * sizeof *g_slot_calls);
}

/* ---- cooperative SuspendThread (the IL2CPP Boehm GC stops the world with it) ----
 * Lifted code keeps registers in host locals between calls, so another thread's guest state is
 * only exact at a call into the runtime. A suspended thread therefore stops at its next import
 * call (before or after it); a thread that is inside an import already counts as stopped. */
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static void w64_park(void)
{
    pthread_mutex_lock(&g_susp_mu);
    t_reg->parked = 1;
    pthread_cond_broadcast(&g_susp_cv);
    while (t_reg->suspend) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    t_reg->parked = 0;
    pthread_mutex_unlock(&g_susp_mu);
}
static treg_t *treg_of(uint64_t tid)
{
    for (int i = 0; i < g_nthreads; i++) if (g_threads[i].c && g_threads[i].tid == tid) return &g_threads[i];
    return NULL;
}
extern void hp_stutter_add_susp(uint64_t us) __attribute__((weak));
int w64_thread_suspend(uint64_t tid)            /* previous suspend count, -1 if unknown */
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    if (t == t_reg) { w64_log("[thread] SuspendThread on itself ignored"); return 0; }
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend++;
    uint64_t t0 = w64_now_ns(), warned = 0;
    while (!t->parked && t->slot < 0 && t->c) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_susp_cv, &g_susp_mu, &ts);
        if (!warned && w64_now_ns() - t0 > 2000000000ull) {
            warned = 1;
            w64_log("[thread] SuspendThread(%#llx): still running guest code at %#llx after 2 s",
                    (unsigned long long)tid, (unsigned long long)t->c->rip);
        }
    }
    if (hp_stutter_add_susp) hp_stutter_add_susp((w64_now_ns() - t0) / 1000ull);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
int w64_thread_resume(uint64_t tid)
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend;
    if (t->suspend > 0) t->suspend--;
    pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
CPU *w64_thread_cpu(uint64_t tid) { treg_t *t = treg_of(tid); return t ? t->c : NULL; }

void dispatch(CPU *c, uint64_t target)
{
    uint64_t k = target - HLE_BASE;
    if (k < (uint64_t)W64_SENT_SLOTS * HLE_STRIDE) {
        uint64_t i = k / HLE_STRIDE;
        slot_t *s = &g_slots[i];
        if (g_slot_stat) {
            if (g_slot_stat < 0) { g_slot_stat = getenv("W64_GLSTAT") != NULL; if (g_slot_stat) g_slot_calls = calloc(W64_SENT_SLOTS, sizeof *g_slot_calls); }
            if (g_slot_calls) __atomic_fetch_add(&g_slot_calls[i], 1, __ATOMIC_RELAXED);
        }
        if (w64_trace) w64_log("[imp] %s", s->name);
        t_cur_slot = i;
        if (!s->fn) { unimpl_import(c); return; }
        if (t_reg) {
            int64_t sv = t_reg->slot;
            if (t_reg->suspend) w64_park();
            t_reg->slot = (int64_t)i; s->fn(c); t_reg->slot = sv;
            if (t_reg->suspend) w64_park();
        } else s->fn(c);
        return;
    }
    /* Fast path for native COM methods (DXVK D3D11/DXGI): host code never overlaps
     * guest PE VAs, so check before probing the 16 MB guest function hash table. */
    if (w64_native_code(target)) {
        static uint32_t ncslot = (uint32_t)-1;
        if (ncslot == (uint32_t)-1) ncslot = w64_import_slot("native", "COM method");
        t_cur_slot = ncslot;
        if (t_reg) {
            int64_t sv = t_reg->slot;
            if (t_reg->suspend) w64_park();
            t_reg->slot = (int64_t)ncslot; w64_native_call(c, target); t_reg->slot = sv;
            if (t_reg->suspend) w64_park();
        } else w64_native_call(c, target);
        return;
    }
    void (*fn)(CPU *) = ht_lookup(target);
    if (fn) { fn(c); return; }
    /* An import/dynapi thunk (`jmp [rip+disp]`) that is only ever used through
     * its address never made it into the catalog: follow the pointer. */
    w64_module_t *tm = w64_module_by_va(target);
    if (tm && target + 7 < tm->base + tm->size) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)target;
        int rex = b[0] == 0x48;
        if (b[rex] == 0xFF && b[rex + 1] == 0x25) {
            int32_t disp;
            memcpy(&disp, b + rex + 2, 4);
            uint64_t slot = target + (uint64_t)(rex + 6) + (uint64_t)(int64_t)disp;
            dispatch(c, rd64(slot));
            return;
        }
    }
#ifdef W64_LAZY_JIT
    extern int w64_jit_dispatch(CPU *c, uint64_t target);
    if (tm && w64_jit_dispatch(c, target)) return;
#endif
    if (target == 0) w64_fatal(c, "call to NULL");
    w64_fatal(c, "dispatch to unknown guest address %#llx", (unsigned long long)target);
}

void dispatch_jmp(CPU *c, uint64_t target) { dispatch(c, target); }

/* eh64.c bookkeeping: the shadow call-stack depth is not tracked here. */
int  es3_cs_depth_get(void) { return 0; }
void es3_cs_depth_set(int d) { (void)d; }

/* ------------------------------------------------------------------ handles */
typedef struct { int type; void *obj; } hent_t;
#define HMAX 65536
static hent_t g_handles[HMAX];
static pthread_mutex_t g_h_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t w64_handle_new(int type, void *obj)
{
    pthread_mutex_lock(&g_h_mu);
    for (int i = 16; i < HMAX; i++)
        if (g_handles[i].type == H_FREE) {
            g_handles[i].type = type; g_handles[i].obj = obj;
            pthread_mutex_unlock(&g_h_mu);
            return (uint64_t)i * 4;
        }
    pthread_mutex_unlock(&g_h_mu);
    return 0;
}

static int h_index(uint64_t h) { return (h & 3) || h / 4 >= HMAX ? -1 : (int)(h / 4); }

void *w64_handle_get(uint64_t h, int type)
{
    int i = h_index(h);
    if (i < 0 || g_handles[i].type == H_FREE) return NULL;
    if (type && g_handles[i].type != type) return NULL;
    return g_handles[i].obj;
}

int w64_handle_type(uint64_t h) { int i = h_index(h); return i < 0 ? H_FREE : g_handles[i].type; }

void w64_handle_close(uint64_t h)
{
    int i = h_index(h);
    if (i < 0) return;
    pthread_mutex_lock(&g_h_mu);
    g_handles[i].type = H_FREE; g_handles[i].obj = NULL;
    pthread_mutex_unlock(&g_h_mu);
}

/* ------------------------------------------------------------------ TEB / TLS */
static uint8_t *g_peb;
static __thread CPU *t_cpu;
static atomic_uint g_next_tid = 0x1000;
__thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void) { return atomic_fetch_add(&g_next_tid, 4); }

void w64_set_last_error(uint32_t e) { if (w64_teb) memcpy(w64_teb + TEB_LAST_ERROR, &e, 4); }
uint32_t w64_get_last_error(void) { uint32_t e = 0; if (w64_teb) memcpy(&e, w64_teb + TEB_LAST_ERROR, 4); return e; }


/* Guest stack + TEB + implicit TLS block for the calling host thread. */
void w64_thread_attach(CPU *c)
{
    size_t stack_sz = 16u << 20;
    uint8_t *stk = mmap(NULL, stack_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) w64_fatal(NULL, "guest stack mmap failed");
    uint8_t *teb = calloc(1, TEB_SIZE);
    uint64_t hi = (uint64_t)(uintptr_t)(stk + stack_sz), lo = (uint64_t)(uintptr_t)stk;
    memcpy(teb + TEB_STACK_BASE, &hi, 8);
    memcpy(teb + TEB_STACK_LIMIT, &lo, 8);
    uint64_t self = (uint64_t)(uintptr_t)teb, peb = (uint64_t)(uintptr_t)g_peb;
    memcpy(teb + TEB_SELF, &self, 8);
    memcpy(teb + TEB_PEB, &peb, 8);
    uint64_t pid = 0x100, tid = w64_preset_tid ? w64_preset_tid : atomic_fetch_add(&g_next_tid, 4);
    memcpy(teb + TEB_PID, &pid, 8);
    memcpy(teb + TEB_TID, &tid, 8);
    { uint64_t ap = w64_tls_array_new(); memcpy(teb + TEB_TLS_PTR, &ap, 8); }
    w64_teb = teb;
    memset(c, 0, sizeof *c);
    c->rsp = hi - 0x100;
    c->mxcsr = 0x1F80;
    t_cpu = c;
    uintptr_t hlo = 0, hhi = 0;            /* host stack, bounds the profiler's frame walk */
    {
        pthread_attr_t at;
        void *sa = NULL; size_t ss = 0;
        if (!pthread_getattr_np(pthread_self(), &at)) {
            if (!pthread_attr_getstack(&at, &sa, &ss)) { hlo = (uintptr_t)sa; hhi = hlo + ss; }
            pthread_attr_destroy(&at);
        }
    }
    pthread_mutex_lock(&g_slot_mu);
    t_reg = NULL;
    for (int i = 0; i < g_nthreads && !t_reg; i++) if (!g_threads[i].c) t_reg = &g_threads[i];   /* entry of an exited thread */
    if (!t_reg && g_nthreads < 256) t_reg = &g_threads[g_nthreads++];
    if (t_reg) { t_reg->c = c; t_reg->teb = teb; t_reg->slot = -1; t_reg->tid = tid; t_reg->ktid = (int)gettid(); t_reg->hstk_lo = hlo; t_reg->hstk_hi = hhi; }
    g_live_threads++;
    pthread_mutex_unlock(&g_slot_mu);
}

CPU *w64_cpu(void)
{
    if (!t_cpu) {
        CPU *c = calloc(1, sizeof(CPU));
        w64_thread_attach(c);
        w64_modules_thread_attach(c);       /* TLS callbacks + DllMain(DLL_THREAD_ATTACH) */
    }
    return t_cpu;
}

/* Undo w64_thread_attach when a guest thread ends (CreateThread / thread pool work): guest stack,
 * TEB (+ TLS expansion slots), implicit TLS block and the CPU struct. The game starts short-lived
 * threads all the time; keeping them would grow memory for as long as the game runs. */
void w64_thread_detach(void)
{
    CPU *c = t_cpu;
    uint8_t *teb = w64_teb;
    if (!c || !teb) return;
    pthread_mutex_lock(&g_slot_mu);
    if (t_reg) { t_reg->c = NULL; t_reg->teb = NULL; t_reg->slot = -1; t_reg->tid = 0; }
    g_live_threads--;
    pthread_mutex_unlock(&g_slot_mu);
    t_reg = NULL;
    uint64_t hi, lo, tlsp, ex;
    memcpy(&hi, teb + TEB_STACK_BASE, 8);
    memcpy(&lo, teb + TEB_STACK_LIMIT, 8);
    memcpy(&tlsp, teb + TEB_TLS_PTR, 8);
    memcpy(&ex, teb + TEB_TLS_EXP, 8);
    w64_tls_array_free(tlsp);
    if (ex) free((void *)(uintptr_t)ex);
    w64_teb = NULL;
    t_cpu = NULL;
    munmap((void *)(uintptr_t)lo, (size_t)(hi - lo));
    free(teb);
    free(c);
}

uint64_t w64_thread_id(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_TID) : 0; }

/* ------------------------------------------------------------------ host -> guest */
#define W64_RET_MAGIC 0x00000000E5E2FFF0ull

uint64_t w64_callv(CPU *c, uint64_t fn, int n, const uint64_t *args, unsigned float_mask)
{
    uint64_t save_rsp = c->rsp, save_rip = c->rip;
    uint64_t sp = (c->rsp - 0x40) & ~15ull;
    int nst = n > 4 ? n - 4 : 0;
    sp -= (uint64_t)(0x20 + 8 * nst);
    sp &= ~15ull;
    for (int k = 0; k < nst; k++) wr64(sp + 0x20 + 8 * (uint64_t)k, args[4 + k]);
    uint64_t *r[4] = { &c->rcx, &c->rdx, &c->r8, &c->r9 };
    for (int k = 0; k < n && k < 4; k++) {
        *r[k] = args[k];
        if (float_mask & (1u << k)) { c->xmm[k].u64[0] = args[k]; c->xmm[k].u64[1] = 0; }
    }
    c->rsp = sp;
    push64(c, W64_RET_MAGIC);
    dispatch(c, fn);
    if (c->rsp != sp)
        w64_log("[call] %#llx returned with rsp off by %lld", (unsigned long long)fn, (long long)(c->rsp - sp));
    c->rsp = save_rsp;
    c->rip = save_rip;
    return c->rax;
}

uint64_t w64_call(CPU *c, uint64_t fn, int n, ...)
{
    uint64_t a[16] = { 0 };
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n && i < 16; i++) a[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return w64_callv(c, fn, n, a, 0);
}

/* ------------------------------------------------------------------ loader */
static uint32_t u32at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16at(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t u64at(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int w64_load(const char *gamedir)
{
    /* Reserve the sentinel range so no host allocation can land there. */
    void *sres = mmap((void *)(uintptr_t)(HLE_BASE & ~0xFFFFull), (size_t)W64_SENT_SLOTS * HLE_STRIDE + 0x10000,
                      PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (sres == MAP_FAILED) w64_log("warning: could not reserve the sentinel range (%s)", strerror(errno));
    { void w64_fonts_init(void); w64_fonts_init(); }
    { char td[1200]; snprintf(td, sizeof td, "%s/C", w64_userdir); mkdir(td, 0777); snprintf(td, sizeof td, "%s/C/Temp", w64_userdir); mkdir(td, 0777); }
    { void w64_memreport_start(void); w64_memreport_start(); }
    if (w64_modules_init(gamedir)) return -1;
    w64_module_t *exe = &g_mods[0];
    uint64_t base = exe->base;
    w64_image_base = base;
    w64_image_size = exe->size;
    w64_entry = exe->entry;
    es3_eh_image_base = base;
    g_image_delta = 0;

    /* PEB: the fields the static CRT and common library code read directly */
    g_peb = calloc(1, 0x1000);
    memcpy(g_peb + 0x10, &base, 8);          /* ImageBaseAddress */
    {
        uint8_t *pp = calloc(1, 0x800);      /* RTL_USER_PROCESS_PARAMETERS */
        uint32_t ml = 0x800;
        memcpy(pp, &ml, 4); memcpy(pp + 4, &ml, 4);
        static uint16_t img[] = u"" GAME_WIN_EXE, cmd[] = u"\"" GAME_WIN_EXE "\"", cwd[] = u"" GAME_WIN_BINDIR "\\";
        uint16_t l;
        uint64_t q;
        l = (uint16_t)(sizeof img - 2); memcpy(pp + 0x60, &l, 2); l += 2; memcpy(pp + 0x62, &l, 2); q = (uint64_t)(uintptr_t)img; memcpy(pp + 0x68, &q, 8);
        l = (uint16_t)(sizeof cmd - 2); memcpy(pp + 0x70, &l, 2); l += 2; memcpy(pp + 0x72, &l, 2); q = (uint64_t)(uintptr_t)cmd; memcpy(pp + 0x78, &q, 8);
        l = (uint16_t)(sizeof cwd - 2); memcpy(pp + 0x38, &l, 2); l += 2; memcpy(pp + 0x3A, &l, 2); q = (uint64_t)(uintptr_t)cwd; memcpy(pp + 0x40, &q, 8);
        q = (uint64_t)(uintptr_t)pp; memcpy(g_peb + 0x20, &q, 8);
        uint8_t *ldr = calloc(1, 0x100);     /* PEB_LDR_DATA with empty module lists */
        uint32_t len = 0x58, init = 1;
        memcpy(ldr, &len, 4); memcpy(ldr + 4, &init, 4);
        for (int k = 0; k < 3; k++) { q = (uint64_t)(uintptr_t)(ldr + 0x10 + 16 * k); memcpy(ldr + 0x10 + 16 * k, &q, 8); memcpy(ldr + 0x18 + 16 * k, &q, 8); }
        q = (uint64_t)(uintptr_t)ldr; memcpy(g_peb + 0x18, &q, 8);
        q = 0x150000ull; memcpy(g_peb + 0x30, &q, 8);   /* ProcessHeap */
        uint32_t v;
        v = 10; memcpy(g_peb + 0x118, &v, 4);           /* OSMajorVersion */
        v = 0; memcpy(g_peb + 0x11C, &v, 4);
        uint16_t b = 19045; memcpy(g_peb + 0x120, &b, 2);
        v = 2; memcpy(g_peb + 0x124, &v, 4);            /* OSPlatformId */
        v = 8; memcpy(g_peb + 0xB8, &v, 4);             /* NumberOfProcessors */
    }
    ht_build();
#ifdef W64_LAZY_JIT
    { extern int w64_jit_setup(const char *userdir); if (w64_jit_setup(w64_userdir)) return -1; }
#endif
    return 0;
}

static void *watchdog(void *arg)
{
    int secs = (int)(intptr_t)arg;
    for (;;) {
        sleep((unsigned)secs);
        { void w64_live_dump(void); if (getenv("W64_ALLOCLOG")) w64_live_dump(); }
        pthread_mutex_lock(&g_slot_mu);
        w64_log("[watch] ---- %d threads ----", g_live_threads);
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            CPU *c = t->c;
            if (!c) continue;
            char buf[512];
            size_t o = 0;
            uint64_t base = rd64((uint64_t)(uintptr_t)t->teb + TEB_STACK_BASE);
            int n = 0;
            for (uint64_t p = c->rsp; p + 8 <= base && n < 8 && p < c->rsp + 0x4000; p += 8) {
                uint64_t v = rd64(p);
                if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
                    o += (size_t)snprintf(buf + o, sizeof buf - o, " %llx", (unsigned long long)v); n++;
                }
            }
            buf[o] = 0;
            w64_log("[watch] tid %#llx rip %#llx in %s |%s", (unsigned long long)t->tid, (unsigned long long)c->rip,
                    t->slot >= 0 ? (g_slots[t->slot].name ? g_slots[t->slot].name : "?") : "-", buf);
        }
        pthread_mutex_unlock(&g_slot_mu);
    }
    return NULL;
}

/* ---- sampling profiler (W64_PROF=1): guest rip of every thread at ~1 kHz ---- */
static uint64_t func_of(uint64_t rip)
{
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        int n = (int)*w64_modspecs[m].ndisp;
        if (!n || rip < t[0].va || rip > t[n - 1].va + 0x100000) continue;
        int lo = 0, hi = n - 1, best = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (t[mid].va <= rip) { best = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (best >= 0) return t[best].va;
    }
    return 0;
}
/* JIT mode keeps no guest rip in CPU (c->rip only moves at dispatcher exits), so the profiler
 * interrupts every thread that is running guest code (not inside an import) with SIGPROF; the
 * handler stores the host pc and walks the host frame-pointer chain (Cranelift and the NDK both
 * keep frame records on arm64). The profiler thread maps the pcs to guest functions through a
 * sorted copy of the JIT code table and to native code through dladdr. Reported per thread,
 * for the threads that used the most CPU in the window:
 *   self = first guest function on the stack (includes the runtime helpers it calls)
 *   incl = guest function anywhere on the stack (once per sample)
 *   nat  = native leaf (runtime helper / host library), printed as lib+offset
 *   imp  = import the thread was inside of (idle waits included)
 *   from = callers of the hottest self functions */
#include <dlfcn.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>

extern size_t w64_jit_code_snapshot(uint64_t *out, size_t cap) __attribute__((weak));

#define PROF_DEPTH 48
#define PROF_SIG SIGPROF
typedef struct { volatile uint32_t req, done; uint32_t n; uintptr_t pc[PROF_DEPTH]; } psamp_t;
static psamp_t g_psamp[256];

static void prof_sig(int sig, siginfo_t *si, void *ucv)
{
    (void)sig; (void)si;
    treg_t *r = t_reg;
    if (!r) return;
    psamp_t *s = &g_psamp[r - g_threads];
    ucontext_t *uc = ucv;
    uintptr_t pc, lr = 0, fp, sp;
#if defined(__aarch64__)
    pc = uc->uc_mcontext.pc; lr = uc->uc_mcontext.regs[30]; fp = uc->uc_mcontext.regs[29]; sp = uc->uc_mcontext.sp;
#elif defined(__x86_64__)
    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP]; fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP]; sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
#else
    return;
#endif
    uint32_t n = 0;
    s->pc[n++] = pc;
    s->pc[n++] = lr;
    uintptr_t hi = r->hstk_hi;
    while (hi && n < PROF_DEPTH && fp >= sp && fp + 16 <= hi && !(fp & 7)) {
        uintptr_t nfp = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
        if (!ret) break;
        s->pc[n++] = ret;
        if (nfp <= fp) break;
        fp = nfp;
    }
    s->n = n;
    __atomic_store_n(&s->done, s->req, __ATOMIC_RELEASE);
}

/* sorted (native address, guest VA) pairs of the JIT code table */
static uint64_t *g_code;
static size_t g_ncode, g_capcode;
static int code_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
#define MEMO_N (1u << 16)
static struct { uintptr_t pc; uint64_t key; uint8_t kind; } g_memo[MEMO_N];
static void prof_snapshot(void)
{
    if (!w64_jit_code_snapshot) return;
    size_t n = w64_jit_code_snapshot(NULL, 0);
    if (n + 1024 > g_capcode) {
        size_t cap = n + n / 2 + 4096;
        uint64_t *p = realloc(g_code, cap * 16);
        if (!p) return;
        g_code = p; g_capcode = cap;
    }
    n = w64_jit_code_snapshot(g_code, g_capcode);
    if (n > g_capcode) n = g_capcode;
    qsort(g_code, n, 16, code_cmp);
    g_ncode = n;
    memset(g_memo, 0, sizeof g_memo);
}
enum { PK_NONE, PK_GUEST, PK_NATIVE };
/* host pc -> guest function VA (PK_GUEST) or native function / pc (PK_NATIVE) */
static int prof_resolve(uintptr_t pc, uint64_t *key)
{
    pc &= 0x0000FFFFFFFFFFFFull;
    if (!pc) return PK_NONE;
    uint32_t h = (uint32_t)((pc * 0x9E3779B97F4A7C15ull) >> 48) & (MEMO_N - 1);
    if (g_memo[h].pc == pc) { *key = g_memo[h].key; return g_memo[h].kind; }
    int kind = PK_NONE;
    uint64_t k = 0;
    Dl_info di;
    if (dladdr((void *)pc, &di) && di.dli_fname) {
        kind = PK_NATIVE;
        k = di.dli_saddr ? (uint64_t)(uintptr_t)di.dli_saddr : (uint64_t)pc;
    } else if (g_ncode) {
        size_t lo = 0, hi = g_ncode;
        while (hi - lo > 1) { size_t mid = (lo + hi) / 2; if (g_code[2 * mid] <= pc) lo = mid; else hi = mid; }
        if (g_code[2 * lo] <= pc && pc - g_code[2 * lo] < 0x40000) { kind = PK_GUEST; k = g_code[2 * lo + 1]; }
    }
    if (kind == PK_NONE) { kind = PK_NATIVE; k = pc; }    /* JIT code newer than the snapshot, or unknown */
    g_memo[h].pc = pc; g_memo[h].key = k; g_memo[h].kind = (uint8_t)kind;
    *key = k;
    return kind;
}

enum { PT_SELF, PT_INCL, PT_NAT, PT_IMP, PT_FROM, PT_KINDS };
#define PROF_N (1u << 17)
typedef struct { uint64_t k, k2; uint32_t n; uint16_t t; uint8_t kind, used; } pent_t;
static pent_t g_pt[PROF_N];
static void pt_add(int t, int kind, uint64_t k, uint64_t k2)
{
    uint64_t hv = (k ^ (k2 * 31) ^ ((uint64_t)t << 40) ^ ((uint64_t)kind << 56)) * 0x9E3779B97F4A7C15ull;
    uint32_t h = (uint32_t)(hv >> 40) & (PROF_N - 1);
    for (int probe = 0; probe < 64; probe++, h = (h + 1) & (PROF_N - 1)) {
        pent_t *e = &g_pt[h];
        if (!e->used) { e->used = 1; e->k = k; e->k2 = k2; e->t = (uint16_t)t; e->kind = (uint8_t)kind; e->n = 1; return; }
        if (e->k == k && e->k2 == k2 && e->t == t && e->kind == kind) { e->n++; return; }
    }
}
/* top `want` entries of one thread and kind (optionally only those with k == match) */
static int pt_top(int t, int kind, int want, const uint64_t *match, pent_t **out)
{
    int n = 0;
    for (uint32_t h = 0; h < PROF_N; h++) {
        pent_t *e = &g_pt[h];
        if (!e->used || e->t != t || e->kind != kind || (match && e->k != *match)) continue;
        if (n < want) out[n++] = e; else if (e->n > out[want - 1]->n) out[want - 1] = e; else continue;
        int k = n - 1;
        while (k > 0 && out[k - 1]->n < out[k]->n) { pent_t *x = out[k - 1]; out[k - 1] = out[k]; out[k] = x; k--; }
    }
    return n;
}
static void prof_native_name(uint64_t a, char *buf, size_t sz)
{
    Dl_info di;
    if (dladdr((void *)(uintptr_t)a, &di) && di.dli_fname) {
        const char *b = strrchr(di.dli_fname, '/');
        snprintf(buf, sz, "%s+%#llx %s", b ? b + 1 : di.dli_fname, (unsigned long long)(a - (uintptr_t)di.dli_fbase),
                 di.dli_sname ? di.dli_sname : "");
    } else snprintf(buf, sz, "jit/anon %#llx", (unsigned long long)a);
}
/* utime + stime of a host thread, in clock ticks; -1 if it is gone */
static long long task_cpu(int ktid, char *comm, size_t csz)
{
    char p[64], b[512];
    snprintf(p, sizeof p, "/proc/self/task/%d/stat", ktid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    char *l = strchr(b, '('), *r = strrchr(b, ')');
    if (!l || !r) return -1;
    if (comm) { size_t cl = (size_t)(r - l - 1); if (cl >= csz) cl = csz - 1; memcpy(comm, l + 1, cl); comm[cl] = 0; }
    unsigned long long ut = 0, st = 0;
    /* after ") ": state(3) ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime(14) stime(15) */
    if (sscanf(r + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) return -1;
    return (long long)(ut + st);
}

/* ---- hot thread placement (on by default, W64_PIN=0 turns it off) ----
 * Android's scheduler kept the game's busiest threads (render, game) on the mid cores, at times on
 * a little core, while the prime core ran other work. Once a second this thread measures every
 * thread of the process and pins the busiest: a thread at >= 50% of a core gets the fastest cores,
 * the next two at >= 40% the second-fastest cluster, and while the fastest cores are held every
 * other thread of the process may use any core but those. A holder keeps them until it drops
 * below 35% or another thread is 10 points busier for 3 seconds in a row.
 * Another process can be busy on the fastest cores too (seen: a spinning system service); then a
 * holder waits for its core instead of running, which costs more than the faster core gains. When
 * a holder spends over 10% of two passes in a row runnable but waiting, the holders move to the
 * mid cores and the rest of the process may use every core again, for 30 s, doubling up to 8 min
 * while the contention lasts.
 * Android resets affinity when it moves the app between cpusets (background and back), so the
 * masks are checked and reapplied each pass. On Android the property debug.ahport.pin (0 or 1)
 * switches placement at run time, for A/B tests in one scene. */
#include <dirent.h>
#include <sched.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#define PIN_MAX 512
enum { PIN_ALL, PIN_FAST, PIN_MID, PIN_REST, PIN_BG };
/* Background helper threads (named w64-bg-*, e.g. the JIT precompiler) are busy by design: they must
 * never win the fast or mid cores from the game, so they get the slowest cluster only. */
/* background work that nothing waits for: the JIT precompiler, DXVK 2's low-priority compiler
 * workers (optimized pipelines that replace already working linked ones) */
static int pin_is_bg(const char *comm) { return strncmp(comm, "w64-bg", 6) == 0 || strcmp(comm, "dxvk-shader-l") == 0; }
static long cpu_max_khz(int cpu)
{
    char p[96];
    long f = 0;
    snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    FILE *fp = fopen(p, "r");
    if (fp) { if (fscanf(fp, "%ld", &f) != 1) f = 0; fclose(fp); }
    return f;
}
/* time a host thread spent runnable but waiting for a cpu, in ns; -1 if unknown */
static long long task_wait_ns(int ktid)
{
    char p[64];
    unsigned long long run = 0, wait = 0;
    snprintf(p, sizeof p, "/proc/self/task/%d/schedstat", ktid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int ok = fscanf(f, "%llu %llu", &run, &wait) == 2;
    fclose(f);
    return ok ? (long long)wait : -1;
}
static void cpuset_str(const cpu_set_t *s, int ncpu, char *b, size_t n)
{
    size_t o = 0;
    b[0] = 0;
    for (int i = 0; i < ncpu && o + 8 < n; i++) {
        if (!CPU_ISSET(i, s)) continue;
        int j = i;
        while (j + 1 < ncpu && CPU_ISSET(j + 1, s)) j++;
        o += (size_t)snprintf(b + o, n - o, o ? ",%d" : "%d", i);
        if (j > i) o += (size_t)snprintf(b + o, n - o, "-%d", j);
        i = j;
    }
}
/* run-time switch: 1 on, 0 off, -1 not set */
static int pin_prop(void)
{
#ifdef __ANDROID__
    char v[PROP_VALUE_MAX] = "";
    if (__system_property_get(GAME_PROP_PREFIX ".pin", v) > 0) return v[0] != '0';
#endif
    return -1;
}
static void *placer(void *arg)
{
    (void)arg;
    int ncpu = (int)sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;
    if (ncpu < 2) return NULL;
    static long fr[CPU_SETSIZE];
    long f1 = 0, f2 = 0;
    for (int i = 0; i < ncpu; i++) { fr[i] = cpu_max_khz(i); if (fr[i] > f1) f1 = fr[i]; }
    for (int i = 0; i < ncpu; i++) if (fr[i] < f1 && fr[i] > f2) f2 = fr[i];
    cpu_set_t set[5];
    for (int k = 0; k < 5; k++) CPU_ZERO(&set[k]);
    for (int i = 0; i < ncpu; i++) {
        CPU_SET(i, &set[PIN_ALL]);
        CPU_SET(i, fr[i] == f1 ? &set[PIN_FAST] : &set[PIN_REST]);
        if (fr[i] == f2) CPU_SET(i, &set[PIN_MID]);
        if (fr[i] < f2) CPU_SET(i, &set[PIN_BG]);
    }
    if (!CPU_COUNT(&set[PIN_BG])) set[PIN_BG] = set[PIN_REST];
    int nfast = CPU_COUNT(&set[PIN_FAST]);
    if (!f1 || !f2 || nfast * 2 > ncpu) {
        w64_log("[pin] no separate fast cores (%d cpus, top %ld kHz): thread placement off", ncpu, f1);
        return NULL;
    }
    char sf[64], sm[64], sr[64];
    cpuset_str(&set[PIN_FAST], ncpu, sf, sizeof sf);
    cpuset_str(&set[PIN_MID], ncpu, sm, sizeof sm);
    cpuset_str(&set[PIN_REST], ncpu, sr, sizeof sr);
    w64_log("[pin] thread placement on: fast cpus %s (%ld MHz), mid %s (%ld MHz), others use %s",
            sf, f1 / 1000, sm, f2 / 1000, sr);

    static struct { int tid, cls, pinned, seen; long long prev, pwait; double use; char comm[20]; } th[PIN_MAX];
    int nth = 0, hold[CPU_SETSIZE], nhold = 0, chal = 0, chal_n = 0, waited = 0, calm = 0, enabled = 1;
    uint64_t fast_off_until = 0, backoff = 30;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    uint64_t last = w64_now_ns();
    for (;;) {
        sleep(1);
        uint64_t now = w64_now_ns();
        double secs = (double)(now - last) / 1e9;
        last = now;
        if (secs <= 0) continue;
        int pp = pin_prop();
        if (pp >= 0 && pp != enabled) {
            enabled = pp;
            w64_log("[pin] placement %s (" GAME_PROP_PREFIX ".pin)", enabled ? "on" : "off");
        }

        /* measure */
        for (int i = 0; i < nth; i++) th[i].seen = 0;
        DIR *d = opendir("/proc/self/task");
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            int tid = atoi(e->d_name);
            if (tid <= 0) continue;
            char comm[20];
            long long c = task_cpu(tid, comm, sizeof comm);
            if (c < 0) continue;
            int k = -1;
            for (int i = 0; i < nth && k < 0; i++) if (th[i].tid == tid) k = i;
            if (k < 0) {
                if (nth >= PIN_MAX) continue;
                k = nth++;
                memset(&th[k], 0, sizeof th[k]);
                th[k].tid = tid; th[k].prev = c; th[k].pwait = -1;
            } else {
                th[k].use = 100.0 * (double)(c - th[k].prev) / (double)hz / secs;
                th[k].prev = c;
            }
            memcpy(th[k].comm, comm, sizeof comm);
            th[k].seen = 1;
        }
        closedir(d);
        int w = 0;
        for (int i = 0; i < nth; i++) if (th[i].seen) th[w++] = th[i];
        nth = w;
#define PIN_FIND(t) ({ int _k = -1; for (int _i = 0; _i < nth && _k < 0; _i++) if (th[_i].tid == (t)) _k = _i; _k; })

        /* choose the holders of the fast cores */
        int nh = 0;
        for (int h = 0; h < nhold; h++) {
            int k = PIN_FIND(hold[h]);
            if (k >= 0 && th[k].use >= 35.0) hold[nh++] = hold[h];
            else w64_log("[pin] tid %d '%s' leaves the fast cores (%.0f%%)", hold[h], k >= 0 ? th[k].comm : "gone", k >= 0 ? th[k].use : 0.0);
        }
        nhold = nh;
        for (;;) {
            int best = -1;
            for (int i = 0; i < nth; i++) {
                int held = 0;
                for (int h = 0; h < nhold && !held; h++) held = hold[h] == th[i].tid;
                if (pin_is_bg(th[i].comm)) continue;
                if (!held && (best < 0 || th[i].use > th[best].use)) best = i;
            }
            if (best < 0 || th[best].use < 50.0) { chal_n = 0; break; }
            if (nhold < nfast) {
                hold[nhold++] = th[best].tid;
                th[best].pwait = -1;
                w64_log("[pin] tid %d '%s' gets the fast cores (%.0f%%)", th[best].tid, th[best].comm, th[best].use);
                continue;
            }
            int weak = 0;
            for (int h = 1; h < nhold; h++) if (th[PIN_FIND(hold[h])].use < th[PIN_FIND(hold[weak])].use) weak = h;
            int kw = PIN_FIND(hold[weak]);
            if (th[best].use > th[kw].use + 10.0) {
                if (chal == th[best].tid) chal_n++; else { chal = th[best].tid; chal_n = 1; }
                if (chal_n >= 3) {
                    w64_log("[pin] tid %d '%s' (%.0f%%) takes the fast cores from tid %d (%.0f%%)", th[best].tid, th[best].comm,
                            th[best].use, th[kw].tid, th[kw].use);
                    hold[weak] = th[best].tid;
                    th[best].pwait = -1;
                    chal_n = 0;
                }
            } else chal_n = 0;
            break;
        }

        /* is another process busy on the fast cores? (holders runnable but not running) */
        int fast_on = enabled && now >= fast_off_until;
        if (fast_on && nhold) {
            double worst = 0;
            for (int h = 0; h < nhold; h++) {
                int k = PIN_FIND(hold[h]);
                long long wt = task_wait_ns(hold[h]);
                if (th[k].cls == PIN_FAST && th[k].pwait >= 0 && wt >= 0) {
                    double f = (double)(wt - th[k].pwait) / (secs * 1e9);
                    if (f > worst) worst = f;
                }
                th[k].pwait = wt;
            }
            waited = worst > 0.10 ? waited + 1 : 0;
            if (waited >= 2) {
                w64_log("[pin] fast cores contested (holder waited %.0f%% of the last second): mid cores for %llu s",
                        100.0 * worst, (unsigned long long)backoff);
                fast_off_until = now + backoff * 1000000000ull;
                if (backoff < 480) backoff *= 2;
                waited = 0;
                calm = 0;
                fast_on = 0;
            } else if (worst < 0.03 && backoff > 30 && waited == 0) {
                if (++calm >= 120) { backoff = 30; calm = 0; }     /* two quiet minutes on the fast cores */
            }
        }
        if (!fast_on) for (int h = 0; h < nhold; h++) { int k = PIN_FIND(hold[h]); if (k >= 0) th[k].pwait = -1; }

        /* classes: holders fast, the next two busy threads mid, the rest anything but the fast cores;
         * with the fast cores off: holders and the next two mid, the rest anything */
        int m[2] = { -1, -1 };
        for (int i = 0; i < nth; i++) {
            int held = 0;
            for (int h = 0; h < nhold && !held; h++) held = hold[h] == th[i].tid;
            if (!enabled) { th[i].cls = PIN_ALL; continue; }
            if (pin_is_bg(th[i].comm)) { th[i].cls = PIN_BG; continue; }
            th[i].cls = held ? (fast_on ? PIN_FAST : PIN_MID) : (nhold && fast_on) ? PIN_REST : PIN_ALL;
            if (held || th[i].use < 40.0) continue;
            if (m[0] < 0 || th[i].use > th[m[0]].use) { m[1] = m[0]; m[0] = i; }
            else if (m[1] < 0 || th[i].use > th[m[1]].use) m[1] = i;
        }
        for (int j = 0; j < 2; j++) if (m[j] >= 0) th[m[j]].cls = PIN_MID;
        for (int i = 0; i < nth; i++) {
            int cls = th[i].cls;
            if (cls == PIN_ALL && !th[i].pinned) continue;      /* never touched: leave it to the scheduler */
            cpu_set_t cur;
            CPU_ZERO(&cur);
            if (sched_getaffinity(th[i].tid, sizeof cur, &cur) == 0 && CPU_EQUAL(&cur, &set[cls])) continue;
            if (sched_setaffinity(th[i].tid, sizeof set[cls], &set[cls]) == 0) th[i].pinned = cls != PIN_ALL;
        }
#undef PIN_FIND
    }
    return NULL;
}

static void *profiler(void *arg)
{
    (void)arg;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = prof_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(PROF_SIG, &sa, NULL);
    prof_snapshot();
    static uint8_t pend[256];
    static uint32_t nsamp[256], nstk[256], nimp[256];
    static int cpu_tid[256];
    static long long cpu_prev[256];
    static uintptr_t stk[256][PROF_DEPTH];
    static uint32_t stkn[256];
    static int stkt[256];
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    uint64_t last = w64_now_ns(), last_snap = last, rounds = 0;
    uint32_t seq = 0;
    w64_log("[prof] sampling profiler on: per-thread guest stacks every 1 ms, report every 20 s");
    for (;;) {
        usleep(1000);
        seq++;
        rounds++;
        int nst = 0;
        pthread_mutex_lock(&g_slot_mu);
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            psamp_t *s = &g_psamp[i];
            if (pend[i] && __atomic_load_n(&s->done, __ATOMIC_ACQUIRE) == s->req && t->c) {
                uint32_t n = s->n < PROF_DEPTH ? s->n : PROF_DEPTH;
                memcpy(stk[nst], s->pc, n * sizeof(uintptr_t));
                stkn[nst] = n; stkt[nst] = i; nst++;
            }
            pend[i] = 0;
            if (!t->c) continue;
            nsamp[i]++;
            int64_t sl = t->slot;
            if (sl >= 0) { pt_add(i, PT_IMP, HLE_SENTINEL(sl), 0); nimp[i]++; continue; }
            if (!w64_jit_code_snapshot) {             /* no JIT: recompiled code keeps c->rip */
                uint64_t rip = t->c->rip;
                if (rip) pt_add(i, PT_SELF, func_of(rip), 0);
                continue;
            }
            if (!t->ktid) continue;
            s->req = seq;
            pend[i] = 1;
            syscall(SYS_tgkill, (int)getpid(), t->ktid, PROF_SIG);
        }
        pthread_mutex_unlock(&g_slot_mu);

        for (int j = 0; j < nst; j++) {
            int i = stkt[j];
            uint64_t keys[PROF_DEPTH];
            uint8_t kinds[PROF_DEPTH];
            int nk = 0;
            for (uint32_t f = 0; f < stkn[j]; f++) {
                uint64_t k;
                int kd = prof_resolve(stk[j][f], &k);
                if (kd == PK_NONE) continue;
                if (nk && keys[nk - 1] == k && kinds[nk - 1] == kd) continue;
                keys[nk] = k; kinds[nk] = (uint8_t)kd; nk++;
            }
            if (!nk) continue;
            nstk[i]++;
            if (kinds[0] == PK_NATIVE) pt_add(i, PT_NAT, keys[0], 0);
            int first = -1, second = -1;
            for (int f = 0; f < nk; f++) {
                if (kinds[f] != PK_GUEST) continue;
                if (first < 0) first = f;
                else if (second < 0 && keys[f] != keys[first]) second = f;
                int dup = 0;
                for (int g = 0; g < f && !dup; g++) dup = kinds[g] == PK_GUEST && keys[g] == keys[f];
                if (!dup) pt_add(i, PT_INCL, keys[f], 0);
            }
            if (first >= 0) {
                pt_add(i, PT_SELF, keys[first], 0);
                pt_add(i, PT_FROM, keys[first], second >= 0 ? keys[second] : 0);
            } else pt_add(i, PT_SELF, 0, 0);          /* only native frames (runtime, host libraries) */
        }

        uint64_t now = w64_now_ns();
        if (now - last_snap > 2000000000ull) { prof_snapshot(); last_snap = now; }
        if (now - last < 20000000000ull) continue;
        double secs = (double)(now - last) / 1e9;
        last = now;

        /* the four threads that used the most CPU in this window */
        int top[4] = { -1, -1, -1, -1 };
        double topc[4] = { 0 };
        char comms[256][20];
        double cpu[256];
        pthread_mutex_lock(&g_slot_mu);
        int nthr = g_nthreads;
        int ktids[256];
        for (int i = 0; i < nthr; i++) ktids[i] = g_threads[i].c ? g_threads[i].ktid : 0;
        pthread_mutex_unlock(&g_slot_mu);
        for (int i = 0; i < nthr; i++) {
            cpu[i] = 0; comms[i][0] = 0;
            if (!ktids[i]) continue;
            long long c = task_cpu(ktids[i], comms[i], sizeof comms[i]);
            if (c < 0) continue;
            if (cpu_tid[i] == ktids[i]) cpu[i] = 100.0 * (double)(c - cpu_prev[i]) / (double)hz / secs;
            else cpu[i] = nsamp[i] ? 100.0 * (double)(nsamp[i] - nimp[i]) / (double)rounds : 0;   /* new thread */
            cpu_tid[i] = ktids[i]; cpu_prev[i] = c;
            for (int k = 0; k < 4; k++)
                if (top[k] < 0 || cpu[i] > topc[k]) {
                    memmove(&top[k + 1], &top[k], (3 - k) * sizeof top[0]); memmove(&topc[k + 1], &topc[k], (3 - k) * sizeof topc[0]);
                    top[k] = i; topc[k] = cpu[i]; break;
                }
        }
        double cpusum = 0;
        for (int i = 0; i < nthr; i++) cpusum += cpu[i];
        w64_log("[prof] ---- %.0f s, %llu rounds, %d guest threads, %.0f%% CPU in guest threads ----", secs,
                (unsigned long long)rounds, g_live_threads, cpusum);
        for (int k = 0; k < 4; k++) {
            int i = top[k];
            if (i < 0) continue;
            double ns = nsamp[i] ? (double)nsamp[i] : 1;
            w64_log("[prof] T%d tid=%d '%s' cpu=%.0f%% samples=%u in-import=%.0f%% stacks=%u", i, ktids[i], comms[i], cpu[i],
                    nsamp[i], 100.0 * nimp[i] / ns, nstk[i]);
            pent_t *o[16];
            int n = pt_top(i, PT_SELF, 16, NULL, o);
            for (int m = 0; m < n; m++)
                w64_log("[prof]   self %5.1f%% %#llx%s", 100.0 * o[m]->n / ns, (unsigned long long)o[m]->k, o[m]->k ? "" : " (native frames only)");
            pent_t *hot[3] = { 0 };
            int nh = n < 3 ? n : 3;
            for (int m = 0; m < nh; m++) hot[m] = o[m];
            n = pt_top(i, PT_INCL, 16, NULL, o);
            for (int m = 0; m < n; m++)
                w64_log("[prof]   incl %5.1f%% %#llx", 100.0 * o[m]->n / ns, (unsigned long long)o[m]->k);
            for (int m = 0; m < nh; m++) {
                pent_t *c[4];
                uint64_t key = hot[m]->k;
                if (!key) continue;
                int nc = pt_top(i, PT_FROM, 4, &key, c);
                for (int q = 0; q < nc; q++)
                    w64_log("[prof]   from %#llx <- %#llx %5.1f%%", (unsigned long long)key, (unsigned long long)c[q]->k2,
                            100.0 * c[q]->n / ns);
            }
            n = pt_top(i, PT_NAT, 8, NULL, o);
            for (int m = 0; m < n; m++) {
                char nm[160];
                prof_native_name(o[m]->k, nm, sizeof nm);
                w64_log("[prof]   nat  %5.1f%% %s", 100.0 * o[m]->n / ns, nm);
            }
            n = pt_top(i, PT_IMP, 6, NULL, o);
            for (int m = 0; m < n; m++) {
                uint64_t va = o[m]->k;
                const char *nm = va >= HLE_SENTINEL(0) && va < HLE_SENTINEL(W64_SENT_SLOTS) ? g_slots[(va - HLE_SENTINEL(0)) / HLE_STRIDE].name : NULL;
                w64_log("[prof]   imp  %5.1f%% %s", 100.0 * o[m]->n / ns, nm ? nm : "?");
            }
        }
        memset(g_pt, 0, sizeof g_pt);
        memset(nsamp, 0, sizeof nsamp); memset(nstk, 0, sizeof nstk); memset(nimp, 0, sizeof nimp);
        rounds = 0;
    }
    return NULL;
}

int w64_run_entry(void)
{
    if (getenv("W64_PROF")) { pthread_t th; pthread_create(&th, NULL, profiler, NULL); }
    const char *pin = getenv("W64_PIN");
    if (!pin || strcmp(pin, "0")) { pthread_t th; pthread_create(&th, NULL, placer, NULL); }
    if (getenv("W64_WATCH")) { pthread_t th; pthread_create(&th, NULL, watchdog, (void *)(intptr_t)atoi(getenv("W64_WATCH"))); }
    CPU *c = calloc(1, sizeof(CPU));
    w64_thread_attach(c);
    if (w64_module_attach(&g_mods[0])) w64_fatal(c, "module initialisation failed");
    w64_log("[run] entry %#llx", (unsigned long long)w64_entry);
    uint64_t r = w64_call(c, w64_entry, 0);
    w64_log("[run] entry returned %#llx", (unsigned long long)r);
    return (int)r;
}
