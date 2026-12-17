// Windows window + Vulkan loader for the PC build. The window lives on the RSX thread; messages are pumped on every flip.
#ifdef _WIN32
#include "gfx_vk.h"
#include "rt.h"

static HWND hwnd;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { ExitProcess(0); }
    return DefWindowProcA(h, m, w, l);
}

PFN_vkGetInstanceProcAddr vkplat_init(int width, int height, const char **ext) {
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib) return NULL;
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ACVDWindow";
    RegisterClassA(&wc);
    RECT r = {0, 0, width, height};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowA("ACVDWindow", "Armored Core: Verdict Day (recomp)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                         CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return NULL;
    *ext = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
    return (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
}

int vkplat_window_changed(void) { return 0; }

int vkplat_surface(VkInstance inst, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR *out) {
    VkWin32SurfaceCreateInfoKHR i = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    i.hinstance = GetModuleHandleA(NULL);
    i.hwnd = hwnd;
    PFN_vkCreateWin32SurfaceKHR f = (PFN_vkCreateWin32SurfaceKHR)gipa(inst, "vkCreateWin32SurfaceKHR");
    return f && f(inst, &i, NULL, out) == VK_SUCCESS ? 0 : -1;
}

void vkplat_size(int *w, int *h) {
    RECT r;
    GetClientRect(hwnd, &r);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

void vkplat_pump(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}
#endif
