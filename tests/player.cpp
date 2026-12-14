#include "matte_cobalt_bridge.h"
#include "starboard/event.h"
#include "starboard/player.h"
#include "starboard/storage.h"
#include <cstdlib>
#include <sys/resource.h>
#include <signal.h>
#include <cassert>
#include <cstring>
#include <poll.h>
#include <unistd.h>
#include <vector>

extern CobaltStreamCallback g_matte_stream_cb;
extern void (*g_matte_bounds)(void*, int, int, int, int);
static int bytes_freed, errors, destroyed, opens, video = -1;
static int bounds_width;

int main(int argc, char**) {
    char dir[] = "/tmp/cobalt-test-XXXXXX";
    assert(mkdtemp(dir));
    CobaltConfig config{};
    config.pi3 = argc > 1;
    config.lib_path = "target/test-engine.so";
    config.storage_dir = config.cache_dir = dir;
    config.url = "about:blank";
    assert(matte_cobalt_start(&config));
    matte_cobalt_visibility(false, false);
    matte_cobalt_visibility(false, true);
    matte_cobalt_visibility(false, true);
    matte_cobalt_visibility(false, false);
    matte_cobalt_visibility(true, false);

    // Force a short write to the replacement. The old bytes must survive.
    assert(!SbStorageIsValidRecord(SbStorageOpenRecord("../other")));
    auto record = SbStorageOpenRecord("settings");
    assert(SbStorageIsValidRecord(record));
    assert(SbStorageWriteRecord(record,"old",3));
    rlimit previous{};
    assert(getrlimit(RLIMIT_FSIZE, &previous) == 0);
    rlimit small{1, previous.rlim_max};
    signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
    assert(!SbStorageWriteRecord(record,"new",3));
    assert(setrlimit(RLIMIT_FSIZE, &previous) == 0);
    assert(SbStorageCloseRecord(record));
    record = SbStorageOpenRecord("settings");
    char saved[4]{};
    assert(SbStorageReadRecord(record, saved, 4) == 3 && !strcmp(saved, "old"));
    assert(SbStorageCloseRecord(record));
    assert(SbStorageDeleteRecord("settings"));
    assert(rmdir(dir) == 0);

    // Due callbacks can cancel another due callback before it begins.
    SbEventId other;
    SbEventSchedule([](void* id) { SbEventCancel(*static_cast<SbEventId*>(id)); }, &other, 0);
    other = SbEventSchedule([](void*) { assert(false); }, nullptr, 0);
    matte_cobalt_dispatch();
    auto supports = [](const char* mime) {
        return SbMediaCanPlayMimeAndKeySystem(mime, "") == kSbMediaSupportTypeProbably;
    };
    assert(supports(R"(video/mp4; codecs="vp09.00.51.08, mp4a.40.2")") == !config.pi3);
    assert(supports("video/mp4; codecs=av01.0.12M.08; width=3840; framerate=60") == !config.pi3);
    assert(supports(R"(video/mp4; codecs="avc1.640028, mp4a.40.2"; width=1920; height=1080; framerate=29.97)") == config.pi3);
    assert(!supports("video/mp4; codecs=avc1.640028; width=3840"));
    assert(!supports("video/mp4; codecs=avc1.640028; framerate=60"));
    assert(!supports("video/mp4; codecs=avc1.6E0028"));
    assert(!supports("video/webm; codecs=avc1"));
    assert(SbMediaCanPlayMimeAndKeySystem("video/webm; codecs=\"vp9, opus\"", "") == kSbMediaSupportTypeNotSupported);
    assert(SbMediaCanPlayMimeAndKeySystem("audio/mp4; codecs=\"mp4a.40.2\"", "protected") == kSbMediaSupportTypeNotSupported);
    g_matte_stream_cb = [](void*, int op, int v, int a, int64_t) {
        if (op == MATTE_STREAM_OPEN) {
            assert(a == -1 && v >= 0);
            video = v;
            ++opens;
        }
    };
    g_matte_bounds = [](void*, int, int, int w, int) { bounds_width = w; };
    SbPlayerCreationParam param{};
    param.output_mode = kSbPlayerOutputModePunchOut;
    param.video_stream_info.codec = config.pi3 ? kSbMediaVideoCodecH264 : kSbMediaVideoCodecVp9;
    param.video_stream_info.frame_width = 1280;
    param.video_stream_info.frame_height = 720;
    param.audio_stream_info.codec = kSbMediaAudioCodecNone;
    auto player = SbPlayerCreate(kSbWindowInvalid, &param,
        [](SbPlayer, void*, const void*) { ++bytes_freed; }, nullptr,
        [](SbPlayer, void*, SbPlayerState s, int) { if (s == kSbPlayerStateDestroyed) ++destroyed; },
        [](SbPlayer, void*, SbPlayerError, const char*) { ++errors; }, nullptr, nullptr);
    assert(SbPlayerIsValid(player));
    SbPlayerSeek(player, 0, 1);
    SbPlayerSetBounds(player, 0, 100, 100, 640, 360);
    std::vector<uint8_t> data(2 * 1024 * 1024);
    SbPlayerSampleInfo s{};
    s.buffer = data.data();
    s.buffer_size = data.size();
    SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
    assert(opens == 1 && bounds_width == 640 && bytes_freed == 1);
    char header[32];
    assert(read(video, header, sizeof header) == 32 && !memcmp(header, "DKIF", 4));
    // Keep the pipe unread. The old writer must exit during a paused seek.
    SbPlayerSetPlaybackRate(player, 0);
    SbPlayerSeek(player, 3000000, 2);
    pollfd wait{video, 0, 0};
    assert(poll(&wait, 1, 2000) == 1 && (wait.revents & POLLHUP));
    close(video);
    s.timestamp = 3000000;
    SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
    matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, false, -1, nullptr);
    matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, 200, true, false, 1, nullptr);
    SbPlayerInfo info{};
    SbPlayerGetInfo(player, &info);
    assert(info.current_media_timestamp == 3200000 && info.dropped_video_frames == 1);
    assert(info.is_paused && opens == 2);
    SbDrmSampleInfo encrypted{};
    s.drm_info = &encrypted;
    SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
    assert(errors == 1 && bytes_freed == 3);
    SbPlayerDestroy(player);
    close(video);
    assert(destroyed == 1);
    matte_cobalt_stop();
}
