// Prototype (poc/punch-out): a Starboard 16 SbPlayer that decodes nothing.
//
// Cobalt demuxes YouTube's streams and hands us compressed samples. We pass
// them on to Matte's own player, which decodes (on the GPU where it can) and
// shows the picture under the app's UI: Starboard's "punch-out" mode, where
// Cobalt leaves the video's rectangle transparent. Nothing leaves Cobalt but
// samples it already downloaded, so no stream address is ever extracted.
//
// Video goes out as IVF (VP9/AV1 or Annex B H.264, microsecond times), sound as ADTS (AAC):
// each through a pipe of its own, written by a thread of its own so that a
// full pipe never blocks Cobalt (which writes both from one thread). A
// stream asks Cobalt for more only while its queue has room.
//
// Matte's player says where it is (Progress); that, plus the time since,
// is the media time Cobalt sees. A seek ends the stream and opens a new one
// at the new place.

#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <string_view>
#include <algorithm>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "matte_cobalt_bridge.h"
#include "starboard/decode_target.h"
#include "starboard/media.h"
#include "starboard/player.h"

// Set by matte_cobalt_start (matte_starboard.cpp).
extern bool g_matte_pi3;
extern uint32_t g_matte_video_max_width;
extern uint32_t g_matte_video_max_height;
extern uint32_t g_matte_video_max_fps;
extern uint32_t g_matte_video_codecs;
extern CobaltStreamCallback g_matte_stream_cb;
extern void* g_matte_stream_ud;
extern void (*g_matte_bounds)(void*, int, int, int, int);
extern void (*g_matte_speed)();

namespace {

constexpr size_t kVideoHigh = 6 * 1024 * 1024;
constexpr size_t kVideoLow = 3 * 1024 * 1024;
constexpr size_t kAudioHigh = 384 * 1024;
constexpr size_t kAudioLow = 192 * 1024;
// Samples of a stream written before we say we can present.
constexpr int kPrerollSamples = 8;

using Clock = std::chrono::steady_clock;

void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(v & 0xff);
    b.push_back(v >> 8);
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back((v >> (8 * i)) & 0xff);
}
void put64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back((v >> (8 * i)) & 0xff);
}

const int kAacRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                           22050, 16000, 12000, 11025, 8000,  7350};

struct Adts {
    int profile = 1;  // AAC LC (object type 2) - 1
    int rate_index = 4;
    int channels = 2;
};

Adts adts_from(const SbMediaAudioStreamInfo& info) {
    Adts a;
    a.channels = info.number_of_channels ? info.number_of_channels : 2;
    for (int i = 0; i < 13; ++i) {
        if (kAacRates[i] == (int)info.samples_per_second) a.rate_index = i;
    }
    if (info.audio_specific_config && info.audio_specific_config_size >= 2) {
        auto* c = static_cast<const uint8_t*>(info.audio_specific_config);
        int object = c[0] >> 3;
        int rate = ((c[0] & 7) << 1) | (c[1] >> 7);
        int ch = (c[1] >> 3) & 0xf;
        // HE-AAC is LC with implicit SBR in ADTS; keep the core's rate.
        if (object >= 1 && object <= 4) a.profile = object - 1;
        if (rate < 13) a.rate_index = rate;
        if (ch > 0 && ch < 8) a.channels = ch;
    }
    return a;
}

std::vector<uint8_t> adts_frame(const Adts& a, const uint8_t* data, int size) {
    std::vector<uint8_t> f;
    size_t len = 7 + (size_t)size;
    f.reserve(len);
    f.push_back(0xff);
    f.push_back(0xf1);
    f.push_back(((a.profile & 3) << 6) | ((a.rate_index & 0xf) << 2) | ((a.channels >> 2) & 1));
    f.push_back(((a.channels & 3) << 6) | ((len >> 11) & 3));
    f.push_back((len >> 3) & 0xff);
    f.push_back(((len & 7) << 5) | 0x1f);
    f.push_back(0xfc);
    f.insert(f.end(), data, data + size);
    return f;
}

const char* ivf_fourcc(SbMediaVideoCodec c) {
    if (g_matte_pi3) return c == kSbMediaVideoCodecH264 ? "H264" : nullptr;
    switch (c) {
        case kSbMediaVideoCodecH264: return (g_matte_video_codecs & MATTE_VIDEO_H264) ? "H264" : nullptr;
        case kSbMediaVideoCodecVp9: return (g_matte_video_codecs & MATTE_VIDEO_VP9) ? "VP90" : nullptr;
        case kSbMediaVideoCodecAv1: return (g_matte_video_codecs & MATTE_VIDEO_AV1) ? "AV01" : nullptr;
        case kSbMediaVideoCodecVp8: return (g_matte_video_codecs & MATTE_VIDEO_VP8) ? "VP80" : nullptr;
        default: return nullptr;
    }
}

std::vector<uint8_t> ivf_header(SbMediaVideoCodec c, int w, int h) {
    std::vector<uint8_t> b = {'D', 'K', 'I', 'F'};
    put16(b, 0);
    put16(b, 32);
    const char* cc = ivf_fourcc(c);
    b.insert(b.end(), cc, cc + 4);
    put16(b, (uint16_t)w);
    put16(b, (uint16_t)h);
    put32(b, 1000000);  // time base: 1/1000000 s
    put32(b, 1);
    put32(b, 0);  // frame count: unknown, it's a stream
    put32(b, 0);
    return b;
}

std::vector<uint8_t> ivf_frame(int64_t pts_us, const uint8_t* data, int size) {
    std::vector<uint8_t> f;
    f.reserve(12 + (size_t)size);
    put32(f, (uint32_t)size);
    put64(f, (uint64_t)pts_us);
    f.insert(f.end(), data, data + size);
    return f;
}

// One stream's pipe and the thread that writes into it.
struct Writer {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> q;
    size_t bytes = 0;
    size_t low = 0;
    bool eos = false;
    bool closing = false;
    bool want_data = false;  // Cobalt waits for NeedsData
    int fd = -1;
    int cancel = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ~Writer() { if (cancel >= 0) ::close(cancel); }
    const char* name = "";
    // Called (unlocked) when the queue drains below `low` and Cobalt waits.
    std::function<void()> on_room;

    void run() {
        for (;;) {
            std::vector<uint8_t> item;
            bool room = false;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return closing || !q.empty() || eos; });
                if (closing || (q.empty() && eos)) break;
                item = std::move(q.front());
                q.pop_front();
                bytes -= item.size();
                if (want_data && bytes < low) {
                    want_data = false;
                    room = true;
                }
            }
            if (room && on_room) on_room();
            size_t off = 0;
            while (off < item.size()) {
                ssize_t n = ::write(fd, item.data() + off, item.size() - off);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && errno == EAGAIN) {
                    // A seek must interrupt a full pipe even while paused.
                    pollfd waits[] = {{fd, POLLOUT, 0}, {cancel, POLLIN, 0}};
                    int r = poll(waits, 2, -1);
                    if (r < 0 && errno == EINTR) continue;
                    if (r > 0 && waits[1].revents) break;
                    if (r > 0) continue;
                }
                if (n <= 0) {
                    std::fprintf(stderr, "[punch-out] %s write: %s\n", name, std::strerror(errno));
                    std::lock_guard<std::mutex> lk(mu);
                    closing = true;
                    break;
                }
                off += (size_t)n;
            }
            std::lock_guard<std::mutex> lk(mu);
            if (closing) break;
        }
        ::close(fd);
        fd = -1;
        // Nothing more will be read: let Cobalt go on writing into nothing
        // rather than wait for room that never comes.
        bool room = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            q.clear();
            bytes = 0;
            if (want_data && !eos) {
                want_data = false;
                room = true;
            }
        }
        if (room && on_room) on_room();
    }

    // Queue an item: whether Cobalt may write more now.
    bool push(std::vector<uint8_t> item, size_t high) {
        std::lock_guard<std::mutex> lk(mu);
        if (!closing) {
            bytes += item.size();
            q.push_back(std::move(item));
            cv.notify_one();
        }
        if (bytes < high || closing) return true;
        want_data = true;
        return false;
    }

    void end() {
        std::lock_guard<std::mutex> lk(mu);
        eos = true;
        cv.notify_one();
    }

    void close() {
        std::lock_guard<std::mutex> lk(mu);
        closing = true;
        eventfd_write(cancel, 1);
        cv.notify_one();
    }
};

}  // namespace

struct SbPlayerPrivate {
    std::recursive_mutex mu;
    SbPlayerDeallocateSampleFunc dealloc_cb = nullptr;
    SbPlayerDecoderStatusFunc decoder_status_cb = nullptr;
    SbPlayerStatusFunc player_status_cb = nullptr;
    SbPlayerErrorFunc error_cb = nullptr;
    void* context = nullptr;

    bool has_video = false;
    bool has_audio = false;
    SbMediaVideoCodec vcodec = kSbMediaVideoCodecNone;
    int width = 0;
    int height = 0;
    struct SizeChange { int64_t pts; int width, height; };
    std::deque<SizeChange> sizes;
    int input_width = 0, input_height = 0;
    Adts adts;

    int ticket = SB_PLAYER_INITIAL_TICKET;
    double rate = 0.0;
    double volume = 1.0;

    // The stream now: what came before it opened, and its writers.
    int64_t seek_to = 0;
    bool have_v0 = false, have_a0 = false;
    int64_t v0 = 0, a0 = 0;
    int64_t base_us = 0;
    std::deque<std::pair<SbMediaType, std::vector<uint8_t>>> held;  // before it opens
    std::shared_ptr<Writer> vw, aw;
    bool opened = false;
    bool presenting = false;
    bool video_eos = false, audio_eos = false;
    int vsamples = 0, asamples = 0;
    int64_t last_pts = 0;  // the latest sample of this stream
    int frames = 0;
    int dropped = 0, dropped_before_seek = 0;
    int x = 0, y = 0, render_width = 0, render_height = 0;
    size_t held_bytes = 0;
    bool failed = false;
    bool replaced = false;
    // Ended events still to come for streams we replaced or closed.
    int stale_ends = 0;
    // The numbers of its first stream and of the one now.
    uint32_t first_stream = 0, stream = 0;

    // The clock: Matte's player's last word, and when it came.
    int64_t pos_us = 0;
    bool pos_known = false;
    bool pos_paused = true;
    Clock::time_point pos_at = Clock::now();
    int64_t last_time = 0;
    // Until Matte's player first says where it is: our own clock, running
    // from when Cobalt plays. (Matte's player takes a while to open a live
    // pipe; a clock stuck there starves it of the sound it waits for, and
    // YouTube gives up on a stream that doesn't move.)
    int64_t local_pos = 0;
    Clock::time_point local_at = Clock::now();
    bool local_running = false;
};

namespace {

// Never destroyed: writers may take it while the process exits.
std::mutex& g_current_mu = *new std::mutex;
SbPlayerPrivate* g_current = nullptr;
// A close can be acknowledged after the next player has been created.
int g_retired_ends = 0;
std::atomic<uint32_t> g_streams{0};
// Matte's player stays paused while the page plays (matte_cobalt_player_hold).
std::atomic<bool> g_held{false};

void stream_call(int op, int vfd = -1, int afd = -1, int64_t offset_ms = 0,
                 uint32_t stream = 0) {
    if (g_matte_stream_cb) {
        g_matte_stream_cb(g_matte_stream_ud, op, vfd, afd, offset_ms, stream);
    } else {
        if (vfd >= 0) ::close(vfd);
        if (afd >= 0) ::close(afd);
    }
}

void needs_data(SbPlayerPrivate* p, SbMediaType t, int ticket) {
    if (p->decoder_status_cb) {
        p->decoder_status_cb(p, p->context, t, kSbPlayerDecoderStateNeedsData, ticket);
    }
}

std::shared_ptr<Writer> start_writer(SbPlayerPrivate* p, SbMediaType t, int* read_end, size_t low) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return nullptr;
    fcntl(fds[1], F_SETPIPE_SZ, 1024 * 1024);
    auto w = std::make_shared<Writer>();
    if (w->cancel < 0 || fcntl(fds[1], F_SETFL, O_NONBLOCK) < 0) {
        close(fds[0]);
        close(fds[1]);
        return nullptr;
    }
    w->fd = fds[1];
    w->name = t == kSbMediaTypeVideo ? "video" : "audio";
    w->low = low;
    int ticket = p->ticket;
    w->on_room = [p, t, ticket] {
        // Only for the player and stream it was made for.
        std::lock_guard<std::mutex> g(g_current_mu);
        if (g_current == p) {
            std::lock_guard<std::recursive_mutex> lk(p->mu);
            if (p->ticket == ticket) needs_data(p, t, ticket);
        }
    };
    *read_end = fds[0];
    std::thread([w] { w->run(); }).detach();
    return w;
}

// End the stream we have (writers stop; Matte's side ends with its pipes).
void drop_stream(SbPlayerPrivate* p) {
    if (p->vw) p->vw->close();
    if (p->aw) p->aw->close();
    p->vw.reset();
    p->aw.reset();
    p->held.clear();
    p->held_bytes = 0;
    p->failed = false;
    p->have_v0 = p->have_a0 = false;
    p->vsamples = p->asamples = 0;
    p->video_eos = p->audio_eos = false;
    p->presenting = false;
    p->pos_known = false;
    p->local_running = false;
    p->local_pos = 0;
}

// A video can only start at a keyframe, up to seconds before the place asked
// for. The pictures from there to that place must be decoded, but not watched:
// they get this time together, and Matte's player skips those that are late.
// (Not times before 0: the player takes the earliest as the start.)
constexpr int64_t kLeadUs = 100000;

// The media time where the stream starts.
int64_t stream_base(SbPlayerPrivate* p) {
    if (!p->has_video) return p->a0;
    return std::max(p->v0, p->seek_to - kLeadUs);
}

// The time of a picture in the stream. In order, whatever is squeezed.
int64_t stream_time(SbPlayerPrivate* p, int64_t pts) {
    const int64_t base = stream_base(p);
    if (base == p->v0 || pts >= p->seek_to) return pts - base;
    return (pts - p->v0) * kLeadUs / (p->seek_to - p->v0);
}

// Both streams have begun (or the only one has): open Matte's side.
void open_stream(SbPlayerPrivate* p) {
    p->base_us = stream_base(p);
    int vfd = -1, afd = -1;
    if (p->has_video) {
        p->vw = start_writer(p, kSbMediaTypeVideo, &vfd, kVideoLow);
        if (p->vw) p->vw->push(ivf_header(p->vcodec, p->width, p->height), SIZE_MAX);
    }
    if (p->has_audio) {
        p->aw = start_writer(p, kSbMediaTypeAudio, &afd, kAudioLow);
    }
    if ((p->has_video && !p->vw) || (p->has_audio && !p->aw)) {
        if (vfd >= 0) close(vfd);
        if (afd >= 0) close(afd);
        drop_stream(p);
        p->failed = true;
        if (p->error_cb) p->error_cb(p,p->context,kSbPlayerErrorDecode,"Could not create stream pipes");
        return;
    }
    int64_t offset_ms = p->has_video && p->has_audio ? (p->a0 - p->base_us) / 1000 : 0;
    std::fprintf(stderr, "[punch-out] open stream at %.3fs (video %d, sound %d, offset %lld ms)\n",
                 p->base_us / 1e6, p->has_video, p->has_audio, (long long)offset_ms);
    if (p->opened) p->stale_ends++;  // the shell replaces the one before
    p->opened = true;
    p->stream = ++g_streams;
    stream_call(MATTE_STREAM_OPEN, vfd, afd, offset_ms, p->stream);
    if (p->has_video && g_matte_bounds)
        g_matte_bounds(g_matte_stream_ud,p->x,p->y,p->render_width,p->render_height);
    if (p->rate > 0 && !g_held) stream_call(MATTE_STREAM_PLAY);
    p->pos_us = 0;
    p->pos_at = Clock::now();
    p->local_pos = p->seek_to > p->base_us ? p->seek_to - p->base_us : 0;
    p->local_at = Clock::now();
    p->local_running = false;
    // What came before it opened goes in now, in order.
    auto held = std::move(p->held);
    p->held.clear();
    for (auto& [t, bytes] : held) {
        auto& w = t == kSbMediaTypeVideo ? p->vw : p->aw;
        if (w) w->push(std::move(bytes), SIZE_MAX);
    }
    if (p->video_eos && p->vw) p->vw->end();
    if (p->audio_eos && p->aw) p->aw->end();
}

int64_t since(Clock::time_point at) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - at).count();
}

int64_t media_time(SbPlayerPrivate* p) {
    int64_t t = p->seek_to;
    if (p->pos_known) {
        t = p->base_us + p->pos_us;
        if (!p->pos_paused && p->rate > 0) t += (int64_t)(since(p->pos_at) * p->rate);
    } else if (p->vw || p->aw) {
        t = p->base_us + p->local_pos;
        if (p->local_running && p->rate > 0) t += (int64_t)(since(p->local_at) * p->rate);
    }
    // Never back, between two reports (the seek sets where it starts).
    if (t < p->last_time) t = p->last_time;
    p->last_time = t;
    return t;
}

// Cobalt plays or holds: our clock follows until Matte's player reports.
// `now`: the media time at the change (taken before a rate changes).
void local_clock(SbPlayerPrivate* p, int64_t now) {
    if (p->pos_known || !(p->vw || p->aw)) return;
    p->local_pos = now - p->base_us;
    p->local_at = Clock::now();
    p->local_running = p->presenting && p->rate > 0;
}

// Matte also says "finished" when it stops a stream for another reason, like
// an app opened over Cobalt. It is the end only if Cobalt sent its last sample
// and the clock got there: the last samples go out seconds before they show.
bool played_out(SbPlayerPrivate* p) {
    constexpr int64_t kSlackUs = 2000000;  // progress comes now and then
    return (!p->has_video || p->video_eos) && (!p->has_audio || p->audio_eos) &&
           media_time(p) >= p->last_pts - kSlackUs;
}

void maybe_present(SbPlayerPrivate* p, int ticket) {
    if (p->failed || p->presenting || !p->opened) return;
    bool v = !p->has_video || p->video_eos || p->vsamples >= kPrerollSamples;
    bool a = !p->has_audio || p->audio_eos || p->asamples >= kPrerollSamples;
    if (!(v && a)) return;
    local_clock(p, media_time(p));  // still held: it starts from here
    p->presenting = true;
    local_clock(p, media_time(p));
    std::fprintf(stderr, "[punch-out] presenting\n");
    if (p->player_status_cb) {
        p->player_status_cb(p, p->context, kSbPlayerStatePresenting, ticket);
    }
}

}  // namespace

extern "C" {

// From the app's thread that reads Matte's player events.
void matte_cobalt_stream_event(int kind, int64_t position_ms, bool paused, bool finished, int64_t dropped,
                               const char* error) {
    std::lock_guard<std::mutex> g(g_current_mu);
    if (g_retired_ends > 0) {
        if (kind == MATTE_STREAM_EVENT_ENDED) --g_retired_ends;
        return;
    }
    SbPlayerPrivate* p = g_current;
    if (!p) return;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (kind == MATTE_STREAM_EVENT_PROGRESS) {
        static int logged = 0;
        if (logged++ < 5 || logged % 20 == 0) {
            std::fprintf(stderr, "[punch-out] Matte: at %lld ms%s (stale %d)\n", (long long)position_ms,
                         paused ? ", paused" : "", p->stale_ends);
        }
        if (!p->opened || p->stale_ends > 0 || (!p->vw && !p->aw)) return;
        if (dropped >= 0) {
            int lost = static_cast<int>(std::min<int64_t>(dropped, p->vsamples));
            p->dropped = std::max(p->dropped, p->dropped_before_seek + lost);
        }
        p->pos_us = position_ms * 1000;
        p->pos_paused = paused;
        p->pos_at = Clock::now();
        p->pos_known = true;
        return;
    }
    // Ended.
    std::fprintf(stderr, "[punch-out] Matte: ended at %lld ms (finished %d, error %s, stale %d)\n",
                 (long long)position_ms, (int)finished, error ? error : "none", p->stale_ends);
    if (p->stale_ends > 0) {
        p->stale_ends--;
        return;
    }
    if (!p->opened) return;
    p->opened = false;
    if (!p->vw && !p->aw) return;
    // Before the clock stops: it counts the time since the last progress.
    const bool at_end = finished && played_out(p);
    if (position_ms > 0 || !p->pos_known) p->pos_us = position_ms * 1000;
    p->pos_known = p->pos_paused = true;
    if (error && error[0]) {
        std::fprintf(stderr, "[punch-out] Matte's player: %s\n", error);
        if (p->error_cb) p->error_cb(p, p->context, kSbPlayerErrorDecode, error);
        return;
    }
    if (at_end && p->player_status_cb) {
        p->player_status_cb(p, p->context, kSbPlayerStateEndOfStream, p->ticket);
    }
}

void matte_cobalt_stream_refused(uint32_t stream, const char* error) {
    std::lock_guard<std::mutex> g(g_current_mu);
    SbPlayerPrivate* p = g_current;
    // Opened and given up since: don't wait for its Ended.
    if (!p || stream < p->first_stream) {
        if (g_retired_ends > 0) --g_retired_ends;
        return;
    }
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (stream != p->stream) {
        if (p->stale_ends > 0) --p->stale_ends;
        return;
    }
    if (!p->opened) return;
    p->opened = false;
    // The stream it was to replace may still be there: end it, which gives
    // the Ended we count on.
    if (p->stale_ends > 0) stream_call(MATTE_STREAM_CLOSE);
    if (!p->vw && !p->aw) return;  // a seek is on its way to another
    std::fprintf(stderr, "[punch-out] Matte refused the stream: %s\n", error ? error : "?");
    if (p->error_cb) p->error_cb(p, p->context, kSbPlayerErrorDecode, error ? error : "");
}

static bool eq_ascii_ci(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return true;
}

// Parse vp09.<profile>.<level>.<bitDepth>[.<chroma>.<primaries>.<transfer>...].
// Returns true if the string requests 10/12-bit or HDR (profile != 0, bit depth > 8,
// or PQ/HLG transfer characteristics 16/18).
static bool vp09_is_hdr(std::string_view c) {
    auto dot = c.find('.');
    if (dot == std::string_view::npos) return false;
    c.remove_prefix(dot + 1);
    int field = 0;
    while (!c.empty()) {
        auto next = c.find('.');
        auto tok = c.substr(0, next);
        unsigned v = 0;
        auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v, 10);
        if (res.ec == std::errc{} && res.ptr == tok.data() + tok.size()) {
            if (field == 0 && v != 0) return true;            // profile != 0 (e.g. 02 = 10-bit)
            if (field == 2 && v > 8) return true;             // bit depth > 8
            if (field == 5 && (v == 16 || v == 18)) return true;  // PQ / HLG transfer
        }
        if (next == std::string_view::npos) break;
        c.remove_prefix(next + 1);
        ++field;
    }
    return false;
}

SbMediaSupportType SbMediaCanPlayMimeAndKeySystem(const char* mime, const char* key_system) {
    if (key_system && key_system[0] != '\0') return kSbMediaSupportTypeNotSupported;
    if (!mime) return kSbMediaSupportTypeNotSupported;
    using View = std::string_view;
    auto trim = [](View v) {
        auto first = v.find_first_not_of(" \t");
        if (first == View::npos) return View{};
        return v.substr(first, v.find_last_not_of(" \t") - first + 1);
    };
    auto unquote = [](View v) {
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
            return v.substr(1, v.size() - 2);
        return v;
    };
    auto parse_pos = [](View v, double& out) {
        auto end = v.data() + v.size();
        auto res = std::from_chars(v.data(), end, out);
        return res.ec == std::errc{} && res.ptr == end && out > 0;
    };

    View text(mime);
    auto container = trim(text.substr(0, text.find(';')));
    const bool video = container == "video/mp4" || container == "video/webm";
    if (!video && container != "audio/mp4") return kSbMediaSupportTypeNotSupported;
    if (container == "video/webm" &&
        !(g_matte_video_codecs & (MATTE_VIDEO_VP9 | MATTE_VIDEO_AV1 | MATTE_VIDEO_VP8)))
        return kSbMediaSupportTypeNotSupported;

    bool has_w = false, has_h = false, has_fps = false, hdr_eotf = false;
    double w = 0, h = 0, fps = 0;
    bool has_codecs_param = false;
    View codecs_val;

    View params = text;
    while (params.find(';') != View::npos) {
        params.remove_prefix(params.find(';') + 1);
        auto field = trim(params.substr(0, params.find(';')));
        auto eq = field.find('=');
        if (eq == View::npos) continue;
        auto key = trim(field.substr(0, eq));
        auto value = unquote(trim(field.substr(eq + 1)));
        if (key == "codecs") {
            has_codecs_param = true;
            codecs_val = value;
        } else if (video && key == "width") {
            if (!parse_pos(value, w)) return kSbMediaSupportTypeNotSupported;
            has_w = true;
        } else if (video && key == "height") {
            if (!parse_pos(value, h)) return kSbMediaSupportTypeNotSupported;
            has_h = true;
        } else if (video && key == "framerate") {
            if (!parse_pos(value, fps)) return kSbMediaSupportTypeNotSupported;
            has_fps = true;
        } else if (video && eq_ascii_ci(key, "eotf")) {
            if (eq_ascii_ci(value, "bt709") || eq_ascii_ci(value, "srgb")) {
                // SDR transfer function
            } else if (eq_ascii_ci(value, "smpte2084") || eq_ascii_ci(value, "arib-std-b67")) {
                hdr_eotf = true;
            } else {
                return kSbMediaSupportTypeNotSupported;
            }
        }
    }

    bool has_video = false, has_avc = false, has_vp9 = false, has_av1 = false;
    if (has_codecs_param) {
        View list = codecs_val;
        for (;;) {
            auto comma = list.find(',');
            auto c = trim(list.substr(0, comma));
            auto family = c.substr(0, c.find('.'));
            if (video && container == "video/mp4" && family == "avc1" &&
                (g_matte_video_codecs & MATTE_VIDEO_H264)) {
                if (c != family) {
                    unsigned avc;
                    if (c.size() != 11) return kSbMediaSupportTypeNotSupported;
                    auto result = std::from_chars(c.data() + 5, c.data() + 11, avc, 16);
                    if (result.ec != std::errc{} || result.ptr != c.data() + 11)
                        return kSbMediaSupportTypeNotSupported;
                    unsigned profile = avc >> 16;
                    if ((profile != 66 && profile != 77 && profile != 100) ||
                        (avc & 255) > (g_matte_pi3 ? 41u : 42u))
                        return kSbMediaSupportTypeNotSupported;
                }
                has_video = true;
                has_avc = true;
            } else if (video && (family == "vp09" || family == "vp9") &&
                       (g_matte_video_codecs & MATTE_VIDEO_VP9)) {
                if (family == "vp09" && vp09_is_hdr(c) &&
                    !(g_matte_video_codecs & MATTE_VIDEO_VP9_HDR))
                    return kSbMediaSupportTypeNotSupported;
                has_video = true;
                has_vp9 = true;
            } else if (video && family == "av01" && (g_matte_video_codecs & MATTE_VIDEO_AV1)) {
                has_video = true;
                has_av1 = true;
            } else if (c != "mp4a.40.2" && c != "mp4a.40.5" && c != "mp4a.40.29") {
                return kSbMediaSupportTypeNotSupported;
            }
            if (comma == View::npos) break;
            list.remove_prefix(comma + 1);
        }
    }

    if (video) {
        const bool avc = g_matte_pi3 || has_avc;
        if (hdr_eotf) {
            if (avc) return kSbMediaSupportTypeNotSupported;
            if (has_vp9 && !(g_matte_video_codecs & MATTE_VIDEO_VP9_HDR))
                return kSbMediaSupportTypeNotSupported;
            if (!has_vp9 && !has_av1 &&
                !(g_matte_video_codecs & (MATTE_VIDEO_VP9_HDR | MATTE_VIDEO_AV1)))
                return kSbMediaSupportTypeNotSupported;
        }
        // Limit clear AVC to 1080p60 (1080p30 on Pi 3), and other codecs to
        // the device's sustainable decode ceiling. Every codec enforces a
        // frame rate limit: YouTube asks for 9999 fps as well, and hides all
        // formats above 32 fps from a device that says yes.
        uint32_t max_w = g_matte_video_max_width;
        uint32_t max_h = g_matte_video_max_height;
        uint32_t max_fps = g_matte_video_max_fps;
        if (avc) {
            max_w = std::min(max_w, 1920u);
            max_h = std::min(max_h, 1080u);
        }
        if (g_matte_pi3) max_fps = std::min(max_fps, 30u);
        if (has_fps && fps > max_fps) return kSbMediaSupportTypeNotSupported;
        if (has_w && has_h) {
            if (std::max(w, h) > max_w || std::min(w, h) > max_h)
                return kSbMediaSupportTypeNotSupported;
        } else if (has_w && w > max_w) {
            return kSbMediaSupportTypeNotSupported;
        } else if (has_h && h > max_h) {
            return kSbMediaSupportTypeNotSupported;
        }
    }

    if (!has_codecs_param) return kSbMediaSupportTypeMaybe;
    return has_video == video ? kSbMediaSupportTypeProbably : kSbMediaSupportTypeNotSupported;
}

int SbMediaGetAudioBufferBudget() { return 5 * 1024 * 1024; }
bool SbMediaGetAudioConfiguration(int output_index, SbMediaAudioConfiguration* out) {
    if (output_index != 0 || !out) return false;
    std::memset(out, 0, sizeof(*out));
    out->connector = kSbMediaAudioConnectorHdmi;
    out->coding_type = kSbMediaAudioCodingTypePcm;
    out->number_of_channels = 2;
    return true;
}
int SbMediaGetBufferAllocationUnit() { return 1024 * 1024; }
int64_t SbMediaGetBufferGarbageCollectionDurationThreshold() { return 170 * 1000000LL; }
int SbMediaGetBufferPadding() { return 0; }
int SbMediaGetInitialBufferCapacity() { return 16 * 1024 * 1024; }
int SbMediaGetProgressiveBufferBudget(SbMediaVideoCodec, int, int, int) { return 12 * 1024 * 1024; }
// Evergreen collects compressed video against this limit. Give UHD segments
// more room while keeping the existing budgets on Pi 3 and through 1080p.
int SbMediaGetVideoBufferBudget(SbMediaVideoCodec, int width, int height, int bits_per_pixel) {
    constexpr int MiB = 1024 * 1024;
    if (g_matte_pi3) return 16 * MiB;
    if (width <= 1920 && height <= 1080) return 30 * MiB;
    return (bits_per_pixel <= 8 ? 100 : 160) * MiB;
}
bool SbMediaIsBufferPoolAllocateOnDemand() { return true; }

SbPlayer SbPlayerCreate(SbWindow, const SbPlayerCreationParam* param,
                        SbPlayerDeallocateSampleFunc deallocate_sample_func,
                        SbPlayerDecoderStatusFunc decoder_status_func,
                        SbPlayerStatusFunc player_status_func, SbPlayerErrorFunc error_func,
                        void* context, SbDecodeTargetGraphicsContextProvider*) {
    if (!param || SbDrmSystemIsValid(param->drm_system) ||
        param->output_mode == kSbPlayerOutputModeDecodeToTexture) return kSbPlayerInvalid;
    if (param->video_stream_info.codec != kSbMediaVideoCodecNone &&
        !ivf_fourcc(param->video_stream_info.codec)) {
        std::fprintf(stderr, "[punch-out] video codec %d can't go through IVF\n",
                     (int)param->video_stream_info.codec);
        return kSbPlayerInvalid;
    }
    if (param->audio_stream_info.codec != kSbMediaAudioCodecNone &&
        param->audio_stream_info.codec != kSbMediaAudioCodecAac) {
        std::fprintf(stderr, "[punch-out] audio codec %d isn't AAC\n",
                     (int)param->audio_stream_info.codec);
        return kSbPlayerInvalid;
    }
    signal(SIGPIPE, SIG_IGN);
    auto* p = new SbPlayerPrivate();
    p->dealloc_cb = deallocate_sample_func;
    p->decoder_status_cb = decoder_status_func;
    p->player_status_cb = player_status_func;
    p->error_cb = error_func;
    p->context = context;
    p->has_video = param->video_stream_info.codec != kSbMediaVideoCodecNone;
    p->has_audio = param->audio_stream_info.codec != kSbMediaAudioCodecNone;
    p->vcodec = param->video_stream_info.codec;
    p->width = param->video_stream_info.frame_width;
    p->height = param->video_stream_info.frame_height;
    if (p->has_audio) {
        const auto& a = param->audio_stream_info;
        p->adts = adts_from(a);
        std::fprintf(stderr, "[punch-out] audio: %s, %u Hz, %u channels, %u bits\n",
                     a.mime ? a.mime : "?", a.samples_per_second, a.number_of_channels,
                     a.bits_per_sample);
        std::fprintf(stderr, "[punch-out] ADTS: profile %d, rate index %d, channels %d\n",
                     p->adts.profile, p->adts.rate_index, p->adts.channels);
    }
    std::fprintf(stderr, "[punch-out] player: video %s %dx%d, sound %s\n",
                 p->has_video ? ivf_fourcc(p->vcodec) : "none", p->width, p->height,
                 p->has_audio ? "AAC" : "none");

    {
        // One player at a time: Matte's player plays one stream.
        std::lock_guard<std::mutex> g(g_current_mu);
        if (g_current) {
            std::lock_guard<std::recursive_mutex> previous(g_current->mu);
            g_retired_ends += g_current->stale_ends;
            if (g_current->opened) {
                ++g_retired_ends;
                stream_call(MATTE_STREAM_CLOSE);
            }
            drop_stream(g_current);
            g_current->opened = false;
            g_current->failed = true;
            g_current->replaced = true;
        }
        g_current = p;
        p->first_stream = g_streams + 1;
    }
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (p->player_status_cb) {
        p->player_status_cb(p, p->context, kSbPlayerStateInitialized, p->ticket);
    }
    return p;
}

void SbPlayerDestroy(SbPlayer player) {
    if (!SbPlayerIsValid(player)) return;
    {
        std::lock_guard<std::mutex> g(g_current_mu);
        std::lock_guard<std::recursive_mutex> lk(player->mu);
        bool current = g_current == player;
        if (current) {
            g_current = nullptr;
            g_retired_ends += player->stale_ends;
            if (player->opened) {
                ++g_retired_ends;
                stream_call(MATTE_STREAM_CLOSE);
            }
        }
        drop_stream(player);
    }
    if (player->player_status_cb)
        player->player_status_cb(player, player->context, kSbPlayerStateDestroyed, player->ticket);
    delete player;
}

void SbPlayerSeek(SbPlayer player, int64_t seek_to_timestamp, int ticket) {
    if (!SbPlayerIsValid(player)) return;
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    if (player->replaced) return;
    std::fprintf(stderr, "[punch-out] seek to %.3fs\n", seek_to_timestamp / 1e6);
    // The old picture stays until the new stream's first; its sound stops.
    if (player->opened) stream_call(MATTE_STREAM_PAUSE);
    drop_stream(player);
    player->ticket = ticket;
    // Matte counts per stream. Starboard counts over the player's lifetime.
    player->dropped_before_seek = player->dropped;
    player->sizes.clear();
    player->seek_to = seek_to_timestamp;
    player->last_time = seek_to_timestamp;
    player->last_pts = seek_to_timestamp;
    if (player->player_status_cb) {
        player->player_status_cb(player, player->context, kSbPlayerStatePrerolling, ticket);
    }
    if (player->has_video) needs_data(player, kSbMediaTypeVideo, ticket);
    if (player->has_audio) needs_data(player, kSbMediaTypeAudio, ticket);
}

void SbPlayerWriteSamples(SbPlayer player, SbMediaType type, const SbPlayerSampleInfo* samples,
                          int count) {
    if (!SbPlayerIsValid(player) || !samples || count <= 0) return;
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    SbPlayerPrivate* p = player;
    int ticket = p->ticket;
    bool more = true;
    for (int i = 0; i < count; ++i) {
        const SbPlayerSampleInfo& s = samples[i];
        if (!p->failed && (s.drm_info || (!p->vw && !p->aw && s.buffer_size > 0 &&
            p->held_bytes + (size_t)s.buffer_size > kVideoHigh + kAudioHigh))) {
            p->failed = true;
            if (p->error_cb) p->error_cb(p,p->context,kSbPlayerErrorDecode,
                s.drm_info ? "Protected playback unsupported" : "Preroll queue full");
        }
        if (!p->failed && s.buffer && s.buffer_size > 0) {
            auto* data = static_cast<const uint8_t*>(s.buffer);
            std::vector<uint8_t> item;
            p->last_pts = std::max(p->last_pts, s.timestamp);
            if (type == kSbMediaTypeVideo) {
                if (!p->have_v0) {
                    p->have_v0 = true;
                    p->v0 = s.timestamp;
                }
                item = ivf_frame(stream_time(p, s.timestamp), data, s.buffer_size);
                p->vsamples++;
                p->frames++;
                // Compressed input can be seconds ahead of presentation.
                // Keep the first dimensions for the IVF header during preroll.
                const auto& info = s.video_sample_info.stream_info;
                int width = info.frame_width, height = info.frame_height;
                // WebM can keep the initial TrackEntry dimensions through
                // VP9 switches. Profile 0 keyframes carry the coded size
                // after the sync code and four bits of colour information.
                if (p->vcodec == kSbMediaVideoCodecVp9 && s.buffer_size >= 9 &&
                    (data[0] & 0xfc) == 0x80 && data[1] == 0x49 &&
                    data[2] == 0x83 && data[3] == 0x42 && (data[4] >> 5) != 7) {
                    width = 1 + (((data[4] & 15) << 12) | (data[5] << 4) | (data[6] >> 4));
                    height = 1 + (((data[6] & 15) << 12) | (data[7] << 4) | (data[8] >> 4));
                } else if (p->vsamples > 1 && width == p->input_width && height == p->input_height) {
                    width = height = 0; // unchanged container metadata
                }
                p->input_width = info.frame_width;
                p->input_height = info.frame_height;
                if (width > 0 && height > 0) {
                    if (p->vsamples == 1) {
                        p->width = width;
                        p->height = height;
                    } else if (width != (p->sizes.empty() ? p->width : p->sizes.back().width) ||
                               height != (p->sizes.empty() ? p->height : p->sizes.back().height)) {
                        p->sizes.push_back({s.timestamp, width, height});
                    }
                }
            } else {
                if (!p->have_a0) {
                    p->have_a0 = true;
                    p->a0 = s.timestamp;
                }
                // Cobalt's own demuxer hands AAC over as ADTS already
                // (Chromium's MP4 parser converts it): as is, then.
                bool adts = s.buffer_size >= 7 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0;
                item = adts ? std::vector<uint8_t>(data, data + s.buffer_size)
                            : adts_frame(p->adts, data, s.buffer_size);
                p->asamples++;
            }
            auto& w = type == kSbMediaTypeVideo ? p->vw : p->aw;
            if (w) {
                more = w->push(std::move(item), type == kSbMediaTypeVideo ? kVideoHigh : kAudioHigh);
            } else {
                p->held_bytes += item.size();
                p->held.emplace_back(type, std::move(item));
            }
        }
        if (p->dealloc_cb && s.buffer) p->dealloc_cb(p, p->context, s.buffer);
    }
    if (p->failed) return;
    if (!p->vw && !p->aw && (!p->has_video || p->have_v0) && (!p->has_audio || p->have_a0)) {
        open_stream(p);
    }
    maybe_present(p, ticket);
    if (more && !p->failed) needs_data(p, type, ticket);
}

void SbPlayerWriteEndOfStream(SbPlayer player, SbMediaType type) {
    if (!SbPlayerIsValid(player)) return;
    std::fprintf(stderr, "[punch-out] end of %s\n", type == kSbMediaTypeVideo ? "video" : "audio");
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    SbPlayerPrivate* p = player;
    if (type == kSbMediaTypeVideo) {
        p->video_eos = true;
        if (!p->have_v0) {  // nothing at all came: it has no picture
            p->have_v0 = true;
            p->v0 = p->seek_to;
        }
        if (p->vw) p->vw->end();
    } else {
        p->audio_eos = true;
        if (!p->have_a0) {
            p->have_a0 = true;
            p->a0 = p->seek_to;
        }
        if (p->aw) p->aw->end();
    }
    if (p->failed) return;
    if (!p->vw && !p->aw && (!p->has_video || p->have_v0) && (!p->has_audio || p->have_a0)) {
        open_stream(p);
    }
    maybe_present(p, p->ticket);
}

void SbPlayerGetInfo(SbPlayer player, SbPlayerInfo* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    if (!SbPlayerIsValid(player)) return;
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    out->current_media_timestamp = media_time(player);
    out->duration = SB_PLAYER_NO_DURATION;
    while (!player->sizes.empty() && player->sizes.front().pts <= out->current_media_timestamp) {
        const auto& change = player->sizes.front();
        player->width = change.width;
        player->height = change.height;
        std::fprintf(stderr, "[punch-out] video %dx%d at %.3fs\n",
                     change.width, change.height, change.pts / 1e6);
        player->sizes.pop_front();
    }
    out->frame_width = player->width;
    out->frame_height = player->height;
    out->is_paused = player->rate == 0.0;
    out->volume = player->volume;
    out->total_video_frames = player->frames;
    out->dropped_video_frames = player->dropped;
    out->playback_rate = player->rate;
}

bool SbPlayerSetPlaybackRate(SbPlayer player, double rate) {
    if (!SbPlayerIsValid(player)) return false;
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    std::fprintf(stderr, "[punch-out] rate %.2f\n", rate);
    if (!(rate >= 0.0)) return false;
    // Matte's player plays at 1 or not at all. Another speed plays at 1, the
    // closest: Evergreen holds the video (rate 0) before it sets a new speed,
    // and refused, would leave it there. SbPlayerGetInfo says 1.
    if (rate != 0.0 && rate != 1.0) {
        rate = 1.0;
        if (g_matte_speed) g_matte_speed();
    }
    bool was = player->rate > 0;
    int64_t at = media_time(player);
    // The clock holds still from here until the player says otherwise.
    if (player->pos_known) {
        int64_t now = media_time(player);
        player->pos_us = now - player->base_us;
        player->pos_at = Clock::now();
        player->pos_paused = rate == 0.0;
    }
    player->rate = rate;
    local_clock(player, at);
    if (player->opened && (player->vw || player->aw) && was != (rate > 0) && !(g_held && rate > 0)) {
        stream_call(rate > 0 ? MATTE_STREAM_PLAY : MATTE_STREAM_PAUSE);
    }
    return true;
}

void SbPlayerSetVolume(SbPlayer player, double volume) {
    if (!SbPlayerIsValid(player)) return;
    std::lock_guard<std::recursive_mutex> lk(player->mu);
    player->volume = volume;  // Matte's volume is the system's
}

void SbPlayerSetBounds(SbPlayer p, int, int x, int y, int width, int height) {
    if (!SbPlayerIsValid(p)) return;
    // All zeros: the whole screen again (render::bounds).
    const bool reset = x == 0 && y == 0 && width == 0 && height == 0;
    if (!reset && (width <= 0 || height <= 0)) return;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (x == p->x && y == p->y && width == p->render_width && height == p->render_height) return;
    p->x = x;
    p->y = y;
    p->render_width = width;
    p->render_height = height;
    if (p->opened && p->vw && g_matte_bounds)
        g_matte_bounds(g_matte_stream_ud,x,y,width,height);
}

bool SbPlayerGetAudioConfiguration(SbPlayer, int idx, SbMediaAudioConfiguration* out) {
    return SbMediaGetAudioConfiguration(idx, out);
}
int SbPlayerGetMaximumNumberOfSamplesPerWrite(SbPlayer, SbMediaType) { return 1; }
SbPlayerOutputMode SbPlayerGetPreferredOutputMode(const SbPlayerCreationParam*) {
    return kSbPlayerOutputModePunchOut;
}

SbDecodeTarget SbPlayerGetCurrentFrame(SbPlayer) { return kSbDecodeTargetInvalid; }
bool SbDecodeTargetGetInfo(SbDecodeTarget, SbDecodeTargetInfo*) { return false; }
void SbDecodeTargetRelease(SbDecodeTarget) {}

// 0: no player, 1: paused with no open stream, 2: playing, 3: paused with stream.
int matte_cobalt_player_state() {
    std::lock_guard<std::mutex> g(g_current_mu);
    SbPlayerPrivate* p = g_current;
    if (!p) return 0;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (p->rate > 0.0) return 2;
    return p->opened ? 3 : 1;
}

// Matte's player has the new stream open, on its first picture.
bool matte_cobalt_player_opened() {
    std::lock_guard<std::mutex> g(g_current_mu);
    SbPlayerPrivate* p = g_current;
    if (!p) return false;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    return p->opened && p->pos_known;
}

// Hold the picture and the sound of whatever the page plays, or let go.
void matte_cobalt_player_hold(bool held) {
    std::lock_guard<std::mutex> g(g_current_mu);
    if (g_held == held) return;
    g_held = held;
    SbPlayerPrivate* p = g_current;
    if (held || !p) return;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    if (p->opened && (p->vw || p->aw) && p->rate > 0) stream_call(MATTE_STREAM_PLAY);
}

// Someone paused it. The rate is also 0 while a video loads or seeks.
bool matte_cobalt_player_paused() {
    std::lock_guard<std::mutex> g(g_current_mu);
    SbPlayerPrivate* p = g_current;
    if (!p) return false;
    std::lock_guard<std::recursive_mutex> lk(p->mu);
    return p->presenting && p->rate == 0.0;
}

}  // extern "C"
