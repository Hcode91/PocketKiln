// XMA2, the Xbox 360's sound compression, with FFmpeg's decoder (in libkilnmovie.so beside the movies': LGPL-2.1).
// SPDX-License-Identifier: LGPL-2.1-or-later
#include <libavcodec/avcodec.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Decodes one sound (one or two channels, in packets of 2048 bytes) to 16-bit samples. Returns how many frames were
// written to out (at most max), or -1.
__attribute__((visibility("default")))
int kiln_xma_decode(const uint8_t* data, int size, int channels, int rate, int16_t* out, int max) {
    enum { PACKET = 2048 };
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_XMA2);
    if (!codec || channels < 1 || channels > 2 || rate <= 0 || size < PACKET) return -1;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    AVPacket* p = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    int at = 0, ok = c && p && f;
    if (ok) {
        c->sample_rate = rate;
        c->pkt_timebase = (AVRational){1, rate};
        c->block_align = PACKET;
        c->bits_per_coded_sample = 16;
        av_channel_layout_default(&c->ch_layout, channels);
        // XMA2WAVEFORMATEX, after its WAVEFORMATEX: one stream, its speakers; the decoder uses no more of it
        c->extradata = av_mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE);
        ok = c->extradata != NULL;
        if (ok) { c->extradata_size = 34; c->extradata[0] = 1; c->extradata[2] = channels == 2 ? 3 : 4; }
        ok = ok && avcodec_open2(c, codec, NULL) >= 0;
    }
    for (int pos = 0; ok && at < max; pos += PACKET) {
        const int more = pos + PACKET <= size;
        if (more) {
            if (av_new_packet(p, PACKET) < 0) break;
            memcpy(p->data, data + pos, PACKET);
        }
        const int sent = avcodec_send_packet(c, more ? p : NULL);
        av_packet_unref(p);
        if (sent < 0 && !more) break;
        while (at < max && avcodec_receive_frame(c, f) >= 0) {
            for (int i = 0; i < f->nb_samples && at < max; ++i, ++at)
                for (int k = 0; k < channels; ++k) {
                    float v = ((const float*)f->extended_data[k])[i] * 32768.f;
                    out[at * channels + k] = (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
                }
            av_frame_unref(f);
        }
        if (!more) break;
    }
    av_frame_free(&f);
    av_packet_free(&p);
    avcodec_free_context(&c);
    return ok ? at : -1;
}
