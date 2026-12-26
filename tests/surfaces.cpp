// The life of a window's GBM surface: gone once both its EGL surface and the
// shell are done with it, and only once. EGL and GBM are stand-ins.
#include "matte_cobalt_bridge.h"
#include "starboard/egl.h"
#include "starboard/key.h"
#include "starboard/socket.h"
#include "starboard/system.h"
#include <EGL/egl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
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

// A server that answers one of Evergreen's connections.
static void server_answers() {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof at;
    assert(bind(listener, reinterpret_cast<sockaddr*>(&at), len) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&at), &len) == 0);
    auto client = SbSocketCreate(kSbSocketAddressTypeIpv4, kSbSocketProtocolTcp);
    SbSocketAddress to{};
    to.type = kSbSocketAddressTypeIpv4;
    std::memcpy(to.address, &at.sin_addr, 4);
    to.port = ntohs(at.sin_port);
    SbSocketConnect(client, &to);
    const int peer = accept(listener, nullptr, nullptr);
    assert(peer >= 0 && send(peer, "x", 1, 0) == 1);
    char got;
    int n = -1;
    for (int i = 0; i < 1000 && n < 1; i++, usleep(1000))
        n = SbSocketReceiveFrom(client, &got, 1, nullptr);
    assert(n == 1);
    SbSocketDestroy(client);
    close(peer);
    close(listener);
}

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

    // The page drew: Back is its own. One that can't load any more takes no
    // key, until a server answers and it draws again.
    server_answers();
    held = draw(second);
    matte_cobalt_release_buffer(held);
    matte_cobalt_send_key(kSbKeyEscape);
    assert(!matte_cobalt_stop_requested());
    auto cant_load = [] {
        assert(SbSystemRaisePlatformError(kSbSystemPlatformErrorTypeConnectionError,
            [](SbSystemPlatformErrorResponse, void*) {}, nullptr));
        matte_cobalt_send_key(kSbKeyReturn);  // answered: a new try starts
    };
    cant_load();
    server_answers();
    held = draw(second);
    matte_cobalt_send_key(kSbKeyEscape);
    assert(!matte_cobalt_stop_requested());
    matte_cobalt_release_buffer(held);
    // The splash screen it kept is not a page.
    cant_load();
    held = draw(second);
    matte_cobalt_release_buffer(held);
    matte_cobalt_send_key(kSbKeyEscape);
    assert(matte_cobalt_stop_requested());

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
