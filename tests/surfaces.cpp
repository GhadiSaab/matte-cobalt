// The life of a window's GBM surface: gone once both its EGL surface and the
// shell are done with it, and only once. EGL and GBM are stand-ins.
#include "matte_cobalt_bridge.h"
#include "starboard/egl.h"
#include <EGL/egl.h>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <dlfcn.h>
#include <thread>
#include <unistd.h>

struct Surface {
    int destroyed, locked;
};

// The host's own calls come here rather than to libEGL.
extern "C" {
EGLSurface eglCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType window, const EGLint*) {
    static char handles[8];
    static int next;
    return window ? &handles[next++] : EGL_NO_SURFACE;
}
EGLBoolean eglDestroySurface(EGLDisplay, EGLSurface) { return EGL_TRUE; }
EGLBoolean eglSwapBuffers(EGLDisplay, EGLSurface) { return EGL_TRUE; }
EGLBoolean eglGetConfigAttrib(EGLDisplay, EGLConfig, EGLint, EGLint*) { return EGL_TRUE; }
EGLint eglGetError() { return EGL_SUCCESS; }
}

static std::atomic<int> slot{-1};

int main() {
    char dir[] = "/tmp/cobalt-surfaces-XXXXXX";
    assert(mkdtemp(dir));
    CobaltConfig config{};
    config.lib_path = "target/test-engine.so";
    config.storage_dir = config.cache_dir = dir;
    config.url = "about:blank";
    config.render_node = "/dev/null";
    config.on_dmabuf = [](void*, int index, int, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t,
                          uint32_t, bool) { slot = index; };
    assert(matte_cobalt_start(&config));
    assert(rmdir(dir) == 0);
    auto* gbm = dlopen("libgbm.so.1", RTLD_NOW | RTLD_NOLOAD);
    assert(gbm);
    auto* surfaces = static_cast<Surface*>(dlsym(gbm, "surfaces"));
    assert(surfaces);  // the stand-in, not Mesa's

    auto* egl = SbGetEglInterface();
    auto create = [&] { return egl->eglCreateWindowSurface(nullptr, nullptr, 0, nullptr); };
    auto draw = [&](void* surface) {
        assert(egl->eglSwapBuffers(nullptr, surface));
        return slot.load();
    };

    // The shell returns a buffer of a window that is no longer the newest but
    // still has its EGL surface: the window stays until that goes.
    auto first = create();
    int held = draw(first);
    auto second = create();
    matte_cobalt_release_buffer(held);
    assert(!surfaces[0].destroyed);
    assert(egl->eglDestroySurface(nullptr, first));
    assert(surfaces[0].destroyed == 1);

    // The other way round: the window stays until its buffer comes back.
    held = draw(second);
    assert(egl->eglDestroySurface(nullptr, second));
    assert(!surfaces[1].destroyed);
    matte_cobalt_release_buffer(held);
    assert(surfaces[1].destroyed == 1);

    // Evergreen still draws while the process exits.
    static auto last = create();
    slot = -1;
    std::thread([] {
        for (;;) {
            SbGetEglInterface()->eglSwapBuffers(nullptr, last);
            matte_cobalt_release_buffer(slot);
        }
    }).detach();
    while (slot < 0) std::this_thread::yield();
}
