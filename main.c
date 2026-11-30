// blur_screen.prx - GoldHEN plugin
// Hold L1 + L2 + R1 + R2 together => whole screen turns into a very strong blur.
// Release any of the four buttons => picture is back on the next frame.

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
attr_public uint32_t g_pluginVersion = 0x00000100; // 1.00

// Test-build switches (set by the workflow with -D flags):
//   V_NOLOAD = don't call load_prx, V_NOHOOK = find functions but install no hooks.
#ifdef V_NOHOOK
#define V_PAD_ONLY
#define V_VIDEO_ONLY
#endif

// ------------------------------------------------------------------
// Strength. Blur block = BLOCK_TX x BLOCK_TY micro tiles (8x8 px each).
// 16 x 8 tiles = 128 x 64 pixel blocks => about 15 x 17 colour cells on 1080p,
// so you can barely see anything. Bigger numbers = even less detail.
// DARKEN: 256 = no darkening, lower = darker.
// ------------------------------------------------------------------
#define BLOCK_TX 16
#define BLOCK_TY 8
#define DARKEN   200

#define BTN_L2 0x00000100u
#define BTN_R2 0x00000200u
#define BTN_L1 0x00000400u
#define BTN_R1 0x00000800u
#define COMBO  (BTN_L1 | BTN_L2 | BTN_R1 | BTN_R2)

typedef struct {
    int32_t pixelFormat;
    int32_t tilingMode;   // 0 = tiled (8x8 micro tiles), 1 = linear
    int32_t aspectRatio;
    uint32_t width, height, pixelPitch;
    uint64_t reserved[2];
} VoBufAttr;

#define MAX_BUFS 16
static void *g_bufs[MAX_BUFS];
static VoBufAttr g_attr;
static int g_numBufs = 0;
#ifdef V_VIDEO_ONLY
static volatile int g_blur = 1;   // test build: blur is always on, no buttons needed
#else
static volatile int g_blur = 0;
#endif

// The SDK's HOOK() macro takes the *address* of the function from a variable that has
// the function's name, so we resolve the real addresses ourselves (by NID) into these.
static uint64_t sceVideoOutRegisterBuffers = 0;
static uint64_t sceVideoOutSubmitFlip = 0;
static uint64_t scePadReadState = 0;
static uint64_t scePadRead = 0;

HOOK_INIT(sceVideoOutRegisterBuffers);
HOOK_INIT(sceVideoOutSubmitFlip);
HOOK_INIT(scePadReadState);
HOOK_INIT(scePadRead);

// ---------------------------------------------------------------- blur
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
    *b += v & 0xFF;
    *g += (v >> 8) & 0xFF;
    *r += (v >> 16) & 0xFF;
    *a += v >> 24;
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
            for (uint32_t ty = by; ty < ye; ty++)
                for (uint32_t tx = bx; tx < xe; tx++) {
                    uint32_t *t = px + ((size_t)ty * tilesX + tx) * 64;
                    for (int i = 0; i < 64; i++) t[i] = out;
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

// ---------------------------------------------------------------- diagnostics (on-screen notifications)
static volatile int g_seenPad = 0, g_seenReg = 0, g_seenFlip = 0, g_lastCombo = 0;

static void note(const char *m)
{
    char b[160];
    snprintf(b, sizeof(b), "blur_screen: %s", m);
#ifndef V_QUIET
    NotifyStatic(TEX_ICON_SYSTEM, b);
#else
    (void)b;
#endif
}

// ---------------------------------------------------------------- hooks
static void update_combo(const uint32_t *buttons)
{
    g_seenPad = 1;
    g_blur = ((*buttons & COMBO) == COMBO);
    if (g_blur && !g_lastCombo) note("L1+L2+R1+R2 detected");
    g_lastCombo = g_blur;
}

int32_t scePadReadState_hook(int32_t handle, void *data)
{
    int32_t r = HOOK_CONTINUE(scePadReadState, int32_t (*)(int32_t, void *), handle, data);
    if (r == 0 && data) update_combo((const uint32_t *)data); // first u32 = buttons
    return r;
}

int32_t scePadRead_hook(int32_t handle, void *data, int32_t count)
{
    int32_t r = HOOK_CONTINUE(scePadRead, int32_t (*)(int32_t, void *, int32_t), handle, data, count);
    if (r > 0 && data) update_combo((const uint32_t *)data); // first sample
    return r;
}

int32_t sceVideoOutRegisterBuffers_hook(int32_t h, int32_t start, void *const *addrs,
                                        int32_t num, const VoBufAttr *attr)
{
    if (addrs && attr) {
        g_attr = *attr;
        for (int i = 0; i < num && (start + i) < MAX_BUFS; i++) g_bufs[start + i] = addrs[i];
        if (start + num > g_numBufs) g_numBufs = start + num;
        if (!g_seenReg) {
            g_seenReg = 1;
            final_printf("[blur_screen] buffers %ux%u fmt=%x tile=%d\n", (unsigned)attr->width,
                         (unsigned)attr->height, (unsigned)attr->pixelFormat, (int)attr->tilingMode);
        }
    }
    return HOOK_CONTINUE(sceVideoOutRegisterBuffers,
        int32_t (*)(int32_t, int32_t, void *const *, int32_t, const VoBufAttr *),
        h, start, addrs, num, attr);
}

int32_t sceVideoOutSubmitFlip_hook(int32_t h, int32_t index, uint32_t mode, int64_t arg)
{
    g_seenFlip = 1;
    if (g_blur && index >= 0 && index < g_numBufs && g_bufs[index]) {
        // 10-bit formats (A2R10G10B10) are skipped: byte averaging would corrupt colours.
        const uint32_t fmt = (uint32_t)g_attr.pixelFormat;
        if (fmt != 0x88060000u && fmt != 0x88740000u) {
            if (g_attr.tilingMode == 0) blur_tiled((uint32_t *)g_bufs[index]);
            else                        blur_linear((uint32_t *)g_bufs[index]);
        }
    }
    return HOOK_CONTINUE(sceVideoOutSubmitFlip,
        int32_t (*)(int32_t, int32_t, uint32_t, int64_t), h, index, mode, arg);
}

// ---------------------------------------------------------------- address lookup
static int try_dlsym(int h, const char *name, uint64_t *out)
{
    uint64_t a = 0;
    if (sys_dynlib_dlsym(h, name, &a) == 0 && a != 0) { *out = a; return 1; }
    return 0;
}

// Looks a function up by its plain name in every loaded module (this worked on your PS4).
static int find_symbol(const char *plain, uint64_t *out)
{
    for (int h = 1; h < 0x400; h++)
        if (try_dlsym(h, plain, out)) return 1;
    return 0;
}

// Imports resolved by the normal linker. The asm labels keep these names from clashing
// with whatever prototypes the SDK headers declare.
extern int my_pthread_create(void *thread, const void *attr, void *(*entry)(void *),
                             void *arg, const char *name) __asm__("scePthreadCreate");
extern int my_usleep(unsigned int us) __asm__("sceKernelUsleep");

// ---------------------------------------------------------------- worker thread
// plugin_load must return immediately (like HKCoop does). The real work - finding the
// functions and installing the hooks - happens here, in a background thread.
static void *worker(void *arg)
{
    (void)arg;
    my_usleep(100 * 1000);   // 0.1 s: let plugin_load return first

    int tries = 0;
    while (tries++ < 600) {   // up to ~1 minute
        if (!sceVideoOutRegisterBuffers) find_symbol("sceVideoOutRegisterBuffers", &sceVideoOutRegisterBuffers);
        if (!sceVideoOutSubmitFlip)      find_symbol("sceVideoOutSubmitFlip",      &sceVideoOutSubmitFlip);
        if (!scePadReadState)            find_symbol("scePadReadState",            &scePadReadState);
        if (!scePadRead)                 find_symbol("scePadRead",                 &scePadRead);
        if (sceVideoOutRegisterBuffers && sceVideoOutSubmitFlip && scePadReadState && scePadRead) break;
        my_usleep(100 * 1000);
    }

    final_printf("[blur_screen] addrs: reg=%lx flip=%lx padstate=%lx padread=%lx tries=%d\n",
                 (unsigned long)sceVideoOutRegisterBuffers, (unsigned long)sceVideoOutSubmitFlip,
                 (unsigned long)scePadReadState, (unsigned long)scePadRead, tries);

#ifndef V_PAD_ONLY      // test build "video": only the screen hooks
    if (sceVideoOutRegisterBuffers) HOOK(sceVideoOutRegisterBuffers);
    if (sceVideoOutSubmitFlip)      HOOK(sceVideoOutSubmitFlip);
#endif
#ifndef V_VIDEO_ONLY    // test build "pad": only the button hooks
    if (scePadReadState)            HOOK(scePadReadState);
    if (scePadRead)                 HOOK(scePadRead);
#endif

    char m[128];
    snprintf(m, sizeof(m), "v3 ready. reg=%d flip=%d padstate=%d padread=%d tries=%d",
             sceVideoOutRegisterBuffers != 0, sceVideoOutSubmitFlip != 0,
             scePadReadState != 0, scePadRead != 0, tries);
    note(m);
    return 0;
}

// ---------------------------------------------------------------- plugin entry
int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    final_printf("[GoldHEN] Plugin Author(s): %s\n", g_pluginAuth);

    uint64_t thr = 0;
    int rc = my_pthread_create(&thr, 0, worker, 0, "blur_resolve");
    final_printf("[blur_screen] worker thread rc=%d\n", rc);
    return 0;
}

int32_t attr_public plugin_unload(int32_t argc, const char *argv[])
{
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
#ifndef V_PAD_ONLY
    if (sceVideoOutRegisterBuffers) UNHOOK(sceVideoOutRegisterBuffers);
    if (sceVideoOutSubmitFlip)      UNHOOK(sceVideoOutSubmitFlip);
#endif
#ifndef V_VIDEO_ONLY
    if (scePadReadState)            UNHOOK(scePadReadState);
    if (scePadRead)                 UNHOOK(scePadRead);
#endif
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void *args)
{
    return 0;
}

s32 attr_module_hidden module_stop(s64 argc, const void *args)
{
    return 0;
}
