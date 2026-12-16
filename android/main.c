// Android entry (NativeActivity): runs the game on its own thread, hands the window to the renderer and feeds the gamepad.
// Game files (the owner's own copy, never part of the APK or the repo) are looked up in the app's files folder on the
// SD card first, then on internal storage:  EBOOT.elf  disc/PS3_GAME/...  sdata/PS3_GAME/...  hdd0/
// The log goes to log.txt there. An optional env.txt (KEY=VALUE lines) sets the ACVD_* debug variables.
#include "../runtime/input.h"
#include "../runtime/osk.h"
#include <android/input.h>
#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAG "acvd"
int acvd_main(int argc, char **argv);
void gfx_android_set_window(ANativeWindow *w);

static char dir[512];
static struct android_app *the_app;

// last folder with EBOOT.elf from Context.getExternalFilesDirs(null); removable storage comes after internal
static int find_dir(struct android_app *app) {
    JNIEnv *e;
    JavaVM *vm = app->activity->vm;
    if ((*vm)->AttachCurrentThread(vm, &e, NULL)) return 0;
    jclass c = (*e)->GetObjectClass(e, app->activity->clazz);
    jmethodID m = (*e)->GetMethodID(e, c, "getExternalFilesDirs", "(Ljava/lang/String;)[Ljava/io/File;");
    jobjectArray a = (*e)->CallObjectMethod(e, app->activity->clazz, m, NULL);
    int found = 0, n = a ? (*e)->GetArrayLength(e, a) : 0;
    for (int k = n - 1; k >= 0 && !found; k--) {
        jobject f = (*e)->GetObjectArrayElement(e, a, k);
        if (!f) continue;
        jmethodID p = (*e)->GetMethodID(e, (*e)->GetObjectClass(e, f), "getAbsolutePath", "()Ljava/lang/String;");
        jstring s = (*e)->CallObjectMethod(e, f, p);
        const char *u = (*e)->GetStringUTFChars(e, s, NULL);
        char t[600];
        snprintf(t, sizeof t, "%s/EBOOT.elf", u);
        snprintf(dir, sizeof dir, "%s", u);
        found = access(t, R_OK) == 0;
        __android_log_print(ANDROID_LOG_INFO, TAG, "%s: %s", u, found ? "game found" : "no EBOOT.elf");
        (*e)->ReleaseStringUTFChars(e, s, u);
    }
    (*vm)->DetachCurrentThread(vm);
    return found;
}

// ---- text entry: GameActivity shows an Android text box and calls nativeText when it closes
static void call_activity(const char *name, const uint16_t *title, const uint16_t *init, int limit) {
    JNIEnv *e;
    JavaVM *vm = the_app->activity->vm;
    int attached = (*vm)->GetEnv(vm, (void **)&e, JNI_VERSION_1_6) != JNI_OK;
    if (attached && (*vm)->AttachCurrentThread(vm, &e, NULL)) return;
    jobject act = the_app->activity->clazz;
    jclass c = (*e)->GetObjectClass(e, act);
    if (title) {
        int a = 0, b = 0;
        while (title[a]) a++;
        while (init[b]) b++;
        jmethodID m = (*e)->GetMethodID(e, c, name, "(Ljava/lang/String;Ljava/lang/String;I)V");
        (*e)->CallVoidMethod(e, act, m, (*e)->NewString(e, title, a), (*e)->NewString(e, init, b), (jint)limit);
    } else (*e)->CallVoidMethod(e, act, (*e)->GetMethodID(e, c, name, "()V"));
    if ((*e)->ExceptionCheck(e)) { (*e)->ExceptionDescribe(e); (*e)->ExceptionClear(e); }
    if (attached) (*vm)->DetachCurrentThread(vm);
}
void osk_open(const uint16_t *title, const uint16_t *init, int limit) { call_activity("openKeyboard", title, init, limit); }
void osk_close(void) { call_activity("closeKeyboard", NULL, NULL, 0); }
JNIEXPORT void JNICALL Java_io_github_stiben7_acvdrecomp_GameActivity_nativeText(JNIEnv *e, jclass c, jboolean cancelled, jstring s) {
    (void)c;
    const jchar *t = (*e)->GetStringChars(e, s, NULL);
    osk_done(cancelled, t, (*e)->GetStringLength(e, s));
    (*e)->ReleaseStringChars(e, s, t);
}

static void load_env(void) {
    FILE *f = fopen("env.txt", "r");
    char l[1024];
    while (f && fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *q = strchr(l, '=');
        if (q && l[0] != '#') { *q = 0; setenv(l, q + 1, 1); }
    }
    if (f) fclose(f);
}

static void *game_thread(void *arg) {
    (void)arg;
    char *argv[] = {"acvd", "EBOOT.elf", "disc", "hdd0", "sdata", NULL};
    int r = acvd_main(5, argv);
    __android_log_print(ANDROID_LOG_INFO, TAG, "game returned %d", r);
    _exit(0);
}

static uint16_t key_bit(int32_t k) {
    switch (k) {
    case AKEYCODE_BUTTON_A: return PAD_CROSS;
    case AKEYCODE_BUTTON_B: return PAD_CIRCLE;
    case AKEYCODE_BUTTON_X: return PAD_SQUARE;
    case AKEYCODE_BUTTON_Y: return PAD_TRIANGLE;
    case AKEYCODE_BUTTON_L1: return PAD_L1;
    case AKEYCODE_BUTTON_R1: return PAD_R1;
    case AKEYCODE_BUTTON_L2: return PAD_L2;
    case AKEYCODE_BUTTON_R2: return PAD_R2;
    case AKEYCODE_BUTTON_THUMBL: return PAD_L3;
    case AKEYCODE_BUTTON_THUMBR: return PAD_R3;
    case AKEYCODE_BUTTON_START: return PAD_START;
    case AKEYCODE_BUTTON_SELECT: return PAD_SELECT;
    case AKEYCODE_DPAD_UP: return PAD_UP;
    case AKEYCODE_DPAD_DOWN: return PAD_DOWN;
    case AKEYCODE_DPAD_LEFT: return PAD_LEFT;
    case AKEYCODE_DPAD_RIGHT: return PAD_RIGHT;
    }
    return 0;
}

static uint8_t stick(float v) {
    if (v > -0.08f && v < 0.08f) return 128;
    int a = (int)(128 + v * 127.5f);
    return (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : a);
}

static PadState s = {1, 0, 128, 128, 128, 128, 0, 0};
static uint16_t keys, hat, trig;

static int32_t on_input(struct android_app *app, AInputEvent *e) {
    (void)app;
    if (AInputEvent_getType(e) == AINPUT_EVENT_TYPE_KEY) {
        uint16_t b = key_bit(AKeyEvent_getKeyCode(e));
        if (!b) return AKeyEvent_getKeyCode(e) == AKEYCODE_BACK;   // Back must not close the game
        if (AKeyEvent_getAction(e) == AKEY_EVENT_ACTION_DOWN) keys |= b; else keys &= ~b;
    } else if (AInputEvent_getSource(e) & AINPUT_SOURCE_CLASS_JOYSTICK) {
#define AX(a) AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_##a, 0)
        s.lx = stick(AX(X)); s.ly = stick(AX(Y)); s.rx = stick(AX(Z)); s.ry = stick(AX(RZ));
        float l = AX(LTRIGGER) > AX(BRAKE) ? AX(LTRIGGER) : AX(BRAKE), r = AX(RTRIGGER) > AX(GAS) ? AX(RTRIGGER) : AX(GAS);
        s.l2 = (uint8_t)(l * 255); s.r2 = (uint8_t)(r * 255);
        trig = (l > 0.12f ? PAD_L2 : 0) | (r > 0.12f ? PAD_R2 : 0);
        hat = (AX(HAT_X) < -0.5f ? PAD_LEFT : 0) | (AX(HAT_X) > 0.5f ? PAD_RIGHT : 0) |
              (AX(HAT_Y) < -0.5f ? PAD_UP : 0) | (AX(HAT_Y) > 0.5f ? PAD_DOWN : 0);
    } else return 0;
    s.buttons = keys | hat | trig;
    PadState o = s;
    if ((o.buttons & PAD_L2) && !o.l2) o.l2 = 255;   // digital-only triggers
    if ((o.buttons & PAD_R2) && !o.r2) o.r2 = 255;
    input_feed(&o);
    return 1;
}

static void on_cmd(struct android_app *app, int32_t cmd) {
    static int started;
    if (cmd == APP_CMD_INIT_WINDOW) {
        gfx_android_set_window(app->window);
        if (!started && dir[0]) {
            started = 1;
            pthread_t t;
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 64u << 20);
            pthread_create(&t, &a, game_thread, NULL);
        }
    } else if (cmd == APP_CMD_LOST_FOCUS) {   // dialog or home screen in front: release everything held
        static const PadState idle = {1, 0, 128, 128, 128, 128, 0, 0};
        s = idle;
        keys = hat = trig = 0;
        input_feed(&idle);
    } else if (cmd == APP_CMD_TERM_WINDOW) {
        gfx_android_set_window(NULL);
    }
}

void android_main(struct android_app *app) {
    the_app = app;
    if (find_dir(app) && !chdir(dir)) {
        rename("log.txt", "log_prev.txt");
        if (!freopen("log.txt", "w", stderr)) __android_log_print(ANDROID_LOG_WARN, TAG, "cannot write log.txt");
        mkdir("run", 0775);
        mkdir("hdd0", 0775);
        load_env();
    } else {
        __android_log_print(ANDROID_LOG_ERROR, TAG, "game files not found: copy them to the app's files folder");
        dir[0] = 0;
    }
    ANativeActivity_setWindowFlags(app->activity, 0x80 /* KEEP_SCREEN_ON */, 0);
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    while (!app->destroyRequested) {
        struct android_poll_source *src = NULL;
        int ev;
        if (ALooper_pollOnce(-1, NULL, &ev, (void **)&src) >= 0 && src) src->process(app, src);
    }
    _exit(0);
}
