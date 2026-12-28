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

// Prototype (poc/punch-out): the player hands its stream to Matte's player.
// op: MATTE_STREAM_*; for OPEN, the pipes' read ends (-1: none), which the
// callee owns from then on, the sound's offset from the picture, and the
// stream's number.
#define MATTE_STREAM_OPEN 0
#define MATTE_STREAM_PLAY 1
#define MATTE_STREAM_PAUSE 2
#define MATTE_STREAM_CLOSE 3
typedef void (*CobaltStreamCallback)(
    void* user_data,
    int op,
    int video_fd,
    int audio_fd,
    int64_t audio_offset_ms,
    uint32_t stream
);

#define MATTE_STREAM_EVENT_PROGRESS 0
#define MATTE_STREAM_EVENT_ENDED 1
// What Matte's player says about the stream (any thread).
void matte_cobalt_stream_event(int kind, int64_t position_ms, bool paused, bool finished, int64_t dropped,
                               const char* error);
// Matte refused to open `stream`: no event will come for it (any thread).
void matte_cobalt_stream_refused(uint32_t stream, const char* error);

#define MATTE_VIDEO_H264    (1u << 0)
#define MATTE_VIDEO_VP9     (1u << 1)
#define MATTE_VIDEO_VP9_HDR (1u << 2)
#define MATTE_VIDEO_AV1     (1u << 3)
#define MATTE_VIDEO_VP8     (1u << 4)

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
    float video_pixel_ratio;
    bool pi3;
    // Video capability limits (0 = defaults for pi3 vs non-pi3).
    uint32_t video_max_width;
    uint32_t video_max_height;
    uint32_t video_max_fps;
    uint32_t video_codecs;
    void (*wake)(void);
    CobaltFrameCallback on_frame;
    CobaltDmabufCallback on_dmabuf;
    CobaltStreamCallback on_stream;  // NULL: the player decodes to textures
    void (*on_bounds)(void*, int, int, int, int);
    void (*on_offline)(void);  // the page can't be loaded (any thread)
    void (*on_speed)(void);    // the page asked for another speed (any thread)
    void* user_data;
} CobaltConfig;

// Call `stop` (on a thread of its own) at every SIGTERM or SIGINT. As a
// container's PID 1, the kernel drops those signals unless they are handled.
bool matte_cobalt_catch_term(void (*stop)(void));
bool matte_cobalt_start(const CobaltConfig* cfg);
uint64_t matte_cobalt_dispatch(void);
void matte_cobalt_visibility(bool visible, bool suspended);
void matte_cobalt_link(const char* uri);
void matte_cobalt_video_ratio(float ratio);
void matte_cobalt_send_key(int sb_key);
void matte_cobalt_release_buffer(int buffer_index);
void matte_cobalt_on_vsync(void);
void matte_cobalt_stop(void);
bool matte_cobalt_stop_requested(void);

#ifdef __cplusplus
}
#endif

#endif  // MATTE_COBALT_BRIDGE_H_
