// Android EGL + OpenGL ES 3.2 surface. The GL context lives on the RSX thread; the activity thread hands windows over
// with gfx_android_set_window(). While there is no window (app in background) the context stays on a 1x1 pbuffer.
#ifdef __ANDROID__
#include "gl_api.h"
#include "rt.h"
#include <EGL/egl.h>
#include <android/native_window.h>
#include <time.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static ANativeWindow *want, *have;   // requested by the activity / used by the surface
static int running;                  // the RSX thread has a context and will follow window changes
static EGLDisplay dpy;
static EGLConfig cfg;
static EGLContext ctx;
static EGLSurface surf = EGL_NO_SURFACE, pbuf = EGL_NO_SURFACE;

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

// RSX thread, lock held
static void follow_window(void) {
    if (have == want) return;
    eglMakeCurrent(dpy, pbuf, pbuf, ctx);
    if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
    surf = EGL_NO_SURFACE;
    have = want;
    if (have) {
        surf = eglCreateWindowSurface(dpy, cfg, have, NULL);
        if (surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) LOGE("[gfx] window surface failed: 0x%x", eglGetError());
        eglSwapInterval(dpy, 0);   // the game paces itself on vblank / flip
        LOGW("[gfx] window %dx%d", ANativeWindow_getWidth(have), ANativeWindow_getHeight(have));
    }
    pthread_cond_broadcast(&changed);
}

int glplat_init(int width, int height) {
    (void)width; (void)height;
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, NULL, NULL)) return -1;
    const EGLint ca[] = {EGL_RENDERABLE_TYPE, 0x40 /* ES3 */, EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) { LOGE("[gfx] no EGL config"); return -1; }
    const EGLint xa[] = {0x3098 /* major */, 3, 0x30FB /* minor */, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT) { LOGE("[gfx] no ES 3.2 context: 0x%x", eglGetError()); return -1; }
    const EGLint pa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    pbuf = eglCreatePbufferSurface(dpy, cfg, pa);
    if (!eglMakeCurrent(dpy, pbuf, pbuf, ctx)) { LOGE("[gfx] eglMakeCurrent: 0x%x", eglGetError()); return -1; }
    pthread_mutex_lock(&lock);
    running = 1;
    follow_window();
    pthread_mutex_unlock(&lock);
    return 0;
}

void *glplat_proc(const char *name) { return (void *)eglGetProcAddress(name); }
int glplat_is_es(void) { return 1; }

void glplat_present(void) {
    if (surf != EGL_NO_SURFACE) eglSwapBuffers(dpy, surf);
    pthread_mutex_lock(&lock);
    follow_window();
    pthread_mutex_unlock(&lock);
}

void glplat_size(int *w, int *h) {
    EGLint a = 1, b = 1;
    if (surf != EGL_NO_SURFACE) { eglQuerySurface(dpy, surf, EGL_WIDTH, &a); eglQuerySurface(dpy, surf, EGL_HEIGHT, &b); }
    *w = a;
    *h = b;
}
#endif
