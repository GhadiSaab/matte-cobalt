#ifndef MATTE_COBALT_BRIDGE_H_
#define MATTE_COBALT_BRIDGE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*CobaltFrameCallback)(
    void* user_data,
    const uint8_t* rgba,
    uint32_t width,
    uint32_t height
);

typedef void (*CobaltDmabufCallback)(
    void* user_data,
    int buffer_index,
    int dmabuf_fd,
    uint32_t width,
    uint32_t height,
    uint32_t fourcc,
    uint64_t modifier,
    uint32_t offset,
    uint32_t pitch,
    bool is_new
);

typedef struct CobaltConfig {
    const char* lib_path;
    const char* content_dir;
    const char* font_dir;
    const char* font_cfg_dir;
    const char* cache_dir;
    const char* storage_dir;
    const char* url;
    const char* render_node;  // NULL = software surfaceless pbuffer
    uint32_t width;
    uint32_t height;
    CobaltFrameCallback on_frame;
    CobaltDmabufCallback on_dmabuf;
    void* user_data;
} CobaltConfig;

bool matte_cobalt_start(const CobaltConfig* cfg);
void matte_cobalt_pump_ms(int duration_ms);
void matte_cobalt_send_key(int sb_key);
void matte_cobalt_release_buffer(int buffer_index);
void matte_cobalt_on_vsync(void);
void matte_cobalt_stop(void);
bool matte_cobalt_stop_requested(void);

#ifdef __cplusplus
}
#endif

#endif  // MATTE_COBALT_BRIDGE_H_
