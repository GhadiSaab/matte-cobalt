#include "matte_cobalt_bridge.h"
#include "starboard/system.h"
#include "starboard/key.h"
#include "starboard/socket.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "starboard/event.h"
#include "starboard/file.h"
#include "starboard/player.h"
#include "starboard/socket_waiter.h"
#include "starboard/storage.h"
#include "starboard/system.h"
#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <cassert>
#include <algorithm>
#include <cstring>
#include <string>
#include <chrono>
#include <thread>
#include <poll.h>
#include <sys/time.h>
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
extern void (*g_matte_speed)();
static int bytes_freed, errors, destroyed, opens, video = -1;
static int bounds_width;
static int term_pipe[2];

// Matte may refuse a stream. That is never the end of another one.
static void refused_streams(SbPlayerCreationParam param) {
    static int failed, closes;
    static uint32_t last;
    const auto before = g_matte_stream_cb;
    g_matte_stream_cb = [](void*, int op, int v, int, int64_t, uint32_t stream, uint32_t, uint32_t) {
        if (op == MATTE_STREAM_OPEN) {
            close(v);
            last = stream;
        }
        closes += op == MATTE_STREAM_CLOSE;
    };
    auto create = [&] {
        auto player = SbPlayerCreate(kSbWindowInvalid, &param, nullptr, nullptr, nullptr,
            [](SbPlayer, void*, SbPlayerError, const char*) { ++failed; }, nullptr, nullptr);
        assert(SbPlayerIsValid(player));
        SbPlayerSetBounds(player, 0, 100, 100, 640, 360);  // a preview opens at once
        return player;
    };
    char sample[100]{};
    auto open = [&](SbPlayer player, int ticket) {
        SbPlayerSampleInfo s{};
        s.buffer = sample;
        s.buffer_size = sizeof sample;
        SbPlayerSeek(player, 0, ticket);
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        return last;
    };
    auto position = [](SbPlayer player) {
        SbPlayerInfo info{};
        SbPlayerGetInfo(player, &info);
        return info.current_media_timestamp;
    };
    auto ended = [] { matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, false, -1, nullptr); };
    auto at = [](int64_t ms) { matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, ms, true, false, 0, nullptr); };

    // A seek's stream is refused before the Ended of the one it replaces.
    auto player = create();
    open(player, 1);
    matte_cobalt_stream_refused(open(player, 2), "refused");
    assert(failed == 1 && closes == 1);
    ended();
    // The next one works, its events taken as its own.
    auto refused = open(player, 3);
    at(1000);
    assert(position(player) == 1000000);

    // One already replaced: its Ended won't come, only the first one's.
    open(player, 4);
    matte_cobalt_stream_refused(refused, "refused");
    at(2000);
    assert(position(player) == 2000000 && failed == 1);

    // One of a player since gone: the next player gets its events at once.
    refused = last;
    SbPlayerDestroy(player);
    player = create();
    open(player, 1);
    matte_cobalt_stream_refused(refused, "refused");
    at(3000);
    assert(position(player) == 3000000 && failed == 1);
    SbPlayerDestroy(player);
    ended();
    g_matte_stream_cb = before;
}

// After a seek the stream starts at the place asked for, not at the keyframe
// before it: the pictures between the two take a tenth of a second.
static void starts_at_the_seek(SbPlayerCreationParam param) {
    static int fd;
    static int64_t offset;
    const auto before = g_matte_stream_cb;
    g_matte_stream_cb = [](void*, int op, int v, int a, int64_t offset_ms, uint32_t, uint32_t, uint32_t) {
        if (op != MATTE_STREAM_OPEN) return;
        fd = v;
        if (a >= 0) close(a);
        offset = offset_ms;
    };
    param.audio_stream_info.codec = kSbMediaAudioCodecAac;
    param.audio_stream_info.samples_per_second = 48000;
    param.audio_stream_info.number_of_channels = 2;
    // From keyframe to sound; and one with nothing before the place.
    struct { int64_t seek, key, sound, offset; std::vector<int64_t> times; } cases[] = {
        {10000000, 4000000, 10010000, 110, {0, 50000, 100000, 140000}},
        {10000000, 10000000, 10010000, 10, {0, 3000000, 6000000, 6040000}},
        {0, 0, 0, 0, {0, 3000000, 6000000, 6040000}},
    };
    for (auto& c : cases) {
        auto player = SbPlayerCreate(kSbWindowInvalid, &param, nullptr, nullptr, nullptr, nullptr,
                                     nullptr, nullptr);
        assert(SbPlayerIsValid(player));
        SbPlayerSeek(player, c.seek, 1);
        char sample[100]{};
        SbPlayerSampleInfo s{};
        s.buffer = sample;
        s.buffer_size = sizeof sample;
        s.timestamp = c.key;
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        s.timestamp = c.sound;
        SbPlayerWriteSamples(player, kSbMediaTypeAudio, &s, 1);  // it opens
        for (int64_t after : {3000000, 6000000, 6040000}) {
            s.timestamp = c.key + after;
            SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        }
        assert(offset == c.offset);
        char frame[32];
        assert(read(fd, frame, 32) == 32);  // the file's header
        for (int64_t time : c.times) {
            char data[12 + sizeof sample];
            size_t got = 0;
            while (got < sizeof data) {
                ssize_t n = read(fd, data + got, sizeof data - got);
                assert(n > 0);
                got += n;
            }
            int64_t at;
            std::memcpy(&at, data + 4, sizeof at);
            assert(at == time);
        }
        close(fd);
        // Matte counts from the stream's start.
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, 2000, true, false, 0, nullptr);
        SbPlayerInfo info{};
        SbPlayerGetInfo(player, &info);
        assert(info.current_media_timestamp == c.sound - c.offset * 1000 + 2000000);
        SbPlayerDestroy(player);
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, false, -1, nullptr);
    }
    g_matte_stream_cb = before;
}

// The TV follows the frame rate of a video that fills the screen. The times of
// its pictures say what it is, rounded to 1 ms.
static void tells_the_frame_rate(SbPlayerCreationParam param) {
    static uint32_t num, den;
    static int opened;
    const auto before = g_matte_stream_cb;
    g_matte_stream_cb = [](void*, int op, int v, int, int64_t, uint32_t, uint32_t n, uint32_t d) {
        if (op != MATTE_STREAM_OPEN) return;
        close(v);
        ++opened;
        num = n;
        den = d;
    };
    char sample[100]{};
    SbPlayerSampleInfo s{};
    s.buffer = sample;
    s.buffer_size = sizeof sample;
    auto play = [&](uint32_t n, uint32_t d, int width, int64_t from, int skip, int height = 0) {
        auto player = SbPlayerCreate(kSbWindowInvalid, &param, nullptr, nullptr, nullptr, nullptr,
                                     nullptr, nullptr);
        assert(SbPlayerIsValid(player));
        SbPlayerSetBounds(player, 0, 0, 0, width, height ? height : width * 9 / 16);
        SbPlayerSeek(player, from, 1);
        opened = num = den = 0;
        int written = 0;
        for (int i = 0; i < 300 && !opened; ++i) {
            if (skip && i % skip == skip - 1) continue;
            s.timestamp = from + (int64_t)(i * 1000.0 * d / n) * 1000;
            SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
            ++written;
        }
        assert(opened == 1);
        return std::make_pair(player, written);
    };
    auto end = [](SbPlayer player) {
        SbPlayerDestroy(player);
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, false, -1, nullptr);
    };
    const uint32_t rates[][2] = {{24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1},
                                 {50, 1}, {60000, 1001}, {60, 1}};
    for (auto& r : rates) {
        for (int64_t from : std::vector<int64_t>{0, 7000, 3723456000}) {
            auto [player, written] = play(r[0], r[1], 1920, from, 0);
            assert(num == r[0] && den == r[1]);
            // Known from then on: a seek waits for nothing.
            opened = num = 0;
            SbPlayerSeek(player, 60000000, 2);
            s.timestamp = 60000000;
            SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
            assert(opened == 1 && num == r[0]);
            end(player);
            matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, false, -1, nullptr);
        }
    }
    // A preview opens at its first picture, and leaves the TV alone.
    auto [preview, first] = play(25, 1, 640, 0, 0);
    assert(first == 1 && num == 0 && den == 0);
    end(preview);
    // Nor does a Short. A film or a 4:3 video fills it one way.
    end(play(30, 1, 607, 0, 0, 1080).first);
    assert(num == 0 && den == 0);
    end(play(24, 1, 1920, 0, 0, 804).first);
    assert(num == 24 && den == 1);
    end(play(25, 1, 1440, 0, 0, 1080).first);
    assert(num == 25 && den == 1);
    // A picture missing now and then changes nothing; a rate TVs don't have,
    // or none, is not guessed.
    end(play(25, 1, 1920, 0, 20).first);
    assert(num == 25 && den == 1);
    end(play(17, 1, 1920, 0, 0).first);
    assert(num == 0 && den == 0);
    // Little video at first: it doesn't wait for more than a second.
    auto slow = SbPlayerCreate(kSbWindowInvalid, &param, nullptr, nullptr, nullptr, nullptr,
                               nullptr, nullptr);
    SbPlayerSeek(slow, 0, 1);
    opened = num = 0;
    s.timestamp = 0;
    SbPlayerWriteSamples(slow, kSbMediaTypeVideo, &s, 1);
    assert(!opened);
    std::this_thread::sleep_for(std::chrono::milliseconds(1010));
    s.timestamp = 40000;
    SbPlayerWriteSamples(slow, kSbMediaTypeVideo, &s, 1);
    assert(opened == 1 && num == 0);
    end(slow);
    g_matte_stream_cb = before;
}

int main(int argc, char**) {
    char dir[] = "/tmp/cobalt-test-XXXXXX";
    assert(mkdtemp(dir));
    CobaltConfig config{};
    config.pi3 = argc > 1;
    config.lib_path = "target/test-engine.so";
    config.storage_dir = config.cache_dir = dir;
    config.url = "about:blank";
    assert(matte_cobalt_start(&config));
    auto engine = dlopen(config.lib_path, RTLD_NOW | RTLD_NOLOAD);
    assert(engine);
    auto& events = *static_cast<unsigned*>(dlsym(engine, "engine_events"));
    matte_cobalt_visibility(false, false);
    // Covered: Start, Blur, Conceal. The last releases the player.
    assert(events == 3);
    matte_cobalt_visibility(false, true);
    matte_cobalt_visibility(false, true);
    matte_cobalt_visibility(false, false);
    matte_cobalt_visibility(true, false);

    auto window = SbWindowCreate(nullptr);
    matte_cobalt_video_ratio(2);
    matte_cobalt_video_ratio(2);
    matte_cobalt_link("https://www.youtube.com/tv");
    SbWindowDestroy(window);

    // A page that can't load, between two tries: there is no error to answer.
    // A server that takes the connection and says nothing is not a page: Back
    // still leaves (tests/surfaces.cpp has the page that drew).
    auto cant_load = [] {
        return SbSystemRaisePlatformError(kSbSystemPlatformErrorTypeConnectionError,
            [](SbSystemPlatformErrorResponse, void*) {}, nullptr);
    };
    assert(cant_load());
    matte_cobalt_send_key(kSbKeyReturn);
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof at;
    assert(bind(listener, reinterpret_cast<sockaddr*>(&at), len) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&at), &len) == 0);
    auto client = SbSocketCreate(kSbSocketAddressTypeIpv4, kSbSocketProtocolTcp);
    assert(!SbSocketIsConnected(client));
    SbSocketAddress to{};
    to.type = kSbSocketAddressTypeIpv4;
    std::memcpy(to.address, &at.sin_addr, 4);
    to.port = ntohs(at.sin_port);
    SbSocketConnect(client, &to);
    for (int i = 0; i < 100 && !SbSocketIsConnected(client); i++) usleep(1000);
    assert(SbSocketIsConnected(client));
    SbSocketDestroy(client);
    close(listener);
    assert(!matte_cobalt_stop_requested());
    matte_cobalt_send_key(kSbKeyEscape);
    assert(matte_cobalt_stop_requested());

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

    // SIGTERM reaches the host: PID 1 would ignore it, others would die.
    assert(pipe(term_pipe) == 0);
    assert(matte_cobalt_catch_term([] { assert(write(term_pipe[1], "t", 1) == 1); }));
    for (int sig : {SIGTERM, SIGINT}) {
        raise(sig);
        pollfd told{term_pipe[0], POLLIN, 0};
        char byte;
        assert(poll(&told, 1, 2000) == 1 && read(term_pipe[0], &byte, 1) == 1);
    }

    // Due callbacks can cancel another due callback before it begins.
    SbEventId other;
    SbEventSchedule([](void* id) { SbEventCancel(*static_cast<SbEventId*>(id)); }, &other, 0);
    other = SbEventSchedule([](void*) { assert(false); }, nullptr, 0);
    matte_cobalt_dispatch();
    // A wait ends for a wake-up or when its time is up, and for nothing else.
    {
        using namespace std::chrono;
        auto waiter = SbSocketWaiterCreate();
        auto timed = [&](int64_t us, SbSocketWaiterResult expected) {
            auto start = steady_clock::now();
            assert(SbSocketWaiterWaitTimed(waiter, us) == expected);
            return duration_cast<microseconds>(steady_clock::now() - start).count();
        };
        timed(0, kSbSocketWaiterResultTimedOut);
        assert(timed(300, kSbSocketWaiterResultTimedOut) >= 300);

        // Each wake-up ends one wait.
        SbSocketWaiterWakeUp(waiter);
        SbSocketWaiterWakeUp(waiter);
        timed(1000000, kSbSocketWaiterResultWokenUp);
        timed(1000000, kSbSocketWaiterResultWokenUp);
        timed(0, kSbSocketWaiterResultTimedOut);

        // These wrapped around as 32-bit milliseconds, to 0 and to forever.
        for (int64_t us : {(int64_t{1} << 32) * 1000, INT64_MAX}) {
            std::thread wake([&] {
                std::this_thread::sleep_for(milliseconds(30));
                SbSocketWaiterWakeUp(waiter);
            });
            assert(timed(us, kSbSocketWaiterResultWokenUp) >= 20000);
            wake.join();
        }

        // Neither a ready socket nor a signal cuts the wait short.
        static int served;
        SbSocketAddress any{};
        any.type = kSbSocketAddressTypeIpv4;
        any.address[0] = 127;
        any.address[3] = 1;
        auto receiver = SbSocketCreate(kSbSocketAddressTypeIpv4, kSbSocketProtocolUdp);
        assert(SbSocketBind(receiver, &any) == kSbSocketOk && SbSocketGetLocalAddress(receiver, &any));
        assert(SbSocketSendTo(receiver, "x", 1, &any) == 1);
        assert(SbSocketWaiterAdd(waiter, receiver, nullptr,
            [](SbSocketWaiter, SbSocket s, void*, int) {
                char byte;
                assert(SbSocketReceiveFrom(s, &byte, 1, nullptr) == 1);
                ++served;
            }, kSbSocketWaiterInterestRead, true));
        signal(SIGALRM, [](int) {});
        itimerval alarm{{}, {0, 10000}};
        assert(setitimer(ITIMER_REAL, &alarm, nullptr) == 0);
        assert(timed(50000, kSbSocketWaiterResultTimedOut) >= 50000 && served == 1);
        assert(SbSocketWaiterRemove(waiter, receiver) && SbSocketDestroy(receiver));
        assert(SbSocketWaiterDestroy(waiter));
    }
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
    g_matte_stream_cb = [](void*, int op, int v, int a, int64_t, uint32_t, uint32_t, uint32_t) {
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
    refused_streams(param);
    starts_at_the_seek(param);
    tells_the_frame_rate(param);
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
    // All zeros is the whole screen; other empty rectangles mean nothing.
    SbPlayerSetBounds(player, 0, 0, 0, 0, 0);
    assert(bounds_width == 0);
    SbPlayerSetBounds(player, 0, 100, 100, 640, 360);
    SbPlayerSetBounds(player, 0, 10, 10, 0, 0);
    SbPlayerSetBounds(player, 0, 0, 0, 0, 360);
    assert(bounds_width == 640);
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
    // Matte plays at 1 or not at all: another speed plays at 1, and says so.
    static int asked, plays;
    g_matte_speed = [] { ++asked; };
    const auto stream = g_matte_stream_cb;
    g_matte_stream_cb = [](void*, int op, int, int, int64_t, uint32_t, uint32_t, uint32_t) {
        plays += op == MATTE_STREAM_PLAY ? 1 : -1;
    };
    // As Evergreen changes the speed: it holds the video first.
    for (double rate : {1.25, 0.5, 2.0, 1.0}) {
        assert(SbPlayerSetPlaybackRate(player, 0));
        const int before = plays;
        assert(SbPlayerSetPlaybackRate(player, rate) && plays == before + 1);
        SbPlayerGetInfo(player, &info);
        assert(!info.is_paused && info.playback_rate == 1.0);
    }
    assert(asked == 3 && !SbPlayerSetPlaybackRate(player, -1));
    SbPlayerGetInfo(player, &info);
    assert(info.playback_rate == 1.0);
    g_matte_stream_cb = stream;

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

    // Matte stops a covered app's stream as "finished". Only a stream that
    // played to its last sample has ended.
    static int ends;
    for (int covered = 0; covered < 3; ++covered) {
        ends = 0;
        player = SbPlayerCreate(kSbWindowInvalid, &param, nullptr, nullptr,
            [](SbPlayer, void*, SbPlayerState state, int) {
                if (state == kSbPlayerStateEndOfStream) ++ends;
            }, nullptr, nullptr, nullptr);
        assert(SbPlayerIsValid(player));
        // The end of the previous player's stream comes late.
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, 0, false, true, -1, nullptr);
        SbPlayerSeek(player, 0, 1);
        s = {};
        s.buffer = data.data();
        s.buffer_size = 100;
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        s.timestamp = 10000000;
        SbPlayerWriteSamples(player, kSbMediaTypeVideo, &s, 1);
        if (covered) SbPlayerWriteEndOfStream(player, kSbMediaTypeVideo);
        // 0: more to come; 1: all sent, not yet shown; 2: the real end.
        const int64_t at = covered == 2 ? 9900 : 3000;
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_PROGRESS, at, true, false, 0, nullptr);
        matte_cobalt_stream_event(MATTE_STREAM_EVENT_ENDED, at, false, true, -1, nullptr);
        assert(ends == (covered == 2));
        SbPlayerGetInfo(player, &info);
        assert(info.current_media_timestamp == at * 1000);
        SbPlayerDestroy(player);
        close(video);
    }
    matte_cobalt_stop();

    // A page that can't load: one answer for each error, by OK or Back.
    static std::vector<SbSystemPlatformErrorResponse> answers;
    auto fail = [] {
        return SbSystemRaisePlatformError(kSbSystemPlatformErrorTypeConnectionError,
            [](SbSystemPlatformErrorResponse r, void*) { answers.push_back(r); }, nullptr);
    };
    assert(fail() && !fail() && answers.empty());
    matte_cobalt_send_key(kSbKeyReturn);
    assert(answers.size() == 1 && answers.back() == kSbSystemPlatformErrorResponsePositive);
    assert(fail());
    matte_cobalt_send_key(kSbKeyEscape);
    assert(answers.size() == 2 && answers.back() == kSbSystemPlatformErrorResponseNegative);
}
