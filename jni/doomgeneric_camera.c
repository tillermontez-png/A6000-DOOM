// doomgeneric platform layer for Sony PMCA cameras (Android 2.3.7 / ARMv7).
//
// Design: the Java render thread drives everything.
//   nativeCreate()  -> doomgeneric_Create()  (D_DoomMain, returns after init)
//   nativeTick()    -> doomgeneric_Tick()    (exactly one frame)
//   nativeBlit(bmp) -> copy DG_ScreenBuffer into an ARGB_8888 Bitmap
//   nativeKey()     -> push into the key queue DG_GetKey() drains
// Nothing here touches camera APIs; it is a plain Android NDK library.

#include <jni.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <errno.h>

#include "doomgeneric/doomgeneric.h"

// ---- Build 9: Java-backed native trace -------------------------------------
// Builds #7/#8 proved native libc fopen-for-write does NOTHING in this app:
// no trace file was ever created, on the card OR the internal /data partition,
// even though nativeCreate was entered (Java logged "J1"). Meanwhile Java file
// I/O to the card works fine (DOOMLOG). So we route native markers THROUGH JAVA:
// dc_trace calls the static DoomActivity.nativeLog(String), which appends to the
// card log. Valid ONLY on the render thread during nativeCreate() -- the cached
// JNIEnv/class ref are live for the whole synchronous nativeCreate call chain
// (doomgeneric_Create -> D_DoomMain -> ...). No native file I/O / printf here.
static JNIEnv   *dc_env = NULL;
static jclass    dc_cls = NULL;
static jmethodID dc_mid = NULL;

static int trace_init(JNIEnv *env)
{
    jclass cls;
    jmethodID mid;

    dc_env = NULL;
    dc_cls = NULL;
    dc_mid = NULL;

    cls = (*env)->FindClass(env, "com/doomcam/DoomActivity");
    if (cls == NULL || (*env)->ExceptionCheck(env)) {
        return 0;   // preserve exception for Java run() catch(Throwable)
    }

    mid = (*env)->GetStaticMethodID(env, cls, "nativeLog",
                                    "(Ljava/lang/String;)V");
    if (mid == NULL || (*env)->ExceptionCheck(env)) {
        (*env)->DeleteLocalRef(env, cls);
        return 0;
    }

    dc_cls = cls;
    dc_mid = mid;
    dc_env = env;
    return 1;
}

static void trace_end(void)
{
    JNIEnv *env = dc_env;
    jclass cls = dc_cls;
    dc_env = NULL;
    dc_cls = NULL;
    dc_mid = NULL;
    if (env != NULL && cls != NULL) {
        (*env)->DeleteLocalRef(env, cls);
    }
}

/* External linkage so instrumented doomgeneric sources can call it (build #10). */
void dc_trace(const char *s)
{
    JNIEnv *env = dc_env;
    jstring msg;

    if (env == NULL || dc_cls == NULL || dc_mid == NULL || s == NULL) {
        return;
    }
    if ((*env)->ExceptionCheck(env)) {
        return;   // never swallow an existing engine/JNI exception
    }

    msg = (*env)->NewStringUTF(env, s);
    if (msg == NULL || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (msg != NULL) (*env)->DeleteLocalRef(env, msg);
        return;
    }

    (*env)->CallStaticVoidMethod(env, dc_cls, dc_mid, msg);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, msg);
}

#define TRACE(s) dc_trace(s)

#define TAG "doomcam"

// ---- bionic compat ---------------------------------------------------------
// The A7S (Android 2.3) bionic libc does not export atof(); without it
// libdoomcam.so fails to load ("cannot locate 'atof'"). Provide a small,
// dependency-free implementation (no strtod) so the symbol resolves locally.
double atof(const char *s)
{
    if (!s) return 0.0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int sign = 1;
    if (*s == '-') { sign = -1; s++; } else if (*s == '+') { s++; }
    double r = 0.0;
    while (*s >= '0' && *s <= '9') { r = r * 10.0 + (*s - '0'); s++; }
    if (*s == '.') {
        s++;
        double frac = 1.0;
        while (*s >= '0' && *s <= '9') { frac *= 0.1; r += (*s - '0') * frac; s++; }
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        int esign = 1, e = 0;
        if (*s == '-') { esign = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { e = e * 10 + (*s - '0'); s++; }
        double p = 1.0;
        while (e-- > 0) p *= 10.0;
        if (esign < 0) r /= p; else r *= p;
    }
    return sign * r;
}

#define TAG "doomcam"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define KEYQ 64
static unsigned short s_q[KEYQ];
static void on_doom_exit(void);
static volatile unsigned int s_qr = 0, s_qw = 0;

// ---------------------------------------------------------------- DG_* hooks

void DG_Init(void)
{
    // Free checkpoint INSIDE doomgeneric_Create (called after M_FindResponseFile
    // + the DG_ScreenBuffer malloc, just before D_DoomMain). Routed via Java.
    TRACE("G00 DG_Init entered");
    if (DG_ScreenBuffer == NULL) TRACE("G01 ScreenBuffer NULL");
    else                         TRACE("G01 ScreenBuffer OK");
    TRACE("G02 DG_Init returning");
}

/* Doom's I_Error path ends in exit(-1); make that visible in logcat too. */
static void on_doom_exit(void)
{
    LOGE("doom called exit() -- see DOOMOUT.TXT on the card for I_Error text");
    fflush(NULL);
}

// No-op: Java pulls the frame after each tick via nativeBlit().
void DG_DrawFrame(void) { }

void DG_SetWindowTitle(const char *title) { (void)title; }

void DG_SleepMs(uint32_t ms) { usleep(ms * 1000); }

uint32_t DG_GetTicksMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    if (s_qr == s_qw) return 0;
    unsigned short d = s_q[s_qr % KEYQ];
    s_qr++;
    *pressed = (d >> 8) & 1;
    *key     = (unsigned char)(d & 0xff);
    return 1;
}

// ---------------------------------------------------------------------- JNI

#define JNIFN(name) Java_com_doomcam_DoomActivity_##name

JNIEXPORT void JNICALL JNIFN(nativeCreate)(JNIEnv *env, jobject thiz,
                                           jstring jIwad, jstring jWork)
{
    const char *iwad = NULL;
    const char *work = NULL;
    static char *argv[5];   // must outlive this call: doomgeneric keeps myargv
    (void)thiz;

    // Set up the Java trace channel FIRST. If it fails, the pending exception
    // is left for Java's run() catch(Throwable) to record in DOOMLOG.
    if (!trace_init(env)) return;

    TRACE("N00 BUILD 9 nativeCreate entered");

    iwad = (*env)->GetStringUTFChars(env, jIwad, NULL);
    if (!iwad) { TRACE("N01 IWAD JNI null"); goto cleanup; }
    TRACE("N01 IWAD ok");

    work = (*env)->GetStringUTFChars(env, jWork, NULL);
    if (!work) { TRACE("N02 WORK JNI null"); goto cleanup; }
    TRACE("N02 WORK ok");

    // Doom writes default.cfg and savegames relative to $HOME / cwd.
    if (setenv("HOME", work, 1) != 0) TRACE("N03 setenv FAILED");
    else                              TRACE("N03 setenv ok");
    if (chdir(work) != 0)             TRACE("N04 chdir FAILED");
    else                              TRACE("N04 chdir ok");

    // stdout/stderr redirection stays SKIPPED (freopen/dup2 are unsafe/unexported).
    TRACE("N05 stdout redirect skipped");

    argv[0] = strdup("doom");
    argv[1] = strdup("-iwad");
    argv[2] = strdup(iwad);
    argv[3] = strdup("-nomusic");   // harmless; there is no music backend anyway
    argv[4] = NULL;
    if (!argv[0] || !argv[1] || !argv[2] || !argv[3]) {
        jclass oom;
        TRACE("N06 strdup FAILED");
        oom = (*env)->FindClass(env, "java/lang/OutOfMemoryError");
        if (oom != NULL) {
            (*env)->ThrowNew(env, oom, "doom argv allocation failed");
            (*env)->DeleteLocalRef(env, oom);
        }
        goto cleanup;
    }
    TRACE("N06 argv ready");

    TRACE("N07 before doomgeneric_Create");
    doomgeneric_Create(4, argv);
    TRACE("N08 doomgeneric_Create returned (init OK)");

cleanup:
    if (work != NULL) (*env)->ReleaseStringUTFChars(env, jWork, work);
    if (iwad != NULL) (*env)->ReleaseStringUTFChars(env, jIwad, iwad);
    trace_end();
}

JNIEXPORT void JNICALL JNIFN(nativeTick)(JNIEnv *env, jobject thiz)
{
    doomgeneric_Tick();
}

JNIEXPORT void JNICALL JNIFN(nativeKey)(JNIEnv *env, jobject thiz,
                                        jint pressed, jint key)
{
    s_q[s_qw % KEYQ] = (unsigned short)(((pressed & 1) << 8) | (key & 0xff));
    s_qw++;
}

// Convert Doom's 0xAARRGGBB buffer into the Bitmap, expanding 2x on the way.
// Doing the scale here is nearly free; letting Canvas do it costs ~99 ms/frame
// because it converts and dithers into the surface's RGB_565 format.
// Supports a 565 destination (fast path, matches the camera's surface) and an
// 8888 destination (fallback; note Android's 8888 is byte order R,G,B,A, so
// R and B swap relative to Doom's word layout, and alpha must be forced).
JNIEXPORT void JNICALL JNIFN(nativeBlit)(JNIEnv *env, jobject thiz, jobject bmp)
{
    AndroidBitmapInfo info;
    void *pixels = NULL;
    const uint32_t *src;
    int x, y;

    if (AndroidBitmap_getInfo(env, bmp, &info) < 0) return;
    if (AndroidBitmap_lockPixels(env, bmp, &pixels) < 0) return;

    src = (const uint32_t *)DG_ScreenBuffer;
    if (src == NULL) { AndroidBitmap_unlockPixels(env, bmp); return; }

    if (info.format == ANDROID_BITMAP_FORMAT_RGB_565) {
        for (y = 0; y < DOOMGENERIC_RESY; y++) {
            const uint32_t *sp = src + y * DOOMGENERIC_RESX;
            uint16_t *r0 = (uint16_t *)((char *)pixels + (size_t)(2 * y)     * info.stride);
            uint16_t *r1 = (uint16_t *)((char *)pixels + (size_t)(2 * y + 1) * info.stride);
            for (x = 0; x < DOOMGENERIC_RESX; x++) {
                uint32_t p = sp[x];
                uint16_t c = (uint16_t)(((p >> 8) & 0xf800)    /* R 5 */
                                      | ((p >> 5) & 0x07e0)    /* G 6 */
                                      | ((p >> 3) & 0x001f));  /* B 5 */
                r0[2 * x] = c; r0[2 * x + 1] = c;
            }
            memcpy(r1, r0, (size_t)DOOMGENERIC_RESX * 2 * sizeof(uint16_t));
        }
    } else if (info.format == ANDROID_BITMAP_FORMAT_RGBA_8888) {
        for (y = 0; y < DOOMGENERIC_RESY; y++) {
            const uint32_t *sp = src + y * DOOMGENERIC_RESX;
            uint32_t *r0 = (uint32_t *)((char *)pixels + (size_t)(2 * y)     * info.stride);
            uint32_t *r1 = (uint32_t *)((char *)pixels + (size_t)(2 * y + 1) * info.stride);
            for (x = 0; x < DOOMGENERIC_RESX; x++) {
                uint32_t p = sp[x];
                uint32_t c = 0xff000000u
                           | ((p & 0x00ff0000u) >> 16)
                           |  (p & 0x0000ff00u)
                           | ((p & 0x000000ffu) << 16);
                r0[2 * x] = c; r0[2 * x + 1] = c;
            }
            memcpy(r1, r0, (size_t)DOOMGENERIC_RESX * 2 * sizeof(uint32_t));
        }
    }
    AndroidBitmap_unlockPixels(env, bmp);
}
