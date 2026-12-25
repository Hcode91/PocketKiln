// PocketKiln - libkilnmovie.so: Bink movies, and the .avi films of 1990s PC games (Indeo, Cinepak...), decoded with FFmpeg's decoders (LGPL-2.1, built from FFmpeg's source by
// tools/android/build_movie.sh as a library of its own), for players that show a game's full-screen movies themselves
// rather than run the game's own decoder. One call gives the next picture (RGBA) and the sound that goes with it
// (48 kHz stereo).
// SPDX-License-Identifier: MIT
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TRACKS 8

typedef struct KilnMovie {
    AVFormatContext* fmt;
    AVCodecContext* video;
    int video_stream;
    AVCodecContext* audio[MAX_TRACKS];
    int audio_stream[MAX_TRACKS];
    int tracks;
    AVFrame* frame;
    AVPacket* pkt;
    float* snd;        // sound decoded and not yet given, a lane for each track's channels (mono or stereo, interleaved)
    int snd_n[MAX_TRACKS], snd_cap;
    int ended;
} KilnMovie;

void kiln_movie_close(KilnMovie* m) {
    if (!m) return;
    if (m->video) avcodec_free_context(&m->video);
    for (int i = 0; i < m->tracks; ++i) avcodec_free_context(&m->audio[i]);
    if (m->fmt) avformat_close_input(&m->fmt);
    av_frame_free(&m->frame);
    av_packet_free(&m->pkt);
    free(m->snd);
    free(m);
}

static AVCodecContext* open_stream(AVStream* st) {
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return NULL;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    if (!c) return NULL;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0 || avcodec_open2(c, codec, NULL) < 0) { avcodec_free_context(&c); return NULL; }
    return c;
}

// the picture formats to_rgba reads: 8-bit planes of Y, U and V at any size, or packed RGB
static int readable(enum AVPixelFormat p) {
    if (p == AV_PIX_FMT_PAL8 || p == AV_PIX_FMT_RGB24 || p == AV_PIX_FMT_BGR24 || p == AV_PIX_FMT_RGB555LE) return 1;
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(p);
    return d && d->nb_components == 3 && (d->flags & AV_PIX_FMT_FLAG_PLANAR) && !(d->flags & AV_PIX_FMT_FLAG_RGB) && d->comp[0].depth == 8;
}

// Opens a movie. NULL when it isn't one this can play. [fps_num]/[fps_den] pictures a second.
KilnMovie* kiln_movie_open(const char* path, int* width, int* height, int* fps_num, int* fps_den) {
    KilnMovie* m = (KilnMovie*)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->video_stream = -1;
    if (avformat_open_input(&m->fmt, path, NULL, NULL) < 0 || avformat_find_stream_info(m->fmt, NULL) < 0) { kiln_movie_close(m); return NULL; }
    for (unsigned i = 0; i < m->fmt->nb_streams; ++i) {
        AVStream* st = m->fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && m->video_stream < 0) {
            m->video = open_stream(st);
            if (m->video) m->video_stream = (int)i;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && m->tracks < MAX_TRACKS) {
            AVCodecContext* c = open_stream(st);
            if (c) { m->audio[m->tracks] = c; m->audio_stream[m->tracks++] = (int)i; }
        }
    }
    m->frame = av_frame_alloc();
    m->pkt = av_packet_alloc();
    m->snd_cap = 48000 * 2;   // (two seconds a lane, in samples)
    m->snd = (float*)calloc((size_t)m->snd_cap * 2 * MAX_TRACKS, sizeof(float));
    if (m->video_stream < 0 || !m->frame || !m->pkt || !m->snd || !readable(m->video->pix_fmt)) { kiln_movie_close(m); return NULL; }
    AVRational r = m->fmt->streams[m->video_stream]->avg_frame_rate;
    if (r.num <= 0 || r.den <= 0) r = (AVRational){30, 1};
    *width = m->video->width; *height = m->video->height; *fps_num = r.num; *fps_den = r.den;
    return m;
}

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

// video-range BT.601 YUV (4:2:0, or 4:1:0 from Indeo and so on) to RGBA
static void to_rgba(const AVFrame* f, uint8_t* out, int w, int h) {
    int sx = 1, sy = 1;
    if (f->format == AV_PIX_FMT_PAL8 || f->format == AV_PIX_FMT_RGB24 || f->format == AV_PIX_FMT_BGR24 || f->format == AV_PIX_FMT_RGB555LE) {
        for (int y = 0; y < h; ++y) {
            const uint8_t* p = f->data[0] + (ptrdiff_t)y * f->linesize[0];
            uint8_t* o = out + (size_t)y * w * 4;
            for (int x = 0; x < w; ++x, o += 4) {
                if (f->format == AV_PIX_FMT_PAL8) { uint32_t v = ((const uint32_t*)f->data[1])[p[x]]; o[0] = v >> 16; o[1] = v >> 8; o[2] = v; }
                else if (f->format == AV_PIX_FMT_RGB555LE) { int v = p[2 * x] | p[2 * x + 1] << 8; o[0] = ((v >> 10) & 31) * 255 / 31; o[1] = ((v >> 5) & 31) * 255 / 31; o[2] = (v & 31) * 255 / 31; }
                else { int b = f->format == AV_PIX_FMT_BGR24; o[0] = p[3 * x + (b ? 2 : 0)]; o[1] = p[3 * x + 1]; o[2] = p[3 * x + (b ? 0 : 2)]; }
                o[3] = 255;
            }
        }
        return;
    }
    av_pix_fmt_get_chroma_sub_sample(f->format, &sx, &sy);
    for (int y = 0; y < h; ++y) {
        const uint8_t* py = f->data[0] + (ptrdiff_t)y * f->linesize[0];
        const uint8_t* pu = f->data[1] + (ptrdiff_t)(y >> sy) * f->linesize[1];
        const uint8_t* pv = f->data[2] + (ptrdiff_t)(y >> sy) * f->linesize[2];
        uint8_t* o = out + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            int c = (py[x] - 16) * 298 + 128, d = pu[x >> sx] - 128, e = pv[x >> sx] - 128;
            o[0] = clamp8((c + 409 * e) >> 8);
            o[1] = clamp8((c - 100 * d - 208 * e) >> 8);
            o[2] = clamp8((c + 516 * d) >> 8);
            o[3] = 255;
            o += 4;
        }
    }
}

static void keep_sound(KilnMovie* m, int t, const AVFrame* f) {
    int ch = f->ch_layout.nb_channels >= 2 ? 2 : 1;
    float* lane = m->snd + (size_t)t * m->snd_cap * 2;
    for (int i = 0; i < f->nb_samples && m->snd_n[t] < m->snd_cap; ++i) {
        float l, r;
        if (f->format == AV_SAMPLE_FMT_FLTP) { l = ((float*)f->extended_data[0])[i]; r = ch == 2 ? ((float*)f->extended_data[1])[i] : l; }
        else if (f->format == AV_SAMPLE_FMT_FLT) { l = ((float*)f->data[0])[i * f->ch_layout.nb_channels]; r = ch == 2 ? ((float*)f->data[0])[i * f->ch_layout.nb_channels + 1] : l; }
        else if (f->format == AV_SAMPLE_FMT_S16) { const int16_t* s = (int16_t*)f->data[0] + i * f->ch_layout.nb_channels; l = s[0] / 32768.f; r = ch == 2 ? s[1] / 32768.f : l; }
        else if (f->format == AV_SAMPLE_FMT_S16P) { l = ((int16_t*)f->extended_data[0])[i] / 32768.f; r = ch == 2 ? ((int16_t*)f->extended_data[1])[i] / 32768.f : l; }
        else if (f->format == AV_SAMPLE_FMT_U8) { const uint8_t* s = f->data[0] + i * f->ch_layout.nb_channels; l = (s[0] - 128) / 128.f; r = ch == 2 ? (s[1] - 128) / 128.f : l; }
        else { l = r = 0; }
        lane[2 * m->snd_n[t]] = l;
        lane[2 * m->snd_n[t] + 1] = r;
        m->snd_n[t]++;
    }
}

// The next picture into [rgba] (width * height * 4 bytes), and the sound decoded since the last one into [sound]
// (interleaved stereo, at most [sound_cap] frames; the count goes to [sound_frames]; the movie's own rate, which is
// given by kiln_movie_rate). Six one-channel tracks are taken as 5.1 (left, right, centre, bass, back left, back
// right) and mixed down; otherwise the first track plays. 1 for a picture, 0 at the end.
int kiln_movie_next(KilnMovie* m, uint8_t* rgba, float* sound, int sound_cap, int* sound_frames) {
    *sound_frames = 0;
    int got = 0;
    while (!got && !m->ended) {
        int r = av_read_frame(m->fmt, m->pkt);
        if (r < 0) { m->ended = 1; break; }
        if (m->pkt->stream_index == m->video_stream) {
            if (avcodec_send_packet(m->video, m->pkt) >= 0 && avcodec_receive_frame(m->video, m->frame) >= 0) {
                to_rgba(m->frame, rgba, m->video->width, m->video->height);
                got = 1;
            }
        } else {
            for (int t = 0; t < m->tracks; ++t) {
                if (m->pkt->stream_index != m->audio_stream[t]) continue;
                if (avcodec_send_packet(m->audio[t], m->pkt) < 0) break;
                while (avcodec_receive_frame(m->audio[t], m->frame) >= 0) keep_sound(m, t, m->frame);
            }
        }
        av_packet_unref(m->pkt);
    }
    if (m->tracks) {
        int surround = m->tracks == 6;
        for (int t = 0; t < 6 && surround; ++t) if (m->audio[t]->ch_layout.nb_channels != 1) surround = 0;
        int n = m->snd_n[0];
        for (int t = 1; t < (surround ? 6 : 1); ++t) if (m->snd_n[t] < n) n = m->snd_n[t];
        if (n > sound_cap) n = sound_cap;
        #define LANE(t) (m->snd + (size_t)(t) * m->snd_cap * 2)
        for (int i = 0; i < n; ++i) {
            if (surround) {
                float c = LANE(2)[2 * i] * 0.7071f, b = LANE(3)[2 * i] * 0.5f;
                sound[2 * i] = LANE(0)[2 * i] + c + b + LANE(4)[2 * i] * 0.7071f;
                sound[2 * i + 1] = LANE(1)[2 * i] + c + b + LANE(5)[2 * i] * 0.7071f;
            } else {
                sound[2 * i] = LANE(0)[2 * i];
                sound[2 * i + 1] = LANE(0)[2 * i + 1];
            }
        }
        for (int t = 0; t < m->tracks; ++t) {   // what was given (or is never used) goes
            int used = t < (surround ? 6 : 1) ? n : m->snd_n[t];
            memmove(LANE(t), LANE(t) + 2 * used, (size_t)(m->snd_n[t] - used) * 2 * sizeof(float));
            m->snd_n[t] -= used;
        }
        #undef LANE
        *sound_frames = n;
    }
    return got;
}

// the sound's sample rate (0 with no sound)
int kiln_movie_rate(KilnMovie* m) { return m->tracks ? m->audio[0]->sample_rate : 0; }
