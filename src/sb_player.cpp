// Minimal FFmpeg-backed Starboard 16 SbPlayer + SbDecodeTarget implementation.
// Decodes VP9 / AV1 / H.264 video frames directly to 3-plane YUV420 GL_ALPHA
// textures (zero CPU sws_scale, zero libswscale dependency).

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}

#include <GLES2/gl2.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "starboard/decode_target.h"
#include "starboard/media.h"
#include "starboard/player.h"

struct DecodedFrame {
    int64_t pts_us = 0;
    int width = 0;
    int height = 0;
    int cw = 0;
    int ch = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
};

struct SbDecodeTargetPrivate {
    GLuint tex[3] = {0, 0, 0};
    int width = 0;
    int height = 0;
    int cw = 0;
    int ch = 0;
};

struct SbPlayerPrivate {
    std::mutex mu;
    SbPlayerDeallocateSampleFunc dealloc_cb = nullptr;
    SbPlayerDecoderStatusFunc decoder_status_cb = nullptr;
    SbPlayerStatusFunc player_status_cb = nullptr;
    SbPlayerErrorFunc error_cb = nullptr;
    void* context = nullptr;

    bool has_video = false;
    bool has_audio = false;
    AVCodecContext* vctx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;

    int ticket = SB_PLAYER_INITIAL_TICKET;
    double playback_rate = 1.0;
    double volume = 1.0;
    int64_t clock_base_pts_us = 0;
    std::chrono::steady_clock::time_point clock_base_time = std::chrono::steady_clock::now();
    bool clock_running = false;
    bool presenting = false;
    bool video_eos = false;
    bool audio_eos = false;
    bool video_needs_data_pending = false;

    int frame_width = 0;
    int frame_height = 0;
    int total_frames = 0;

    std::deque<DecodedFrame> frames;
    DecodedFrame current;
    bool has_current = false;
};

static int64_t current_pts_locked(const SbPlayerPrivate* p) {
    if (!p->clock_running || p->playback_rate <= 0.0) {
        return p->clock_base_pts_us;
    }
    auto now = std::chrono::steady_clock::now();
    int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        now - p->clock_base_time).count();
    return p->clock_base_pts_us + (int64_t)(elapsed_us * p->playback_rate);
}

static const AVCodec* find_video_decoder(SbMediaVideoCodec codec) {
    switch (codec) {
        case kSbMediaVideoCodecVp9: return avcodec_find_decoder(AV_CODEC_ID_VP9);
        case kSbMediaVideoCodecH264: return avcodec_find_decoder(AV_CODEC_ID_H264);
        case kSbMediaVideoCodecAv1: return avcodec_find_decoder(AV_CODEC_ID_AV1);
        case kSbMediaVideoCodecVp8: return avcodec_find_decoder(AV_CODEC_ID_VP8);
        case kSbMediaVideoCodecH265: return avcodec_find_decoder(AV_CODEC_ID_HEVC);
        default: return nullptr;
    }
}

static void copy_plane_8(std::vector<uint8_t>& dst, const uint8_t* src, int stride, int w, int h) {
    dst.resize((size_t)w * (size_t)h);
    if (stride == w) {
        std::memcpy(dst.data(), src, (size_t)w * (size_t)h);
    } else {
        for (int row = 0; row < h; ++row) {
            std::memcpy(dst.data() + (size_t)row * w, src + (size_t)row * stride, (size_t)w);
        }
    }
}

static void copy_plane_10_to_8(std::vector<uint8_t>& dst, const uint8_t* src, int stride, int w, int h) {
    dst.resize((size_t)w * (size_t)h);
    for (int row = 0; row < h; ++row) {
        const uint16_t* srow = reinterpret_cast<const uint16_t*>(src + (size_t)row * stride);
        uint8_t* drow = dst.data() + (size_t)row * w;
        for (int x = 0; x < w; ++x) {
            drow[x] = (uint8_t)(srow[x] >> 2);
        }
    }
}

static bool extract_yuv420(const AVFrame* f, int64_t fallback_pts, DecodedFrame& out) {
    int w = f->width;
    int h = f->height;
    if (w <= 0 || h <= 0) return false;
    int cw = (w + 1) / 2;
    int ch = (h + 1) / 2;
    out.pts_us = (f->pts != AV_NOPTS_VALUE) ? f->pts : fallback_pts;
    out.width = w;
    out.height = h;
    out.cw = cw;
    out.ch = ch;

    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        copy_plane_8(out.y, f->data[0], f->linesize[0], w, h);
        copy_plane_8(out.u, f->data[1], f->linesize[1], cw, ch);
        copy_plane_8(out.v, f->data[2], f->linesize[2], cw, ch);
        return true;
    }
    if (f->format == AV_PIX_FMT_YUV420P10LE) {
        copy_plane_10_to_8(out.y, f->data[0], f->linesize[0], w, h);
        copy_plane_10_to_8(out.u, f->data[1], f->linesize[1], cw, ch);
        copy_plane_10_to_8(out.v, f->data[2], f->linesize[2], cw, ch);
        return true;
    }
    if (f->format == AV_PIX_FMT_NV12) {
        copy_plane_8(out.y, f->data[0], f->linesize[0], w, h);
        out.u.resize((size_t)cw * (size_t)ch);
        out.v.resize((size_t)cw * (size_t)ch);
        for (int row = 0; row < ch; ++row) {
            const uint8_t* uv = f->data[1] + (size_t)row * f->linesize[1];
            uint8_t* du = out.u.data() + (size_t)row * cw;
            uint8_t* dv = out.v.data() + (size_t)row * cw;
            for (int x = 0; x < cw; ++x) {
                du[x] = uv[2 * x];
                dv[x] = uv[2 * x + 1];
            }
        }
        return true;
    }
    return false;
}

static void upload_alpha_plane(GLuint tex, int w, int h, const uint8_t* data) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, w, h, 0, GL_ALPHA, GL_UNSIGNED_BYTE, data);
}

extern "C" {

// Only the punch-out player (sb_punch_out.cpp) hands its stream to Matte.
void matte_cobalt_stream_event(int, int64_t, bool, bool, int64_t, const char*) {}
void matte_cobalt_stream_refused(uint32_t, const char*) {}

SbMediaSupportType SbMediaCanPlayMimeAndKeySystem(const char* mime, const char* key_system) {
    if (key_system && key_system[0] != '\0') return kSbMediaSupportTypeNotSupported;
    if (!mime) return kSbMediaSupportTypeNotSupported;
    if (std::strstr(mime, "video/webm") || std::strstr(mime, "video/mp4") ||
        std::strstr(mime, "audio/webm") || std::strstr(mime, "audio/mp4")) {
        if (std::strstr(mime, "vp9") || std::strstr(mime, "vp09") ||
            std::strstr(mime, "avc1") || std::strstr(mime, "av01") ||
            std::strstr(mime, "opus") || std::strstr(mime, "mp4a")) {
            return kSbMediaSupportTypeProbably;
        }
        return kSbMediaSupportTypeMaybe;
    }
    return kSbMediaSupportTypeNotSupported;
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
int SbMediaGetVideoBufferBudget(SbMediaVideoCodec, int, int, int) { return 30 * 1024 * 1024; }
bool SbMediaIsBufferPoolAllocateOnDemand() { return true; }

SbPlayer SbPlayerCreate(
    SbWindow /*window*/,
    const SbPlayerCreationParam* param,
    SbPlayerDeallocateSampleFunc deallocate_sample_func,
    SbPlayerDecoderStatusFunc decoder_status_func,
    SbPlayerStatusFunc player_status_func,
    SbPlayerErrorFunc error_func,
    void* context,
    SbDecodeTargetGraphicsContextProvider* /*provider*/
) {
    if (!param || SbDrmSystemIsValid(param->drm_system)) return kSbPlayerInvalid;
    auto* p = new SbPlayerPrivate();
    p->dealloc_cb = deallocate_sample_func;
    p->decoder_status_cb = decoder_status_func;
    p->player_status_cb = player_status_func;
    p->error_cb = error_func;
    p->context = context;
    p->has_video = (param->video_stream_info.codec != kSbMediaVideoCodecNone);
    p->has_audio = (param->audio_stream_info.codec != kSbMediaAudioCodecNone);

    if (p->has_video) {
        const AVCodec* dec = find_video_decoder(param->video_stream_info.codec);
        if (dec) {
            p->vctx = avcodec_alloc_context3(dec);
            p->vctx->thread_count = 2;
            if (avcodec_open2(p->vctx, dec, nullptr) < 0) {
                avcodec_free_context(&p->vctx);
            } else {
                p->frame = av_frame_alloc();
                p->pkt = av_packet_alloc();
            }
        }
        std::fprintf(stderr, "[sb-player] created video codec=%d decoder=%s (3-plane YUV420)\n",
                     (int)param->video_stream_info.codec,
                     p->vctx ? p->vctx->codec->name : "NONE");
    }

    if (p->player_status_cb) {
        p->player_status_cb(p, p->context, kSbPlayerStateInitialized, p->ticket);
        p->player_status_cb(p, p->context, kSbPlayerStatePrerolling, p->ticket);
    }
    if (p->decoder_status_cb) {
        if (p->has_video) {
            p->decoder_status_cb(p, p->context, kSbMediaTypeVideo, kSbPlayerDecoderStateNeedsData, p->ticket);
        }
        if (p->has_audio) {
            p->decoder_status_cb(p, p->context, kSbMediaTypeAudio, kSbPlayerDecoderStateNeedsData, p->ticket);
        }
    }
    return p;
}

void SbPlayerDestroy(SbPlayer player) {
    if (!SbPlayerIsValid(player)) return;
    {
        std::lock_guard<std::mutex> lk(player->mu);
        if (player->frame) av_frame_free(&player->frame);
        if (player->pkt) av_packet_free(&player->pkt);
        if (player->vctx) avcodec_free_context(&player->vctx);
    }
    delete player;
}

void SbPlayerSeek(SbPlayer player, int64_t seek_to_timestamp, int ticket) {
    if (!SbPlayerIsValid(player)) return;
    bool ask_v = false, ask_a = false;
    {
        std::lock_guard<std::mutex> lk(player->mu);
        player->ticket = ticket;
        player->clock_base_pts_us = seek_to_timestamp;
        player->clock_base_time = std::chrono::steady_clock::now();
        player->clock_running = false;
        player->presenting = false;
        player->video_eos = false;
        player->audio_eos = false;
        player->frames.clear();
        player->has_current = false;
        if (player->vctx) avcodec_flush_buffers(player->vctx);
        ask_v = player->has_video;
        ask_a = player->has_audio;
    }
    if (player->player_status_cb) {
        player->player_status_cb(player, player->context, kSbPlayerStatePrerolling, ticket);
    }
    if (player->decoder_status_cb) {
        if (ask_v) player->decoder_status_cb(player, player->context, kSbMediaTypeVideo, kSbPlayerDecoderStateNeedsData, ticket);
        if (ask_a) player->decoder_status_cb(player, player->context, kSbMediaTypeAudio, kSbPlayerDecoderStateNeedsData, ticket);
    }
}

void SbPlayerWriteSamples(
    SbPlayer player,
    SbMediaType sample_type,
    const SbPlayerSampleInfo* sample_infos,
    int number_of_sample_infos
) {
    if (!SbPlayerIsValid(player) || !sample_infos || number_of_sample_infos <= 0) return;

    bool become_presenting = false;
    bool need_more = false;
    int ticket = 0;

    {
        std::lock_guard<std::mutex> lk(player->mu);
        ticket = player->ticket;

        for (int i = 0; i < number_of_sample_infos; ++i) {
            const SbPlayerSampleInfo& s = sample_infos[i];
            if (!s.drm_info && sample_type == kSbMediaTypeVideo && player->vctx && s.buffer && s.buffer_size > 0) {
                av_packet_unref(player->pkt);
                if (av_new_packet(player->pkt, s.buffer_size) == 0) {
                    std::memcpy(player->pkt->data, s.buffer, s.buffer_size);
                    player->pkt->pts = s.timestamp;
                    player->pkt->dts = s.timestamp;
                    if (avcodec_send_packet(player->vctx, player->pkt) == 0) {
                        while (avcodec_receive_frame(player->vctx, player->frame) == 0) {
                            DecodedFrame df;
                            if (extract_yuv420(player->frame, s.timestamp, df)) {
                                player->frame_width = df.width;
                                player->frame_height = df.height;
                                player->total_frames++;
                                player->frames.push_back(std::move(df));
                                while (player->frames.size() > 3) {
                                    player->frames.pop_front();
                                }
                            }
                        }
                    }
                }
            }
            if (player->dealloc_cb && s.buffer) {
                player->dealloc_cb(player, player->context, s.buffer);
            }
        }

        if (!player->presenting && (!player->has_video || !player->frames.empty())) {
            player->presenting = true;
            player->clock_running = true;
            player->clock_base_time = std::chrono::steady_clock::now();
            if (!player->frames.empty()) {
                player->clock_base_pts_us = player->frames.front().pts_us;
            }
            become_presenting = true;
        }

        if (sample_type == kSbMediaTypeVideo) {
            need_more = !player->video_eos && player->frames.size() < 2;
            player->video_needs_data_pending = !need_more;
        } else {
            need_more = !player->audio_eos;
        }
    }

    if (become_presenting && player->player_status_cb) {
        player->player_status_cb(player, player->context, kSbPlayerStatePresenting, ticket);
    }
    if (need_more && player->decoder_status_cb) {
        player->decoder_status_cb(player, player->context, sample_type, kSbPlayerDecoderStateNeedsData, ticket);
    }
}

void SbPlayerWriteEndOfStream(SbPlayer player, SbMediaType stream_type) {
    if (!SbPlayerIsValid(player)) return;
    bool all_eos = false;
    int ticket = 0;
    {
        std::lock_guard<std::mutex> lk(player->mu);
        ticket = player->ticket;
        if (stream_type == kSbMediaTypeVideo) player->video_eos = true;
        if (stream_type == kSbMediaTypeAudio) player->audio_eos = true;
        all_eos = (!player->has_video || player->video_eos) && (!player->has_audio || player->audio_eos);
    }
    if (all_eos && player->player_status_cb) {
        player->player_status_cb(player, player->context, kSbPlayerStateEndOfStream, ticket);
    }
}

void SbPlayerGetInfo(SbPlayer player, SbPlayerInfo* out_player_info) {
    if (!out_player_info) return;
    std::memset(out_player_info, 0, sizeof(*out_player_info));
    if (!SbPlayerIsValid(player)) return;
    std::lock_guard<std::mutex> lk(player->mu);
    out_player_info->current_media_timestamp = current_pts_locked(player);
    out_player_info->duration = SB_PLAYER_NO_DURATION;
    out_player_info->frame_width = player->frame_width;
    out_player_info->frame_height = player->frame_height;
    out_player_info->is_paused = (player->playback_rate == 0.0);
    out_player_info->volume = player->volume;
    out_player_info->total_video_frames = player->total_frames;
    out_player_info->dropped_video_frames = 0;
}

bool SbPlayerSetPlaybackRate(SbPlayer player, double playback_rate) {
    if (!SbPlayerIsValid(player)) return false;
    std::lock_guard<std::mutex> lk(player->mu);
    player->clock_base_pts_us = current_pts_locked(player);
    player->clock_base_time = std::chrono::steady_clock::now();
    player->playback_rate = playback_rate;
    player->clock_running = (playback_rate > 0.0) && player->presenting;
    return true;
}

void SbPlayerSetVolume(SbPlayer player, double volume) {
    if (!SbPlayerIsValid(player)) return;
    std::lock_guard<std::mutex> lk(player->mu);
    player->volume = volume;
}

void SbPlayerSetBounds(SbPlayer, int, int, int, int, int) {}
bool SbPlayerGetAudioConfiguration(SbPlayer, int idx, SbMediaAudioConfiguration* out) {
    return SbMediaGetAudioConfiguration(idx, out);
}
int SbPlayerGetMaximumNumberOfSamplesPerWrite(SbPlayer, SbMediaType) { return 1; }
SbPlayerOutputMode SbPlayerGetPreferredOutputMode(const SbPlayerCreationParam*) {
    return kSbPlayerOutputModeDecodeToTexture;
}

SbDecodeTarget SbPlayerGetCurrentFrame(SbPlayer player) {
    if (!SbPlayerIsValid(player)) return kSbDecodeTargetInvalid;
    DecodedFrame frame_copy;
    bool have = false;
    bool ask_more = false;
    int ticket = 0;

    {
        std::lock_guard<std::mutex> lk(player->mu);
        ticket = player->ticket;
        int64_t now_pts = current_pts_locked(player);
        bool paused = (player->playback_rate <= 0.0);
        if (paused) {
            if (!player->has_current && !player->frames.empty()) {
                player->current = player->frames.front();
                player->has_current = true;
            }
        } else {
            while (!player->frames.empty() && player->frames.front().pts_us <= now_pts) {
                player->current = std::move(player->frames.front());
                player->has_current = true;
                player->frames.pop_front();
            }
            if (!player->has_current && !player->frames.empty()) {
                player->current = std::move(player->frames.front());
                player->has_current = true;
                player->frames.pop_front();
            }
        }
        if (player->has_current) {
            frame_copy = player->current;
            have = true;
        }
        if (!paused && player->video_needs_data_pending && !player->video_eos && player->frames.size() < 2) {
            player->video_needs_data_pending = false;
            ask_more = true;
        }
    }

    if (ask_more && player->decoder_status_cb) {
        player->decoder_status_cb(player, player->context, kSbMediaTypeVideo, kSbPlayerDecoderStateNeedsData, ticket);
    }

    if (!have || frame_copy.width <= 0 || frame_copy.height <= 0) {
        return kSbDecodeTargetInvalid;
    }

    // Upload Y, U, V planes directly as GL_ALPHA textures (Cobalt's GPU shader
    // performs the YUV -> RGB conversion on the GPU, zero CPU sws_scale).
    auto* dt = new SbDecodeTargetPrivate();
    glGenTextures(3, dt->tex);
    upload_alpha_plane(dt->tex[0], frame_copy.width, frame_copy.height, frame_copy.y.data());
    upload_alpha_plane(dt->tex[1], frame_copy.cw, frame_copy.ch, frame_copy.u.data());
    upload_alpha_plane(dt->tex[2], frame_copy.cw, frame_copy.ch, frame_copy.v.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    dt->width = frame_copy.width;
    dt->height = frame_copy.height;
    dt->cw = frame_copy.cw;
    dt->ch = frame_copy.ch;
    return dt;
}

bool SbDecodeTargetGetInfo(SbDecodeTarget target, SbDecodeTargetInfo* out_info) {
    if (!SbDecodeTargetIsValid(target) || !out_info) return false;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->format = kSbDecodeTargetFormat3PlaneYUVI420;
    out_info->is_opaque = true;
    out_info->width = target->width;
    out_info->height = target->height;

    const int pw[3] = {target->width, target->cw, target->cw};
    const int ph[3] = {target->height, target->ch, target->ch};
    for (int i = 0; i < 3; ++i) {
        out_info->planes[i].texture = target->tex[i];
        out_info->planes[i].gl_texture_target = GL_TEXTURE_2D;
        out_info->planes[i].gl_texture_format = GL_ALPHA;
        out_info->planes[i].width = pw[i];
        out_info->planes[i].height = ph[i];
        out_info->planes[i].content_region.left = 0.0f;
        out_info->planes[i].content_region.top = 0.0f;
        out_info->planes[i].content_region.right = (float)pw[i];
        out_info->planes[i].content_region.bottom = (float)ph[i];
    }
    return true;
}

void SbDecodeTargetRelease(SbDecodeTarget target) {
    if (!SbDecodeTargetIsValid(target)) return;
    glDeleteTextures(3, target->tex);
    delete target;
}

}  // extern "C"
