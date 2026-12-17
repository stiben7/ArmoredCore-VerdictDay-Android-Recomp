// Host input for pad port 0.
//   Windows: XInput controller (xinput1_4 / 9_1_0, loaded at runtime) merged with the keyboard
//            (only while the game window has focus):
//              arrows = d-pad, WASD = left stick, numpad 8/4/5/6 = right stick,
//              K = cross, L = circle, J = square, I = triangle, Q/E = L1/R1, 1/3 = L2/R2,
//              Enter = start, Backspace = select, Z/C = L3/R3
//   Everywhere: ACVD_PAD_SCRIPT="cross@8,cross@12.5,start@20" presses buttons for 150 ms at the given seconds
//            after the first poll (headless testing).
#include "input.h"
#include "rt.h"
#include "spu_rt.h"
#include <stdlib.h>
#include <string.h>

static const struct { const char *name; uint16_t bit; } names[] = {
    {"select", PAD_SELECT}, {"l3", PAD_L3}, {"r3", PAD_R3}, {"start", PAD_START}, {"up", PAD_UP}, {"right", PAD_RIGHT},
    {"down", PAD_DOWN}, {"left", PAD_LEFT}, {"l2", PAD_L2}, {"r2", PAD_R2}, {"l1", PAD_L1}, {"r1", PAD_R1},
    {"triangle", PAD_TRIANGLE}, {"circle", PAD_CIRCLE}, {"cross", PAD_CROSS}, {"square", PAD_SQUARE},
};

#define MAX_SCRIPT 64
static struct { uint16_t bit; u64 at_us; } script[MAX_SCRIPT];
static int nscript = -1;
static u64 t0;

static void script_init(void) {
    nscript = 0;
    t0 = plat_usec();
    const char *e = getenv("ACVD_PAD_SCRIPT");
    if (!e) return;
    char buf[1024];
    strncpy(buf, e, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (char *tok = strtok(buf, ","); tok && nscript < MAX_SCRIPT; tok = strtok(NULL, ",")) {
        char *at = strchr(tok, '@');
        if (!at) continue;
        *at = 0;
        for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
            if (!strcmp(tok, names[k].name)) {
                script[nscript].bit = names[k].bit;
                script[nscript].at_us = (u64)(atof(at + 1) * 1e6);
                nscript++;
            }
    }
    LOGW("[pad] %d scripted presses", nscript);
}

static volatile uint16_t ctl_bits;   // from the ACVD_CTL file, below
static volatile u32 ctl_stick = 0x80808080;   // lx ly rx ry
static uint16_t script_buttons(void) {
    u64 t = plat_usec() - t0;
    uint16_t b = ctl_bits;
    for (int k = 0; k < nscript; k++)
        if (t >= script[k].at_us && t < script[k].at_us + 150000) b |= script[k].bit;
    return b;
}

static void script_apply(PadState *s) {
    s->buttons |= script_buttons();
    u32 v = ctl_stick;
    if (v != 0x80808080) { s->lx = v >> 24; s->ly = v >> 16; s->rx = v >> 8; s->ry = v; }
}

// ACVD_CTL=file: commands read from that file while running, then the file is removed. Words: button names (pressed one
// after another, 150 ms each), "draws" (list the draws of one frame), "threads" (log every guest thread's call chain), "spu" (the same for SPU threads), "stacks" (host call stacks), "peek:ADDR" (log 64 bytes), "log:N", "stick:lx,ly,rx,ry,ms".
static void *ctl_main(void *path) {
    for (;;) {
        plat_usleep(100000);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        char buf[1024];
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        if (!n || remove(path)) continue;
        buf[n] = 0;
        for (char *w = strtok(buf, " \r\n"); w; w = strtok(NULL, " \r\n")) {
            if (!strcmp(w, "threads")) thread_dump_all();
            else if (!strcmp(w, "stacks")) plat_dump_stacks();
            else if (!strcmp(w, "spu")) spu_dump_all("run");
            else if (!strcmp(w, "draws")) { extern volatile int gfx_list; gfx_list = 1; }
            else if (!strcmp(w, "fpedit")) { extern volatile int gfx_fpedit; gfx_fpedit = 1; }
            else if (!strcmp(w, "trace")) thread_trace_main(200, "run/trace.tsv");
            else if (!strncmp(w, "log:", 4)) g_log_level = atoi(w + 4);
            else if (!strncmp(w, "stick:", 6)) {   // stick:lx,ly,rx,ry,ms  (0..255, middle 128)
                unsigned a = 128, b = 128, p = 128, q = 128, ms = 200;
                sscanf(w + 6, "%u,%u,%u,%u,%u", &a, &b, &p, &q, &ms);
                ctl_stick = (a & 255) << 24 | (b & 255) << 16 | (p & 255) << 8 | (q & 255);
                plat_usleep(ms * 1000);
                ctl_stick = 0x80808080;
            }
            else if (!strncmp(w, "peek:", 5)) {
                u32 a = (u32)strtoul(w + 5, NULL, 16);
                LOGW("[peek] %08x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", a, rd32(a), rd32(a + 4),
                     rd32(a + 8), rd32(a + 12), rd32(a + 16), rd32(a + 20), rd32(a + 24), rd32(a + 28), rd32(a + 32), rd32(a + 36),
                     rd32(a + 40), rd32(a + 44), rd32(a + 48), rd32(a + 52), rd32(a + 56), rd32(a + 60));
            }
            for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
                if (!strcmp(w, names[k].name)) {
                    ctl_bits = names[k].bit; plat_usleep(150000);
                    ctl_bits = 0; plat_usleep(250000);
                }
        }
    }
    return NULL;
}
void input_ctl_init(void) {
    static plat_thread th;
    char *p = getenv("ACVD_CTL");
    if (p) plat_thread_create(&th, ctl_main, p, 0);
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XGAMEPAD;
typedef struct { DWORD dwPacketNumber; XGAMEPAD Gamepad; } XSTATE;
typedef DWORD(WINAPI *XGetState)(DWORD, XSTATE *);
static XGetState xget;
static int xinit;

static uint8_t axis(SHORT v, int invert) {
    int a = v / 256 + 128;
    if (invert) a = 255 - a;
    if (a > 118 && a < 138) a = 128;   // dead zone
    return (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : a);
}

static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

void input_poll(int port, PadState *s) {
    memset(s, 0, sizeof *s);
    s->lx = s->ly = s->rx = s->ry = 128;
    if (port != 0) return;
    s->connected = 1;
    if (nscript < 0) script_init();
    if (!xinit) {
        xinit = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        if (m) xget = (XGetState)GetProcAddress(m, "XInputGetState");
    }
    XSTATE x;
    if (xget && xget(0, &x) == 0) {
        WORD w = x.Gamepad.wButtons;
        static const struct { WORD x; uint16_t p; } map[] = {
            {0x0001, PAD_UP}, {0x0002, PAD_DOWN}, {0x0004, PAD_LEFT}, {0x0008, PAD_RIGHT}, {0x0010, PAD_START},
            {0x0020, PAD_SELECT}, {0x0040, PAD_L3}, {0x0080, PAD_R3}, {0x0100, PAD_L1}, {0x0200, PAD_R1},
            {0x1000, PAD_CROSS}, {0x2000, PAD_CIRCLE}, {0x4000, PAD_SQUARE}, {0x8000, PAD_TRIANGLE},
        };
        for (size_t k = 0; k < sizeof map / sizeof map[0]; k++)
            if (w & map[k].x) s->buttons |= map[k].p;
        s->l2 = x.Gamepad.bLeftTrigger;
        s->r2 = x.Gamepad.bRightTrigger;
        if (s->l2 > 30) s->buttons |= PAD_L2;
        if (s->r2 > 30) s->buttons |= PAD_R2;
        s->lx = axis(x.Gamepad.sThumbLX, 0);
        s->ly = axis(x.Gamepad.sThumbLY, 1);
        s->rx = axis(x.Gamepad.sThumbRX, 0);
        s->ry = axis(x.Gamepad.sThumbRY, 1);
    }
    // keyboard only when one of our windows is in front
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid == GetCurrentProcessId()) {
        static const struct { int vk; uint16_t p; } km[] = {
            {VK_UP, PAD_UP}, {VK_DOWN, PAD_DOWN}, {VK_LEFT, PAD_LEFT}, {VK_RIGHT, PAD_RIGHT}, {VK_RETURN, PAD_START},
            {VK_BACK, PAD_SELECT}, {'Z', PAD_L3}, {'C', PAD_R3}, {'Q', PAD_L1}, {'E', PAD_R1}, {'1', PAD_L2}, {'3', PAD_R2},
            {'K', PAD_CROSS}, {'L', PAD_CIRCLE}, {'J', PAD_SQUARE}, {'I', PAD_TRIANGLE},
        };
        for (size_t k = 0; k < sizeof km / sizeof km[0]; k++)
            if (key(km[k].vk)) s->buttons |= km[k].p;
        if (key('1')) s->l2 = 255;
        if (key('3')) s->r2 = 255;
        if (key('A')) s->lx = 0;
        if (key('D')) s->lx = 255;
        if (key('W')) s->ly = 0;
        if (key('S')) s->ly = 255;
        if (key(VK_NUMPAD4)) s->rx = 0;
        if (key(VK_NUMPAD6)) s->rx = 255;
        if (key(VK_NUMPAD8)) s->ry = 0;
        if (key(VK_NUMPAD5)) s->ry = 255;
    }
    script_apply(s);
}
#else
// Android: the activity (android/main.c) feeds the gamepad state. Presses are latched until the game has polled once, so a
// tap shorter than a frame is not lost.
static pthread_mutex_t feed_lock = PTHREAD_MUTEX_INITIALIZER;
static PadState fed = {1, 0, 128, 128, 128, 128, 0, 0};
static uint16_t latched;
void input_feed(const PadState *s) {
    pthread_mutex_lock(&feed_lock);
    latched |= s->buttons & ~fed.buttons;
    fed = *s;
    pthread_mutex_unlock(&feed_lock);
}
void input_poll(int port, PadState *s) {
    memset(s, 0, sizeof *s);
    s->lx = s->ly = s->rx = s->ry = 128;
    if (port != 0) return;
    if (nscript < 0) script_init();
    pthread_mutex_lock(&feed_lock);
    *s = fed;
    s->buttons |= latched;
    latched = 0;
    pthread_mutex_unlock(&feed_lock);
    s->connected = 1;
    script_apply(s);
}
#endif

#ifndef __ANDROID__
// PC test build: no text box, answer with ACVD_OSK_TEXT (or the initial text / "PILOT")
#include "osk.h"
void osk_open(const uint16_t *title, const uint16_t *init, int limit) {
    (void)title;
    uint16_t t[OSK_MAX];
    int n = 0;
    const char *e = getenv("ACVD_OSK_TEXT");
    if (!e && init[0]) { while (init[n]) { t[n] = init[n]; n++; } }
    else for (e = e ? e : "PILOT"; e[n] && n < limit && n < OSK_MAX - 1; n++) t[n] = (uint8_t)e[n];
    osk_done(0, t, n);
}
void osk_close(void) {}
#endif
