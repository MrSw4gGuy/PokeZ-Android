// Android host layer (runtime/platform.h). arm64.
//
// Android is Linux, so most of this is runtime/platform/linux.c unchanged. It is its own file rather than #ifdefs
// in that one because the differences are not cosmetic: bionic has no <execinfo.h>, an app cannot read
// /proc/self/pagemap, and it cannot start a child process at all. Each of those is noted where it bites.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/thermal.h>
#include <jni.h>
#include <math.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/ucontext.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>

#include "../paths.h"
#include "../platform.h"
#include "../settings.h"
#include "posix_log.h"

void rt_crash_explain(char *out, size_t n, const char *log_path);  // runtime/crash_explain.c

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// ---- page write tracking: not available to an app
// Linux does this with a userfaultfd in write-protect mode plus PAGEMAP_SCAN over /proc/self/pagemap. On Android
// /proc/<pid>/pagemap has been privileged since Android 10, and userfaultfd is reachable only through a seccomp
// hole most devices do not open. The callers already cope with no tracking (it is also how an older Linux kernel
// behaves), so this reports nothing rather than pretending.
void plat_write_tracking_off(const char *why) { (void)why; }
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    (void)addr, (void)size, (void)pages, (void)max, (void)page;
    return -1;
}
int plat_written_pages_peek(uint64_t addr, uint64_t size) { (void)addr; (void)size; return -1; }
bool plat_page_state(uint64_t addr, char *out, size_t n) { (void)addr; (void)out; (void)n; return false; }
void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
bool plat_mem_usage(uint64_t *process, uint64_t *guest) { (void)process; (void)guest; return false; }
void plat_sample_focus(void) {}

// ---- guest address space
// As on Linux: everything readable/writable from the start, MAP_NORESERVE so the untouched part of the window
// costs nothing. The window sits near 0x7000000000 (~481 GB), which fits a 39-bit user address space (512 GB) but
// not by much - MAP_FIXED_NOREPLACE makes a clash a clean failure instead of a silent relocation.
// On failure this says why, to logcat: the caller (reserve_guest_space in runtime/main.c) is a static
// constructor that runs during dlopen, long before any log file exists, and on Android it cannot re-exec to get a
// fresh layout the way the desktop does - so this is the only chance to find out what went wrong.
static void report_reservation_failure(uint64_t lo, uint64_t hi, int err) {
    __android_log_print(ANDROID_LOG_ERROR, "ZARecomp",
                        "guest window %llx-%llx (%llu MB) refused: %s",
                        (unsigned long long)lo, (unsigned long long)hi,
                        (unsigned long long)((hi - lo) >> 20), strerror(err));
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) return;
    char line[512];
    uint64_t top = 0;
    int overlaps = 0;
    while (fgets(line, sizeof line, m)) {
        uint64_t a, b;
        if (sscanf(line, "%llx-%llx", (unsigned long long *)&a, (unsigned long long *)&b) != 2) continue;
        if (b > top) top = b;
        if (a < hi && b > lo && overlaps < 8) {  // what is sitting inside the window we wanted
            overlaps++;
            for (char *c = line; *c; c++)
                if (*c == '\n') *c = 0;
            __android_log_print(ANDROID_LOG_ERROR, "ZARecomp", "  in the way: %s", line);
        }
    }
    fclose(m);
    __android_log_print(ANDROID_LOG_ERROR, "ZARecomp",
                        "  %d mapping(s) overlap; highest address in this process: %llx",
                        overlaps, (unsigned long long)top);

    // Where could the window go instead? The base is a choice the port makes (rt.h GUEST_LO / MAIN_BASE, and the
    // address passed to tools/gen.py), not something the Switch fixes, so a free gap of the right size is a
    // candidate - as long as it still fits the 39 bits the generated code assumes.
    m = fopen("/proc/self/maps", "r");
    if (!m) return;
    uint64_t need = hi - lo, prev_end = 0x1000000, found = 0;
    while (fgets(line, sizeof line, m) && found < 6) {
        uint64_t a, b;
        if (sscanf(line, "%llx-%llx", (unsigned long long *)&a, (unsigned long long *)&b) != 2) continue;
        if (a > prev_end && a - prev_end >= need) {
            found++;
            __android_log_print(ANDROID_LOG_ERROR, "ZARecomp", "  free gap: %llx-%llx (%llu GB)",
                                (unsigned long long)prev_end, (unsigned long long)a,
                                (unsigned long long)((a - prev_end) >> 30));
        }
        if (b > prev_end) prev_end = b;
    }
    fclose(m);
    if (!found)
        __android_log_print(ANDROID_LOG_ERROR, "ZARecomp", "  no free gap of %llu GB anywhere",
                            (unsigned long long)(need >> 30));
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) { report_reservation_failure(lo, hi, errno); return false; }
    if (p != (void *)(uintptr_t)lo) {
        munmap(p, hi - lo);
        __android_log_print(ANDROID_LOG_ERROR, "ZARecomp",
                            "guest window %llx: the kernel ignored MAP_FIXED_NOREPLACE and offered %p",
                            (unsigned long long)lo, p);
        return false;
    }
    __android_log_print(ANDROID_LOG_INFO, "ZARecomp", "guest window %llx-%llx reserved",
                        (unsigned long long)lo, (unsigned long long)hi);
    return true;
}

// ---- guest memory the GPU shares (platform.h plat_gpu_share)
// Qualcomm's driver has no VK_EXT_external_memory_host, so the guest window can't be imported by pointer and shader
// global memory (every storage buffer on the Switch's GPU) read zero: no 3D, no characters, empty text boxes. What it
// does import is an AHardwareBuffer. So one range of guest memory is an AHardwareBuffer BLOB: its dma-buf (one of the
// file descriptors AHardwareBuffer_sendHandleToUnixSocket hands out - the NDK's only way to a native handle) mapped
// MAP_SHARED at the guest address, and the same buffer imported by the renderer (exec.c gmem_import). Checked on an
// SM-S936B with tools/linux/android-port/test_ahb_gmem.c: CPU writes reach the GPU and GPU writes the CPU at 256 MB.
// Never much bigger: 1 GB is refused (-129), and 2 GB or more crashed the vendor allocator service on its size
// arithmetic, which restarts Android's whole display stack. One range per boot; LARECOMP_GPU_SHARE=0: off.
#define GPU_SHARE_MAX (512ull << 20)
static struct { uint64_t addr, size; AHardwareBuffer *ahb; } g_share;

static int ahb_fds(AHardwareBuffer *b, int *fds, int max) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
    if (AHardwareBuffer_sendHandleToUnixSocket(b, sv[0])) { close(sv[0]); close(sv[1]); return -1; }
    char data[4096], ctl[CMSG_SPACE(sizeof(int) * 32)];
    struct iovec iov = {data, sizeof data};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
    ssize_t r = recvmsg(sv[1], &m, 0);
    close(sv[0]);
    close(sv[1]);
    if (r < 0) return -1;
    int n = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            for (int i = 0; i < (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int)) && n < max; i++) fds[n++] = ((int *)CMSG_DATA(c))[i];
    return n;
}

bool plat_gpu_share(uint64_t addr, uint64_t size) {
    const char *e = getenv("LARECOMP_GPU_SHARE");
    if (g_share.ahb || (e && !atoi(e)) || size > GPU_SHARE_MAX || (addr | size) & 0xFFF) return false;
    AHardwareBuffer_Desc d = {.width = (uint32_t)size, .height = 1, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_BLOB,
                              .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                                       AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER};
    AHardwareBuffer *b = NULL;
    int err = AHardwareBuffer_allocate(&d, &b);
    if (err) { fprintf(stderr, "[share] AHardwareBuffer of %llu MB: %d\n", (unsigned long long)(size >> 20), err); return false; }
    int fds[32], n = ahb_fds(b, fds, 32), fd = -1;
    for (int i = 0; i < n; i++)  // (the dma-buf is the descriptor as long as the buffer; the other is gralloc's metadata)
        if (fd < 0 && lseek(fds[i], 0, SEEK_END) >= (off_t)size) fd = fds[i];
    void *m = fd < 0 ? MAP_FAILED
                     : mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    for (int i = 0; i < n; i++) close(fds[i]);  // (the mapping keeps the dma-buf)
    if (m != (void *)(uintptr_t)addr) {
        fprintf(stderr, "[share] %llx +%llx: %s\n", (unsigned long long)addr, (unsigned long long)size,
                fd < 0 ? "no dma-buf among the buffer's descriptors" : strerror(errno));
        if (m != MAP_FAILED) munmap(m, size);
        plat_reset_guest(addr, addr + size);  // (MAP_FIXED may have taken the old pages: fresh ones, as before)
        AHardwareBuffer_release(b);
        return false;
    }
    g_share.addr = addr, g_share.size = size, g_share.ahb = b;
    fprintf(stderr, "[share] guest memory %llx +%llx (%llu MB) is an AHardwareBuffer the GPU imports\n",
            (unsigned long long)addr, (unsigned long long)size, (unsigned long long)(size >> 20));
    return true;
}

void *plat_gpu_shared(uint64_t *addr, uint64_t *size) {
    *addr = g_share.addr, *size = g_share.size;
    return g_share.ahb;
}

// Pages back to zero. Inside the shared range they stay that memory (the renderer's import holds the same pages):
// zeroed in place - unless the whole range goes (a reboot), which lets the buffer go too.
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    uint64_t s0 = g_share.addr, s1 = g_share.addr + g_share.size;
    if (g_share.ahb && lo < s1 && s0 < hi) {
        if (lo <= s0 && hi >= s1) {
            AHardwareBuffer_release(g_share.ahb);  // (the renderer's import keeps its own reference until it is freed)
            memset(&g_share, 0, sizeof g_share);
        } else {
            uint64_t a = lo > s0 ? lo : s0, z = hi < s1 ? hi : s1;
            memset((void *)(uintptr_t)a, 0, z - a);
            bool ok = true;
            if (lo < a) ok = plat_reset_guest(lo, a);
            if (z < hi) ok = plat_reset_guest(z, hi) && ok;
            return ok;
        }
    }
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == (void *)(uintptr_t)lo;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- performance hints (platform.h plat_perf_hint): Android's ADPF, API 33 - looked up at run time (the app runs from
// API 31, where there's none: then nothing). A session for the presenting thread gets the frame's real budget (33.3 ms
// at 30 fps, 16.7 at 60) and each frame's work: the scheduler keeps the CPU clocks that meet it instead of holding them
// up for a frame rate the game doesn't run at (ACNHRecomp found the same on its Snapdragon port: less heat at the same
// frame rate). Only the thread that first calls in. LARECOMP_PERF_HINT=0: off.
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

// ---- GPU turbo (test only: LARECOMP_GPU_TURBO=1 while frames are late, 2 always): Adreno's GPU
// at its highest clock (the thermal limits still apply), through the KGSL power-control property libadrenotools'
// adrenotools_set_turbo sets: off on /dev/kgsl-3d0, the governor's again when the setting goes off, the app goes to the
// background or ends (the property is device-wide and outlives the app). Taken from nx2androidX's perf_android.c
// (DM_GPU_TURBO=auto): a Galaxy Z Fold7 (Adreno 830) with an ADPF session had its GPU held at 160 MHz, 222-443 MHz
// without, and the busy course of Super Mario Bros. Wonder dropped 3 of 300 frames at the highest clock against 31-115.
// 1 (when needed): on once 4 of the last 64 frames came later than their budget, off again after a hold (20 s, doubled
// up to 5 min when it is needed again within 30 s of going off) in which no frame was late. A device without KGSL or one
// that refuses the ioctl is tried once and left alone. Any Vulkan driver on KGSL: Qualcomm's and Turnip.
// NOT an option: on the Galaxy S25+ (2026-11-18) power control off held the GPU at the clock it had - 525 MHz of 1200 -
// and the station went 35 -> 16 fps (GPU 22 -> 52 ms a frame), Turnip and Qualcomm's driver alike. And it outlived the
// app: a process killed (adb's force-stop: no atexit, no event) left it off for every later start, so each start gives
// the power control back to the governor first.
static int g_turbo_on, g_turbo_dead;
static int turbo_set(int want) {
    struct { unsigned type; void *value; size_t size; } prop;
    uint32_t enable = !want;  // (kgsl.h: KGSL_PROP_PWRCTRL 0xE, 0 = power control off)
    prop.type = 0xE, prop.value = &enable, prop.size = sizeof enable;
    int fd = open("/dev/kgsl-3d0", O_RDWR);
    int r = fd < 0 ? -1 : ioctl(fd, _IOW(0x09, 0x32, prop), &prop);  // IOCTL_KGSL_SETPROPERTY
    int err = errno;
    if (fd >= 0) close(fd);
    errno = err;
    return r;
}
static bool turbo_release(void *ud, SDL_Event *e) {  // (an event watch: the app going away gives the clock back)
    (void)ud;
    if ((e->type == SDL_EVENT_WILL_ENTER_BACKGROUND || e->type == SDL_EVENT_TERMINATING) && g_turbo_on && !turbo_set(0)) {
        g_turbo_on = 0;
        fprintf(stderr, "[turbo] the GPU's own clock control again (the app left the front)\n");
    }
    return true;
}
static void turbo_exit(void) { if (g_turbo_on) turbo_set(0); }
static void gpu_turbo_tick(uint64_t target_ns) {
    static int64_t last, since, off_at, hold = 20000000000ll;
    static uint64_t late_bits;  // (the last 64 frames: 1 = came later than its budget)
    static int env = -2;
    if (g_turbo_dead) return;
    if (env == -2) {
        const char *e = getenv("LARECOMP_GPU_TURBO");
        env = e ? atoi(e) : 0;
        if (!turbo_set(0)) fprintf(stderr, "[turbo] the GPU's power control given back to the governor at start\n");
    }
    int mode = env;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec, dt = last ? now - last : 0;
    last = now;
    late_bits = late_bits << 1 | (dt > (int64_t)target_ns * 5 / 4 && dt < 1000000000ll);  // (a second or more: a load)
    int late = __builtin_popcountll(late_bits), want = g_turbo_on;
    if (mode == 2) want = 1;
    else if (mode != 1) want = 0;
    else if (!g_turbo_on && late >= 4) {
        if (off_at && now - off_at < 30000000000ll) hold = hold * 2 > 300000000000ll ? 300000000000ll : hold * 2;
        since = now, want = 1;
    } else if (g_turbo_on && now - since >= hold && !late) off_at = now, want = 0;
    if (want == g_turbo_on) return;
    if (turbo_set(want)) {
        g_turbo_dead = 1;
        fprintf(stderr, "[turbo] the GPU's power control could not be set (%s): not tried again\n", strerror(errno));
        return;
    }
    static bool hooked;
    if (!hooked) hooked = true, SDL_AddEventWatch(turbo_release, NULL), atexit(turbo_exit);
    g_turbo_on = want;
    fprintf(stderr, "[turbo] %s (%s, %d of the last 64 frames late)\n", want ? "the GPU at its highest clock" : "the GPU's own clock control again",
            mode == 2 ? "always" : mode == 1 ? "when needed" : "off", late);
}

void plat_perf_hint(uint64_t work_ns, uint64_t target_ns) {
    gpu_turbo_tick(target_ns);
    static int state = -1;  // (-1 not tried, 0 none, 1 on)
    static APerformanceHintSession *s;
    static int64_t cur_target;
    static int (*report)(APerformanceHintSession *, int64_t);
    static int (*update)(APerformanceHintSession *, int64_t);
    if (state < 0) {
        state = 0;
        const char *e = getenv("LARECOMP_PERF_HINT");
        if (e && !atoi(e)) return;
        void *h = dlopen("libandroid.so", RTLD_NOW);
        APerformanceHintManager *(*get)(void) = h ? (APerformanceHintManager * (*)(void)) dlsym(h, "APerformanceHint_getManager") : NULL;
        APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t) =
            h ? (APerformanceHintSession * (*)(APerformanceHintManager *, const int32_t *, size_t, int64_t))
                    dlsym(h, "APerformanceHint_createSession") : NULL;
        report = h ? (int (*)(APerformanceHintSession *, int64_t))dlsym(h, "APerformanceHint_reportActualWorkDuration") : NULL;
        update = h ? (int (*)(APerformanceHintSession *, int64_t))dlsym(h, "APerformanceHint_updateTargetWorkDuration") : NULL;
        APerformanceHintManager *m = get ? get() : NULL;
        int32_t tid = (int32_t)gettid();
        s = m && create && report && update ? create(m, &tid, 1, (int64_t)target_ns) : NULL;
        cur_target = (int64_t)target_ns;
        state = s != NULL;
        fprintf(stderr, "[perfhint] %s\n", s ? "performance hint session on (the frame budget goes to the scheduler)"
                                             : "no performance hints here (API 33+)");
    }
    if (state != 1 || !work_ns) return;
    if ((int64_t)target_ns != cur_target) update(s, (int64_t)target_ns), cur_target = (int64_t)target_ns;
    report(s, (int64_t)work_ns);
}

// ---- the display's rate (platform.h plat_frame_rate_hint): ANativeWindow_setFrameRate (API 30, looked up at run time)
// on the window SDL made. The phone's adaptive refresh follows what an app presents and took the S25+'s display from
// 120 Hz down to 30 while the game ran at 30 - with frame generation's 60 images a second shown at 30 Hz, half of them
// never reached the screen and it looked like 30 fps (LARECOMP_FG_TIMING: "display refresh 33.33 ms"). 0: no preference.
void plat_frame_rate_hint(void *sdl_window, float fps) {
    static int (*set)(void *, float, int8_t);
    static int tried;
    static float cur = -1;
    if (fps == cur || !sdl_window) return;
    if (!tried) {
        tried = 1;
        void *h = dlopen("libandroid.so", RTLD_NOW);
        set = h ? (int (*)(void *, float, int8_t))dlsym(h, "ANativeWindow_setFrameRate") : NULL;
    }
    void *nw = SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window *)sdl_window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    if (!set || !nw) return;
    // (compatibility 1, FIXED_SOURCE: content made at that rate - the display goes to it or a multiple of it)
    int r = set(nw, fps, fps > 0 ? 1 : 0);
    fprintf(stderr, "[display] frame rate asked: %.0f%s (%d)\n", fps, fps > 0 ? " fps" : " (no preference)", r);
    cur = fps;
}

// ---- restart (platform.h plat_restart_app): a GPU driver is chosen once a process, before the start screen draws on
// it (android_vk.c), so a new one needs a new process. The activity starts itself again as a fresh task
// (Intent.makeRestartActivityTask of its launch intent, while it is still in front: no background-start limits), then
// this process ends; Android brings up a new one for that pending start. JNI through SDL's env and activity.
void plat_restart_app(void) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    bool ok = false;
    if (env && act) {
        jclass ac = (*env)->GetObjectClass(env, act);
        jobject pm = (*env)->CallObjectMethod(env, act, (*env)->GetMethodID(env, ac, "getPackageManager",
                                                                            "()Landroid/content/pm/PackageManager;"));
        jobject pkg = (*env)->CallObjectMethod(env, act, (*env)->GetMethodID(env, ac, "getPackageName", "()Ljava/lang/String;"));
        jobject launch = NULL;
        if (pm && pkg) {
            jclass pc = (*env)->GetObjectClass(env, pm);
            launch = (*env)->CallObjectMethod(env, pm, (*env)->GetMethodID(env, pc, "getLaunchIntentForPackage",
                                                                           "(Ljava/lang/String;)Landroid/content/Intent;"), pkg);
        }
        jclass ic = (*env)->FindClass(env, "android/content/Intent");
        if (launch && ic) {
            jobject comp = (*env)->CallObjectMethod(env, launch, (*env)->GetMethodID(env, ic, "getComponent",
                                                                                     "()Landroid/content/ComponentName;"));
            jmethodID mk = (*env)->GetStaticMethodID(env, ic, "makeRestartActivityTask",
                                                     "(Landroid/content/ComponentName;)Landroid/content/Intent;");
            jobject again = comp ? (*env)->CallStaticObjectMethod(env, ic, mk, comp) : NULL;
            if (again) {
                (*env)->CallVoidMethod(env, act, (*env)->GetMethodID(env, ac, "startActivity", "(Landroid/content/Intent;)V"), again);
                ok = !(*env)->ExceptionCheck(env);
            }
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    fprintf(stderr, "[app] restart%s\n", ok ? "" : ": the activity couldn't be started again, closing only");
    fflush(NULL);
    _exit(0);  // (no atexit handlers: the GPU device and its threads go with the process)
}

// ---- the player's packages by content:// URI (platform.h plat_android_open_uri): the activity's ContentResolver, as
// SDLActivity.openFileDescriptor does, but with the framework's classes only (FindClass on this native thread sees the
// system class loader, not the app's) and every exception cleared - a revoked grant is a SecurityException, which
// SDL's version leaves pending. takePersistableUriPermission keeps the grant ACTION_OPEN_DOCUMENT gave past this
// process: without it the next start couldn't open the package again.
int plat_android_open_uri(const char *uri, bool keep) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    int fd = -1;
    if (!env || !act) return -1;
    (*env)->PushLocalFrame(env, 16);
    jclass ac = (*env)->GetObjectClass(env, act);
    jobject cr = (*env)->CallObjectMethod(env, act, (*env)->GetMethodID(env, ac, "getContentResolver",
                                                                        "()Landroid/content/ContentResolver;"));
    jclass uc = (*env)->FindClass(env, "android/net/Uri");
    jstring js = (*env)->NewStringUTF(env, uri);
    jobject u = cr && uc && js ? (*env)->CallStaticObjectMethod(env, uc, (*env)->GetStaticMethodID(env, uc, "parse",
                                                                "(Ljava/lang/String;)Landroid/net/Uri;"), js) : NULL;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), u = NULL;
    if (u) {
        jclass cc = (*env)->GetObjectClass(env, cr);
        if (keep) {
            (*env)->CallVoidMethod(env, cr, (*env)->GetMethodID(env, cc, "takePersistableUriPermission",
                                                                "(Landroid/net/Uri;I)V"), u, 1 /* FLAG_GRANT_READ_URI_PERMISSION */);
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                fprintf(stderr, "[nsp] %s: Android didn't keep the access (it lasts until the app closes)\n", uri);
            }
        }
        jstring mode = (*env)->NewStringUTF(env, "r");
        jobject pfd = (*env)->CallObjectMethod(env, cr, (*env)->GetMethodID(env, cc, "openFileDescriptor",
                      "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;"), u, mode);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), pfd = NULL;
        if (pfd) {
            jclass pc = (*env)->GetObjectClass(env, pfd);
            fd = (*env)->CallIntMethod(env, pfd, (*env)->GetMethodID(env, pc, "detachFd", "()I"));
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), fd = -1;
        }
    }
    (*env)->PopLocalFrame(env, NULL);
    if (fd < 0) errno = EACCES;
    return fd;
}

// ---- thermal: how much of the render scale the temperature allows (platform.h plat_thermal_scale)
// AThermal_getThermalHeadroom (API 31) is the system's forecast of how close the device will be, on average over the
// next forecast seconds, to its severe throttling point - 1.0 is that point. The thermal profile selects the render
// scale curve: the cooler profile (60 fps) keeps the chosen resolution (its headroom is only logged); the no-cooler
// (40 fps even) and economy (30 fps) profiles step 100/85/70/60/50%. The cooler's curve was 100/85/70/60% until 2026-11-25: on the Galaxy S25+
// the headroom stayed 0.83-0.95 at 60% as at 100% (this game's GPU cost hardly follows the pixel count; the heat is the
// 60 fps itself), so the steps only made cutscenes and text blocky - even one step to 85% did, the phone starting a
// session warm (the system's own throttling still guards the device). The API wants a call a second at most (more
// often it answers NaN). A "[thermal]" line every 30 s and on each step. LARECOMP_THERMAL=0: off.
static const double thermal_steps_cooler[] = {1.0};
static const double thermal_steps_no_cooler[] = {1.0, 0.85, 0.7, 0.6, 0.5};

static double thermal_scale_cache = 1.0;  // (the scale above, for plat_thermal_throttled)

int plat_thermal_throttled(void) { return thermal_scale_cache < 1.0; }

double plat_thermal_scale(double now) {
    static AThermalManager *mgr;
    static int off = -1, step, last_profile = -1;
    static double next_read, last_change = -1e9, last_line = -1e9, scale = 1.0;
    int profile = g_settings.thermal_profile == THERMAL_PROFILE_COOLER ? THERMAL_PROFILE_COOLER : THERMAL_PROFILE_NO_COOLER;  // (economy: the same curve)
    const double *steps = profile == THERMAL_PROFILE_NO_COOLER ? thermal_steps_no_cooler : thermal_steps_cooler;
    int nsteps = profile == THERMAL_PROFILE_NO_COOLER ?
                 (int)(sizeof thermal_steps_no_cooler / sizeof *thermal_steps_no_cooler) :
                 (int)(sizeof thermal_steps_cooler / sizeof *thermal_steps_cooler);
    if (last_profile != profile) {
        int nearest = 0;
        for (int i = 1; i < nsteps; i++) if (fabs(steps[i] - scale) < fabs(steps[nearest] - scale)) nearest = i;
        step = nearest;
        scale = steps[step];
        last_profile = profile;
        last_change = -1e9;
        fprintf(stderr, "[thermal] profile: %s\n", profile == THERMAL_PROFILE_NO_COOLER ? "without cooler" : "with cooler");
    }
    if (off < 0) {
        const char *e = getenv("LARECOMP_THERMAL");
        off = e && !strcmp(e, "0");
        if (!off && !(mgr = AThermal_acquireManager())) off = 1;
        fprintf(stderr, "[thermal] render scale by thermal headroom: %s\n", off ? "off" : "on");
    }
    if (off || now < next_read) return thermal_scale_cache = scale;
    next_read = now + 1.0;
    float h = AThermal_getThermalHeadroom(mgr, 10);
    if (isnan(h)) return thermal_scale_cache = scale;
    int last = nsteps - 1, was = step;
    // (with a cooler: the thresholds measured on the phone before the profiles, 0.90 down / 0.70 up - 0.80 / 0.60 stepped
    // down earlier than without any profile, and a scale below 100% also stops framepace.c's 60 fps tries; without a
    // cooler a little earlier, with the extra 50% step and a slower climb back)
    float down_at = profile == THERMAL_PROFILE_NO_COOLER ? 0.85f : 0.90f;
    float up_below = profile == THERMAL_PROFILE_NO_COOLER ? 0.65f : 0.70f;
    double down_wait = profile == THERMAL_PROFILE_NO_COOLER ? 8.0 : 10.0;
    double up_wait = profile == THERMAL_PROFILE_NO_COOLER ? 45.0 : 30.0;
    if (h >= down_at && step < last && now - last_change >= down_wait) step++;
    else if (h < up_below && step > 0 && now - last_change >= up_wait) step--;
    if (step != was) last_change = now;
    scale = steps[step];
    thermal_scale_cache = scale;
    if (step != was || now - last_line >= 30) {
        last_line = now;
        fprintf(stderr, "[thermal] headroom %.2f (10 s forecast): render scale %.0f%%%s\n", h, scale * 100,
                step > was ? " - stepped down" : step < was ? " - stepped up" : "");
    }
    return scale;
}

// ---- time (identical to Linux: bionic has all of these)
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uint64_t plat_thread_cpu_ns(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 ? (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec : 0;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

int plat_cpu_count(void) {
    cpu_set_t set;
    return sched_getaffinity(0, sizeof set, &set) == 0 ? CPU_COUNT(&set) : 0;
}

void plat_thread_guest(int prio) { (void)prio; }

// SCHED_FIFO needs a privilege an app never has, so in practice this is the setpriority path. Worth keeping: on a
// phone the vsync thread competing with the guest threads is the difference between steady and stuttering frames.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);
}
int plat_thread_realtime_check(uint64_t period_ns) { (void)period_ns; return -1; }

// ---- entry point
// SDLActivity does not call main(): it dlsym's the name getMainFunction() returns, which is "SDL_main", out of
// libmain.so. On the desktop SDL3/SDL_main.h arranges that with a #define over main, but runtime/main.c includes
// only SDL.h, and changing it would reach every platform. This bridge is Android-only and costs one call.
int main(int argc, char **argv);
int SDL_main(int argc, char **argv);
int SDL_main(int argc, char **argv) { return main(argc, argv); }

// ---- process
static char g_log_path[1024];

// An app has no terminal and its stderr goes nowhere useful by default, so the log always goes to a file (and a
// copy of the fatal lines to logcat, which is what `adb logcat` shows while debugging on a cable).
static void log_to_file(void) {
    char dir[900];
    if (!rt_data_root_early(dir, sizeof dir)) return;
    for (char *c = dir + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    session_log_open(dir, g_log_path, sizeof g_log_path);
}
// This session's log file (runtime/bugrec.c packs it into a recorded bug report); "" without one
const char *rt_log_file(void) { return g_log_path; }

// runtime/paths.c works out the data folder from $HOME, which on Android points nowhere useful. The app's own
// directories are what it should use, and paths.c already honours LARECOMP_DATA_ROOT, so setting that is the whole
// fix. External storage first on purpose: /sdcard/Android/data/<package>/files is reachable from a file manager
// and over USB, and the player has to copy several GB of game files into it by hand. Internal storage would be
// private to the app and need root to write to.
static void pick_data_root(void) {
    if (getenv("LARECOMP_DATA_ROOT")) return;  // an explicit choice wins (adb shell setprop / a dev run)
    const char *p = SDL_GetAndroidExternalStoragePath();
    if (!p || !*p) p = SDL_GetAndroidInternalStoragePath();
    if (p && *p) setenv("LARECOMP_DATA_ROOT", p, 1);
}

// The game code library ships in the APK next to libmain.so, which is where gamelib.c looks anyway - but it also
// wants lasgame.so.id beside it, and an APK's lib directory only ever holds .so files. Naming the library through
// LARECOMP_GAME_LIB makes gamelib.c take it as given and let the id embedded in it decide instead.
static void point_at_game_lib(void) {
    if (getenv("LARECOMP_GAME_LIB")) return;
    char p[1024];
    if (!plat_exe_path(p, sizeof p)) return;
    char *slash = strrchr(p, '/');
    if (!slash) return;
    snprintf(slash + 1, sizeof p - (size_t)(slash + 1 - p), "lasgame.so");
    if (access(p, R_OK) == 0) setenv("LARECOMP_GAME_LIB", p, 1);
}

// The free fonts the desktop builds ship beside the executable (third_party/fonts: BIZ UDPGothic under the SIL OFL,
// DejaVu Sans under its own free licence) travel as APK assets here, because the APK's lib directory only holds .so
// files. runtime/hle/pl.c needs one of them on a phone with no font dump from the player's console: Android's own
// Roboto lacks the "□" (U+25A1) the game looks up unchecked at startup (issue #45), so pl.c rightly passes it over.
// Copied out to internal storage once (again only if the size changed); rt_resource finds them through
// LARECOMP_RESOURCE_DIR. SDL_IOFromFile reads a relative path from the APK's assets on Android.
// The public APK (za_apk.sh PUBLIC=1) also carries what the start screen builds the game code with (runtime/gamebuild.c):
// zig's C headers and the game code's own (assets/gamebuild/, listed in its files.txt - an AAssetManager lists no
// subfolders), unpacked the same way to res/zig-lib and res/gamelib-src. zig itself is libzig.so in the lib folder:
// the one place an app may run a program from (W^X on its data folders).
static bool unpack_asset(const char *asset, const char *out, bool quiet) {
    SDL_IOStream *in = SDL_IOFromFile(asset, "rb");
    if (!in) {
        if (!quiet) __android_log_print(ANDROID_LOG_WARN, "ZARecomp", "asset %s: %s", asset, SDL_GetError());
        return false;
    }
    Sint64 size = SDL_GetIOSize(in);
    struct stat st;
    if (size >= 0 && stat(out, &st) == 0 && st.st_size == size) { SDL_CloseIO(in); return true; }  // (already there)
    for (char *s = strchr(out + 1, '/'), p[1100]; s; s = strchr(s + 1, '/')) {  // (its folders: mkdir -p)
        snprintf(p, sizeof p, "%.*s", (int)(s - out), out);
        mkdir(p, 0755);
    }
    char tmp[1110];
    snprintf(tmp, sizeof tmp, "%s.tmp", out);
    FILE *f = fopen(tmp, "wb");
    bool ok = f != NULL;
    char buf[65536];
    size_t k;
    while (ok && (k = SDL_ReadIO(in, buf, sizeof buf)) > 0) ok = fwrite(buf, 1, k, f) == k;
    SDL_CloseIO(in);
    if (f) ok = fclose(f) == 0 && ok;
    if (ok && rename(tmp, out) == 0) {
        if (!quiet) __android_log_print(ANDROID_LOG_INFO, "ZARecomp", "unpacked %s (%lld bytes)", asset, (long long)size);
        return true;
    }
    remove(tmp);
    return false;
}

static void unpack_bundled_resources(void) {
    if (getenv("LARECOMP_RESOURCE_DIR")) return;
    const char *base = SDL_GetAndroidInternalStoragePath();
    if (!base || !*base) return;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/res", base);
    mkdir(dir, 0755);
    static const char *const files[] = {"BIZUDPGothic-Regular.ttf", "DejaVuSans.ttf"};
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        char asset[128], out[1100];
        snprintf(asset, sizeof asset, "fonts/%s", files[i]);
        snprintf(out, sizeof out, "%s/%s", dir, files[i]);
        unpack_asset(asset, out, false);
    }
    // (the public APK's first-run settings, za-default.ini: runtime/paths.c copies them to larecomp.ini when there is
    // none yet - the personal APK has no such asset, and keeps the code's defaults)
    char ini[1100];
    snprintf(ini, sizeof ini, "%s/za-default.ini", dir);
    unpack_asset("za-default.ini", ini, true);
    // (the game code builder's files - zig's headers, Python's standard library, the generator: ~900 - each checked by
    // its size, and not at all when files.txt is the one the last complete copy saved beside them: an update of the
    // APK with other files has another list)
    SDL_IOStream *list = SDL_IOFromFile("gamebuild/files.txt", "rb");
    if (list) {
        Sint64 n = SDL_GetIOSize(list);
        char *txt = n > 0 ? (char *)malloc((size_t)n + 1) : NULL;
        size_t got = txt ? SDL_ReadIO(list, txt, (size_t)n) : 0;
        SDL_CloseIO(list);
        int copied = 0, failed = 0;
        char stamp[1100];
        snprintf(stamp, sizeof stamp, "%s/gamebuild-files.txt", dir);
        if (txt) {
            txt[got] = 0;
            FILE *sf = fopen(stamp, "rb");
            char *was = (char *)malloc(got + 2);
            size_t wn = sf ? fread(was, 1, got + 1, sf) : 0;
            if (sf) fclose(sf);
            bool same = wn == got && !memcmp(was, txt, got);
            free(was);
            if (same) { free(txt); txt = NULL; copied = -1; }
        }
        if (txt) {
            char *keep = strdup(txt);  // (strtok cuts txt up: the stamp is the list as it was)
            for (char *line = strtok(txt, "\r\n"); line; line = strtok(NULL, "\r\n")) {
                char asset[600], out[1100];
                snprintf(asset, sizeof asset, "gamebuild/%s", line);
                snprintf(out, sizeof out, "%s/%s", dir, line);
                if (unpack_asset(asset, out, true)) copied++; else failed++;
            }
            free(txt);
            FILE *sf = failed ? NULL : fopen(stamp, "wb");
            if (sf) fwrite(keep, 1, strlen(keep), sf), fclose(sf);
            free(keep);
        }
        if (copied < 0)
            __android_log_print(ANDROID_LOG_INFO, "ZARecomp", "game code builder files: in place (same list)");
        else
            __android_log_print(failed ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "ZARecomp",
                                "game code builder files: %d in place, %d failed", copied, failed);
    }
    setenv("LARECOMP_RESOURCE_DIR", dir, 1);
}

// The public APK's first start (runtime/paths.c, right after it copied za-default.ini to the new larecomp.ini; the data
// root is the working directory): its Turnip package (assets/turnip, tools/linux/android-port/fetch_turnip_android.sh)
// into drivers/, where F1 > Video > GPU driver lists it, and chosen in larecomp.ini on an Adreno 8xx - the GPUs that build
// is made for (kgsl's gpu_model: "Adreno830v2" on the S25+). Elsewhere the system's driver stays; a start that can't get
// the GPU up on Turnip goes back to it by itself (android_vk.c: vk_driver_trial). The personal APK has no such assets.
#define BUNDLED_TURNIP "turnip-gen8-v39"
void plat_first_run_settings(const char *ini) {
    char dst[256];
    bool ok = true;
    static const char *const files[] = {"meta.json", "libvulkan_freedreno.so"};
    for (size_t i = 0; i < sizeof files / sizeof *files && ok; i++) {
        char asset[64];
        snprintf(asset, sizeof asset, "turnip/%s", files[i]);
        snprintf(dst, sizeof dst, "drivers/" BUNDLED_TURNIP "/%s", files[i]);
        ok = unpack_asset(asset, dst, true);
    }
    if (!ok) return;
    char model[64] = "";
    FILE *f = fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
    if (f) {
        if (!fgets(model, sizeof model, f)) model[0] = 0;
        fclose(f);
    }
    model[strcspn(model, "\r\n")] = 0;
    bool adreno8 = !strncmp(model, "Adreno8", 7);
    if (adreno8 && (f = fopen(ini, "a"))) {
        fprintf(f, "vk_driver = %s\n", BUNDLED_TURNIP);
        fclose(f);
    }
    fprintf(stderr, "[paths] first run: driver package %s in drivers/; GPU %s: %s\n", BUNDLED_TURNIP, model[0] ? model : "unknown",
            adreno8 ? "chosen" : "the system's driver kept");
}

// An app has no environment of its own to set, and the runtime's switches (LARECOMP_*) are environment variables:
// <data root>/env.txt holds them, one NAME=value a line (# comments), pushed with adb for a test run. Read after
// pick_data_root, so LARECOMP_DATA_ROOT itself can't come from here; a variable already set wins.
static void load_env_file(void) {
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (!root) return;
    char p[1024], line[1024];
    snprintf(p, sizeof p, "%s/env.txt", root);
    FILE *f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 0);
        __android_log_print(ANDROID_LOG_INFO, "ZARecomp", "env.txt: %s=%s", line, eq + 1);
    }
    fclose(f);
}

void plat_init(void) {
    unpack_bundled_resources();
    // The UI is laid out for landscape. The manifest asks for sensorLandscape, but SDLActivity overrides it with
    // its own setRequestedOrientation from this hint, and without one it followed the phone into portrait.
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    // the Back gesture opens / closes the menu (menu.mm, as F1) instead of finishing the activity
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    // Android's own keyboard never comes up (it covered half the screen and its text often didn't reach the field):
    // text input stays on for a hardware keyboard, and the name entry and our text fields use the app's on-screen
    // keyboard instead, by touch too (runtime/ui/osk.mm, menu.mm keyboard_draw)
    SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
    point_at_game_lib();
    pick_data_root();  // before log_to_file: that is the first thing to read the data folder
    load_env_file();
    log_to_file();
    raise_open_file_limit();
}

// /proc/self/exe is app_process64 (every app is forked from the zygote), which tells the caller nothing. The
// equivalent here is our own shared library, which is what the paths code actually wants to sit next to.
bool plat_exe_path(char *buf, size_t size) {
    Dl_info di = {0};
    if (!dladdr((void *)plat_exe_path, &di) || !di.dli_fname) return false;
    snprintf(buf, size, "%s", di.dli_fname);
    return true;
}

// There is no /etc/os-release: the Android release and the device come from system properties.
void plat_os_name(char *buf, size_t size) {
    char rel[PROP_VALUE_MAX] = "", sdk[PROP_VALUE_MAX] = "", model[PROP_VALUE_MAX] = "";
    __system_property_get("ro.build.version.release", rel);
    __system_property_get("ro.build.version.sdk", sdk);
    __system_property_get("ro.product.model", model);
    struct utsname u;
    const char *kern = uname(&u) == 0 ? u.release : "?";
    snprintf(buf, size, "Android %s (API %s)%s%s (%s)", rel[0] ? rel : "?", sdk[0] ? sdk : "?",
             model[0] ? ", " : "", model, kern);
}

void plat_system_info(PlatSysInfo *si) {
    memset(si, 0, sizeof *si);
    plat_os_name(si->os, sizeof si->os);
    // /proc/cpuinfo on arm64 has no "model name": the SoC is a property, and the core count is what we can count.
    char soc[PROP_VALUE_MAX] = "", manuf[PROP_VALUE_MAX] = "";
    __system_property_get("ro.soc.model", soc);
    __system_property_get("ro.soc.manufacturer", manuf);
    if (soc[0]) snprintf(si->cpu, sizeof si->cpu, "%s%s%s", manuf, manuf[0] ? " " : "", soc);
    else snprintf(si->cpu, sizeof si->cpu, "arm64");
    // arm64 has no SMT, so every hardware thread is a core: the two counts are the same here.
    si->cores = si->threads = (int)sysconf(_SC_NPROCESSORS_CONF);
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) si->ram = (uint64_t)pages * (uint64_t)psz;
    si->package = "apk";
}

// Re-exec means restarting the process, which an app does not get to do: the Activity is the one that can.
void plat_exec(char *const argv[]) { (void)argv; }

// ---- diagnostics
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

void plat_fatal_notice(void) {
    char text[1600];
    rt_crash_explain(text, sizeof text, g_log_path);
    __android_log_write(ANDROID_LOG_FATAL, "ZARecomp", text);
    if (!g_log_path[0]) return;
    fflush(stderr);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "ZA Recomp", text, NULL);
}

static void *notice_thread(void *text) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "ZA Recomp", text, NULL);
    free(text);
    return NULL;
}
void plat_notice(const char *text) {
    __android_log_write(ANDROID_LOG_WARN, "ZARecomp", text);
    if (!g_log_path[0]) return;
    pthread_t t;
    char *copy = strdup(text);
    if (copy && !pthread_create(&t, NULL, notice_thread, copy)) pthread_detach(t);
    else free(copy);
}

bool plat_module_name(uint64_t pc, char *out, size_t n) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_fname) return false;
    snprintf(out, n, "%s", di.dli_fname);
    return true;
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

// bionic has no backtrace(): the unwinder is reached through <unwind.h>, which is what libc++ and the platform's
// own crash reporter use. Same output as the Linux version, so the log lines stay comparable between the two.
typedef struct { void **pcs; int n, max; } Unwind;

static _Unwind_Reason_Code unwind_frame(struct _Unwind_Context *ctx, void *arg) {
    Unwind *u = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc || u->n >= u->max) return _URC_END_OF_STACK;
    u->pcs[u->n++] = (void *)pc;
    return _URC_NO_REASON;
}

void plat_print_backtrace(void) {
    void *bt[64];
    Unwind u = {.pcs = bt, .n = 0, .max = 64};
    _Unwind_Backtrace(unwind_frame, &u);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < u.n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) fprintf(stderr, "  #%-2d %016llx %s+%llx (lasrecomp+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

// Our handler runs first and debuggerd stays chained behind it, so a fault we do not recognise still produces the
// system tombstone. rt_fault_watch returning true (a guest page fault we handle) never reaches debuggerd at all.
void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes: the game code builder's (runtime/gamebuild.c), as linux.c starts them
// An app can't exec a file from its data folders (W^X since Android 10), only from its lib folder - where the public
// APK keeps zig (libzig.so, extracted on install: useLegacyPackaging) - or the system's own (/system/bin/sh). The
// personal APK ships lasgame.so ready-made and never starts any.
#include <ftw.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;  // (its own process group: plat_proc_kill ends what it starts)
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    if (rc) __android_log_print(ANDROID_LOG_WARN, "ZARecomp", "spawn %s: %s", argv[0], strerror(rc));
    return rc ? 0 : (PlatProc)pid;
}
void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}
int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? PLAT_PROC_SIGNALED + WTERMSIG(st) : 255;
}

// Where the game code is built and loaded from: internal storage (<files>/gamecode), not the data root on external
// storage - that one is mounted noexec, so a lasgame.so there would not dlopen, and its FUSE layer makes the build's
// ~3,500 files slower to write. exefs/ stays in the game folder (nsp_setup); a link to it here is what the builder
// reads (gamebuild.c, gamelib.c). NULL: no internal storage (never on a phone).
const char *plat_code_dir(const char *game_dir) {
    static char dir[1024];
    const char *base = SDL_GetAndroidInternalStoragePath();
    if (!base || !*base || !game_dir) return NULL;
    snprintf(dir, sizeof dir, "%s/gamecode", base);
    mkdir(dir, 0755);
    // (absolute: the start screen's game folder is relative to the data root - "extracted" - and a link holding that
    // would point inside gamecode/)
    char link[1100], want[1100], have[1100], abs_game[1024];
    if (!realpath(game_dir, abs_game)) snprintf(abs_game, sizeof abs_game, "%s", game_dir);
    snprintf(link, sizeof link, "%s/exefs", dir);
    snprintf(want, sizeof want, "%s/exefs", abs_game);
    ssize_t n = readlink(link, have, sizeof have - 1);
    if (n < 0 || (size_t)n != strlen(want) || memcmp(have, want, (size_t)n)) {
        remove(link);
        if (symlink(want, link)) __android_log_print(ANDROID_LOG_WARN, "ZARecomp", "gamecode/exefs link: %s", strerror(errno));
    }
    return dir;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path) == 0 || errno == ENOENT ? 0 : -1;
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }
bool plat_onedrive_synced(const char *dir) { (void)dir; return false; }
// (as linux.c: anything but a plain file or folder - the start screen strips links from imported saves and mods)
bool plat_is_link(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && !S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode);
}

void plat_terminate(void) { _exit(0); }

int plat_open_file(const char *path, int flags) { return open(path, flags, 0644); }
int plat_rename(const char *from, const char *to) {
    if (!access(to, F_OK)) { errno = EEXIST; return -1; }
    return rename(from, to);
}

bool plat_window_screen_hash(void *hwnd, uint32_t *out) { (void)hwnd, (void)out; return false; }
