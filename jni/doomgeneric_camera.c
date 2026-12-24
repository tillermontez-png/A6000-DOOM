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
#include <signal.h>
#include <ucontext.h>

#include "doomgeneric/doomgeneric.h"

// ---- crash diagnostics -----------------------------------------------------
// The camera firmware has no logcat/tombstones, and the engine crashes hard
// inside init with no readable trace. These helpers use ONLY raw syscalls
// (open/write) -- never stdio -- so they stay valid even if stdout's FILE* is
// corrupt (a suspected cross-firmware bionic __sF layout mismatch). Everything
// is appended to /mnt/sdcard/DOOMTRACE.TXT, readable over Mass Storage.
#define TRACE_PATH "/mnt/sdcard/DOOMTRACE.TXT"

static void craw(const char *msg)
{
    int fd = open(TRACE_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    size_t n = 0; while (msg[n]) n++;
    write(fd, msg, n);
    write(fd, "\n", 1);
    close(fd);
}

static void craw_hex(const char *label, unsigned long v)
{
    char buf[64]; int i = 0;
    while (label[i] && i < 40) { buf[i] = label[i]; i++; }
    buf[i++] = '0'; buf[i++] = 'x';
    const char *hx = "0123456789abcdef";
    for (int s = 28; s >= 0; s -= 4) buf[i++] = hx[(v >> s) & 0xf];
    buf[i] = 0;
    craw(buf);
}

static void crash_handler(int sig, siginfo_t *si, void *uc)
{
    craw("=== CRASH ===");
    craw_hex("signal=", (unsigned long)sig);
    craw_hex("fault_addr=", (unsigned long)(si ? si->si_addr : 0));
    ucontext_t *u = (ucontext_t *)uc;
    if (u) {
        craw_hex("pc=", (unsigned long)u->uc_mcontext.arm_pc);
        craw_hex("lr=", (unsigned long)u->uc_mcontext.arm_lr);
        craw_hex("sp=", (unsigned long)u->uc_mcontext.arm_sp);
    }
    // dump /proc/self/maps so pc can be mapped back to libdoomcam.so + offset
    int mf = open("/proc/self/maps", O_RDONLY);
    if (mf >= 0) {
        int tf = open(TRACE_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (tf >= 0) {
            char b[1024]; int r;
            craw("--- maps ---");
            while ((r = read(mf, b, sizeof(b))) > 0) write(tf, b, r);
            close(tf);
        }
        close(mf);
    }
    _exit(42);
}

static void install_crash_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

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
    craw("nativeCreate: enter");
    install_crash_handler();
    craw("nativeCreate: handler installed");

    const char *iwad = (*env)->GetStringUTFChars(env, jIwad, NULL);
    const char *work = (*env)->GetStringUTFChars(env, jWork, NULL);
    char path[512];
    craw("nativeCreate: got strings");

    // Doom writes default.cfg and savegames relative to $HOME / cwd.
    setenv("HOME", work, 1);
    if (chdir(work) != 0) LOGE("chdir(%s) failed", work);
    craw("nativeCreate: setenv+chdir done");

    // Doom talks to stdout/stderr, which Android discards -- including the
    // I_Error message that precedes exit(-1). Point both at a file on the card
    // so failures leave a readable trace. Unbuffered, so nothing is lost when
    // Doom calls exit() from inside I_Error.
    snprintf(path, sizeof(path), "%s/DOOMOUT.TXT", work);
    craw("nativeCreate: before freopen(stdout)");
    if (freopen(path, "w", stdout) != NULL) {
        setvbuf(stdout, NULL, _IONBF, 0);
        dup2(fileno(stdout), 2);          /* stderr -> same file */
        LOGI("stdout/stderr -> %s", path);
    } else {
        LOGE("could not open %s", path);
    }
    craw("nativeCreate: after freopen(stdout)");
    atexit(on_doom_exit);

    // argv must outlive this call: doomgeneric keeps the pointers in myargv.
    static char *argv[5];
    argv[0] = strdup("doom");
    argv[1] = strdup("-iwad");
    argv[2] = strdup(iwad);
    argv[3] = strdup("-nomusic");   // harmless; there is no music backend anyway
    argv[4] = NULL;

    craw("nativeCreate: before doomgeneric_Create");
    LOGI("doomgeneric_Create iwad=%s cwd=%s", iwad, work);
    doomgeneric_Create(4, argv);
    LOGI("doomgeneric_Create returned");
    craw("nativeCreate: after doomgeneric_Create (OK!)");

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
