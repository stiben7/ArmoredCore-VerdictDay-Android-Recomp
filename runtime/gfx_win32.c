// Windows window + OpenGL 4.3 core context for the host build. The window lives on the RSX thread, which is
// the only thread that issues GL calls; messages are pumped on every present.
#include "gl_api.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

static HWND hwnd;
static HDC hdc;
static HGLRC glrc;
static HMODULE gl32;

typedef HGLRC(WINAPI *PFNCREATECTX)(HDC, HGLRC, const int *);
typedef BOOL(WINAPI *PFNSWAPINTERVAL)(int);

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { ExitProcess(0); }
    return DefWindowProcA(h, m, w, l);
}

void *glplat_proc(const char *name) {
    void *p = (void *)wglGetProcAddress(name);
    if (!p || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) p = (void *)GetProcAddress(gl32, name);
    return p;
}

int glplat_is_es(void) { return 0; }

int glplat_init(int width, int height) {
    gl32 = LoadLibraryA("opengl32.dll");
    if (!gl32) return -1;
    WNDCLASSA wc = {0};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ACVDWindow";
    RegisterClassA(&wc);
    RECT r = {0, 0, width, height};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowA("ACVDWindow", "Armored Core: Verdict Day (recomp)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                         CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return -1;
    hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd = {sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(hdc, &pfd);
    if (!pf || !SetPixelFormat(hdc, pf, &pfd)) return -1;
    HGLRC tmp = wglCreateContext(hdc);
    if (!tmp || !wglMakeCurrent(hdc, tmp)) return -1;
    PFNCREATECTX create = (PFNCREATECTX)wglGetProcAddress("wglCreateContextAttribsARB");
    if (create) {
        const int attr[] = {0x2091, 4, 0x2092, 3, 0x9126, 0x1, 0};   // major 4, minor 3, core profile
        glrc = create(hdc, NULL, attr);
    }
    if (glrc) {
        wglMakeCurrent(NULL, NULL);
        wglDeleteContext(tmp);
        wglMakeCurrent(hdc, glrc);
    } else {
        glrc = tmp;
    }
    PFNSWAPINTERVAL swap = (PFNSWAPINTERVAL)wglGetProcAddress("wglSwapIntervalEXT");
    if (swap) swap(0);   // the game paces itself on vblank / flip
    return 0;
}

void glplat_present(void) {
    SwapBuffers(hdc);
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

void glplat_size(int *w, int *h) {
    RECT r;
    GetClientRect(hwnd, &r);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}
#elif !defined(__ANDROID__)
// no window system on this platform: the backend stays disabled (Android: gfx_android.c)
int glplat_init(int width, int height) { (void)width; (void)height; return -1; }
void *glplat_proc(const char *name) { (void)name; return 0; }
int glplat_is_es(void) { return 1; }
void glplat_present(void) {}
void glplat_size(int *w, int *h) { *w = *h = 0; }
#endif
