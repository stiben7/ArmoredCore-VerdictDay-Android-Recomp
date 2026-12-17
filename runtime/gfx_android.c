// Android window + Vulkan loader. The activity thread hands windows over with gfx_android_set_window(); the RSX thread picks
// them up between frames. A custom Adreno driver (Turnip) unpacked by GameActivity is opened with libadrenotools:
// ACVD_DRIVER_DIR / ACVD_DRIVER_NAME, otherwise the system's driver is used.
#ifdef __ANDROID__
#include "gfx_vk.h"
#include "rt.h"
#include <android/native_window.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static ANativeWindow *want, *have;   // requested by the activity / used by the surface
static int running;                  // the RSX thread follows window changes

// Activity thread. Returns only once the RSX thread has let go of the old window (it is destroyed after we return).
void gfx_android_set_window(ANativeWindow *w) {
    pthread_mutex_lock(&lock);
    if (w) ANativeWindow_acquire(w);
    ANativeWindow *old = want;
    want = w;
    pthread_cond_broadcast(&changed);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    while (running && old && have == old && old != w)
        if (pthread_cond_timedwait(&changed, &lock, &ts)) break;
    pthread_mutex_unlock(&lock);
    if (old) ANativeWindow_release(old);
}

static void *open_driver(void) {
    const char *dir = getenv("ACVD_DRIVER_DIR"), *name = getenv("ACVD_DRIVER_NAME");
    if (!dir || !name) return NULL;
    Dl_info self = {0};
    if (!dladdr((void *)open_driver, &self) || !self.dli_fname) return NULL;
    char hooks[600], d[600];
    snprintf(hooks, sizeof hooks, "%s", self.dli_fname);
    char *e = strrchr(hooks, '/');
    if (!e) return NULL;
    e[1] = 0;
    snprintf(d, sizeof d, "%s/", dir);
    void *(*open)(int, int, const char *, const char *, const char *, const char *, const char *, void **) = NULL;
    void *tools = dlopen("libadrenotools.so", RTLD_NOW);
    if (tools) *(void **)&open = dlsym(tools, "adrenotools_open_libvulkan");
    void *lib = open ? open(RTLD_NOW, 1 /* ADRENOTOOLS_DRIVER_CUSTOM */, NULL, hooks, d, name, NULL, NULL) : NULL;
    if (lib) LOGW("[gfx] custom driver %s%s", d, name);
    else { const char *err = dlerror(); LOGE("[gfx] custom driver %s%s can't be opened (%s), using the system's", d, name, err ? err : "no details"); }
    return lib;
}

PFN_vkGetInstanceProcAddr vkplat_init(int width, int height, const char **ext) {
    (void)width; (void)height;
    void *lib = open_driver();
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW);
    if (!lib) return NULL;
    *ext = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    pthread_mutex_lock(&lock);
    running = 1;
    pthread_mutex_unlock(&lock);
    return (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
}

int vkplat_window_changed(void) {
    pthread_mutex_lock(&lock);
    int r = have != want;
    pthread_mutex_unlock(&lock);
    return r;
}

int vkplat_surface(VkInstance inst, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR *out) {
    int r = -1;
    pthread_mutex_lock(&lock);
    have = want;
    if (have) {
        VkAndroidSurfaceCreateInfoKHR i = {VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        i.window = have;
        PFN_vkCreateAndroidSurfaceKHR f = (PFN_vkCreateAndroidSurfaceKHR)gipa(inst, "vkCreateAndroidSurfaceKHR");
        r = f && f(inst, &i, NULL, out) == VK_SUCCESS ? 0 : -1;
        LOGW("[gfx] window %dx%d%s", ANativeWindow_getWidth(have), ANativeWindow_getHeight(have), r ? ": no surface" : "");
    }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return r;
}

void vkplat_size(int *w, int *h) {
    pthread_mutex_lock(&lock);
    *w = have ? ANativeWindow_getWidth(have) : 0;
    *h = have ? ANativeWindow_getHeight(have) : 0;
    pthread_mutex_unlock(&lock);
}

void vkplat_pump(void) {}
#endif
