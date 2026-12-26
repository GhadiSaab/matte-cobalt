#include "matte_cobalt_bridge.h"
#include "starboard/event.h"
#include "starboard/file.h"
#include "starboard/player.h"
#include "starboard/storage.h"
#include "starboard/system.h"
#include <cerrno>
#include <cstdlib>
#include <sys/resource.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <cassert>
#include <algorithm>
#include <cstring>
#include <string>
#include <poll.h>
#include <unistd.h>
#include <vector>

// In place of libc's: a signal may interrupt it, or cut it short.
extern "C" ssize_t getrandom(void* out, size_t size, unsigned) noexcept {
    static int calls;
    if (calls++ % 2) {
        errno = EINTR;
        return -1;
    }
    size = std::min<size_t>(size, 256);
    std::memset(out, 'r', size);
    return size;
}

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

    auto window = SbWindowCreate(nullptr);
    matte_cobalt_video_ratio(2);
    matte_cobalt_video_ratio(2);
    matte_cobalt_link("https://www.youtube.com/tv");
    SbWindowDestroy(window);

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
    // The same for a file, and nothing is left beside it (rmdir below).
    std::string file = std::string(dir) + "/file";
    assert(setrlimit(RLIMIT_FSIZE, &previous) == 0);
    assert(SbFileAtomicReplace(file.c_str(), "old", 3));
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
    assert(!SbFileAtomicReplace(file.c_str(), "new", 3));
    assert(setrlimit(RLIMIT_FSIZE, &previous) == 0);
    std::string folder = std::string(dir) + "/folder";
    assert(mkdir(folder.c_str(), 0700) == 0);
    assert(!SbFileAtomicReplace(folder.c_str(), "new", 3) && rmdir(folder.c_str()) == 0);
    char contents[4]{};
    int fd = open(file.c_str(), O_RDONLY);
    assert(read(fd, contents, 4) == 3 && !strcmp(contents, "old") && close(fd) == 0);
    assert(SbFileAtomicReplace(file.c_str(), nullptr, 0) && unlink(file.c_str()) == 0);

    // However little each call gives, the whole buffer is filled.
    std::vector<char> random(1000);
    SbSystemGetRandomData(random.data(), random.size());
    assert(std::count(random.begin(), random.end(), 'r') == 1000);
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
    // Check both sides of the HD boundary, including a return to HD.
    constexpr int MiB = 1024 * 1024;
    for (auto codec : {kSbMediaVideoCodecVp9, kSbMediaVideoCodecAv1}) {
        auto check_budget = [&](int width, int height, int bits, int expected) {
            assert(SbMediaGetVideoBufferBudget(codec, width, height, bits) ==
                   (config.pi3 ? 16 : expected) * MiB);
        };
        check_budget(1280, 720, 8, 30);
        check_budget(1920, 1080, 10, 30);
        check_budget(1921, 1080, 8, 100);
        check_budget(1920, 1081, 10, 160);
        check_budget(2560, 1440, 8, 100);
        check_budget(3840, 2160, 8, 100);
        check_budget(3840, 2160, 10, 160);
        check_budget(1920, 1080, 8, 30);
    }
    auto supports = [](const char* mime) {
        return SbMediaCanPlayMimeAndKeySystem(mime, "") == kSbMediaSupportTypeProbably;
    };
    assert(supports(R"(video/mp4; codecs="vp09.00.51.08, mp4a.40.2")") == !config.pi3);
    assert(supports("video/mp4; codecs=av01.0.12M.08; width=3840; framerate=60") == !config.pi3);
    assert(supports(R"(video/mp4; codecs="avc1.640028, mp4a.40.2"; width=1920; height=1080; framerate=29.97)"));
    assert(!supports("video/mp4; codecs=avc1.640028; width=3840"));
    // YouTube asks for an impossible rate too: a yes to it makes YouTube hide
    // every format above 32 fps.
    for (const char* codec : {"video/webm; codecs=\"vp9\"", "video/mp4; codecs=\"av01.0.05M.08\""}) {
        std::string mime(codec);
        assert(supports((mime + "; framerate=30").c_str()) == !config.pi3);
        assert(supports((mime + "; width=1920; height=1080; framerate=60").c_str()) == !config.pi3);
        assert(!supports((mime + "; framerate=9999").c_str()));
    }
    assert(supports("video/mp4; codecs=avc1.64002A; framerate=60") == !config.pi3);
    assert(!supports("video/mp4; codecs=avc1.64002A; framerate=120"));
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
    SbPlayerInfo info{};
    s.buffer_size = 100;
    s.timestamp = 1000000;
    s.video_sample_info.stream_info.frame_width = 1920;
    s.video_sample_info.stream_info.frame_height = 1080;
    SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
    matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, 999, true, false, 1, nullptr);
    SbPlayerGetInfo(player, &info);
    assert(info.frame_width == 1280 && info.frame_height == 720);
    matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, 1000, true, false, 1, nullptr);
    SbPlayerGetInfo(player, &info);
    assert(info.frame_width == 1920 && info.frame_height == 1080 && opens == 1);
    if (!config.pi3) {
        // A VP9 keyframe can switch to 320x180 while WebM still says 1080p.
        const uint8_t key[] = {0x82,0x49,0x83,0x42,0,0x13,0xf0,0x0b,0x36};
        std::memcpy(data.data(), key, sizeof key);
        s.timestamp = 2000000;
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        data[0] = 0x86; // subsequent inter frame
        s.timestamp += 40000;
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, 2100, true, false, 1, nullptr);
        SbPlayerGetInfo(player, &info);
        assert(info.frame_width == 320 && info.frame_height == 180);
    }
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
    SbPlayerGetInfo(player, &info);
    assert(info.current_media_timestamp == 3200000 && info.dropped_video_frames == 2 && info.total_video_frames == (config.pi3 ? 3 : 5));
    assert(info.is_paused && opens == 2);
    SbDrmSampleInfo encrypted{};
    s.drm_info = &encrypted;
    SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
    assert(errors == 1 && bytes_freed == (config.pi3 ? 4 : 6));
    SbPlayerDestroy(player);
    close(video);
    assert(destroyed == 1);
    matte_cobalt_stop();
}
