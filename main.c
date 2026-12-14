// blur_screen.prx - GoldHEN plugin (v5, staged + self-protecting)
// Hold L1 + L2 + R1 + R2 together => whole screen turns into a very strong blur.
// Release any of the four buttons => picture is back on the next frame.
//
// v5 is ONE file that tests itself gradually. Every time a game is launched it enables
// one more "stage" than the last launch, and writes what worked / what failed to
//     /data/GoldHEN/blur_screen_results.log   (short, human readable)
//     /data/GoldHEN/blur_screen.log           (detailed)
// Stages:  0 file I/O + state   1 crash handler + pointer checker   2 find functions
//          3 pad hooks          4 video hooks (watch only)          5 blur on the combo
// A stage that crashes or never gets confirmed is marked FAIL and the plugin falls back
// to the last stage that worked, so the game keeps running.

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <Common.h>
#include <GoldHEN.h>
#include <orbis/libkernel.h>
#if defined(__has_include)
#if __has_include(<Syscall.h>)
#include <Syscall.h>
#endif
#endif
#include "plugin_common.h"

attr_public const char *g_pluginName = "blur_screen";
attr_public const char *g_pluginDesc = "Hold L1+L2+R1+R2 to blur the whole screen";
attr_public const char *g_pluginAuth = "user";
attr_public uint32_t g_pluginVersion = 0x00000500; // 5.00

int32_t attr_public plugin_load(int32_t argc, const char *argv[]);

// ------------------------------------------------------------------ settings
// Blur block = BLOCK_TX x BLOCK_TY micro tiles (8x8 px each) = 128 x 64 px blocks, so
// almost no detail is left. DARKEN: 256 = no darkening, lower = darker.
#define BLOCK_TX 16
#define BLOCK_TY 8
#define DARKEN   200

#ifndef DIR_MAIN
#define DIR_MAIN "/data/GoldHEN/"
#endif
#ifndef DIR_ALT
#define DIR_ALT "/data/"
#endif
#ifndef CONFIRM_SECS
#define CONFIRM_SECS 10          // survive this long => stage counts as PASS
#endif
#ifndef HEARTBEATS
#define HEARTBEATS 90            // one heartbeat every 2 s (~3 minutes)
#endif
#ifndef TICK_US
#define TICK_US 2000000
#endif
#define SLOW_US   120000         // a blurred frame slower than this counts as "too slow"
#define SLOW_MAX  5              // this many slow frames in a row => blur feature disables itself

#define BTN_L2 0x00000100u
#define BTN_R2 0x00000200u
#define BTN_L1 0x00000400u
#define BTN_R1 0x00000800u
#define COMBO  (BTN_L1 | BTN_L2 | BTN_R1 | BTN_R2)

#define NSTAGES 6
static const char *STAGE_NAME[NSTAGES] = {
    "file I/O + state file", "crash handler + pointer checker", "find system functions",
    "pad polling (no hooks)", "video hooks (watch only)", "blur on L1+L2+R1+R2"
};

typedef struct {
    int32_t pixelFormat;
    int32_t tilingMode;   // 0 = tiled (8x8 micro tiles), 1 = linear
    int32_t aspectRatio;
    uint32_t width, height, pixelPitch;
    uint64_t reserved[2];
} VoBufAttr;

#define MAX_BUFS 16

// The SDK's HOOK() macro takes the address from a variable with the function's name.
static uint64_t sceVideoOutRegisterBuffers = 0;
static uint64_t sceVideoOutSubmitFlip = 0;
static uint64_t scePadReadState = 0;
static uint64_t scePadRead = 0;
HOOK_INIT(sceVideoOutRegisterBuffers);
HOOK_INIT(sceVideoOutSubmitFlip);

// Normal kernel imports (asm labels avoid clashing with SDK header prototypes).
extern int      my_open(const char *path, int flags, int mode) __asm__("sceKernelOpen");
extern long     my_write(int fd, const void *buf, size_t n) __asm__("sceKernelWrite");
extern long     my_read(int fd, void *buf, size_t n) __asm__("sceKernelRead");
extern int      my_close(int fd) __asm__("sceKernelClose");
extern uint64_t my_proc_time(void) __asm__("sceKernelGetProcessTime");
extern int      my_usleep(unsigned int us) __asm__("sceKernelUsleep");
extern int      my_pthread_create(void *thread, const void *attr, void *(*entry)(void *),
                                  void *arg, const char *name) __asm__("scePthreadCreate");

// ------------------------------------------------------------------ global state
static volatile int g_runStage = 0;     // stage whose code is running (used by the crash handler)
static volatile int g_where = 0;        // 0 = not in our code, else a WHERE_* value
static volatile int g_confirmed = 0;    // current attempt already confirmed?
static volatile int g_inCrash = 0;
static const char *WHERE_NAME[] = { "outside plugin", "pad hook", "register hook", "flip hook",
                                    "blur", "worker thread", "plugin_load" };

static char g_res[NSTAGES + 1] = "PPPPP-";   // stages 0-4 already verified on the user's PS4   // per stage: P pass, F fail, - not tested
static int  g_att = -1, g_unc = 0, g_launch = 0, g_target = 0, g_cap = 5;

static char g_pLog[160], g_pRes[160], g_pState[160], g_pCrash[160], g_pCfg[160];
static volatile int g_lock = 0;

// feature switches (graceful degradation): each can go off on its own
static volatile int g_padOn = 0, g_vidOn = 0, g_blurAllowed = 0, g_blurOk = 1;
static volatile int g_combo = 0, g_comboEver = 0;
static int g_hookedReg = 0, g_hookedFlip = 0;

static volatile int c_padState = 0, c_padBad = 0, c_flip = 0, c_reg = 0, c_regBad = 0;
static volatile int c_blurred = 0, c_slow = 0, c_slowRun = 0, c_bufBad = 0;
static volatile uint64_t c_maxBlurUs = 0;
static int g_lastH = 0;

// ------------------------------------------------------------------ tiny string builder
// (own code, no snprintf: the crash handler must not depend on libc state)
typedef struct { char b[600]; size_t n; } Buf;
static void B_s(Buf *o, const char *s) { while (*s && o->n + 1 < sizeof(o->b)) o->b[o->n++] = *s++; o->b[o->n] = 0; }
static void B_h(Buf *o, uint64_t v)
{
    char t[20]; int n = 0;
    do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    B_s(o, "0x");
    while (n && o->n + 1 < sizeof(o->b)) o->b[o->n++] = t[--n];
    o->b[o->n] = 0;
}
static void B_d(Buf *o, int64_t v)
{
    char t[24]; int n = 0; uint64_t u;
    if (v < 0) { B_s(o, "-"); u = (uint64_t)(-v); } else u = (uint64_t)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (n && o->n + 1 < sizeof(o->b)) o->b[o->n++] = t[--n];
    o->b[o->n] = 0;
}

// ------------------------------------------------------------------ files
static int file_append(const char *path, const char *s, size_t n)
{
    int fd = my_open(path, 0x209, 0x1FF);          // O_WRONLY|O_CREAT|O_APPEND
    if (fd < 0) return -1;
    my_write(fd, s, n); my_close(fd);
    return 0;
}
static int file_replace(const char *path, const char *s, size_t n)
{
    int fd = my_open(path, 0x601, 0x1FF);          // O_WRONLY|O_CREAT|O_TRUNC
    if (fd < 0) return -1;
    my_write(fd, s, n); my_close(fd);
    return 0;
}
static int file_read(const char *path, char *buf, size_t cap)
{
    int fd = my_open(path, 0, 0);
    if (fd < 0) return -1;
    long r = my_read(fd, buf, cap - 1);
    my_close(fd);
    if (r < 0) r = 0;
    buf[r] = 0;
    return (int)r;
}

static void blog_raw(const char *s)
{
    if (!g_pLog[0]) return;
    while (__sync_lock_test_and_set(&g_lock, 1)) { }
    char line[420];
    int n = snprintf(line, sizeof(line), "[%llu us] %s\n", (unsigned long long)my_proc_time(), s);
    if (n > 0) { if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1; file_append(g_pLog, line, (size_t)n); }
    __sync_lock_release(&g_lock);
}
#define BLOG(...) do { char _b[300]; snprintf(_b, sizeof(_b), __VA_ARGS__); blog_raw(_b); } while (0)

// RLOG: line goes to the short results log AND to the detailed log.
static void rlog_raw(const char *s)
{
    blog_raw(s);
    if (!g_pRes[0]) return;
    while (__sync_lock_test_and_set(&g_lock, 1)) { }
    char line[420];
    int n = snprintf(line, sizeof(line), "%s\n", s);
    if (n > 0) { if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1; file_append(g_pRes, line, (size_t)n); }
    __sync_lock_release(&g_lock);
}
#define RLOG(...) do { char _b[300]; snprintf(_b, sizeof(_b), __VA_ARGS__); rlog_raw(_b); } while (0)

static void note(const char *m)
{
    char b[170];
    snprintf(b, sizeof(b), "blur_screen: %s", m);
    BLOG("NOTIFY: %s", m);
    NotifyStatic(TEX_ICON_SYSTEM, b);
}

static int init_paths(void)
{
    const char *dirs[2] = { DIR_MAIN, DIR_ALT };
    for (int i = 0; i < 2; i++) {
        char st[160];
        snprintf(st, sizeof(st), "%sblur_screen.state", dirs[i]);
        int fd = my_open(st, 0x209, 0x1FF);
        if (fd < 0) continue;
        my_close(fd);
        snprintf(g_pState, sizeof(g_pState), "%s", st);
        snprintf(g_pLog,   sizeof(g_pLog),   "%sblur_screen.log", dirs[i]);
        snprintf(g_pRes,   sizeof(g_pRes),   "%sblur_screen_results.log", dirs[i]);
        snprintf(g_pCrash, sizeof(g_pCrash), "%sblur_screen.crash", dirs[i]);
        snprintf(g_pCfg,   sizeof(g_pCfg),   "%sblur_screen.cfg", dirs[i]);
        return 1;
    }
    return 0;
}

// ------------------------------------------------------------------ state file
static int tok_int(const char *b, const char *key, int def)
{
    const char *p = strstr(b, key);
    if (!p) return def;
    p += strlen(key);
    int neg = 0, v = 0;
    if (*p == '-') { neg = 1; p++; }
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    return neg ? -v : v;
}
static void save_state(void)
{
    char s[96];
    int n = snprintf(s, sizeof(s), "BLUR6 pv=3 res=%s att=%d unc=%d launch=%d\n", g_res, g_att, g_unc, g_launch);
    file_replace(g_pState, s, (size_t)n);
}
static void load_state(void)
{
    char b[200];
    if (file_read(g_pState, b, sizeof(b)) <= 0 || strncmp(b, "BLUR6", 5) != 0) return;
    const char *p = strstr(b, "res=");
    if (p) {
        int ok = 1;
        for (int i = 0; i < NSTAGES; i++) if (p[4 + i] != 'P' && p[4 + i] != 'F' && p[4 + i] != '-') ok = 0;
        if (ok) for (int i = 0; i < NSTAGES; i++) g_res[i] = p[4 + i];
    }
    if (!strstr(b, "pv=3")) { for (int i = 0; i < NSTAGES - 1; i++) g_res[i] = 'P'; g_res[NSTAGES - 1] = '-'; }  // 0-4 verified, test the blur directly
    g_att = tok_int(b, "att=", -1);
    g_unc = tok_int(b, "unc=", 0);
    g_launch = tok_int(b, "launch=", 0);
    if (g_att < -1 || g_att >= NSTAGES) g_att = -1;
}

// first untested stage; a FAILed stage means "run the stage before it"
static int choose_target(void)
{
    int first = -1;
    for (int i = 0; i < NSTAGES; i++) if (g_res[i] != 'P') { first = i; break; }
    int t;
    if (first < 0) t = NSTAGES - 1;
    else if (g_res[first] == 'F') t = first > 0 ? first - 1 : 0;
    else t = first;
    if (t > g_cap) t = g_cap;
    return t;
}
static void report_table(const char *title)
{
    RLOG("%s", title);
    for (int i = 0; i < NSTAGES; i++)
        RLOG("   stage %d  %-32s : %s", i, STAGE_NAME[i],
             g_res[i] == 'P' ? "PASS" : g_res[i] == 'F' ? "FAIL" : "not tested yet");
}

// ------------------------------------------------------------------ safe pointer validation
typedef int (*vq_fn)(const void *addr, int flags, void *info, size_t infoSize);
static vq_fn g_vq = 0;
static size_t g_vqSize = 0;
static int g_vqOk = 0;
typedef struct { uint64_t s, e; int pr; } Region;

#define P_R 1
#define P_W 2
#define P_X 4

static int addr_basic(uint64_t a, uint64_t n)
{
    if (a < 0x10000ULL) return 0;                        // null page and friends
    if (a >= 0x800000000000ULL) return 0;                // not a canonical user address
    if (n > 0x100000000ULL) return 0;                    // absurd size
    if (a + n < a || a + n > 0x800000000000ULL) return 0;
    return 1;
}
static int vq_query(uint64_t a, uint64_t *s, uint64_t *e, int *pr)
{
    uint64_t info[24];
    memset(info, 0, sizeof(info));
    if (!g_vq || g_vq((const void *)(uintptr_t)a, 0, info, g_vqSize) != 0) return 0;
    *s = info[0]; *e = info[1];
    *pr = *(int *)((char *)info + 24) & 7;
    return 1;
}
// Is [p, p+n) fully mapped with the permissions in `need`? (page by page, region by region)
static int ptr_mapped(const void *p, uint64_t n, int need)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!addr_basic(a, n)) return 0;
    if (!g_vqOk) return 1;                               // checker not available: basic check only
    if (n == 0) n = 1;
    const uint64_t end = a + n;
    for (int guard = 0; a < end && guard < 64; guard++) {
        uint64_t s, e; int pr;
        if (!vq_query(a, &s, &e, &pr)) return 0;
        if (s > a || e <= a) return 0;
        if ((pr & need) != need) return 0;
        a = e;
    }
    return a >= end;
}
// same, with a one-entry cache so a hook that gets the same buffer every frame stays cheap
static int ptr_ok_cached(Region *c, const void *p, uint64_t n, int need)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!addr_basic(a, n)) return 0;
    if (!g_vqOk) return 1;
    if (c->e && a >= c->s && a + n <= c->e && (c->pr & need) == need) return 1;
    uint64_t s, e; int pr;
    if (vq_query(a, &s, &e, &pr) && s <= a && a + n <= e && (pr & need) == need) { c->s = s; c->e = e; c->pr = pr; return 1; }
    return ptr_mapped(p, n, need);
}

// ------------------------------------------------------------------ blur
static VoBufAttr g_attr;
static int g_attrOk = 0, g_numBufs = 0;
static void *g_bufs[MAX_BUFS];          // only buffers that passed validation are stored here
static uint64_t g_bufSize[MAX_BUFS];
static Region g_bufReg[MAX_BUFS];

static inline uint32_t pack_avg(uint64_t b, uint64_t g, uint64_t r, uint64_t a, uint32_t n)
{
    b = ((b / n) * DARKEN) >> 8;
    g = ((g / n) * DARKEN) >> 8;
    r = ((r / n) * DARKEN) >> 8;
    a = a / n;
    return (uint32_t)(b | (g << 8) | (r << 16) | (a << 24));
}
static inline void accumulate(uint32_t v, uint64_t *b, uint64_t *g, uint64_t *r, uint64_t *a)
{
    *b += v & 0xFF; *g += (v >> 8) & 0xFF; *r += (v >> 16) & 0xFF; *a += v >> 24;
}
static void blur_tiled(uint32_t *px)
{
    const uint32_t tilesX = (g_attr.pixelPitch + 7) / 8;
    const uint32_t tilesY = (g_attr.height + 7) / 8;
    for (uint32_t by = 0; by < tilesY; by += BLOCK_TY) {
        const uint32_t ye = (by + BLOCK_TY < tilesY) ? by + BLOCK_TY : tilesY;
        for (uint32_t bx = 0; bx < tilesX; bx += BLOCK_TX) {
            const uint32_t xe = (bx + BLOCK_TX < tilesX) ? bx + BLOCK_TX : tilesX;
            uint64_t b = 0, g = 0, r = 0, a = 0;
            uint32_t n = 0;
            for (uint32_t ty = by; ty < ye; ty++)
                for (uint32_t tx = bx; tx < xe; tx++) {
                    const uint32_t *t = px + ((size_t)ty * tilesX + tx) * 64;
                    for (int i = 0; i < 64; i += 4) { accumulate(t[i], &b, &g, &r, &a); n++; }
                }
            const uint32_t out = pack_avg(b, g, r, a, n);
            const uint64_t out64 = (uint64_t)out | ((uint64_t)out << 32);
            for (uint32_t ty = by; ty < ye; ty++)
                for (uint32_t tx = bx; tx < xe; tx++) {
                    uint64_t *t = (uint64_t *)(px + ((size_t)ty * tilesX + tx) * 64);
                    for (int i = 0; i < 32; i++) t[i] = out64;
                }
        }
    }
}
static void blur_linear(uint32_t *px)
{
    const uint32_t bw = BLOCK_TX * 8, bh = BLOCK_TY * 8;
    const uint32_t w = g_attr.width, h = g_attr.height, pitch = g_attr.pixelPitch;
    for (uint32_t y = 0; y < h; y += bh) {
        const uint32_t ye = (y + bh < h) ? y + bh : h;
        for (uint32_t x = 0; x < w; x += bw) {
            const uint32_t xe = (x + bw < w) ? x + bw : w;
            uint64_t b = 0, g = 0, r = 0, a = 0;
            uint32_t n = 0;
            for (uint32_t j = y; j < ye; j += 2)
                for (uint32_t i = x; i < xe; i += 4) { accumulate(px[(size_t)j * pitch + i], &b, &g, &r, &a); n++; }
            const uint32_t out = pack_avg(b, g, r, a, n);
            for (uint32_t j = y; j < ye; j++)
                for (uint32_t i = x; i < xe; i++) px[(size_t)j * pitch + i] = out;
        }
    }
}

// Returns a reason string if the buffer description is not something we dare to touch.
static const char *attr_problem(const VoBufAttr *a)
{
    const uint32_t f = (uint32_t)a->pixelFormat;
    if (f != 0x80000000u && f != 0x80002200u) return "pixel format not supported (only 8-bit RGBA formats)";
    if (a->tilingMode != 0 && a->tilingMode != 1) return "unknown tiling mode";
    if (a->width < 320 || a->width > 8192) return "width out of range";
    if (a->height < 200 || a->height > 4320) return "height out of range";
    if (a->pixelPitch < a->width || a->pixelPitch > 16384) return "pitch out of range";
    return 0;
}
static uint64_t attr_bytes(const VoBufAttr *a)
{
    if (a->tilingMode == 0) return (uint64_t)((a->pixelPitch + 7) / 8) * ((a->height + 7) / 8) * 256ULL;
    return (uint64_t)a->pixelPitch * a->height * 4ULL;
}

static void do_blur(int32_t index)
{
    static int reasonLogged = 0;
    if (index < 0 || index >= MAX_BUFS || !g_bufs[index] || !g_attrOk) {
        if (++c_bufBad <= 5) BLOG("blur wanted but no validated buffer for index=%d (numBufs=%d)", (int)index, g_numBufs);
        return;
    }
    // the memory must still be mapped and writable right now
    if (!ptr_ok_cached(&g_bufReg[index], g_bufs[index], g_bufSize[index], P_R | P_W)) {
        BLOG("buffer %d is no longer mapped/writable -> dropped", (int)index);
        g_bufs[index] = 0;
        int any = 0;
        for (int i = 0; i < MAX_BUFS; i++) if (g_bufs[i]) any = 1;
        if (!any) { g_blurOk = 0; RLOG("DEGRADE: blur feature disabled (no usable framebuffer left)"); }
        return;
    }
    g_where = 4;
    const uint64_t t0 = my_proc_time();
    if (g_attr.tilingMode == 0) blur_tiled((uint32_t *)g_bufs[index]);
    else                        blur_linear((uint32_t *)g_bufs[index]);
    const uint64_t dt = my_proc_time() - t0;
    g_where = 3;
    c_blurred++;
    if (dt > c_maxBlurUs) c_maxBlurUs = dt;
    if (c_blurred <= 3) BLOG("blurred frame #%d index=%d took %llu us", c_blurred, (int)index, (unsigned long long)dt);
    if (dt > SLOW_US) {
        c_slow++;
        if (++c_slowRun >= SLOW_MAX) {
            g_blurOk = 0;
            RLOG("DEGRADE: blur feature disabled (%d frames in a row slower than %d ms, last %llu us)",
                 SLOW_MAX, SLOW_US / 1000, (unsigned long long)dt);
        }
    } else c_slowRun = 0;
    (void)reasonLogged;
}

// ------------------------------------------------------------------ hooks
static void update_combo(const uint32_t *buttons)
{
    static uint32_t lastBtn = 0xFFFFFFFFu;
    static int btnLogs = 0;
    const uint32_t v = *buttons;
    if (v != lastBtn && btnLogs < 40) { btnLogs++; BLOG("buttons changed: 0x%08x", (unsigned)v); }
    lastBtn = v;
    const int c = ((v & COMBO) == COMBO);
    if (c != g_combo) { BLOG("combo %s", c ? "PRESSED" : "released"); if (c) g_comboEver = 1; }
    g_combo = c;
}
// Pad: NO hooks (the two pad functions are only 16 bytes apart, hooking them crashed the game).
// Instead our own thread asks the pad library for the button state ~50x per second.
static int find_symbol(const char *plain, uint64_t *out);
typedef int (*padstate_fn)(int32_t handle, void *data);
typedef int (*padgethandle_fn)(int32_t userId, int32_t type, int32_t index);
typedef int (*getuser_fn)(int32_t *userId);
static uint64_t g_padbuf[256];          // 2 KB, far bigger than ScePadData
static int g_padHandle = -1;
static uint64_t g_padGetHandle = 0, g_getInitUser = 0, g_getFgUser = 0;
static int g_discoverTries = 0;

static int pad_try(int h)
{
    memset(g_padbuf, 0, sizeof(g_padbuf));
    return ((padstate_fn)(uintptr_t)scePadReadState)(h, g_padbuf);
}
// Find which handle the game's controller has. Logs what each attempt returned.
static void pad_discover(void)
{
    const int n = ++g_discoverTries;
    const int verbose = (n <= 3);
    if (n == 1) {
        find_symbol("scePadGetHandle", &g_padGetHandle);
        find_symbol("sceUserServiceGetInitialUser", &g_getInitUser);
        find_symbol("sceUserServiceGetForegroundUser", &g_getFgUser);
        BLOG("pad: scePadGetHandle=0x%lx GetInitialUser=0x%lx GetForegroundUser=0x%lx", (unsigned long)g_padGetHandle,
             (unsigned long)g_getInitUser, (unsigned long)g_getFgUser);
    }
    int32_t users[2] = { -1, -1 }; int nu = 0;
    if (g_getFgUser) { int32_t u = -1; const int rc = ((getuser_fn)(uintptr_t)g_getFgUser)(&u); if (verbose) BLOG("pad: GetForegroundUser rc=0x%x user=%d", (unsigned)rc, (int)u); if (rc == 0 && u != -1) users[nu++] = u; }
    if (g_getInitUser) { int32_t u = -1; const int rc = ((getuser_fn)(uintptr_t)g_getInitUser)(&u); if (verbose) BLOG("pad: GetInitialUser rc=0x%x user=%d", (unsigned)rc, (int)u); if (rc == 0 && u != -1 && (nu == 0 || users[0] != u)) users[nu++] = u; }
    if (g_padGetHandle) {
        for (int i = 0; i < nu; i++) {
            const int h = ((padgethandle_fn)(uintptr_t)g_padGetHandle)(users[i], 0, 0);
            const int rc = (h >= 0 && h < 4096) ? pad_try(h) : -999;
            if (verbose) BLOG("pad: scePadGetHandle(user %d) = %d, ReadState rc=0x%x", (int)users[i], h, (unsigned)rc);
            if (rc == 0) { g_padHandle = h; BLOG("pad: using handle %d (from GetHandle)", h); return; }
        }
    }
    for (int h = 0; h < 64; h++) {
        const int rc = pad_try(h);
        if (verbose && h < 4) BLOG("pad: scan handle %d -> rc=0x%x", h, (unsigned)rc);
        if (rc == 0) { g_padHandle = h; BLOG("pad: using handle %d (from scan)", h); return; }
    }
}
static void poll_pad(void)
{
    static int noAnswer = 0;
    if (!scePadReadState || !g_padOn) return;
    if (g_padHandle < 0) {
        if (noAnswer % 25 == 0) pad_discover();      // ~every 0.5 s until a handle answers
        if (g_padHandle < 0) { noAnswer++; c_padBad++; g_combo = 0; return; }
    }
    if (pad_try(g_padHandle) == 0) { c_padState++; noAnswer = 0; update_combo((const uint32_t *)g_padbuf); }
    else { BLOG("pad: handle %d stopped answering, rediscovering", g_padHandle); g_padHandle = -1; g_combo = 0; }
}

static void on_register(int32_t start, void *const *addrs, int32_t num, const VoBufAttr *attr)
{
    c_reg++;
    const int logIt = (c_reg <= 8);
    if (start < 0 || num <= 0 || num > MAX_BUFS || start + num > MAX_BUFS ||
        !ptr_mapped(attr, sizeof(VoBufAttr), P_R) || !ptr_mapped(addrs, (uint64_t)num * sizeof(void *), P_R)) {
        if (++c_regBad <= 5) BLOG("RegisterBuffers #%d rejected: bad start/num/pointers (start=%d num=%d)", c_reg, (int)start, (int)num);
        return;
    }
    const VoBufAttr a = *attr;
    if (logIt)
        BLOG("RegisterBuffers #%d: start=%d num=%d %ux%u pitch=%u fmt=0x%x tiling=%d", c_reg, (int)start, (int)num,
             (unsigned)a.width, (unsigned)a.height, (unsigned)a.pixelPitch, (unsigned)a.pixelFormat, (int)a.tilingMode);
    const char *why = attr_problem(&a);
    if (why) { if (++c_regBad <= 5) BLOG("  attr rejected: %s", why); g_attrOk = 0; return; }
    if (start == 0) { for (int i = 0; i < MAX_BUFS; i++) { g_bufs[i] = 0; g_bufReg[i].e = 0; } g_numBufs = 0; }
    g_attr = a; g_attrOk = 1;
    const uint64_t sz = attr_bytes(&a);
    int good = 0;
    for (int i = 0; i < num; i++) {
        void *b = addrs[i];
        const int ok = (((uintptr_t)b & 3) == 0) && ptr_mapped(b, sz, P_R | P_W);
        g_bufs[start + i] = ok ? b : 0;
        g_bufSize[start + i] = sz;
        g_bufReg[start + i].e = 0;
        if (ok) good++;
        if (logIt) BLOG("  buffer[%d] = 0x%lx  %s (%llu bytes)", (int)(start + i), (unsigned long)(uintptr_t)b,
                        ok ? "valid" : "REJECTED (not mapped/writable)", (unsigned long long)sz);
    }
    if (start + num > g_numBufs) g_numBufs = start + num;
    if (!good && g_blurOk) BLOG("  none of the buffers passed validation: blur will stay off");
}

int32_t sceVideoOutRegisterBuffers_hook(int32_t h, int32_t start, void *const *addrs,
                                        int32_t num, const VoBufAttr *attr)
{
    if (g_vidOn) { g_where = 2; on_register(start, addrs, num, attr); g_where = 0; }
    return HOOK_CONTINUE(sceVideoOutRegisterBuffers,
        int32_t (*)(int32_t, int32_t, void *const *, int32_t, const VoBufAttr *),
        h, start, addrs, num, attr);
}
int32_t sceVideoOutSubmitFlip_hook(int32_t h, int32_t index, uint32_t mode, int64_t arg)
{
    if (g_vidOn) {
        g_where = 3;
        c_flip++;
        if (c_flip <= 2) BLOG("flip #%d: handle=%d index=%d mode=%u blurAllowed=%d", c_flip, (int)h, (int)index, (unsigned)mode, (int)g_blurAllowed);
        if (g_blurAllowed && g_blurOk && g_padOn && g_combo) do_blur(index);
        g_where = 0;
    }
    return HOOK_CONTINUE(sceVideoOutSubmitFlip,
        int32_t (*)(int32_t, int32_t, uint32_t, int64_t), h, index, mode, arg);
}

// ------------------------------------------------------------------ crash handler
typedef struct { uint64_t handler; int32_t flags; int32_t pad; uint32_t mask[4]; } PsSigAction;
typedef int (*sigaction_fn)(int sig, const PsSigAction *act, PsSigAction *old);
typedef void (*term_fn)(int code);
// Direct linker imports (like sceKernelOpen). Weak: if the toolchain has no such import the address is simply 0.
extern int imp_vq(const void *addr, int flags, void *info, size_t infoSize) __asm__("sceKernelVirtualQuery") __attribute__((weak));
extern int imp_sigaction(int sig, const PsSigAction *act, PsSigAction *old) __asm__("sigaction") __attribute__((weak));
static term_fn g_term = 0;
static const char *g_termName = "(none)";

static void crash_handler(int sig, void *info, void *uctx)
{
    if (__sync_lock_test_and_set(&g_inCrash, 1)) { if (g_term) g_term(139); return; }
    uint64_t faultAddr = 0, rip = 0; int haveInfo = 0, haveCtx = 0;
    if (info && ptr_mapped(info, 32, P_R))   { faultAddr = *(uint64_t *)((char *)info + 24); haveInfo = 1; }
    if (uctx && ptr_mapped(uctx, 184, P_R))  { rip = *(uint64_t *)((char *)uctx + 176); haveCtx = 1; }
    const uint64_t base = (uint64_t)(uintptr_t)&plugin_load;
    const int inPlugin = haveCtx && rip + 0x30000ULL >= base && rip < base + 0x30000ULL;
    const int where = g_where;
    const int ours = (where != 0) || inPlugin;

    Buf o = { {0}, 0 };
    B_s(&o, "!!! CRASH signal "); B_d(&o, sig);
    B_s(&o, sig == 11 ? " (SIGSEGV)" : sig == 10 ? " (SIGBUS)" : sig == 4 ? " (SIGILL)" : sig == 8 ? " (SIGFPE)" : "");
    B_s(&o, " stage "); B_d(&o, g_runStage);
    B_s(&o, " where="); B_s(&o, (where >= 0 && where <= 6) ? WHERE_NAME[where] : "?");
    B_s(&o, " fault_addr="); if (haveInfo) B_h(&o, faultAddr); else B_s(&o, "?");
    B_s(&o, " rip="); if (haveCtx) B_h(&o, rip); else B_s(&o, "?");
    B_s(&o, " plugin_load="); B_h(&o, base);
    B_s(&o, " in_plugin_code="); B_s(&o, inPlugin ? "yes" : "no");
    B_s(&o, " confirmed="); B_s(&o, g_confirmed ? "yes" : "no");
    B_s(&o, "\n");
    if (g_pRes[0])  file_append(g_pRes, o.b, o.n);
    if (g_pLog[0])  file_append(g_pLog, o.b, o.n);

    if ((ours || !g_confirmed) && g_pCrash[0] && g_runStage >= 0 && g_runStage < NSTAGES) {
        char m[3] = { 'C', (char)('0' + g_runStage), 0 };
        file_replace(g_pCrash, m, 2);
    }
    Buf t = { {0}, 0 };
    B_s(&t, "    -> closing the game cleanly with "); B_s(&t, g_termName); B_s(&t, "; next launch falls back one stage\n");
    if (g_pRes[0]) file_append(g_pRes, t.b, t.n);
    if (g_term) g_term(139);
    // no terminate function found: returning lets the (reset) default action end the process
}

// ------------------------------------------------------------------ address lookup
static int find_symbol(const char *plain, uint64_t *out)
{
    for (int h = 1; h < 0x400; h++) {
        uint64_t a = 0;
        if (sys_dynlib_dlsym(h, plain, &a) == 0 && a != 0) { *out = a; g_lastH = h; return 1; }
    }
    return 0;
}
typedef struct { const char *plain; const char *nid; } SymName;
// tries: plain name, bare NID, NID#1#1, NID#2#2 in every module (libkernel only knows some of these forms)
static int find_sym2(const SymName *n, uint64_t *out, const char **how)
{
    static char buf[4][40];
    const char *forms[4];
    forms[0] = n->plain;
    snprintf(buf[1], sizeof(buf[1]), "%s", n->nid);
    snprintf(buf[2], sizeof(buf[2]), "%s#1#1", n->nid);
    snprintf(buf[3], sizeof(buf[3]), "%s#2#2", n->nid);
    forms[1] = buf[1]; forms[2] = buf[2]; forms[3] = buf[3];
    for (int f = 0; f < 4; f++)
        if (find_symbol(forms[f], out)) { *how = forms[f]; return 1; }
    return 0;
}
static int find_any(const SymName *names, int n, uint64_t *out, const char **which)
{
    for (int i = 0; i < n; i++) if (find_sym2(&names[i], out, which)) return 1;
    return 0;
}

// ------------------------------------------------------------------ stages
static uint64_t g_t0 = 0;
static int g_tooLate = 0;

static void stage_fail(int k, const char *why)
{
    g_res[k] = 'F'; g_att = -1; g_unc = 0;
    save_state();
    RLOG("STAGE %d (%s): FAIL - %s", k, STAGE_NAME[k], why);
    RLOG("   -> only this feature is switched off, the game keeps running with the lower stages");
    char m[150];
    snprintf(m, sizeof(m), "stage %d FAIL (%s): %s", k, STAGE_NAME[k], why);
    note(m);
    g_confirmed = 1;
    (void)g_tooLate;
}
static void stage_pass(int k, const char *evidence)
{
    g_res[k] = 'P';
    if (g_att == k) { g_att = -1; g_unc = 0; }
    save_state();
    RLOG("STAGE %d (%s): PASS  %s", k, STAGE_NAME[k], evidence ? evidence : "");
    g_confirmed = 1;
}

// stage 1: pointer checker + crash handler
static int stage1(void)
{
    g_runStage = 1;
    static const SymName vqN[] = { { "sceKernelVirtualQuery", "rVjRvHJ0X6c" } };
    static const SymName saN[] = { { "sigaction", "KiJEPEWRyUY" }, { "_sigaction", "UDCI-WazohQ" } };
    static const SymName exN[] = { { "_exit", "6Z83sYWFlA8" }, { "exit", "uMei1W9uyNo" } };
    {   // diagnostic: which name forms does this system accept for a function we KNOW exists?
        uint64_t d = 0; int pl = 0, ni = 0;
        for (int h = 1; h < 0x400 && !(pl && ni); h++) {
            if (!pl && sys_dynlib_dlsym(h, "sceKernelUsleep", &d) == 0 && d) pl = h;
            if (!ni && sys_dynlib_dlsym(h, "1jfXLRVzisc", &d) == 0 && d) ni = h;
        }
        RLOG("   diag: sceKernelUsleep found by plain name in module %d, by NID in module %d (0 = not found)", pl, ni);
    }
    uint64_t a = 0; const char *w = 0;

    // --- pointer checker: VirtualQuery, with a self-test on addresses we know ---
    int haveVq = 0;
    if (&imp_vq != 0) { g_vq = (vq_fn)&imp_vq; w = "direct import"; haveVq = 1; }
    else if (find_any(vqN, 1, &a, &w)) { g_vq = (vq_fn)(uintptr_t)a; haveVq = 1; }
    if (haveVq) {
        static const size_t sizes[] = { 0x48, 0x50, 0x58, 0x60, 0x68, 0x70, 0x80 };
        int local = 0;
        const void *known[3] = { (const void *)&plugin_load, (const void *)&local, (const void *)g_res };
        const int need[3] = { P_R | P_X, P_R | P_W, P_R | P_W };
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]) && !g_vqOk; i++) {
            g_vqSize = sizes[i];
            int pass = 1;
            for (int k = 0; k < 3; k++) {
                uint64_t s, e; int pr;
                const uint64_t ka = (uint64_t)(uintptr_t)known[k];
                if (!vq_query(ka, &s, &e, &pr) || s > ka || e <= ka || (pr & need[k]) != need[k]) { pass = 0; break; }
            }
            if (pass) g_vqOk = 1;
        }
        if (g_vqOk) {
            const int neg = ptr_mapped((const void *)0x20000, 8, P_R);   // low address: must be unmapped
            RLOG("   pointer checker: VirtualQuery '%s' self-test PASS (infoSize=0x%x), unmapped-address test %s", w, (unsigned)g_vqSize,
                 neg ? "FAILED (reports mapped) -> checker disabled, basic checks only" : "PASS");
            if (neg) g_vqOk = 0;
        } else {
            RLOG("   pointer checker: VirtualQuery found as '%s' (module %d) but self-test FAILED -> basic checks only", w, g_lastH);
        }
    } else {
        RLOG("   pointer checker: sceKernelVirtualQuery not found under any name form -> basic checks only");
    }
    RLOG("   pointer checker: %s", g_vqOk ? "full (VirtualQuery verified)" : "basic only (null/range) - VirtualQuery unusable");

    // --- terminate function for the clean exit ---
    if (find_any(exN, 2, &a, &w)) { g_term = (term_fn)(uintptr_t)a; g_termName = w; }
    RLOG("   terminate function: %s", g_termName);

    // --- signal handlers ---
    sigaction_fn sa = 0;
    if (&imp_sigaction != 0) { sa = (sigaction_fn)&imp_sigaction; w = "direct import"; a = (uint64_t)(uintptr_t)sa; }
    else if (find_any(saN, 2, &a, &w)) sa = (sigaction_fn)(uintptr_t)a;
    if (!sa) { RLOG("   WARNING: crash handler NOT installed - sigaction not found in any module (testing continues without it)"); return 1; }
    RLOG("   sigaction found as '%s' @0x%lx (module %d)", w, (unsigned long)a, g_lastH);
    if (!ptr_mapped((const void *)(uintptr_t)a, 16, P_R | P_X)) { RLOG("   WARNING: crash handler NOT installed - sigaction address failed validation"); return 1; }
    static const int sigs[4] = { 11, 10, 4, 8 };       // SEGV BUS ILL FPE
    int okSegv = 0, okBus = 0;
    for (int i = 0; i < 4; i++) {
        PsSigAction act; memset(&act, 0, sizeof(act));
        act.handler = (uint64_t)(uintptr_t)&crash_handler;
        act.flags = 0x40 | 0x4;                        // SA_SIGINFO | SA_RESETHAND
        const int rc = sa(sigs[i], &act, 0);
        RLOG("   sigaction(%d) rc=%d", sigs[i], rc);
        if (rc == 0 && sigs[i] == 11) okSegv = 1;
        if (rc == 0 && sigs[i] == 10) okBus = 1;
    }
    if (!okSegv || !okBus) { RLOG("   WARNING: crash handler NOT fully installed (see rc above); testing continues without it"); return 1; }
    RLOG("   crash handler installed for SIGSEGV SIGBUS SIGILL SIGFPE, exit function: %s", g_termName);
    return 1;
}

// ------------------------------------------------------------------ diagnostics: which process is this?
extern int imp_modlist(int32_t *arr, size_t num, size_t *actual) __asm__("sceKernelGetModuleList") __attribute__((weak));
extern int imp_modinfo(int32_t handle, void *info) __asm__("sceKernelGetModuleInfo") __attribute__((weak));
static char g_modbuf[1024];
static size_t g_modInfoSize = 0;
static const char *mod_name(int h)
{
    if (&imp_modinfo == 0) return "?";
    static const size_t sizes[] = { 0x160, 0x168, 0x170, 0x1a8, 0x150, 0x158, 0x178, 0x180, 0x1b0, 0x1c0 };
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        const size_t sz = g_modInfoSize ? g_modInfoSize : sizes[k];
        memset(g_modbuf, 0, sizeof(g_modbuf));
        *(uint64_t *)g_modbuf = sz;
        if (imp_modinfo(h, g_modbuf) == 0) { g_modInfoSize = sz; g_modbuf[263] = 0; return g_modbuf + 8; }
        if (g_modInfoSize) break;
    }
    return "?";
}
static void diag_process(void)
{
    // title id: the game's param.sfo contains it as plain text
    static char sfo[8192];
    const int n = file_read("/app0/sce_sys/param.sfo", sfo, sizeof(sfo));
    if (n <= 0) { RLOG("   process: NO /app0/sce_sys/param.sfo -> this is probably NOT a game process"); }
    else {
        char tid[16] = "?";
        for (int i = 0; i + 9 <= n; i++)
            if (!memcmp(sfo + i, "CUSA", 4) && sfo[i + 4] >= '0' && sfo[i + 4] <= '9') { memcpy(tid, sfo + i, 9); tid[9] = 0; break; }
        RLOG("   process: game files found, title id %s", tid);
    }
    if (&imp_modlist == 0) { BLOG("modules: sceKernelGetModuleList not available"); return; }
    static int32_t arr[300];
    size_t cnt = 0;
    const int rc = imp_modlist(arr, 300, &cnt);
    RLOG("   modules loaded in this process: %d (rc=%d)", (int)cnt, rc);
    char line[300]; size_t len = 0; line[0] = 0;
    for (size_t i = 0; i < cnt && i < 300; i++) {
        char item[80];
        const int m = snprintf(item, sizeof(item), "%d:%s ", (int)arr[i], mod_name((int)arr[i]));
        if (len + (size_t)m >= sizeof(line) - 1) { BLOG("modules: %s", line); len = 0; line[0] = 0; }
        memcpy(line + len, item, (size_t)m + 1); len += (size_t)m;
    }
    if (len) BLOG("modules: %s", line);
}
static void diag_hits(const char *fn)
{
    char line[300]; size_t len = 0; line[0] = 0; int hits = 0;
    for (int h = 1; h < 0x400; h++) {
        uint64_t a = 0;
        if (sys_dynlib_dlsym(h, fn, &a) == 0 && a) {
            char item[100];
            const int m = snprintf(item, sizeof(item), "[handle %d '%s' @0x%lx] ", h, mod_name(h), (unsigned long)a);
            if (len + (size_t)m < sizeof(line) - 1) { memcpy(line + len, item, (size_t)m + 1); len += (size_t)m; }
            hits++;
        }
    }
    RLOG("   %s found %d time(s): %s", fn, hits, line);
}

static int stage2(void)
{
    g_runStage = 2;
    diag_process();
    diag_hits("sceVideoOutSubmitFlip");
    diag_hits("scePadReadState");
    int tries = 0;
    while (tries++ < 100) {
        if (!sceVideoOutRegisterBuffers) find_symbol("sceVideoOutRegisterBuffers", &sceVideoOutRegisterBuffers);
        if (!sceVideoOutSubmitFlip)      find_symbol("sceVideoOutSubmitFlip", &sceVideoOutSubmitFlip);
        if (!scePadReadState)            find_symbol("scePadReadState", &scePadReadState);
        if (!scePadRead)                 find_symbol("scePadRead", &scePadRead);
        if (sceVideoOutRegisterBuffers && sceVideoOutSubmitFlip && scePadReadState && scePadRead) break;
        if (tries <= 2 || tries % 25 == 0)
            BLOG("lookup try %d missing: reg=%d flip=%d padstate=%d padread=%d", tries, sceVideoOutRegisterBuffers == 0,
                 sceVideoOutSubmitFlip == 0, scePadReadState == 0, scePadRead == 0);
        my_usleep(100 * 1000);
    }
    char m[120];
    if (!(sceVideoOutRegisterBuffers && sceVideoOutSubmitFlip && scePadReadState && scePadRead)) {
        snprintf(m, sizeof(m), "functions missing: reg=%d flip=%d padstate=%d padread=%d", sceVideoOutRegisterBuffers == 0,
                 sceVideoOutSubmitFlip == 0, scePadReadState == 0, scePadRead == 0);
        stage_fail(2, m);
        return 0;
    }
    const uint64_t all[4] = { sceVideoOutRegisterBuffers, sceVideoOutSubmitFlip, scePadReadState, scePadRead };
    const char *nm[4] = { "sceVideoOutRegisterBuffers", "sceVideoOutSubmitFlip", "scePadReadState", "scePadRead" };
    for (int i = 0; i < 4; i++) {
        BLOG("found %s @0x%lx", nm[i], (unsigned long)all[i]);
        if (!ptr_mapped((const void *)(uintptr_t)all[i], 16, P_R | P_X)) {
            snprintf(m, sizeof(m), "%s address 0x%lx is not executable memory", nm[i], (unsigned long)all[i]);
            stage_fail(2, m);
            return 0;
        }
    }
    return 1;
}

static int hook_one(uint64_t addr, const char *name)
{
    if (!addr || !ptr_mapped((const void *)(uintptr_t)addr, 16, P_R | P_X)) { BLOG("SKIP %s (address failed validation)", name); return 0; }
    return 1;
}

static int stage3(void)
{
    g_runStage = 3;
    if (!hook_one(scePadReadState, "scePadReadState")) { stage_fail(3, "scePadReadState failed validation"); return 0; }
    g_padOn = 1;      // the worker thread now polls the pad (no hooks)
    return 1;
}

static int stage4(void)
{
    g_runStage = 4;
    if (!hook_one(sceVideoOutRegisterBuffers, "sceVideoOutRegisterBuffers") ||
        !hook_one(sceVideoOutSubmitFlip, "sceVideoOutSubmitFlip")) {
        stage_fail(4, "video functions failed validation");
        return 0;
    }
    BLOG("hooking sceVideoOutRegisterBuffers ..."); HOOK(sceVideoOutRegisterBuffers); g_hookedReg = 1; BLOG("hooked");
    BLOG("hooking sceVideoOutSubmitFlip ...");      HOOK(sceVideoOutSubmitFlip);      g_hookedFlip = 1; BLOG("hooked");
    g_vidOn = 1;
    return 1;
}

static void evidence(int k, char *out, size_t cap)
{
    if (k == 2) snprintf(out, cap, "reg/flip/pad functions found and valid");
    else if (k == 3) snprintf(out, cap, "pad polling: answered=%d no-answer=%d handle=%d, combo seen=%s", c_padState, c_padBad, g_padHandle, g_comboEver ? "YES" : "no (not pressed yet)");
    else if (k == 4) snprintf(out, cap, "flips=%d registerCalls=%d bad=%d buffers=%d attr=%s %ux%u fmt=0x%x tiling=%d", c_flip, c_reg,
                              c_regBad, g_numBufs, g_attrOk ? "ok" : "none yet", (unsigned)g_attr.width, (unsigned)g_attr.height,
                              (unsigned)g_attr.pixelFormat, (int)g_attr.tilingMode);
    else if (k == 5) snprintf(out, cap, "survived; blurred frames so far=%d (hold the 4 buttons now to exercise it)", c_blurred);
    else snprintf(out, cap, "ok");
}

static void next_hint(void)
{
    int first = -1;
    for (int i = 0; i < NSTAGES; i++) if (g_res[i] != 'P') { first = i; break; }
    const int nt = choose_target();
    if (first < 0) RLOG("ALL STAGES PASSED: the plugin is fully active");
    else if (g_res[first] == 'F')
        RLOG("Stage %d (%s) FAILED. Next launches keep running at stage %d (%s) so the game stays stable. "
             "Send me the logs. To retry, delete blur_screen.state.", first, STAGE_NAME[first], nt, STAGE_NAME[nt]);
    else RLOG("NEXT LAUNCH will test stage %d: %s", nt, STAGE_NAME[nt]);
}

// ------------------------------------------------------------------ worker thread
static void rescan(const char *tag)
{
    static const char *fns[3] = { "sceVideoOutSubmitFlip", "sceVideoOutRegisterBuffers", "scePadReadState" };
    char b[16], line[300]; size_t len = 0;
    int mods = -1;
    if (&imp_modlist != 0) { static int32_t arr[300]; size_t c = 0; if (imp_modlist(arr, 300, &c) == 0) mods = (int)c; }
    len = (size_t)snprintf(line, sizeof(line), "game files=%s modules=%d |", file_read("/app0/sce_sys/param.sfo", b, sizeof(b)) > 0 ? "YES" : "no", mods);
    for (int f = 0; f < 3; f++) {
        int n = 0; char hs[80]; size_t hl = 0; hs[0] = 0;
        for (int h = 1; h < 0x400; h++) {
            uint64_t a = 0;
            if (sys_dynlib_dlsym(h, fns[f], &a) == 0 && a) { n++; if (hl < 60) hl += (size_t)snprintf(hs + hl, sizeof(hs) - hl, "%d@%lx ", h, (unsigned long)(a & 0xFFFFFFFFFULL)); }
        }
        if (len < sizeof(line) - 90) len += (size_t)snprintf(line + len, sizeof(line) - len, " %s x%d [%s]", fns[f], n, hs);
    }
    RLOG("RESCAN %s: %s", tag, line);
}

static void status_line(const char *tag)
{
    RLOG("STATUS %s: padAnswered=%d padNoAnswer=%d handle=%d comboSeen=%s | flips=%d registerCalls=%d buffers=%d attr=%s %ux%u | blurred=%d",
         tag, c_padState, c_padBad, g_padHandle, g_comboEver ? "yes" : "no", c_flip, c_reg, g_numBufs, g_attrOk ? "ok" : "none",
         (unsigned)g_attr.width, (unsigned)g_attr.height, c_blurred);
}

static void *worker(void *arg)
{
    (void)arg;
    g_where = 5;
    g_t0 = my_proc_time();
    const int T = g_target;
    BLOG("worker: started, target stage %d", T);
    my_usleep(100 * 1000);     // let plugin_load return first

    int ok = 1;
    if (T >= 1) { ok = stage1(); if (ok && T == 1) stage_pass(1, "(handlers installed)"); }
    if (ok && T >= 2) ok = stage2();
    if (ok && T >= 3) ok = stage3();
    if (ok && T >= 4) ok = stage4();
    if (ok && T >= 5) { g_runStage = 5; g_blurAllowed = 1; BLOG("blur enabled"); }
    g_where = 0;

    if (!ok) {
        report_table("RESULT after failure (this launch keeps running at the lower stage):");
        return 0;
    }
    if (T < 2) {
        report_table("RESULT after this launch:");
        next_hint();
        return 0;
    }

    char m[150];
    snprintf(m, sizeof(m), "v5 launch %d: stage %d (%s) running, testing %d s", g_launch, T, STAGE_NAME[T], CONFIRM_SECS);
    note(m);

    int wasCombo = 0, notes = 0, exercised = 0, statusN = 0;
    static const int statusAt[4] = { 30, 60, 120, 170 };
    const unsigned step = TICK_US / 100 ? TICK_US / 100 : 1;
    for (int i = 1; i <= HEARTBEATS * 100; i++) {
        my_usleep(step);
        if (T >= 3) { g_where = 1; poll_pad(); g_where = 5; }
        if (g_combo && !wasCombo && notes < 6) { notes++; note("L1+L2+R1+R2 detected"); }
        wasCombo = g_combo;
        if (T == 5 && !exercised && c_blurred >= 60) {
            exercised = 1;
            RLOG("BLUR EXERCISED OK: %d frames blurred, slowest %llu us, no crash", c_blurred, (unsigned long long)c_maxBlurUs);
            note("blur worked");
        }
        if (!g_confirmed && (my_proc_time() - g_t0) >= (uint64_t)CONFIRM_SECS * 1000000ULL) {
            char ev[220];
            evidence(T, ev, sizeof(ev));
            stage_pass(T, ev);
            report_table("RESULT after this launch:");
            next_hint();
            snprintf(m, sizeof(m), "stage %d PASS (%s)", T, STAGE_NAME[T]);
            note(m);
        }
        if (T >= 3 && statusN < 4 && (my_proc_time() - g_t0) >= (uint64_t)statusAt[statusN] * 1000000ULL) {
            char tag[16]; snprintf(tag, sizeof(tag), "@%ds", statusAt[statusN]); statusN++; status_line(tag); rescan(tag);
        }
        if (i % 500 == 0)
            BLOG("heartbeat %d: padPolls=%d padNoAnswer=%d flips=%d reg=%d regBad=%d blurred=%d slow=%d combo=%d blurOk=%d",
                 i / 100, c_padState, c_padBad, c_flip, c_reg, c_regBad, c_blurred, c_slow, (int)g_combo, (int)g_blurOk);
    }
    BLOG("worker: exit (hooks stay active)");
    return 0;
}

// ------------------------------------------------------------------ plugin entry
int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    g_where = 6; g_runStage = 0; g_confirmed = 0;
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    if (!init_paths()) {
        final_printf("[blur_screen] no writable folder for state/log -> plugin stays inactive (safe)\n");
        g_where = 0;
        return 0;
    }
    load_state();
    g_launch++;
    {
        char c[64];
        if (file_read(g_pCfg, c, sizeof(c)) > 0) {
            g_cap = tok_int(c, "max_stage=", 5);
            if (g_cap < 0) g_cap = 0;
            if (g_cap > NSTAGES - 1) g_cap = NSTAGES - 1;
        }
    }
    RLOG("==============================================================");
    RLOG("blur_screen v5 (built %s %s) launch #%d  process=%s", __DATE__, __TIME__, g_launch,
         (argc > 0 && argv && argv[0]) ? argv[0] : "?");
    RLOG("log folder: %s   max_stage cap: %d", g_pLog, g_cap);

    // what happened last time?
    char cb[16];
    int crashed = 0;
    if (file_read(g_pCrash, cb, sizeof(cb)) >= 2 && cb[0] == 'C' && cb[1] >= '0' && cb[1] < '0' + NSTAGES) {
        const int d = cb[1] - '0';
        g_res[d] = 'F';
        crashed = 1;
        RLOG("PREVIOUS LAUNCH CRASHED in stage %d (%s) -> marked FAIL (details: line starting with '!!! CRASH' above)", d, STAGE_NAME[d]);
        file_replace(g_pCrash, "H", 1);
        g_att = -1; g_unc = 0;
    }
    if (!crashed && g_att >= 0) {
        g_unc++;
        RLOG("previous launch never confirmed stage %d (closed too early or hard-crashed), strike %d of 2", g_att, g_unc);
        if (g_unc >= 2) { g_res[g_att] = 'F'; RLOG("-> stage %d marked FAIL", g_att); g_att = -1; g_unc = 0; }
    }

    int prevAtt = g_att;
    g_target = choose_target();
    if (g_target == 0) {                  // stage 0 = this very code: file I/O works if we got here
        g_att = 0; save_state();
        stage_pass(0, "(state + log files writable)");
        g_target = choose_target();
        g_confirmed = 0;
    }
    const int newAtt = (g_res[g_target] != 'P') ? g_target : -1;
    if (newAtt != prevAtt) g_unc = 0;
    g_att = newAtt;
    g_confirmed = (g_att < 0);
    save_state();
    report_table("STATE at start of this launch:");
    RLOG("THIS LAUNCH runs up to stage %d: %s%s", g_target, STAGE_NAME[g_target], g_att < 0 ? " (already passed before)" : " (being tested now)");

    uint64_t thr = 0;
    const int rc = my_pthread_create(&thr, 0, worker, 0, "blur_v5");
    BLOG("worker thread rc=%d", rc);
    if (rc != 0 && g_target >= 1) stage_fail(g_target, "worker thread could not be created");
    g_where = 0;
    return 0;
}

int32_t attr_public plugin_unload(int32_t argc, const char *argv[])
{
    BLOG("plugin_unload called");
    g_padOn = 0; g_vidOn = 0; g_blurAllowed = 0;
    if (g_hookedReg)      UNHOOK(sceVideoOutRegisterBuffers);
    if (g_hookedFlip)     UNHOOK(sceVideoOutSubmitFlip);
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void *args) { return 0; }
s32 attr_module_hidden module_stop(s64 argc, const void *args) { return 0; }
