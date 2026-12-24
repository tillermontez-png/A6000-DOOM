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

// ---- native trace (STDIO only, INTERNAL /data) -----------------------------
// This stripped Sony bionic does NOT export the raw POSIX syscall wrappers
// open()/read()/write()/close() as dynamic symbols, so importing them made the
// .so fail to load. We trace using ONLY stdio (fopen/fprintf/fflush/fclose),
// which IS exported and load-safe.
//
// Build #7 traced to the SD card and the file stayed empty even though the
// engine reached nativeCreate: the card is a FUSE mount, so stdio data that
// fflush reports as written is lost when the process crashes before the fuse
// daemon syncs it. Build #8 therefore traces to the INTERNAL app data dir
// (/data, a real ext partition) which survives a hard crash, and OPENS + CLOSES
// the file on every line so each marker is durably on disk. Name is 8.3-safe.
#define DC_TRACE_PRIMARY  "/data/data/com.doomcam/NTR8.TXT"
#define DC_TRACE_FALLBACK "/mnt/sdcard/NTR8.TXT"

static int dc_first = 1;

/* External linkage so instrumented doomgeneric sources can call it (build #9). */
void dc_trace(const char *s)
{
    int saved_errno = errno;
    FILE *f = fopen(DC_TRACE_PRIMARY, dc_first ? "w" : "a");
    if (!f) f = fopen(DC_TRACE_FALLBACK, dc_first ? "w" : "a");
    if (!f) {
        __android_log_print(ANDROID_LOG_ERROR, "doomcam",
                            "TRACE fopen failed errno=%d marker=%s", errno, s);
        errno = saved_errno;
        return;
    }
    dc_first = 0;
    fprintf(f, "%s\n", s);
    fflush(f);
    fclose(f);
    errno = saved_errno;
}

static void trace_init(void)
{
    dc_first = 1;
    dc_trace("=== DOOMCAM BUILD 8 ===");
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

void DG_Init(void) { LOGI("DG_Init %dx%d", DOOMGENERIC_RESX, DOOMGENERIC_RESY); }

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
    trace_init();
    TRACE("N00 nativeCreate enter");

    const char *iwad = (*env)->GetStringUTFChars(env, jIwad, NULL);
    if (!iwad) { TRACE("N01 IWAD JNI null"); return; }
    TRACE("N01 IWAD ok");
    const char *work = (*env)->GetStringUTFChars(env, jWork, NULL);
    if (!work) { TRACE("N02 WORK JNI null"); (*env)->ReleaseStringUTFChars(env, jIwad, iwad); return; }
    TRACE("N02 WORK ok");

    // Doom writes default.cfg and savegames relative to $HOME / cwd.
    if (setenv("HOME", work, 1) != 0) TRACE("N03 setenv failed");
    TRACE("N03 setenv done");
    if (chdir(work) != 0) TRACE("N04 chdir failed");
    TRACE("N04 chdir done");

    // NOTE: stdout/stderr redirection is SKIPPED. freopen(stdout) crashed this
    // firmware's bionic, and the fd-level dup2 needs open() which this libc does
    // not export (it makes the .so fail to load). Doom's own prints go to the
    // default stdout (/dev/null on Android); we rely on our stdio NTRACE markers.
    TRACE("N05 stdout redirect skipped");

    // argv must outlive this call: doomgeneric keeps the pointers in myargv.
    static char *argv[5];
    argv[0] = strdup("doom");
    argv[1] = strdup("-iwad");
    argv[2] = strdup(iwad);
    argv[3] = strdup("-nomusic");   // harmless; there is no music backend anyway
    argv[4] = NULL;

    TRACE("N06 argv ready");
    TRACE("N07 before doomgeneric_Create");
    doomgeneric_Create(4, argv);
    TRACE("N08 doomgeneric_Create returned (init OK)");

    (*env)->ReleaseStringUTFChars(env, jIwad, iwad);
    (*env)->ReleaseStringUTFChars(env, jWork, work);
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
