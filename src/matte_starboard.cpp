// Starboard 16 host for Matte Cobalt Evergreen.
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include "starboard/audio_sink.h"
#include "starboard/configuration.h"
#include "starboard/configuration_constants.h"
#include "starboard/cpu_features.h"
#include "starboard/decode_target.h"
#include "starboard/drm.h"
#include "starboard/egl.h"
#include "starboard/event.h"
#include "starboard/file.h"
#include "starboard/gles.h"
#include "starboard/log.h"
#include "starboard/media.h"
#include "starboard/microphone.h"
#include "starboard/player.h"
#include "starboard/socket.h"
#include "starboard/socket_waiter.h"
#include "starboard/speech_synthesis.h"
#include "starboard/storage.h"
#include "starboard/system.h"
#include "starboard/thread.h"
#include "starboard/time_zone.h"
#include <dlfcn.h>
#include <execinfo.h>
#include "matte_cobalt_bridge.h"
#include "starboard/input.h"
#include "starboard/key.h"
#include "starboard/window.h"

// Internal state managed by matte_cobalt_start / matte_cobalt_stop
// Evergreen's threads and the player's writers run until the process is gone,
// past the destructors that run at exit: what they use is never destroyed.
static std::string& g_content_dir = *new std::string;
static std::string& g_font_dir = *new std::string;
static std::string& g_font_cfg_dir = *new std::string;
static std::string& g_cache_dir = *new std::string;
static std::string& g_storage_dir = *new std::string;
static std::string& g_render_node = *new std::string;
static uint32_t g_win_width = 1920;
static uint32_t g_win_height = 1080;
static std::atomic<bool> g_stop_requested{false};
static std::atomic<uint64_t> g_swap_count{0};
static CobaltFrameCallback g_on_frame = nullptr;
static CobaltDmabufCallback g_on_dmabuf = nullptr;
static void (*g_on_offline)() = nullptr;
static void* g_on_frame_ud = nullptr;
CobaltStreamCallback g_matte_stream_cb = nullptr;
void* g_matte_stream_ud = nullptr;
void (*g_matte_bounds)(void*, int, int, int, int) = nullptr;
void (*g_matte_speed)() = nullptr;
static void* g_cobalt_dl = nullptr;
static void (*g_cobalt_event_handle)(const SbEvent*) = nullptr;
static SbWindow g_active_window = kSbWindowInvalid;

// ============================================================================
#if defined(__x86_64__)
// 0. GLIBC_2.3.2 pthread_cond_* bridge for unversioned Evergreen libcobalt.so
// ============================================================================
// libcobalt.so has no ELF symbol version table, so ld.so resolves its unversioned
// pthread_cond_* imports to glibc's oldest @GLIBC_2.2.5 compat symbols, which
// ignore CLOCK_MONOTONIC and cause pthread_cond_timedwait to spin at 100% CPU!
// Exporting these wrappers from matte-cobalt forwards unversioned callers to
// glibc's modern GLIBC_2.3.2 pthread_cond_* implementations via dlvsym.
extern "C" {
int pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr) noexcept {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*, const pthread_condattr_t*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_init", "GLIBC_2.3.2"));
    return fn(cond, attr);
}
int pthread_cond_destroy(pthread_cond_t* cond) noexcept {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_destroy", "GLIBC_2.3.2"));
    return fn(cond);
}
int pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*, pthread_mutex_t*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_wait", "GLIBC_2.3.2"));
    return fn(cond, mutex);
}
int pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abstime) {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*, pthread_mutex_t*, const struct timespec*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_timedwait", "GLIBC_2.3.2"));
    return fn(cond, mutex, abstime);
}
int pthread_cond_signal(pthread_cond_t* cond) noexcept {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_signal", "GLIBC_2.3.2"));
    return fn(cond);
}
int pthread_cond_broadcast(pthread_cond_t* cond) noexcept {
    static auto fn = reinterpret_cast<int (*)(pthread_cond_t*)>(
        dlvsym(RTLD_NEXT, "pthread_cond_broadcast", "GLIBC_2.3.2"));
    return fn(cond);
}
}
#endif

// ============================================================================
// 1. Starboard 16 Configuration Constants
// ============================================================================
const size_t kSbDefaultMmapThreshold = 256 * 1024U;
const int32_t kSbFileMaxName = 255;
const uint32_t kSbFileMaxOpen = 256;
const char kSbFileAltSepChar = '/';
const char* kSbFileAltSepString = "/";
const uint32_t kSbFileMaxPath = 4096;
const char kSbFileSepChar = '/';
const char* kSbFileSepString = "/";
const bool kSbHasMediaWebmVp9Support = true;
const bool kSbHasThreadPrioritySupport = false;
const size_t kSbMallocAlignment = 16;
const uint32_t kSbMaxThreadLocalKeys = 512;
const int32_t kSbMaxThreadNameLength = 16;
const char* kSbMemoryLogPath = "/tmp/starboard";
const uint32_t kSbMediaMaxAudioBitrateInBitsPerSecond = 40 * 1024 * 1024;
const uint32_t kSbMediaMaxVideoBitrateInBitsPerSecond = 200 * 1024 * 1024;
const uint32_t kSbMediaVideoFrameAlignment = 256;
const size_t kSbMemoryPageSize = 4096;
const uint32_t kSbNetworkReceiveBufferSize = 0;
const uint32_t kSbMaxThreads = 90;
const char kSbPathSepChar = ':';
const char* kSbPathSepString = ":";
const int kSbPreferredRgbaByteOrder = SB_PREFERRED_RGBA_BYTE_ORDER_RGBA;
const uint32_t kSbMaxSystemPathCacheDirectorySize = 24 * 1024 * 1024;

// ============================================================================
// 2. Logging
// ============================================================================
extern "C" {
void SbLog(SbLogPriority priority, const char* message) {
    std::fprintf(stderr, "[cobalt:%d] %s", (int)priority, message ? message : "");
    std::fflush(stderr);
}
void SbLogFlush() { std::fflush(stderr); }
void SbLogFormat(const char* format, va_list arguments) {
    std::vfprintf(stderr, format, arguments);
}
void SbLogRaw(const char* message) {
    if (message) std::fputs(message, stderr);
}
void SbLogRawFormat(const char* format, va_list arguments) {
    std::vfprintf(stderr, format, arguments);
}
}

// ============================================================================
// 3. Event Loop & Scheduler
// ============================================================================
struct ScheduledEvent {
    SbEventId id;
    int64_t due_us;
    SbEventCallback cb;
    void* ctx;
};

static std::mutex& g_ev_mu = *new std::mutex;
static void (*g_wake)() = nullptr;
bool g_matte_pi3 = false;
uint32_t g_matte_video_max_width = 3840;
uint32_t g_matte_video_max_height = 2160;
uint32_t g_matte_video_max_fps = 60;
uint32_t g_matte_video_codecs =
    MATTE_VIDEO_H264 | MATTE_VIDEO_VP9 | MATTE_VIDEO_VP9_HDR | MATTE_VIDEO_AV1 | MATTE_VIDEO_VP8;
static std::atomic<float> g_video_ratio{1.0f};
static std::deque<ScheduledEvent>& g_scheduled = *new std::deque<ScheduledEvent>;
static std::atomic<SbEventId> g_next_ev_id{1};

static int64_t now_mono_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

extern "C" {
SbEventId SbEventSchedule(SbEventCallback callback, void* context, int64_t delay) {
    if (!callback) return kSbEventIdInvalid;
    SbEventId id = g_next_ev_id.fetch_add(1);
    int64_t due = now_mono_us() + (delay > 0 ? delay : 0);
    bool earliest;
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        auto at = std::upper_bound(g_scheduled.begin(), g_scheduled.end(), due,
            [](int64_t time, const ScheduledEvent& ev) { return time < ev.due_us; });
        earliest = at == g_scheduled.begin();
        g_scheduled.insert(at, {id, due, callback, context});
    }
    if (earliest && g_wake) g_wake();
    return id;
}

void SbEventCancel(SbEventId id) {
    std::lock_guard<std::mutex> lk(g_ev_mu);
    g_scheduled.erase(
        std::remove_if(g_scheduled.begin(), g_scheduled.end(),
                       [id](const ScheduledEvent& e) { return e.id == id; }),
        g_scheduled.end());
}
}

// Keep cancellation effective until a callback starts. Bound each turn so a
// self-rescheduling callback cannot starve the shell's input and release events.
uint64_t matte_cobalt_dispatch() {
    constexpr int64_t idle_us = 1000000;
    const auto deadline = now_mono_us() + 2000;
    while (!g_stop_requested.load()) {
        ScheduledEvent ev;
        {
            std::lock_guard<std::mutex> lk(g_ev_mu);
            if (g_scheduled.empty()) return idle_us;
            const auto now = now_mono_us();
            ev = g_scheduled.front();
            if (ev.due_us > now) return std::min(idle_us, ev.due_us - now);
            if (now >= deadline) break;
            g_scheduled.pop_front();
        }
        ev.cb(ev.ctx);
    }
    return 0;
}

// ============================================================================
// 4. EGL/GBM (zero-copy DMA-BUF when render_node is set) or Surfaceless Pbuffer
// ============================================================================
struct SbWindowPrivate {
    int width;
    int height;
};

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#define MATTE_GBM_FORMAT_ARGB8888 0x34325241u
#define MATTE_GBM_BO_USE_RENDERING (1u << 2)

struct GbmApi {
    void* dl = nullptr;
    void* (*create_device)(int fd) = nullptr;
    void* (*surface_create)(void* gbm, uint32_t w, uint32_t h, uint32_t fmt, uint32_t flags) = nullptr;
    void (*surface_destroy)(void*) = nullptr;
    void* (*surface_lock_front_buffer)(void* surf) = nullptr;
    void (*surface_release_buffer)(void* surf, void* bo) = nullptr;
    int (*bo_get_fd)(void* bo) = nullptr;
    uint32_t (*bo_get_stride)(void* bo) = nullptr;
    uint32_t (*bo_get_format)(void* bo) = nullptr;
    uint64_t (*bo_get_modifier)(void* bo) = nullptr;
    uint32_t (*bo_get_offset)(void* bo, int plane) = nullptr;
};

struct GbmSlot {
    void* owner = nullptr;
    void* bo = nullptr;
    int dmabuf_fd = -1;
    bool locked = false;
};

static GbmApi g_gbm;
static int g_drm_fd = -1;
static void* g_gbm_dev = nullptr;
static void* g_gbm_surf = nullptr;
static std::mutex& g_gbm_mu = *new std::mutex;
static GbmSlot g_gbm_slots[3];
static auto& g_windows = *new std::unordered_map<EGLSurface, void*>;
// Native windows whose EGL surface is gone, with a buffer still on screen.
static auto& g_retired = *new std::unordered_set<void*>;

// An old surface may still have a buffer on screen after a Freeze. Keep
// its native window until the shell returns the last outstanding slot.
static void retire_surface(void* owner) {
    bool busy = false;
    for (auto& slot : g_gbm_slots) {
        if (slot.owner != owner) continue;
        if (slot.locked) { busy = true; continue; }
        close(slot.dmabuf_fd);
        slot = {};
    }
    if (busy) {
        g_retired.insert(owner);
        return;
    }
    g_retired.erase(owner);
    g_gbm.surface_destroy(owner);
}

static SbEglBoolean MatteDestroySurface(SbEglDisplay dpy, SbEglSurface surface) {
    if (!eglDestroySurface(dpy, surface)) return EGL_FALSE;
    std::lock_guard<std::mutex> lk(g_gbm_mu);
    auto it = g_windows.find(surface);
    if (it != g_windows.end()) {
        if (it->second == g_gbm_surf) g_gbm_surf = nullptr;
        retire_surface(it->second);
        g_windows.erase(it);
    }
    return EGL_TRUE;
}
static bool g_use_gbm = false;
static std::mutex& g_vsync_mu = *new std::mutex;
static std::condition_variable& g_vsync_cv = *new std::condition_variable;
static uint64_t g_vsync_seq = 0;
static std::atomic<int64_t> g_interactive_until{0};

static bool pace_ui() {
    return g_matte_pi3 || now_mono_us() >= g_interactive_until.load();
}

static void interactive_ui() {
    if (g_matte_pi3) return;
    g_interactive_until.store(now_mono_us() + 1500000);
    g_vsync_cv.notify_all();
}

static EGLDisplay g_egl_dpy = EGL_NO_DISPLAY;
static EGLSurface g_main_surface = EGL_NO_SURFACE;
static int g_surf_w = 1920;
static int g_surf_h = 1080;

static bool init_gbm() {
    if (g_render_node.empty()) return false;
    g_gbm.dl = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_gbm.dl) {
        std::fprintf(stderr, "[matte-cobalt] dlopen(libgbm.so.1) failed: %s\n", dlerror());
        return false;
    }
    g_gbm.create_device = reinterpret_cast<decltype(g_gbm.create_device)>(dlsym(g_gbm.dl, "gbm_create_device"));
    g_gbm.surface_create = reinterpret_cast<decltype(g_gbm.surface_create)>(dlsym(g_gbm.dl, "gbm_surface_create"));
    g_gbm.surface_destroy = reinterpret_cast<decltype(g_gbm.surface_destroy)>(dlsym(g_gbm.dl, "gbm_surface_destroy"));
    g_gbm.surface_lock_front_buffer = reinterpret_cast<decltype(g_gbm.surface_lock_front_buffer)>(dlsym(g_gbm.dl, "gbm_surface_lock_front_buffer"));
    g_gbm.surface_release_buffer = reinterpret_cast<decltype(g_gbm.surface_release_buffer)>(dlsym(g_gbm.dl, "gbm_surface_release_buffer"));
    g_gbm.bo_get_fd = reinterpret_cast<decltype(g_gbm.bo_get_fd)>(dlsym(g_gbm.dl, "gbm_bo_get_fd"));
    g_gbm.bo_get_stride = reinterpret_cast<decltype(g_gbm.bo_get_stride)>(dlsym(g_gbm.dl, "gbm_bo_get_stride"));
    g_gbm.bo_get_format = reinterpret_cast<decltype(g_gbm.bo_get_format)>(dlsym(g_gbm.dl, "gbm_bo_get_format"));
    g_gbm.bo_get_modifier = reinterpret_cast<decltype(g_gbm.bo_get_modifier)>(dlsym(g_gbm.dl, "gbm_bo_get_modifier"));
    g_gbm.bo_get_offset = reinterpret_cast<decltype(g_gbm.bo_get_offset)>(dlsym(g_gbm.dl, "gbm_bo_get_offset"));
    if (!g_gbm.create_device || !g_gbm.surface_create || !g_gbm.surface_lock_front_buffer ||
        !g_gbm.surface_destroy || !g_gbm.surface_release_buffer || !g_gbm.bo_get_fd || !g_gbm.bo_get_stride) {
        return false;
    }
    g_drm_fd = open(g_render_node.c_str(), O_RDWR | O_CLOEXEC);
    if (g_drm_fd < 0) {
        std::fprintf(stderr, "[matte-cobalt] open(%s) failed: %s\n", g_render_node.c_str(), std::strerror(errno));
        return false;
    }
    g_gbm_dev = g_gbm.create_device(g_drm_fd);
    if (!g_gbm_dev) {
        std::fprintf(stderr, "[matte-cobalt] gbm_create_device failed\n");
        return false;
    }
    g_use_gbm = true;
    std::fprintf(stderr, "[matte-cobalt] GBM initialized on %s\n", g_render_node.c_str());
    return true;
}

static SbEglDisplay MatteEglGetDisplay(SbEglNativeDisplayType /*display_id*/) {
    if (g_egl_dpy != EGL_NO_DISPLAY) return g_egl_dpy;
    auto get_platform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (g_use_gbm && g_gbm_dev && get_platform) {
        g_egl_dpy = get_platform(EGL_PLATFORM_GBM_KHR, g_gbm_dev, nullptr);
        std::fprintf(stderr, "[egl] GetPlatformDisplay(GBM) -> %p (err=0x%x)\n", g_egl_dpy, eglGetError());
        std::fflush(stderr);
    }
    if (g_use_gbm) return g_egl_dpy;
    if (g_egl_dpy == EGL_NO_DISPLAY && get_platform) {
        g_egl_dpy = get_platform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        std::fprintf(stderr, "[egl] GetPlatformDisplay(SURFACELESS) -> %p\n", g_egl_dpy);
        std::fflush(stderr);
    }
    if (g_egl_dpy == EGL_NO_DISPLAY) {
        g_egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    return g_egl_dpy;
}

static SbEglBoolean MatteEglInitialize(SbEglDisplay dpy, SbEglInt32* major, SbEglInt32* minor) {
    SbEglBoolean ok = eglInitialize(dpy, major, minor);
    std::fprintf(stderr, "[egl] Initialize(%p) -> %d (%d.%d, err=0x%x) vendor=%s\n",
                 dpy, (int)ok, major ? *major : -1, minor ? *minor : -1, eglGetError(),
                 ok ? (eglQueryString(dpy, EGL_VENDOR) ?: "?") : "?");
    std::fflush(stderr);
    return ok;
}

static SbEglBoolean MatteEglChooseConfig(
    SbEglDisplay dpy,
    const SbEglInt32* attrib_list,
    SbEglConfig* configs,
    SbEglInt32 config_size,
    SbEglInt32* num_config
) {
    std::vector<EGLint> patched;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            EGLint k = attrib_list[i];
            EGLint v = attrib_list[i + 1];
            if (k == EGL_SURFACE_TYPE) {
                if (g_use_gbm) {
                    // Mesa GBM configs only expose EGL_WINDOW_BIT (never EGL_PBUFFER_BIT).
                    v = (v & ~EGL_PBUFFER_BIT) | EGL_WINDOW_BIT;
                } else {
                    v = (v & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
                }
            }
            patched.push_back(k);
            patched.push_back(v);
        }
    }
    patched.push_back(EGL_NONE);
    SbEglBoolean ok = eglChooseConfig(dpy, patched.data(), configs, config_size, num_config);
    if (g_use_gbm) {
        std::fprintf(stderr, "[egl] GBM ChooseConfig -> %d (num=%d, err=0x%x)\n",
                     (int)ok, num_config ? *num_config : -1, eglGetError());
        std::fflush(stderr);
    }
    return ok;
}

static SbEglSurface MatteEglCreatePbufferSurface(
    SbEglDisplay dpy,
    SbEglConfig config,
    const SbEglInt32* attrib_list
) {
    if (g_use_gbm && g_gbm_dev) {
        uint32_t w = 1, h = 1;
        if (attrib_list) {
            for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
                if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0) w = (uint32_t)attrib_list[i + 1];
                if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0) h = (uint32_t)attrib_list[i + 1];
            }
        }
        EGLint visual_id = 0;
        eglGetConfigAttrib(dpy, config, EGL_NATIVE_VISUAL_ID, &visual_id);
        uint32_t gbm_fmt = visual_id ? (uint32_t)visual_id : MATTE_GBM_FORMAT_ARGB8888;
        void* dummy_gbm = g_gbm.surface_create(g_gbm_dev, w, h, gbm_fmt, MATTE_GBM_BO_USE_RENDERING);
        if (dummy_gbm) {
            EGLSurface s = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)dummy_gbm, nullptr);
            std::fprintf(stderr, "[egl] GBM CreatePbufferSurface(%ux%u) -> %p (err=0x%x)\n", w, h, s, eglGetError());
            std::fflush(stderr);
            std::lock_guard<std::mutex> lk(g_gbm_mu);
            if (s) g_windows[s] = dummy_gbm;
            else g_gbm.surface_destroy(dummy_gbm);
            return s;
        }
    }
    return eglCreatePbufferSurface(dpy, config, attrib_list);
}

static SbEglContext MatteEglCreateContext(
    SbEglDisplay dpy,
    SbEglConfig config,
    SbEglContext share,
    const SbEglInt32* attrib_list
) {
    EGLContext ctx = eglCreateContext(dpy, config, share, attrib_list);
    std::fprintf(stderr, "[egl] CreateContext -> %p (err=0x%x)\n", ctx, eglGetError());
    std::fflush(stderr);
    return ctx;
}

static SbEglBoolean MatteEglMakeCurrent(
    SbEglDisplay dpy,
    SbEglSurface draw,
    SbEglSurface read,
    SbEglContext ctx
) {
    static std::atomic<int> mc_logged{0};
    EGLBoolean ok = eglMakeCurrent(dpy, draw, read, ctx);
    if (!ok || mc_logged < 5) {
        mc_logged++;
        const char* ren = (ok && ctx != EGL_NO_CONTEXT) ? (const char*)glGetString(GL_RENDERER) : "-";
        std::fprintf(stderr, "[egl] MakeCurrent(draw=%p, ctx=%p) -> %d (err=0x%x, renderer=%s)\n",
                     draw, ctx, (int)ok, eglGetError(), ren ? ren : "?");
        std::fflush(stderr);
    }
    return ok;
}

static SbEglSurface MatteEglCreateWindowSurface(
    SbEglDisplay dpy,
    SbEglConfig config,
    SbEglNativeWindowType /*win*/,
    const SbEglInt32* /*attrib_list*/
) {
    if (g_use_gbm && g_gbm_dev) {
        EGLint visual_id = 0;
        eglGetConfigAttrib(dpy, config, EGL_NATIVE_VISUAL_ID, &visual_id);
        uint32_t gbm_fmt = visual_id ? (uint32_t)visual_id : MATTE_GBM_FORMAT_ARGB8888;
        std::lock_guard<std::mutex> lk(g_gbm_mu);
        g_gbm_surf = g_gbm.surface_create(
            g_gbm_dev, (uint32_t)g_surf_w, (uint32_t)g_surf_h,
            gbm_fmt, MATTE_GBM_BO_USE_RENDERING);
        if (g_gbm_surf) {
            g_main_surface = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)g_gbm_surf, nullptr);
            std::fprintf(stderr, "[egl] GBM CreateWindowSurface(fmt=0x%x) -> %p (err=0x%x)\n",
                         gbm_fmt, g_main_surface, eglGetError());
            if (g_main_surface) g_windows[g_main_surface] = g_gbm_surf;
            else { g_gbm.surface_destroy(g_gbm_surf); g_gbm_surf = nullptr; }
            return g_main_surface;
        }
        return EGL_NO_SURFACE;
    }
    const EGLint pbuf_attribs[] = {
        EGL_WIDTH, g_surf_w,
        EGL_HEIGHT, g_surf_h,
        EGL_NONE,
    };
    g_main_surface = eglCreatePbufferSurface(dpy, config, pbuf_attribs);
    return g_main_surface;
}

// A server sent something since the start or the last failure. One that takes
// the connection may never do so.
static std::atomic<bool> g_server_answered{false};
// And a page drew after that: until then nothing listens to the remote. (What
// Evergreen draws before it is only the splash screen it kept from YouTube.)
static std::atomic<bool> g_page_drew{false};
static void no_page() {
    g_server_answered.store(false, std::memory_order_release);
    g_page_drew.store(false, std::memory_order_release);
}

static SbEglBoolean MatteEglSwapBuffers(SbEglDisplay dpy, SbEglSurface surface) {
    if (surface == g_main_surface && g_server_answered.load(std::memory_order_acquire))
        g_page_drew.store(true, std::memory_order_release);
    if (g_use_gbm && surface == g_main_surface && g_gbm_surf && g_on_dmabuf) {
        static int swap_logged = 0;
        SbEglBoolean ok = eglSwapBuffers(dpy, surface);
        if (swap_logged < 3) {
            std::fprintf(stderr, "[egl] GBM SwapBuffers -> %d (err=0x%x)\n", (int)ok, eglGetError());
            std::fflush(stderr);
        }
        if (!ok) return ok;
        void* bo = g_gbm.surface_lock_front_buffer(g_gbm_surf);
        if (!bo) {
            std::fprintf(stderr, "[egl] gbm_surface_lock_front_buffer returned NULL\n");
            std::fflush(stderr);
            return ok;
        }

        int slot = -1;
        bool is_new = false;
        int fd = -1;
        {
            std::lock_guard<std::mutex> lk(g_gbm_mu);
            for (int i = 0; i < 3; ++i) {
                if (g_gbm_slots[i].owner == g_gbm_surf && g_gbm_slots[i].bo == bo) {
                    slot = i;
                    fd = g_gbm_slots[i].dmabuf_fd;
                    g_gbm_slots[i].locked = true;
                    break;
                }
            }
            if (slot < 0) {
                // A driver may rotate through more BOs than Matte has slots.
                // Prefer an empty slot, then replace a returned attachment.
                int available = -1;
                for (int i = 0; i < 3; ++i) {
                    if (g_gbm_slots[i].locked) continue;
                    available = i;
                    if (!g_gbm_slots[i].bo) break;
                }
                if (available >= 0 && (fd = g_gbm.bo_get_fd(bo)) >= 0) {
                    slot = available;
                    auto& old = g_gbm_slots[slot];
                    if (old.dmabuf_fd >= 0) close(old.dmabuf_fd);
                    old = {g_gbm_surf, bo, fd, true};
                    is_new = true;
                }
            }
        }
        if (slot >= 0 && fd >= 0) {
            uint32_t fourcc = g_gbm.bo_get_format ? g_gbm.bo_get_format(bo) : MATTE_GBM_FORMAT_ARGB8888;
            uint64_t modifier = g_gbm.bo_get_modifier ? g_gbm.bo_get_modifier(bo) : 0;
            uint32_t offset = g_gbm.bo_get_offset ? g_gbm.bo_get_offset(bo, 0) : 0;
            uint32_t pitch = g_gbm.bo_get_stride(bo);
            if (swap_logged < 3) {
                swap_logged++;
                std::fprintf(stderr, "[egl] GBM dmabuf slot=%d fd=%d fmt=0x%x mod=0x%llx off=%u pitch=%u new=%d\n",
                             slot, fd, fourcc, (unsigned long long)modifier, offset, pitch, (int)is_new);
                std::fflush(stderr);
            }
            g_swap_count.fetch_add(1);
            // Limit UI submissions only. The system video player runs independently.
            // Count rendering and the previous vsync wait toward the interval.
            // Navigation runs at display cadence. Cap background animation
            // after a quiet interval and interrupt the wait on remote input.
            if (pace_ui()) {
                using Clock = std::chrono::steady_clock;
                static thread_local Clock::time_point next_frame{};
                std::unique_lock<std::mutex> lk(g_vsync_mu);
                if (Clock::now() < next_frame) {
                    g_vsync_cv.wait_until(lk, next_frame, [] { return g_stop_requested.load() || !pace_ui(); });
                }
                next_frame = Clock::now() + std::chrono::microseconds(33333);
            }
            uint64_t seq_before = 0;
            {
                std::lock_guard<std::mutex> lk(g_vsync_mu);
                seq_before = g_vsync_seq;
            }
            g_on_dmabuf(g_on_frame_ud, slot, fd, (uint32_t)g_surf_w, (uint32_t)g_surf_h,
                        fourcc, modifier, offset, pitch, is_new);
            // Pace Cobalt's render thread to Matte's real display vsync (Event::Frame)
            // because Mesa GBM has no built-in swap interval / CRTC pacing.
            std::unique_lock<std::mutex> vlk(g_vsync_mu);
            g_vsync_cv.wait_for(vlk, std::chrono::milliseconds(50), [&] {
                return g_vsync_seq != seq_before || g_stop_requested.load();
            });
        } else {
            g_gbm.surface_release_buffer(g_gbm_surf, bo);
        }
        return ok;
    }

    if (surface == g_main_surface && g_surf_w > 0 && g_surf_h > 0 && g_on_frame) {
        // glReadPixels already waits for the result.
        static thread_local std::vector<uint8_t> tmp;

        size_t bytes = (size_t)g_surf_w * g_surf_h * 4;
        if (tmp.size() != bytes) tmp.resize(bytes);

        glReadPixels(0, 0, g_surf_w, g_surf_h, GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
        g_swap_count.fetch_add(1);
        g_on_frame(g_on_frame_ud, tmp.data(), (uint32_t)g_surf_w, (uint32_t)g_surf_h);
    }
    return eglSwapBuffers(dpy, surface);
}

static SbEglBoolean MatteEglCopyBuffers(SbEglDisplay dpy, SbEglSurface s, SbEglNativePixmapType t) {
    return eglCopyBuffers(dpy, s, (EGLNativePixmapType)t);
}
static SbEglSurface MatteEglCreatePixmapSurface(SbEglDisplay dpy, SbEglConfig c, SbEglNativePixmapType p, const SbEglInt32* a) {
    return eglCreatePixmapSurface(dpy, c, (EGLNativePixmapType)p, a);
}

static const SbEglInterface g_matte_egl = {
    &MatteEglChooseConfig,
    &MatteEglCopyBuffers,
    &MatteEglCreateContext,
    &MatteEglCreatePbufferSurface,
    &MatteEglCreatePixmapSurface,
    &MatteEglCreateWindowSurface,
    &eglDestroyContext,
    &MatteDestroySurface,
    &eglGetConfigAttrib,
    &eglGetConfigs,
    &eglGetCurrentDisplay,
    &eglGetCurrentSurface,
    &MatteEglGetDisplay,
    &eglGetError,
    &eglGetProcAddress,
    &MatteEglInitialize,
    &MatteEglMakeCurrent,
    &eglQueryContext,
    &eglQueryString,
    &eglQuerySurface,
    &MatteEglSwapBuffers,
    &eglTerminate,
    &eglWaitGL,
    &eglWaitNative,
    &eglBindTexImage,
    &eglReleaseTexImage,
    &eglSurfaceAttrib,
    &eglSwapInterval,
    &eglBindAPI,
    &eglQueryAPI,
    &eglCreatePbufferFromClientBuffer,
    &eglReleaseThread,
    &eglWaitClient,
    &eglGetCurrentContext,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr,
};

extern "C" {
const SbEglInterface* SbGetEglInterface() { return &g_matte_egl; }

SbWindow SbWindowCreate(const SbWindowOptions* options) {
    auto* w = new SbWindowPrivate();
    w->width = (options && options->size.width > 0) ? options->size.width : (int)g_win_width;
    w->height = (options && options->size.height > 0) ? options->size.height : (int)g_win_height;
    g_surf_w = w->width;
    g_surf_h = w->height;
    g_active_window = w;
    return w;
}
bool SbWindowDestroy(SbWindow window) {
    if (g_active_window == window) g_active_window = kSbWindowInvalid;
    delete window;
    return true;
}
bool SbWindowGetSize(SbWindow window, SbWindowSize* size) {
    if (!window || !size) return false;
    size->width = window->width;
    size->height = window->height;
    size->video_pixel_ratio = g_video_ratio;
    return true;
}
void* SbWindowGetPlatformHandle(SbWindow window) { return window; }
float SbWindowGetDiagonalSizeInInches(SbWindow /*window*/) { return 55.0f; }
void SbWindowSetDefaultOptions(SbWindowOptions* options) {
    if (!options) return;
    std::memset(options, 0, sizeof(*options));
    options->size.width = (int)g_win_width;
    options->size.height = (int)g_win_height;
    options->size.video_pixel_ratio = g_video_ratio;
}
}

// ============================================================================
// 5. System, Paths, CPU, TimeZone, Threads, File
// ============================================================================
// Evergreen can't load its page. It shows nothing itself: it asks the platform
// to tell the viewer, and waits for an answer to try again (it spaces the tries
// out) or to stop.
struct ConnectionError {
    SbSystemPlatformErrorCallback answer;
    void* context;
    SbEventId retry;
};
// Heap-allocated so Evergreen threads cannot race with static destructors at exit.
static std::mutex& g_error_mu = *new std::mutex();
static std::optional<ConnectionError>& g_error = *new std::optional<ConnectionError>();
static std::atomic<bool> g_shown{true};
constexpr int64_t kRetryUs = 2000000;

// Whether Evergreen waited for it.
static bool answer_error(SbSystemPlatformErrorResponse response) {
    std::optional<ConnectionError> error;
    {
        std::lock_guard<std::mutex> lk(g_error_mu);
        error.swap(g_error);
    }
    if (!error) return false;
    SbEventCancel(error->retry);
    error->answer(response, error->context);
    return true;
}

// Try again by itself once there is a network, and someone to see the page.
static void retry_connection(void*) {
    if (g_shown && !SbSystemNetworkIsDisconnected()) {
        answer_error(kSbSystemPlatformErrorResponsePositive);
        return;
    }
    std::lock_guard<std::mutex> lk(g_error_mu);
    if (g_error) g_error->retry = SbEventSchedule(retry_connection, nullptr, kRetryUs);
}

extern "C" {
bool SbSystemGetPath(SbSystemPathId path_id, char* out_path, int path_size) {
    if (!out_path || path_size <= 0) return false;
    std::string p;
    switch (path_id) {
        case kSbSystemPathContentDirectory: p = g_content_dir; break;
        case kSbSystemPathCacheDirectory: p = g_cache_dir; break;
        case kSbSystemPathStorageDirectory: p = g_storage_dir; break;
        case kSbSystemPathDebugOutputDirectory: p = "/tmp"; break;
        case kSbSystemPathTempDirectory: p = "/tmp"; break;
        case kSbSystemPathFontDirectory: p = g_font_dir; break;
        case kSbSystemPathFontConfigurationDirectory: p = g_font_cfg_dir; break;
        case kSbSystemPathExecutableFile: p = "/app/bin/matte-cobalt"; break;
        default: return false;
    }
    if ((int)p.size() >= path_size) return false;
    std::memcpy(out_path, p.c_str(), p.size() + 1);
    return true;
}

bool SbSystemGetProperty(SbSystemPropertyId property_id, char* out_value, int value_length) {
    if (!out_value || value_length <= 0) return false;
#if defined(__aarch64__)
    constexpr auto platform = "Linux; aarch64";
    constexpr auto chipset = "aarch64";
#else
    constexpr auto platform = "Linux; x86_64";
    constexpr auto chipset = "x86_64";
#endif
    const char* v = nullptr;
    switch (property_id) {
        case kSbSystemPropertyFriendlyName: v = "Matte TV"; break;
        case kSbSystemPropertyPlatformName: v = platform; break;
        case kSbSystemPropertyBrandName: v = "Matte"; break;
        case kSbSystemPropertyModelName: v = "MatteBox"; break;
        case kSbSystemPropertySystemIntegratorName: v = "Matte"; break;
        case kSbSystemPropertyFirmwareVersion: v = "0.1.0"; break;
        case kSbSystemPropertyModelYear: v = "2026"; break;
        case kSbSystemPropertyChipsetModelNumber: v = chipset; break;
        default: return false;
    }
    if ((int)std::strlen(v) >= value_length) return false;
    std::strcpy(out_value, v);
    return true;
}

const char* SbSystemGetLocaleId() { return "en-US"; }
int SbSystemGetNumberOfProcessors() {
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof allowed, &allowed) == 0) return CPU_COUNT(&allowed);
    return std::max(1, (int)sysconf(_SC_NPROCESSORS_ONLN));
}
int64_t SbSystemGetTotalCPUMemory() {
    const int64_t budget = (g_matte_pi3 ? 384LL : 1024LL) * 1024 * 1024;
    struct sysinfo info;
    if (sysinfo(&info) != 0) return budget;
    return std::min(budget, (int64_t)info.totalram * info.mem_unit);
}
int64_t SbSystemGetUsedCPUMemory() {
    long pages = 0;
    if (auto* f = fopen("/proc/self/statm", "re")) {
        if (fscanf(f, "%*s %ld", &pages) != 1) pages = 0;
        fclose(f);
    }
    return pages * sysconf(_SC_PAGESIZE);
}
int64_t SbSystemGetTotalGPUMemory() { return 512LL * 1024 * 1024; }
int64_t SbSystemGetUsedGPUMemory() { return 0; }
bool SbSystemHasCapability(SbSystemCapabilityId /*id*/) { return false; }
void SbSystemHideSplashScreen() {}
// No interface is up with a non-link-local address, or (when /proc/net routes
// are readable) no up default route exists. Not knowing counts as connected.
static int has_default_route() {
    bool readable = false;
    if (auto* f = fopen("/proc/net/route", "re")) {
        readable = true;
        char line[256];
        if (fgets(line, sizeof line, f)) {  // header
            while (fgets(line, sizeof line, f)) {
                char iface[64];
                unsigned long dest = 1;
                unsigned flags = 0;
                if (std::sscanf(line, "%63s %lx %*x %x", iface, &dest, &flags) == 3 &&
                    std::strcmp(iface, "lo") != 0 && dest == 0 && (flags & 1u)) {
                    fclose(f);
                    return 1;
                }
            }
        }
        fclose(f);
    }
    if (auto* f = fopen("/proc/net/ipv6_route", "re")) {
        readable = true;
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char dest[40], iface[64];
            unsigned prefix = 1, flags = 0;
            if (std::sscanf(line, "%39s %x %*s %*x %*s %*x %*x %*x %x %63s",
                            dest, &prefix, &flags, iface) == 4 &&
                std::strcmp(iface, "lo") != 0 && prefix == 0 &&
                std::strcmp(dest, "00000000000000000000000000000000") == 0 &&
                (flags & 1u)) {
                fclose(f);
                return 1;
            }
        }
        fclose(f);
    }
    return readable ? 0 : -1;
}
bool SbSystemNetworkIsDisconnected() {
    struct ifaddrs* all = nullptr;
    if (getifaddrs(&all) != 0) return false;
    bool connected = false;
    for (auto* p = all; p && !connected; p = p->ifa_next) {
        constexpr unsigned up = IFF_UP | IFF_RUNNING;
        if (!p->ifa_addr || (p->ifa_flags & IFF_LOOPBACK) || (p->ifa_flags & up) != up) continue;
        if (p->ifa_addr->sa_family == AF_INET) {
            auto* a = reinterpret_cast<const struct sockaddr_in*>(p->ifa_addr);
            connected = (ntohl(a->sin_addr.s_addr) >> 16) != 0xa9fe;  // 169.254/16
        } else if (p->ifa_addr->sa_family == AF_INET6) {
            auto* a = reinterpret_cast<const struct sockaddr_in6*>(p->ifa_addr);
            connected = !IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr);
        }
    }
    freeifaddrs(all);
    if (!connected) return true;
    int route = has_default_route();
    return route == 0;
}
void SbSystemRequestConceal() {}
void SbSystemRequestFreeze() {}
void SbSystemRequestStop(int /*error_level*/) { g_stop_requested.store(true); if (g_wake) g_wake(); }
bool SbSystemSupportsResume() { return false; }
void SbSystemBreakIntoDebugger() {
    std::fprintf(stderr, "[sb] SbSystemBreakIntoDebugger() called! eglErr=0x%x glErr=0x%x\n",
                 eglGetError(), glGetError());
    void* bt[16];
    int n = backtrace(bt, 16);
    for (int i = 0; i < n; ++i) {
        Dl_info info{};
        if (dladdr(bt[i], &info) && info.dli_fname) {
            std::fprintf(stderr, "  #%d %s (%s+0x%lx) [%p]\n", i, info.dli_fname,
                         info.dli_sname ? info.dli_sname : "?",
                         (unsigned long)((uintptr_t)bt[i] - (uintptr_t)info.dli_fbase), bt[i]);
        } else {
            std::fprintf(stderr, "  #%d [%p]\n", i, bt[i]);
        }
    }
    std::fflush(stderr);
    std::abort();
}
SbSystemError SbSystemGetLastError() { return errno; }
void SbSystemClearLastError() { errno = 0; }
int SbSystemGetErrorString(SbSystemError error, char* out_string, int string_length) {
    if (!out_string || string_length <= 0) return 0;
    const char* s = std::strerror(error);
    int n = std::snprintf(out_string, string_length, "%s", s ? s : "unknown");
    return n > 0 ? std::min(n, string_length - 1) : 0;
}
void SbSystemGetRandomData(void* out_buffer, int buffer_size) {
    if (!out_buffer || buffer_size <= 0) return;
    auto* out = static_cast<char*>(out_buffer);
    // A signal can cut a read over 256 bytes short.
    for (size_t left = buffer_size; left > 0;) {
        ssize_t n = getrandom(out, left, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            // Never pass off what was in the buffer as random: keys come of it.
            std::fprintf(stderr, "[sb] getrandom: %s\n", std::strerror(errno));
            std::abort();
        }
        out += n;
        left -= n;
    }
}
uint64_t SbSystemGetRandomUInt64() {
    uint64_t v = 0;
    SbSystemGetRandomData(&v, sizeof(v));
    return v;
}
int SbSystemGetStack(void** /*out_stack*/, int /*stack_size*/) { return 0; }
bool SbSystemSymbolize(const void* /*address*/, char* /*out_buffer*/, int /*buffer_size*/) { return false; }
const void* SbSystemGetExtension(const char* /*name*/) { return nullptr; }
bool SbSystemRaisePlatformError(SbSystemPlatformErrorType type, SbSystemPlatformErrorCallback callback, void* user_data) {
    if (type != kSbSystemPlatformErrorTypeConnectionError) return false;
    no_page();
    if (callback) {
        std::lock_guard<std::mutex> lk(g_error_mu);
        if (g_error) return false;  // one at a time
        g_error = {callback, user_data, SbEventSchedule(retry_connection, nullptr, kRetryUs)};
    }
    std::fprintf(stderr, "[matte-cobalt] can't load the page\n");
    if (g_on_offline) g_on_offline();
    return true;
}
bool SbSystemSignWithCertificationSecretKey(const uint8_t* /*msg*/, size_t /*len*/, uint8_t* /*digest*/, size_t /*dlen*/) { return false; }

bool SbCPUFeaturesGet(SbCPUFeatures* features) {
    if (!features) return false;
    std::memset(features, 0, sizeof(*features));
#if defined(__aarch64__)
    features->architecture = kSbCPUFeaturesArchitectureArm64;
    features->arm.has_neon = true;
#else
    features->architecture = kSbCPUFeaturesArchitectureX86_64;
    features->x86.vendor = "GenuineIntel";
    features->x86.has_cmov = true;
    features->x86.has_mmx = true;
    features->x86.has_sse = true;
    features->x86.has_sse2 = true;
    features->x86.has_tsc = true;
    features->x86.has_sse3 = true;
    features->x86.has_ssse3 = true;
    features->x86.has_sse41 = true;
    features->x86.has_sse42 = true;
    features->x86.has_popcnt = true;
#endif
    return true;
}

SbTimeZone SbTimeZoneGetCurrent() { return 0; }
const char* SbTimeZoneGetName() { return "UTC"; }

SbThreadId SbThreadGetId() { return (SbThreadId)syscall(SYS_gettid); }
bool SbThreadSetPriority(SbThreadPriority /*p*/) { return false; }
bool SbThreadContextGetPointer(SbThreadContext /*ctx*/, SbThreadContextProperty /*prop*/, void** /*out*/) { return false; }
SbThreadSampler SbThreadSamplerCreate(pthread_t /*thread*/) { return kSbThreadSamplerInvalid; }
void SbThreadSamplerDestroy(SbThreadSampler /*s*/) {}
SbThreadContext SbThreadSamplerFreeze(SbThreadSampler /*s*/) { return kSbThreadContextInvalid; }
bool SbThreadSamplerThaw(SbThreadSampler /*s*/) { return false; }

// Write a new file at `tmp` (a mkstemp template beside `path`), then put it in
// the place of `path`. The old file stays on low disk space or an interrupted
// write. The new one's descriptor, or -1.
static int replace_file(std::string tmp, const char* path, const char* data, int64_t size) {
    int fd = mkostemp(tmp.data(), O_CLOEXEC);
    if (fd < 0) return -1;
    int64_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += n;
    }
    if (done != size || fsync(fd) || rename(tmp.c_str(), path)) {
        close(fd);
        unlink(tmp.c_str());
        return -1;
    }
    return fd;
}

bool SbFileAtomicReplace(const char* path, const char* data, int64_t data_size) {
    if (!path || data_size < 0 || (!data && data_size > 0)) return false;
    int fd = replace_file(std::string(path) + ".XXXXXX", path, data, data_size);
    return fd >= 0 && close(fd) == 0;
}
}

// ============================================================================
// 6. File-backed SbStorage
// ============================================================================
struct SbStorageRecordPrivate {
    std::string path;
    int fd;
};

static std::string storage_path_for(const char* name) {
    if (g_storage_dir.empty() || (name && std::strchr(name, '/'))) return {};
    return g_storage_dir + "/" + (name && name[0] ? name : "default") + ".bin";
}

extern "C" {
SbStorageRecord SbStorageOpenRecord(const char* name) {
    std::string p = storage_path_for(name);
    int fd = open(p.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return kSbStorageInvalidRecord;
    return new SbStorageRecordPrivate{p, fd};
}
bool SbStorageCloseRecord(SbStorageRecord record) {
    if (!SbStorageIsValidRecord(record)) return false;
    bool ok = close(record->fd) == 0;
    delete record;
    return ok;
}
bool SbStorageDeleteRecord(const char* name) {
    return unlink(storage_path_for(name).c_str()) == 0;
}
int64_t SbStorageGetRecordSize(SbStorageRecord record) {
    if (!SbStorageIsValidRecord(record)) return -1;
    struct stat st;
    if (fstat(record->fd, &st) != 0) return -1;
    return st.st_size;
}
int64_t SbStorageReadRecord(SbStorageRecord record, char* out_data, int64_t data_size) {
    if (!SbStorageIsValidRecord(record) || !out_data || data_size < 0) return -1;
    int64_t done = 0;
    while (done < data_size) {
        ssize_t n = pread(record->fd, out_data + done, data_size - done, done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (!n) break;
        done += n;
    }
    return done;
}
bool SbStorageWriteRecord(SbStorageRecord record, const char* data, int64_t data_size) {
    if (!SbStorageIsValidRecord(record) || data_size < 0 || (!data && data_size)) return false;
    int fd = replace_file(g_storage_dir + "/.record-XXXXXX", record->path.c_str(), data, data_size);
    if (fd < 0) return false;
    close(record->fd);
    record->fd = fd;
    return true;
}
}

// ============================================================================
// 7. POSIX SbSocket + epoll SbSocketWaiter
// ============================================================================
struct SbSocketPrivate {
    int fd;
    SbSocketAddressType addr_type;
    SbSocketProtocol protocol;
    SbSocketError last_error;
    bool to_server = false;  // we connected it, not a phone on the network
};

static SbSocketError map_errno(int e) {
    switch (e) {
        case 0: return kSbSocketOk;
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case EINPROGRESS: return kSbSocketPending;
        case ECONNRESET:
        case EPIPE: return kSbSocketErrorConnectionReset;
        default: return kSbSocketErrorFailed;
    }
}

static bool sb_to_sockaddr(const SbSocketAddress* sb, struct sockaddr_storage* out, socklen_t* len) {
    std::memset(out, 0, sizeof(*out));
    if (sb->type == kSbSocketAddressTypeIpv4) {
        auto* a = reinterpret_cast<struct sockaddr_in*>(out);
        a->sin_family = AF_INET;
        a->sin_port = htons((uint16_t)sb->port);
        std::memcpy(&a->sin_addr, sb->address, 4);
        *len = sizeof(*a);
        return true;
    }
    if (sb->type == kSbSocketAddressTypeIpv6) {
        auto* a = reinterpret_cast<struct sockaddr_in6*>(out);
        a->sin6_family = AF_INET6;
        a->sin6_port = htons((uint16_t)sb->port);
        std::memcpy(&a->sin6_addr, sb->address, 16);
        *len = sizeof(*a);
        return true;
    }
    return false;
}

static bool sockaddr_to_sb(const struct sockaddr* sa, SbSocketAddress* out) {
    std::memset(out, 0, sizeof(*out));
    if (sa->sa_family == AF_INET) {
        auto* a = reinterpret_cast<const struct sockaddr_in*>(sa);
        out->type = kSbSocketAddressTypeIpv4;
        out->port = ntohs(a->sin_port);
        std::memcpy(out->address, &a->sin_addr, 4);
        return true;
    }
    if (sa->sa_family == AF_INET6) {
        auto* a = reinterpret_cast<const struct sockaddr_in6*>(sa);
        out->type = kSbSocketAddressTypeIpv6;
        out->port = ntohs(a->sin6_port);
        std::memcpy(out->address, &a->sin6_addr, 16);
        return true;
    }
    return false;
}

extern "C" {
SbSocket SbSocketCreate(SbSocketAddressType address_type, SbSocketProtocol protocol) {
    int domain = (address_type == kSbSocketAddressTypeIpv6) ? AF_INET6 : AF_INET;
    int type = (protocol == kSbSocketProtocolUdp) ? SOCK_DGRAM : SOCK_STREAM;
    int fd = socket(domain, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return kSbSocketInvalid;
    return new SbSocketPrivate{fd, address_type, protocol, kSbSocketOk};
}
bool SbSocketDestroy(SbSocket s) {
    if (!SbSocketIsValid(s)) return false;
    close(s->fd);
    delete s;
    return true;
}
SbSocketError SbSocketConnect(SbSocket s, const SbSocketAddress* address) {
    if (!SbSocketIsValid(s) || !address) return kSbSocketErrorFailed;
    struct sockaddr_storage ss;
    socklen_t len = 0;
    if (!sb_to_sockaddr(address, &ss, &len)) return kSbSocketErrorFailed;
    s->to_server = true;
    int r = connect(s->fd, reinterpret_cast<struct sockaddr*>(&ss), len);
    s->last_error = (r == 0) ? kSbSocketOk : map_errno(errno);
    return s->last_error;
}
SbSocketError SbSocketBind(SbSocket s, const SbSocketAddress* local_address) {
    if (!SbSocketIsValid(s) || !local_address) return kSbSocketErrorFailed;
    struct sockaddr_storage ss;
    socklen_t len = 0;
    if (!sb_to_sockaddr(local_address, &ss, &len)) return kSbSocketErrorFailed;
    int r = bind(s->fd, reinterpret_cast<struct sockaddr*>(&ss), len);
    s->last_error = (r == 0) ? kSbSocketOk : map_errno(errno);
    return s->last_error;
}
SbSocketError SbSocketListen(SbSocket s) {
    if (!SbSocketIsValid(s)) return kSbSocketErrorFailed;
    int r = listen(s->fd, SOMAXCONN);
    s->last_error = (r == 0) ? kSbSocketOk : map_errno(errno);
    return s->last_error;
}
SbSocket SbSocketAccept(SbSocket s) {
    if (!SbSocketIsValid(s)) return kSbSocketInvalid;
    int fd = accept4(s->fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) { s->last_error = map_errno(errno); return kSbSocketInvalid; }
    s->last_error = kSbSocketOk;
    return new SbSocketPrivate{fd, s->addr_type, s->protocol, kSbSocketOk};
}
bool SbSocketIsConnected(SbSocket s) {
    if (!SbSocketIsValid(s)) return false;
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    return getpeername(s->fd, reinterpret_cast<struct sockaddr*>(&ss), &len) == 0;
}
bool SbSocketIsConnectedAndIdle(SbSocket s) {
    if (!SbSocketIsConnected(s)) return false;
    char c;
    ssize_t r = recv(s->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}
SbSocketError SbSocketGetLastError(SbSocket s) {
    return SbSocketIsValid(s) ? s->last_error : kSbSocketErrorFailed;
}
bool SbSocketGetLocalAddress(SbSocket s, SbSocketAddress* out) {
    if (!SbSocketIsValid(s) || !out) return false;
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getsockname(s->fd, reinterpret_cast<struct sockaddr*>(&ss), &len) != 0) return false;
    return sockaddr_to_sb(reinterpret_cast<struct sockaddr*>(&ss), out);
}
bool SbSocketGetInterfaceAddress(const SbSocketAddress* /*dest*/, SbSocketAddress* out_addr, SbSocketAddress* out_mask) {
    struct ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return false;
    bool found = false;
    for (auto* p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || (p->ifa_flags & IFF_LOOPBACK)) continue;
        if (p->ifa_addr->sa_family == AF_INET) {
            if (out_addr) sockaddr_to_sb(p->ifa_addr, out_addr);
            if (out_mask && p->ifa_netmask) sockaddr_to_sb(p->ifa_netmask, out_mask);
            found = true;
            break;
        }
    }
    freeifaddrs(ifa);
    return found;
}
int SbSocketReceiveFrom(SbSocket s, char* out_data, int data_size, SbSocketAddress* out_source) {
    if (!SbSocketIsValid(s) || !out_data) return -1;
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    ssize_t r = recvfrom(s->fd, out_data, data_size, 0,
                         out_source ? reinterpret_cast<struct sockaddr*>(&ss) : nullptr,
                         out_source ? &len : nullptr);
    if (r < 0) { s->last_error = map_errno(errno); return -1; }
    s->last_error = kSbSocketOk;
    if (r > 0 && s->to_server) g_server_answered.store(true, std::memory_order_release);
    if (out_source && len > 0) sockaddr_to_sb(reinterpret_cast<struct sockaddr*>(&ss), out_source);
    return (int)r;
}
int SbSocketSendTo(SbSocket s, const char* data, int data_size, const SbSocketAddress* dest) {
    if (!SbSocketIsValid(s) || !data) return -1;
    struct sockaddr_storage ss;
    socklen_t len = 0;
    const struct sockaddr* sa = nullptr;
    if (dest && sb_to_sockaddr(dest, &ss, &len)) sa = reinterpret_cast<struct sockaddr*>(&ss);
    ssize_t r = sendto(s->fd, data, data_size, MSG_NOSIGNAL, sa, len);
    if (r < 0) { s->last_error = map_errno(errno); return -1; }
    s->last_error = kSbSocketOk;
    return (int)r;
}
bool SbSocketIsIpv6Supported() { return true; }
bool SbSocketSetBroadcast(SbSocket s, bool v) { int x = v ? 1 : 0; return setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &x, sizeof(x)) == 0; }
bool SbSocketSetReuseAddress(SbSocket s, bool v) { int x = v ? 1 : 0; return setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &x, sizeof(x)) == 0; }
bool SbSocketSetReceiveBufferSize(SbSocket s, int32_t sz) { return setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0; }
bool SbSocketSetSendBufferSize(SbSocket s, int32_t sz) { return setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0; }
bool SbSocketSetTcpKeepAlive(SbSocket s, bool v, int64_t /*period*/) { int x = v ? 1 : 0; return setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &x, sizeof(x)) == 0; }
bool SbSocketSetTcpNoDelay(SbSocket s, bool v) { int x = v ? 1 : 0; return setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &x, sizeof(x)) == 0; }
bool SbSocketSetTcpWindowScaling(SbSocket /*s*/, bool /*v*/) { return true; }
bool SbSocketJoinMulticastGroup(SbSocket /*s*/, const SbSocketAddress* /*a*/) { return false; }
}

// epoll-based SbSocketWaiter
struct WaiterEntry {
    SbSocket socket;
    void* context;
    SbSocketWaiterCallback callback;
    int interests;
    bool persistent;
};
struct SbSocketWaiterPrivate {
    int epfd;
    int wakefd;
    std::unordered_map<int, WaiterEntry> entries;
};

extern "C" {
SbSocketWaiter SbSocketWaiterCreate() {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    // A semaphore: each wake-up ends one wait.
    int wf = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE);
    if (ep < 0 || wf < 0) { if (ep >= 0) close(ep); if (wf >= 0) close(wf); return kSbSocketWaiterInvalid; }
    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = wf;
    epoll_ctl(ep, EPOLL_CTL_ADD, wf, &ev);
    return new SbSocketWaiterPrivate{ep, wf, {}};
}
bool SbSocketWaiterDestroy(SbSocketWaiter w) {
    if (!SbSocketWaiterIsValid(w)) return false;
    close(w->wakefd);
    close(w->epfd);
    delete w;
    return true;
}
bool SbSocketWaiterAdd(SbSocketWaiter w, SbSocket s, void* ctx, SbSocketWaiterCallback cb, int interests, bool persistent) {
    if (!SbSocketWaiterIsValid(w) || !SbSocketIsValid(s) || !cb) return false;
    if (w->entries.count(s->fd)) return false;
    struct epoll_event ev{};
    if (interests & kSbSocketWaiterInterestRead) ev.events |= EPOLLIN;
    if (interests & kSbSocketWaiterInterestWrite) ev.events |= EPOLLOUT;
    ev.data.fd = s->fd;
    if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, s->fd, &ev) != 0) return false;
    w->entries[s->fd] = {s, ctx, cb, interests, persistent};
    return true;
}
bool SbSocketWaiterRemove(SbSocketWaiter w, SbSocket s) {
    if (!SbSocketWaiterIsValid(w) || !SbSocketIsValid(s)) return false;
    auto it = w->entries.find(s->fd);
    if (it == w->entries.end()) return false;
    epoll_ctl(w->epfd, EPOLL_CTL_DEL, s->fd, nullptr);
    w->entries.erase(it);
    return true;
}
void SbSocketWaiterWakeUp(SbSocketWaiter w) {
    if (!SbSocketWaiterIsValid(w)) return;
    uint64_t one = 1;
    ssize_t r = write(w->wakefd, &one, sizeof(one));
    (void)r;
}
// Leaves only for a wake-up or after at least `duration_us`: sockets are served,
// and signals ignored, in between.
SbSocketWaiterResult SbSocketWaiterWaitTimed(SbSocketWaiter w, int64_t duration_us) {
    if (!SbSocketWaiterIsValid(w)) return kSbSocketWaiterResultInvalid;
    const int64_t start = now_mono_us();
    // Starboard's "forever" is the largest number; ours is negative.
    const bool forever = duration_us < 0 || duration_us > INT64_MAX - start;
    for (;;) {
        int timeout_ms = -1;
        if (!forever) {
            // Rounded up: 0 for what is left of a millisecond would spin.
            const int64_t left = std::max<int64_t>(start + duration_us - now_mono_us(), 0);
            timeout_ms = (int)std::min<int64_t>(left / 1000 + (left % 1000 != 0), INT_MAX);
        }
        struct epoll_event evs[32];
        int n = epoll_wait(w->epfd, evs, 32, timeout_ms);
        if (n < 0 && errno != EINTR) return kSbSocketWaiterResultInvalid;
        bool woke = false;
        for (int i = 0; i < n; ++i) {
            int fd = evs[i].data.fd;
            if (fd == w->wakefd) {
                uint64_t v;
                ssize_t r = read(w->wakefd, &v, sizeof(v));
                (void)r;
                woke = true;
                continue;
            }
            auto it = w->entries.find(fd);
            if (it == w->entries.end()) continue;
            WaiterEntry ent = it->second;
            int ready = 0;
            if (evs[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP)) ready |= kSbSocketWaiterInterestRead;
            if (evs[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) ready |= kSbSocketWaiterInterestWrite;
            ready &= ent.interests;
            if (!ent.persistent) {
                epoll_ctl(w->epfd, EPOLL_CTL_DEL, fd, nullptr);
                w->entries.erase(it);
            }
            if (ready) ent.callback(w, ent.socket, ent.context, ready);
        }
        if (woke) return kSbSocketWaiterResultWokenUp;
        if (!forever && now_mono_us() - start >= duration_us) return kSbSocketWaiterResultTimedOut;
    }
}
void SbSocketWaiterWait(SbSocketWaiter w) {
    SbSocketWaiterWaitTimed(w, -1);
}
}

// ============================================================================
// 8. Stubs: AudioSink / DRM / Mic / Speech (SbPlayer + SbDecodeTarget in sb_player.cpp)
// ============================================================================
extern "C" {
SbAudioSink SbAudioSinkCreate(int, int, SbMediaAudioSampleType, SbMediaAudioFrameStorageType, SbAudioSinkFrameBuffers, int, SbAudioSinkUpdateSourceStatusFunc, SbAudioSinkConsumeFramesFunc, void*) { return kSbAudioSinkInvalid; }
void SbAudioSinkDestroy(SbAudioSink) {}
int SbAudioSinkGetMaxChannels() { return 2; }
int SbAudioSinkGetMinBufferSizeInFrames(int, SbMediaAudioSampleType, int) { return 1024; }
int SbAudioSinkGetNearestSupportedSampleFrequency(int f) { return f > 0 ? f : 48000; }
bool SbAudioSinkIsAudioSampleTypeSupported(SbMediaAudioSampleType t) { return t == kSbMediaAudioSampleTypeInt16Deprecated || t == kSbMediaAudioSampleTypeFloat32; }
bool SbAudioSinkIsValid(SbAudioSink s) { return s != kSbAudioSinkInvalid; }

SbDrmSystem SbDrmCreateSystem(const char*, void*, SbDrmSessionUpdateRequestFunc, SbDrmSessionUpdatedFunc, SbDrmSessionKeyStatusesChangedFunc, SbDrmServerCertificateUpdatedFunc, SbDrmSessionClosedFunc) { return kSbDrmSystemInvalid; }
void SbDrmDestroySystem(SbDrmSystem) {}
void SbDrmCloseSession(SbDrmSystem, const void*, int) {}
void SbDrmGenerateSessionUpdateRequest(SbDrmSystem, int, const char*, const void*, int) {}
const void* SbDrmGetMetrics(SbDrmSystem, int* sz) { if (sz) *sz = 0; return nullptr; }
bool SbDrmIsServerCertificateUpdatable(SbDrmSystem) { return false; }
void SbDrmUpdateServerCertificate(SbDrmSystem, int, const void*, int) {}
void SbDrmUpdateSession(SbDrmSystem, int, const void*, int, const void*, int) {}

SbMicrophone SbMicrophoneCreate(SbMicrophoneId, int, int) { return kSbMicrophoneInvalid; }
void SbMicrophoneDestroy(SbMicrophone) {}
int SbMicrophoneGetAvailable(SbMicrophoneInfo*, int) { return 0; }
bool SbMicrophoneIsSampleRateSupported(SbMicrophoneId, int) { return false; }
bool SbMicrophoneOpen(SbMicrophone) { return false; }
bool SbMicrophoneClose(SbMicrophone) { return false; }
int SbMicrophoneRead(SbMicrophone, void*, int) { return -1; }

void SbSpeechSynthesisCancel() {}
bool SbSpeechSynthesisIsSupported() { return false; }
void SbSpeechSynthesisSpeak(const char*) {}
}

// ============================================================================
// 9. Public C Bridge for Rust host (matte_cobalt_bridge.h)
// ============================================================================
static int g_term_fd = -1;

extern "C" {
bool matte_cobalt_catch_term(void (*stop)(void)) {
    if (g_term_fd >= 0) return false;
    g_term_fd = eventfd(0, EFD_CLOEXEC);
    if (g_term_fd < 0) return false;
    std::thread([stop] {
        eventfd_t count;
        for (;;) {
            if (eventfd_read(g_term_fd, &count) == 0) stop();
            else if (errno != EINTR) return;
        }
    }).detach();
    struct sigaction action{};
    // Only what is safe in a signal handler: one write.
    action.sa_handler = [](int) {
        const int saved = errno;
        const uint64_t one = 1;
        ssize_t r = write(g_term_fd, &one, sizeof one);
        (void)r;
        errno = saved;
    };
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGTERM, &action, nullptr) == 0 && sigaction(SIGINT, &action, nullptr) == 0;
}

bool matte_cobalt_start(const CobaltConfig* cfg) {
    if (!cfg || !cfg->lib_path || !cfg->url) return false;
    g_content_dir = cfg->content_dir ? cfg->content_dir : "";
    g_font_dir = cfg->font_dir ? cfg->font_dir : "";
    g_font_cfg_dir = cfg->font_cfg_dir ? cfg->font_cfg_dir : "";
    g_cache_dir = cfg->cache_dir ? cfg->cache_dir : "/tmp/cobalt-cache";
    g_storage_dir = cfg->storage_dir ? cfg->storage_dir : "/tmp/cobalt-storage";
    g_render_node = cfg->render_node ? cfg->render_node : "";
    g_win_width = cfg->width ? cfg->width : 1920;
    g_win_height = cfg->height ? cfg->height : 1080;
    g_matte_pi3 = cfg->pi3;
    g_matte_video_max_width = cfg->video_max_width ? cfg->video_max_width : (cfg->pi3 ? 1920 : 3840);
    g_matte_video_max_height = cfg->video_max_height ? cfg->video_max_height : (cfg->pi3 ? 1080 : 2160);
    g_matte_video_max_fps = cfg->video_max_fps ? cfg->video_max_fps : (cfg->pi3 ? 30 : 60);
    g_matte_video_codecs = cfg->video_codecs
        ? cfg->video_codecs
        : (cfg->pi3 ? MATTE_VIDEO_H264
                    : (MATTE_VIDEO_H264 | MATTE_VIDEO_VP9 | MATTE_VIDEO_VP9_HDR |
                       MATTE_VIDEO_AV1 | MATTE_VIDEO_VP8));
    interactive_ui();
    g_video_ratio = cfg->video_pixel_ratio;
    g_wake = cfg->wake;
    g_on_frame = cfg->on_frame;
    g_on_dmabuf = cfg->on_dmabuf;
    g_on_offline = cfg->on_offline;
    g_on_frame_ud = cfg->user_data;
    g_matte_stream_cb = cfg->on_stream;
    g_matte_stream_ud = cfg->user_data;
    g_matte_bounds = cfg->on_bounds;
    g_matte_speed = cfg->on_speed;
    g_stop_requested.store(false);
    no_page();

    if (!g_render_node.empty()) {
        if (!init_gbm()) return false;
    }

    mkdir(g_cache_dir.c_str(), 0755);
    mkdir(g_storage_dir.c_str(), 0700);

    // RTLD_DEEPBIND ensures libcobalt.so resolves its own statically-linked
    // libraries (FreeType/HarfBuzz/Brotli/XML) internally instead of being
    // interposed by host/FFmpeg libraries in the global symbol table.
    g_cobalt_dl = dlopen(cfg->lib_path, RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!g_cobalt_dl) {
        std::fprintf(stderr, "[matte-cobalt] dlopen(%s) failed: %s\n", cfg->lib_path, dlerror());
        return false;
    }
    g_cobalt_event_handle = reinterpret_cast<void (*)(const SbEvent*)>(
        dlsym(g_cobalt_dl, "SbEventHandle"));
    if (!g_cobalt_event_handle) {
        std::fprintf(stderr, "[matte-cobalt] SbEventHandle not found\n");
        return false;
    }

    static std::string s_url_arg;
    s_url_arg = std::string("--url=") + cfg->url;
    const char* argv[] = {"cobalt", s_url_arg.c_str(), nullptr};
    SbEventStartData start_data{};
    start_data.argument_count = 2;
    start_data.argument_values = const_cast<char**>(argv);
    start_data.link = nullptr;

    SbEvent ev{};
    ev.type = kSbEventTypeStart;
    ev.timestamp = now_mono_us();
    ev.data = &start_data;
    g_cobalt_event_handle(&ev);
    return true;
}

extern "C" int matte_cobalt_player_state();
extern "C" bool matte_cobalt_player_paused();
extern "C" bool matte_cobalt_player_opened();
extern "C" void matte_cobalt_player_hold(bool held);

static void send_key(int sb_key);

// What the covered video did, to put back on Reveal. YouTube makes a new
// player there and mostly starts it by itself, a paused one too. Sometimes it
// leaves one that played paused, with no picture until a key is pressed.
enum class Restore { kNothing, kPlay, kPause };
static Restore g_restore = Restore::kNothing;
static int g_restore_tries = 0;
static SbEventId g_restore_event = kSbEventIdInvalid;

static void cancel_restore() {
    g_restore = Restore::kNothing;
    matte_cobalt_player_hold(false);
    if (g_restore_event != kSbEventIdInvalid) {
        SbEventCancel(g_restore_event);
        g_restore_event = kSbEventIdInvalid;
    }
}

// One key only plays and one only pauses: unlike the remote's, neither can do
// the opposite when YouTube was faster.
static void restore_play(void*) {
    g_restore_event = kSbEventIdInvalid;
    const int state = matte_cobalt_player_state();
    if (state == 1) {
        std::fprintf(stderr, "[matte-cobalt] resuming playback after reveal\n");
        send_key(kSbKeyPlay);
    } else if (state != 2 && --g_restore_tries > 0) {
        g_restore_event = SbEventSchedule(restore_play, nullptr, 250000);
        return;
    }
    cancel_restore();
}

// Evergreen sends sound only a little ahead of its clock. Paused as soon as it
// plays, it would leave Matte's player without enough to open the stream, and
// the screen black. So let the page play with Matte's player held, and pause
// it once the picture is there. YouTube sometimes leaves the video paused by
// itself: then make it play first, for the same reason.
constexpr int64_t kPausePollUs = 20000;
static int g_restore_playing = 0;
static int g_restore_waiting = 0;
static bool g_pause_sent = false;

static void restore_pause(void*) {
    g_restore_event = kSbEventIdInvalid;
    if (matte_cobalt_player_state() == 2) {
        // 3 s: Matte's player may never open it.
        if (!g_pause_sent && (matte_cobalt_player_opened() || ++g_restore_playing > 150)) {
            std::fprintf(stderr, "[matte-cobalt] keeping the video paused after reveal\n");
            send_key(kSbKeyPause);
            g_pause_sent = true;
            g_restore_tries = 50;
        }
    } else if (g_pause_sent) {
        cancel_restore();  // the page did it
        return;
    } else if (matte_cobalt_player_paused()) {
        if (matte_cobalt_player_opened()) {
            cancel_restore();  // paused, on its picture
            return;
        }
        if (++g_restore_waiting == 25) send_key(kSbKeyPlay);  // after half a second
    }
    if (--g_restore_tries > 0) g_restore_event = SbEventSchedule(restore_pause, nullptr, kPausePollUs);
    else cancel_restore();
}

void matte_cobalt_visibility(bool visible, bool suspended) {
    g_shown = visible && !suspended;
    static int state = 0;
    // Matte ends the stream of a covered app. Conceal makes Evergreen drop its
    // player and Reveal makes a new one at the same place; Blur alone would
    // leave it with a player whose stream is gone.
    const int target = suspended ? 3 : visible ? 0 : 2;
    if (state < 2 && target >= 2) {
        // Covered again before the page had its player back: still paused.
        const bool paused = g_restore == Restore::kPause || matte_cobalt_player_paused();
        cancel_restore();
        matte_cobalt_player_hold(paused);
        if (paused) g_restore = Restore::kPause;
        else if (matte_cobalt_player_state() == 2) g_restore = Restore::kPlay;
    }
    const SbEventType down[] = {kSbEventTypeBlur, kSbEventTypeConceal, kSbEventTypeFreeze};
    const SbEventType up[] = {kSbEventTypeFocus, kSbEventTypeReveal, kSbEventTypeUnfreeze};
    while (state != target && g_cobalt_event_handle) {
        SbEvent ev{};
        ev.type = state < target ? down[state++] : up[--state];
        if (ev.type == kSbEventTypeFocus) interactive_ui();
        ev.timestamp = now_mono_us();
        g_cobalt_event_handle(&ev);
    }
    if (state == 0 && g_restore != Restore::kNothing && g_restore_event == kSbEventIdInvalid) {
        // 15 s for a paused one: the page may have to load it again first.
        const bool pause = g_restore == Restore::kPause;
        g_restore_tries = pause ? 750 : 12;
        g_restore_playing = g_restore_waiting = 0;
        g_pause_sent = false;
        g_restore_event = pause ? SbEventSchedule(restore_pause, nullptr, kPausePollUs)
                                : SbEventSchedule(restore_play, nullptr, 250000);
    }
}

void matte_cobalt_link(const char* uri) {
    if (!g_cobalt_event_handle || !uri) return;
    cancel_restore();  // another page: its video is not the one covered
    interactive_ui();
    SbEvent ev{};
    ev.type = kSbEventTypeLink;
    ev.timestamp = now_mono_us();
    ev.data = const_cast<char*>(uri);
    g_cobalt_event_handle(&ev);
}

void matte_cobalt_video_ratio(float ratio) {
    if (!(ratio > 0) || g_video_ratio.exchange(ratio) == ratio) return;
    SbEventWindowSizeChangedData data{};
    data.window = g_active_window;
    if (!g_cobalt_event_handle || !SbWindowGetSize(data.window, &data.size)) return;
    std::fprintf(stderr, "[matte-cobalt] video ratio changed to %.3f\n", ratio);
    SbEvent ev{};
    ev.type = kSbEventTypeWindowSizeChanged;
    ev.timestamp = now_mono_us();
    ev.data = &data;
    g_cobalt_event_handle(&ev);
}

void matte_cobalt_send_key(int sb_key) {
    // Without a page nothing in Evergreen listens: OK tries again, Back leaves
    // (also while Evergreen waits for a server, or between two tries, with no
    // error to answer).
    if (sb_key == kSbKeyReturn && answer_error(kSbSystemPlatformErrorResponsePositive)) return;
    if (sb_key == kSbKeyEscape) {
        bool had_error = answer_error(kSbSystemPlatformErrorResponseNegative);
        if (had_error || !g_page_drew.load(std::memory_order_acquire)) {
            SbSystemRequestStop(0);
            return;
        }
    }
    // The viewer decides now. The arrows only move, or seek in a paused video.
    if (sb_key != kSbKeyLeft && sb_key != kSbKeyRight && sb_key != kSbKeyUp &&
        sb_key != kSbKeyDown && g_restore == Restore::kPause) cancel_restore();
    send_key(sb_key);
}

static void send_key(int sb_key) {
    if (!g_cobalt_event_handle || !SbWindowIsValid(g_active_window)) return;
    interactive_ui();
    for (SbInputEventType t : {kSbInputEventTypePress, kSbInputEventTypeUnpress}) {
        SbInputData data{};
        data.window = g_active_window;
        data.type = t;
        data.device_type = kSbInputDeviceTypeRemote;
        data.device_id = 1;
        data.key = static_cast<SbKey>(sb_key);
        data.key_location = kSbKeyLocationUnspecified;
        SbEvent ev{};
        ev.type = kSbEventTypeInput;
        ev.timestamp = now_mono_us();
        ev.data = &data;
        g_cobalt_event_handle(&ev);
    }
}

void matte_cobalt_release_buffer(int buffer_index) {
    if (!g_use_gbm || buffer_index < 0 || buffer_index >= 3) return;
    std::lock_guard<std::mutex> lk(g_gbm_mu);
    auto& slot = g_gbm_slots[buffer_index];
    if (!slot.locked) return;
    slot.locked = false;
    g_gbm.surface_release_buffer(slot.owner, slot.bo);
    // Not just any window but the newest: another may still have its surface.
    if (g_retired.count(slot.owner)) retire_surface(slot.owner);
}

void matte_cobalt_on_vsync(void) {
    {
        std::lock_guard<std::mutex> lk(g_vsync_mu);
        g_vsync_seq++;
    }
    g_vsync_cv.notify_all();
}

void matte_cobalt_stop(void) {
    cancel_restore();
    matte_cobalt_visibility(false, true);
    if (g_cobalt_event_handle) {
        SbEvent ev{};
        ev.type = kSbEventTypeStop;
        ev.timestamp = now_mono_us();
        g_cobalt_event_handle(&ev);
    }
    g_stop_requested.store(true);
    g_vsync_cv.notify_all();
}

bool matte_cobalt_stop_requested(void) {
    return g_stop_requested.load();
}
}
