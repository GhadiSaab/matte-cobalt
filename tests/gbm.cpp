// A stand-in for libgbm: surfaces with one buffer each, which count their ends.
#include <cassert>
#include <cstdint>
#include <fcntl.h>

struct Surface {
    int destroyed, locked;
};

extern "C" {
Surface surfaces[8];  // never reused: a second destroy shows
int surface_count;

void* gbm_create_device(int) { return &surface_count; }
void* gbm_surface_create(void*, uint32_t, uint32_t, uint32_t, uint32_t) {
    assert(surface_count < 8);
    return &surfaces[surface_count++];
}
void gbm_surface_destroy(void* surface) {
    auto* s = static_cast<Surface*>(surface);
    assert(!s->locked);
    assert(++s->destroyed == 1);
}
void* gbm_surface_lock_front_buffer(void* surface) {
    ++static_cast<Surface*>(surface)->locked;
    return surface;
}
void gbm_surface_release_buffer(void* surface, void*) {
    assert(!static_cast<Surface*>(surface)->destroyed);
    --static_cast<Surface*>(surface)->locked;
}
int gbm_bo_get_fd(void*) { return open("/dev/null", O_RDONLY | O_CLOEXEC); }
uint32_t gbm_bo_get_stride(void*) { return 4; }
}
