/* AudioToolbox: audio sessions, audio queues and system sounds report success so a game carries on,
 * but nothing is played through them yet. Audio files can't be opened yet, which games treat as a
 * missing sound. The RemoteIO audio unit does play: the game's render callback is called from a thread
 * of ours and what it writes goes out through OpenAL (al.c), which is the other way games make sound. */
#include "rt.h"
#define IMP(n) void IMP_##n(CPU *c)

/* AudioSessionGetProperty(id, &size, out): zeros, except the hardware format properties */
IMP(_AudioSessionInitialize) { RET(c, 0); }
IMP(_AudioSessionSetActive) { RET(c, 0); }
IMP(_AudioSessionSetProperty) { RET(c, 0); }
IMP(_AudioSessionAddPropertyListener) { RET(c, 0); }
IMP(_AudioSessionGetProperty) {
    uint32_t id = ARG(c, 0), sizep = ARG(c, 1), out = ARG(c, 2);
    uint32_t n = sizep ? LD32(sizep) : 0;
    if (out) for (uint32_t k = 0; k < n; k++) ST8(out + k, 0);
    if (id == 0x63687372 && out && n >= 8) {      /* 'chsr': current hardware sample rate (Float64) */
        double r = 44100; uint64_t v; memcpy(&v, &r, 8); ST32(out, (uint32_t)v); ST32(out + 4, (uint32_t)(v >> 32));
    } else if ((id == 0x63686264 || id == 0x696f6264) && out && n >= 4) { /* 'chbd'/'iobd': IO buffer duration (Float32, matches 512-frame unit callback) */
        float d = 512.0f / 44100.0f; uint32_t v; memcpy(&v, &d, 4); ST32(out, v);
    } else if (id == 0x63686e63 && out && n >= 4) { /* 'chnc': current hardware output channels (UInt32) */
        ST32(out, 2);
    } else if (id == 0x63686f76 && out && n >= 4) { /* 'chov': current hardware output volume (Float32) */
        float vol = 1.0f; uint32_t v; memcpy(&v, &vol, 4); ST32(out, v);
    }
    RET(c, 0);
}

/* ------------------------------------------------------------------ audio queues (output)
 * A queue has its stream format, its callback and the buffers enqueued on it. Started, a thread of ours takes
 * the buffers in order, turns them into 16-bit PCM (linear PCM as it is; AAC through the phone's decoder,
 * platform_aac_*), plays them through an OpenAL source of its own (al_out_*), and hands each buffer back with
 * the callback, as iOS does, so the game refills it. A buffer is AudioQueueBuffer
 * {capacity, data, byteSize, userData, packetDescCapacity, packetDescs, packetDescCount}. */
#include <string.h>
#include <time.h>
void *al_out_new(void);
void al_out_queue(void *o, const int16_t *pcm, int frames, int channels, int rate, float gain);
void al_out_stop(void *o, int flush);
void al_out_free(void *o);
void *platform_aac_open(const uint8_t *asc, int len, int rate, int channels);
int platform_aac_decode(void *d, const uint8_t *pkt, int len, int16_t *out, int max_samples, int *rate, int *channels);
void platform_aac_close(void *d);
void *alac_open(const uint8_t *cookie, int len, int *rate, int *channels);
int alac_decode(void *a, const uint8_t *pkt, int len, int16_t *out, int max_samples);
void alac_close(void *a);

typedef struct { uint32_t buf; uint32_t ndesc; uint8_t *desc; } QBuf;
typedef struct AQ {
    uint32_t handle;
    double rate; uint32_t fmt, flags, bpp, fpp, bpf, ch, bits;
    uint32_t cb, user;
    QBuf q[64]; int qn;
    pthread_mutex_t mu;
    volatile int running, quit, flush;
    float gain;
    pthread_t thread;
    uint8_t cookie[256]; int cookie_len;
} AQ;
static AQ *queues[32];
static AQ *aq_of(uint32_t h) { for (int i = 0; i < 32; i++) if (queues[i] && queues[i]->handle == h) return queues[i]; return NULL; }
static uint8_t g_last_asc[64]; static int g_last_asc_len;   /* the last AAC stream parsed (AudioFileStream): its config */
static uint8_t g_last_alac[64]; static int g_last_alac_len;  /* the last Apple Lossless file parsed: its cookie */

/* the AudioSpecificConfig inside an esds magic cookie (or the cookie itself when it's just that) */
static int asc_from_cookie(const uint8_t *p, int n, uint8_t *out) {
    for (int i = 0; i + 2 < n; i++)
        if (p[i] == 0x05) {   /* DecoderSpecificInfo tag, then its length (1-4 bytes of 7 bits) */
            int k = i + 1, len = 0;
            for (int j = 0; j < 4 && k < n; j++) { uint8_t b = p[k++]; len = (len << 7) | (b & 0x7f); if (!(b & 0x80)) break; }
            if (len >= 2 && len <= 64 && k + len <= n) { memcpy(out, p + k, (size_t)len); return len; }
        }
    if (n >= 2 && n <= 8) { memcpy(out, p, (size_t)n); return n; }
    return 0;
}
static void *aq_thread(void *arg) {
    AQ *q = arg;
    CPU *c = cpu_new();
    current_cpu = c;
    void *out = al_out_new();
    void *dec = NULL;
    int dec_failed = 0;
    int16_t *pcm = malloc(sizeof(int16_t) * 2 * 32768);
    while (!q->quit) {
        pthread_mutex_lock(&q->mu);
        if (q->flush) { if (out) al_out_stop(out, 1); q->flush = 0; }
        if (!q->running || !q->qn) { pthread_mutex_unlock(&q->mu); struct timespec t = {0, 4000000}; nanosleep(&t, NULL); continue; }
        QBuf b = q->q[0];
        memmove(q->q, q->q + 1, sizeof(QBuf) * (size_t)(q->qn - 1));
        q->qn--;
        pthread_mutex_unlock(&q->mu);
        uint32_t data = LD32(b.buf + 4), size = LD32(b.buf + 8);
        int frames = 0, och = (int)(q->ch ? q->ch : 2), orate = (int)q->rate;
        if (q->fmt == 0x6c70636d) {   /* 'lpcm' */
            uint32_t bpf = q->bpf ? q->bpf : 2 * q->ch;
            uint32_t n = bpf ? size / bpf : 0;
            if (n > 32768 / 2) n = 32768 / 2;
            for (uint32_t f = 0; f < n; f++)
                for (uint32_t k = 0; k < q->ch && k < 2; k++) {
                    const uint8_t *s8 = (const uint8_t *)PTR(data) + f * bpf + k * (q->bits / 8);
                    int16_t v = q->bits == 8 ? (int16_t)(((int)s8[0] - 128) << 8) : (int16_t)(s8[0] | (s8[1] << 8));
                    if (q->flags & 2) v = (int16_t)((s8[0] << 8) | s8[1]);   /* big-endian */
                    pcm[f * (q->ch > 1 ? 2 : 1) + k] = v;
                }
            frames = (int)n; och = q->ch > 1 ? 2 : 1;
        } else if (q->fmt == 0x616c6163) {   /* 'alac': Apple Lossless (Asphalt 4's music) */
            if (!dec && !dec_failed) {
                const uint8_t *ck = q->cookie_len ? q->cookie : g_last_alac; int cl = q->cookie_len ? q->cookie_len : g_last_alac_len;
                dec = cl ? alac_open(ck, cl, NULL, NULL) : NULL;
                if (!dec) { dec_failed = 1; rt_log("[audio] Apple Lossless queue without a usable cookie: silence"); }
            }
            int total = 0;
            for (uint32_t i = 0; i < b.ndesc; i++) {
                const uint8_t *e = b.desc + 16 * i;
                uint32_t off = (uint32_t)(e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24);
                uint32_t len = (uint32_t)(e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24);
                if (off + len > size) break;
                if (dec) total += alac_decode(dec, (const uint8_t *)PTR(data) + off, (int)len, pcm + total, 2 * 32768 - total);
            }
            och = (int)(q->ch ? q->ch : 2); if (och > 2) och = 2;
            frames = total / och;
        } else if (q->fmt == 0x61616320) {   /* 'aac ' */
            if (!dec && !dec_failed) {
                uint8_t asc[64]; int al = q->cookie_len ? asc_from_cookie(q->cookie, q->cookie_len, asc) : 0;
                if (!al && g_last_asc_len) { memcpy(asc, g_last_asc, (size_t)g_last_asc_len); al = g_last_asc_len; }
                if (!al) {   /* AAC-LC at the queue's rate and channels */
                    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};
                    int ri = 4; for (int i = 0; i < 12; i++) if (rates[i] == (int)q->rate) ri = i;
                    asc[0] = (uint8_t)((2 << 3) | (ri >> 1)); asc[1] = (uint8_t)(((ri & 1) << 7) | ((q->ch ? q->ch : 2) << 3)); al = 2;
                }
                dec = platform_aac_open(asc, al, (int)q->rate, (int)(q->ch ? q->ch : 2));
                if (!dec) { dec_failed = 1; rt_log("[audio] no AAC decoder here: the queue plays silence"); }
            }
            uint32_t nd = b.ndesc;
            const uint8_t *dsc = b.desc;
            int total = 0;
            for (uint32_t i = 0; i < nd; i++) {
                uint32_t off = (uint32_t)(dsc[16 * i] | dsc[16 * i + 1] << 8 | dsc[16 * i + 2] << 16 | (uint32_t)dsc[16 * i + 3] << 24);
                uint32_t len = (uint32_t)(dsc[16 * i + 12] | dsc[16 * i + 13] << 8 | dsc[16 * i + 14] << 16 | (uint32_t)dsc[16 * i + 15] << 24);
                if (off + len > size) break;
                if (dec) {
                    int r = 0, chn = 0;
                    int got = platform_aac_decode(dec, (const uint8_t *)PTR(data) + off, (int)len, pcm + total, 2 * 32768 - total, &r, &chn);
                    if (got > 0) { total += got; if (r) orate = r; if (chn) och = chn; }
                } else total += 1024 * 2;
            }
            if (!dec) { memset(pcm, 0, sizeof(int16_t) * (size_t)total); och = 2; }
            frames = total / (och > 0 ? och : 2);
        }
        if (out && frames > 0) al_out_queue(out, pcm, frames, och, orate > 0 ? orate : 44100, q->gain);
        else if (frames > 0) { struct timespec t = {0, (long)(frames * 1e9 / (orate > 0 ? orate : 44100))}; nanosleep(&t, NULL); }
        free(b.desc);
        if (q->cb && !q->quit) call_guest4(c, q->cb, q->user, q->handle, b.buf, 0);   /* the buffer is free again */
    }
    if (dec) { if (q->fmt == 0x616c6163) alac_close(dec); else platform_aac_close(dec); }
    if (out) al_out_free(out);
    free(pcm);
    return NULL;
}
static void read_asbd(uint32_t a, double *rate, uint32_t w[8]) {
    uint64_t r = LD32(a) | (uint64_t)LD32(a + 4) << 32; memcpy(rate, &r, 8);
    for (int i = 0; i < 8; i++) w[i] = LD32(a + 8 + 4 * i);
}
IMP(_AudioQueueNewOutput) {   /* (format, callback, userData, runLoop, runLoopMode, flags, outAQ) */
    AQ *q = calloc(1, sizeof *q);
    uint32_t w[8]; read_asbd(ARG(c, 0), &q->rate, w);
    q->fmt = w[0]; q->flags = w[1]; q->bpp = w[2]; q->fpp = w[3]; q->bpf = w[4]; q->ch = w[5]; q->bits = w[6] ? w[6] : 16;
    q->cb = ARG(c, 1); q->user = ARG(c, 2); q->gain = 1;
    q->handle = gmalloc(16);
    pthread_mutex_init(&q->mu, NULL);
    int slot = -1;
    for (int i = 0; i < 32; i++) if (!queues[i]) { slot = i; break; }
    if (slot < 0) { free(q); RET(c, 0xfffffffeu); return; }
    queues[slot] = q;
    pthread_create(&q->thread, NULL, aq_thread, q);
    ST32(ARG(c, 6), q->handle);
    rt_log("[audio] queue %08x: '%c%c%c%c', %.0f Hz, %u channel(s)", q->handle, (q->fmt >> 24) & 255, (q->fmt >> 16) & 255, (q->fmt >> 8) & 255, q->fmt & 255, q->rate, q->ch);
    RET(c, 0);
}
IMP(_AudioQueueAllocateBuffer) {
    uint32_t size = ARG(c, 1), b = gmalloc(32);
    for (int k = 0; k < 8; k++) ST32(b + 4 * k, 0);
    ST32(b, size); ST32(b + 4, gmalloc(size ? size : 4));
    ST32(ARG(c, 2), b);
    RET(c, 0);
}
IMP(_AudioQueueAllocateBufferWithPacketDescriptions) {
    uint32_t size = ARG(c, 1), n = ARG(c, 2), b = gmalloc(32);
    for (int k = 0; k < 8; k++) ST32(b + 4 * k, 0);
    ST32(b, size); ST32(b + 4, gmalloc(size ? size : 4));
    ST32(b + 16, n); ST32(b + 20, n ? gcalloc(n, 16) : 0);
    ST32(ARG(c, 3), b);
    RET(c, 0);
}
IMP(_AudioQueueFreeBuffer) { RET(c, 0); }
IMP(_AudioQueueEnqueueBuffer) {   /* (aq, buffer, numPacketDescs, packetDescs) */
    AQ *q = aq_of(ARG(c, 0));
    uint32_t b = ARG(c, 1), nd = ARG(c, 2), d = ARG(c, 3);
    if (!q || !b) { RET(c, 0xffffd0b0u); return; }
    if (!nd || !d) { nd = LD32(b + 24); d = LD32(b + 20); }
    QBuf e = {b, nd, NULL};
    if (nd && d) { e.desc = malloc(16 * nd); memcpy(e.desc, PTR(d), 16 * nd); }
    pthread_mutex_lock(&q->mu);
    if (q->qn < 64) q->q[q->qn++] = e; else free(e.desc);
    pthread_mutex_unlock(&q->mu);
    RET(c, 0);
}
IMP(_AudioQueuePrime) { if (ARG(c, 2)) ST32(ARG(c, 2), ARG(c, 1)); RET(c, 0); }
IMP(_AudioQueueStart) { AQ *q = aq_of(ARG(c, 0)); if (q) q->running = 1; RET(c, 0); }
IMP(_AudioQueueStop) {   /* (aq, immediate): the buffers come back unplayed, or after playing out */
    AQ *q = aq_of(ARG(c, 0));
    if (q) {
        pthread_mutex_lock(&q->mu);
        if (ARG(c, 1)) { for (int i = 0; i < q->qn; i++) free(q->q[i].desc); q->qn = 0; q->flush = 1; }
        q->running = 0;
        pthread_mutex_unlock(&q->mu);
    }
    RET(c, 0);
}
IMP(_AudioQueuePause) { AQ *q = aq_of(ARG(c, 0)); if (q) q->running = 0; RET(c, 0); }
IMP(_AudioQueueFlush) { RET(c, 0); }
IMP(_AudioQueueReset) {
    AQ *q = aq_of(ARG(c, 0));
    if (q) { pthread_mutex_lock(&q->mu); for (int i = 0; i < q->qn; i++) free(q->q[i].desc); q->qn = 0; q->flush = 1; pthread_mutex_unlock(&q->mu); }
    RET(c, 0);
}
IMP(_AudioQueueDispose) {
    AQ *q = aq_of(ARG(c, 0));
    if (q) {
        q->quit = 1; q->running = 0;
        pthread_join(q->thread, NULL);
        for (int i = 0; i < 32; i++) if (queues[i] == q) queues[i] = NULL;
        for (int i = 0; i < q->qn; i++) free(q->q[i].desc);
        free(q);
    }
    RET(c, 0);
}
IMP(_AudioQueueSetParameter) { AQ *q = aq_of(ARG(c, 0)); if (q && ARG(c, 1) == 1) q->gain = ARGF(c, 2); RET(c, 0); }
IMP(_AudioQueueGetParameter) { AQ *q = aq_of(ARG(c, 0)); float v = q && ARG(c, 1) == 1 ? q->gain : 1; uint32_t u; memcpy(&u, &v, 4); if (ARG(c, 2)) ST32(ARG(c, 2), u); RET(c, 0); }
IMP(_AudioQueueSetProperty) {   /* (aq, id, data, size): 'aqmc' the magic cookie */
    AQ *q = aq_of(ARG(c, 0));
    if (q && ARG(c, 1) == 0x61716d63 && ARG(c, 2)) {
        int n = (int)ARG(c, 3); if (n > 256) n = 256;
        memcpy(q->cookie, PTR(ARG(c, 2)), (size_t)n); q->cookie_len = n;
    }
    RET(c, 0);
}
IMP(_AudioQueueAddPropertyListener) { RET(c, 0); }
IMP(_AudioQueueRemovePropertyListener) { RET(c, 0); }
IMP(_AudioQueueGetProperty) {   /* (aq, id, data, &size): 'aqrn' is running */
    AQ *q = aq_of(ARG(c, 0));
    uint32_t sizep = ARG(c, 3), out = ARG(c, 2), n = sizep ? LD32(sizep) : 0;
    if (out) for (uint32_t k = 0; k < n; k++) ST8(out + k, 0);
    if (q && out && n >= 4 && ARG(c, 1) == 0x6171726e) ST32(out, q->running || q->qn ? 1 : 0);
    RET(c, 0);
}

/* ------------------------------------------------------------------ AudioFileStream
 * What the game feeds in is kept; once the file's layout is known the properties are announced to the game
 * (format, data offset and size, magic cookie, ready) and the audio data comes out as packets: WAV (linear PCM,
 * as bytes arrive) and MPEG-4 audio (.m4a, AAC: once its sample table, the moov box, has come in). */
typedef struct {
    uint32_t handle, client, prop_cb, pkt_cb;
    uint8_t *buf; size_t len, cap;
    int state;                        /* 0 the header isn't known yet, 1 producing packets, 2 done */
    int kind;                         /* 1 WAV, 2 MP4 */
    uint32_t ffmt; double rate; uint32_t fmt, flags, bpp, fpp, bpf, ch, bits;
    uint64_t data_off, data_len, sent;
    uint8_t cookie[128]; int cookie_len;
    uint32_t *sizes; uint64_t *offs; uint32_t npk, next_pk;
    uint32_t maxpk;
} AFS;
static AFS *streams[64];
static AFS *afs_of(uint32_t h) { for (int i = 0; i < 64; i++) if (streams[i] && streams[i]->handle == h) return streams[i]; return NULL; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* MP4: the first box of `type` among [p, end); its payload in *pl, *pn */
static int mp4_box(const uint8_t *p, const uint8_t *end, uint32_t type, const uint8_t **pl, size_t *pn) {
    while (p + 8 <= end) {
        uint64_t sz = be32(p); uint32_t t = be32(p + 4); size_t hdr = 8;
        if (sz == 1 && p + 16 <= end) { sz = (uint64_t)be32(p + 8) << 32 | be32(p + 12); hdr = 16; }
        if (sz == 0) sz = (uint64_t)(end - p);
        if (sz < hdr || p + sz > end) return 0;
        if (t == type) { *pl = p + hdr; *pn = (size_t)(sz - hdr); return 1; }
        p += sz;
    }
    return 0;
}
static int mp4_parse(AFS *s) {
    const uint8_t *moov, *trak, *mdia, *minf, *stbl, *x;
    size_t nmoov, ntrak, nmdia, nminf, nstbl, nx;
    const uint8_t *b = s->buf, *e = s->buf + s->len;
    if (!mp4_box(b, e, 0x6d6f6f76, &moov, &nmoov)) return 0;   /* 'moov' */
    /* the first track with an 'mp4a' sample description */
    const uint8_t *tp = moov, *te = moov + nmoov;
    while (mp4_box(tp, te, 0x7472616b, &trak, &ntrak)) {   /* 'trak' */
        tp = trak + ntrak;
        if (!mp4_box(trak, trak + ntrak, 0x6d646961, &mdia, &nmdia)) continue;
        if (!mp4_box(mdia, mdia + nmdia, 0x6d696e66, &minf, &nminf)) continue;
        if (!mp4_box(minf, minf + nminf, 0x7374626c, &stbl, &nstbl)) continue;
        const uint8_t *se = stbl + nstbl;
        if (!mp4_box(stbl, se, 0x73747364, &x, &nx) || nx < 16) continue;   /* 'stsd' */
        const uint8_t *ent = x + 8;   /* version/flags, count, then the first entry (a box) */
        uint32_t etype = be32(ent + 4);
        if (etype != 0x6d703461 && etype != 0x616c6163) continue;   /* 'mp4a' / 'alac' */
        s->ch = be32(ent + 8 + 16) >> 16; s->bits = 0;
        s->rate = (double)(be32(ent + 8 + 24) >> 16);
        int alac = etype == 0x616c6163;
        if (alac) {   /* the inner 'alac' box is the magic cookie: ALACSpecificConfig after its version / flags */
            const uint8_t *ab; size_t na;
            if (mp4_box(ent + 36, ent + be32(ent), 0x616c6163, &ab, &na) && na >= 28) {
                int n = (int)na + 8; if (n > (int)sizeof s->cookie) n = (int)sizeof s->cookie;
                memcpy(s->cookie, ab - 8, (size_t)n); s->cookie_len = n;
                memcpy(g_last_alac, s->cookie, (size_t)n); g_last_alac_len = n;
            }
        }
        const uint8_t *esds; size_t nesds;
        if (!alac && mp4_box(ent + 8 + 28, ent + be32(ent), 0x65736473, &esds, &nesds) && nesds > 4) {
            int n = (int)nesds - 4; if (n > (int)sizeof s->cookie) n = (int)sizeof s->cookie;
            memcpy(s->cookie, esds + 4, (size_t)n); s->cookie_len = n;
        }
        /* sample sizes, chunk offsets, samples per chunk */
        const uint8_t *stsz, *stco, *stsc; size_t nstsz, nstco, nstsc; int co64 = 0;
        if (!mp4_box(stbl, se, 0x7374737a, &stsz, &nstsz)) continue;
        if (!mp4_box(stbl, se, 0x7374636f, &stco, &nstco)) { if (!mp4_box(stbl, se, 0x636f3634, &stco, &nstco)) continue; co64 = 1; }
        if (!mp4_box(stbl, se, 0x73747363, &stsc, &nstsc)) continue;
        uint32_t fixed = be32(stsz + 4), n = be32(stsz + 8);
        s->npk = n; s->sizes = calloc(n ? n : 1, 4); s->offs = calloc(n ? n : 1, 8);
        for (uint32_t i = 0; i < n; i++) { s->sizes[i] = fixed ? fixed : (12 + 4 * i + 4 <= nstsz ? be32(stsz + 12 + 4 * i) : 0); if (s->sizes[i] > s->maxpk) s->maxpk = s->sizes[i]; }
        uint32_t nchunks = be32(stco + 4), nrun = be32(stsc + 4), k = 0;
        for (uint32_t ci = 0; ci < nchunks && k < n; ci++) {
            uint64_t off = co64 ? ((uint64_t)be32(stco + 8 + 8 * ci) << 32 | be32(stco + 12 + 8 * ci)) : be32(stco + 8 + 4 * ci);
            uint32_t per = 1;
            for (uint32_t r = 0; r < nrun; r++) if (be32(stsc + 8 + 12 * r) <= ci + 1) per = be32(stsc + 8 + 12 * r + 4);
            for (uint32_t j = 0; j < per && k < n; j++) { s->offs[k] = off; off += s->sizes[k]; k++; }
        }
        s->fmt = 0x61616320; s->flags = 0; s->bpp = 0; s->fpp = 1024; s->bpf = 0;
        if (alac) {   /* ALACSpecificConfig: frameLength (be32), compatibleVersion, bitDepth, ... */
            const uint8_t *cfg = s->cookie + 12;
            uint32_t fl = s->cookie_len >= 36 ? be32(cfg) : 4096;
            uint32_t depth = s->cookie_len >= 36 ? cfg[5] : 16;
            s->fmt = 0x616c6163; s->fpp = fl ? fl : 4096;
            s->flags = depth == 20 ? 2 : depth == 24 ? 3 : depth == 32 ? 4 : 1;   /* kAppleLosslessFormatFlag_*BitSourceData */
        }
        s->data_off = n ? s->offs[0] : 0;
        s->data_len = 0; for (uint32_t i = 0; i < n; i++) s->data_len += s->sizes[i];
        if (!alac) {
            uint8_t asc[64]; int al = asc_from_cookie(s->cookie, s->cookie_len, asc);
            if (al) { memcpy(g_last_asc, asc, (size_t)al); g_last_asc_len = al; }
        }
        return 1;
    }
    return -1;
}
static int wav_parse(AFS *s) {
    const uint8_t *b = s->buf;
    if (s->len < 12) return 0;
    size_t o = 12;
    int have_fmt = 0;
    while (o + 8 <= s->len) {
        uint32_t id = be32(b + o), sz = le32(b + o + 4);
        if (id == 0x666d7420 && o + 8 + 16 <= s->len) {   /* 'fmt ' */
            uint16_t tag = le16(b + o + 8);
            s->ch = le16(b + o + 10); s->rate = le32(b + o + 12); s->bits = le16(b + o + 22);
            if (tag != 1 && tag != 0xfffe) return -1;
            have_fmt = 1;
        } else if (id == 0x64617461) {   /* 'data' */
            if (!have_fmt) return -1;
            s->data_off = o + 8; s->data_len = sz;
            s->fmt = 0x6c70636d; s->bpf = s->ch * s->bits / 8; s->bpp = s->bpf; s->fpp = 1;
            s->flags = (s->bits > 8 ? 4 : 0) | 8;   /* signed (above 8 bits), packed */
            return 1;
        }
        o += 8 + sz + (sz & 1);
    }
    return 0;
}
static void afs_prop(CPU *c, AFS *s, uint32_t id) {
    uint32_t fl = gcalloc(1, 4);
    call_guest4(c, s->prop_cb, s->client, s->handle, id, fl);
    gfree(fl);
}
static void afs_packets(CPU *c, AFS *s, uint32_t nbytes, uint32_t npk, uint32_t data, uint32_t descs) {
    c->r[13] -= 8;
    ST32(c->r[13], descs);
    call_guest4(c, s->pkt_cb, s->client, nbytes, npk, data);
    c->r[13] += 8;
}
static void afs_run(CPU *c, AFS *s) {
    if (s->state == 0) {
        int r = 0;
        if (!s->kind) {
            if (s->len >= 12 && !memcmp(s->buf, "RIFF", 4) && !memcmp(s->buf + 8, "WAVE", 4)) s->kind = 1;
            else if (s->len >= 8 && be32(s->buf + 4) == 0x66747970) s->kind = 2;   /* 'ftyp' */
            else if (s->len >= 12) s->kind = -1;
        }
        if (s->kind == 1) r = wav_parse(s);
        else if (s->kind == 2) r = mp4_parse(s);
        if (r <= 0) { if (r < 0 || s->kind < 0) s->state = 2; return; }
        s->ffmt = s->kind == 1 ? 0x57415645 : 0x6d346166;   /* 'WAVE' / 'm4af' */
        s->state = 1;
        afs_prop(c, s, 0x66666d74);   /* 'ffmt' */
        afs_prop(c, s, 0x64666d74);   /* 'dfmt' */
        if (s->cookie_len) afs_prop(c, s, 0x6d676963);   /* 'mgic' */
        afs_prop(c, s, 0x62636e74);   /* 'bcnt' */
        afs_prop(c, s, 0x646f6673);   /* 'dofs' */
        afs_prop(c, s, 0x72656479);   /* 'redy' */
    }
    if (s->state != 1) return;
    if (s->kind == 1) {
        uint64_t have = s->len > s->data_off ? s->len - s->data_off : 0;
        if (have > s->data_len) have = s->data_len;
        uint64_t n = have - s->sent;
        if (s->bpf) n -= n % s->bpf;
        if (!n) return;
        uint32_t g = gmalloc((uint32_t)n);
        memcpy(PTR(g), s->buf + s->data_off + s->sent, (size_t)n);
        afs_packets(c, s, (uint32_t)n, s->bpf ? (uint32_t)(n / s->bpf) : 0, g, 0);
        gfree(g);
        s->sent += n;
        if (s->sent >= s->data_len) s->state = 2;
    } else {
        /* AAC packets, a batch at a time, as far as the data has come in */
        while (s->next_pk < s->npk) {
            uint32_t first = s->next_pk, k = first, bytes = 0;
            while (k < s->npk && k - first < 64 && s->offs[k] + s->sizes[k] <= s->len) bytes += s->sizes[k++];
            if (k == first) return;
            uint32_t g = gmalloc(bytes ? bytes : 4), d = gmalloc(16 * (k - first)), at = 0;
            for (uint32_t i = first; i < k; i++) {
                memcpy((uint8_t *)PTR(g) + at, s->buf + s->offs[i], s->sizes[i]);
                uint32_t e = d + 16 * (i - first);
                ST32(e, at); ST32(e + 4, 0); ST32(e + 8, 0); ST32(e + 12, s->sizes[i]);
                at += s->sizes[i];
            }
            afs_packets(c, s, bytes, k - first, g, d);
            gfree(g); gfree(d);
            s->next_pk = k;
        }
        s->state = 2;
    }
}
IMP(_AudioFileStreamOpen) {   /* (clientData, propertyListener, packets, fileTypeHint, outStreamID) */
    AFS *s = calloc(1, sizeof *s);
    s->client = ARG(c, 0); s->prop_cb = ARG(c, 1); s->pkt_cb = ARG(c, 2);
    s->handle = gmalloc(16);
    int slot = -1;
    for (int i = 0; i < 64; i++) if (!streams[i]) { slot = i; break; }
    if (slot < 0) { free(s); RET(c, 0x21707270u); return; }
    streams[slot] = s;
    if (ARG(c, 4)) ST32(ARG(c, 4), s->handle);
    RET(c, 0);
}
IMP(_AudioFileStreamParseBytes) {   /* (stream, byteCount, data, flags) */
    AFS *s = afs_of(ARG(c, 0));
    uint32_t n = ARG(c, 1), p = ARG(c, 2);
    if (!s) { RET(c, 0x21737464u); return; }
    if (n && p) {
        if (s->len + n > s->cap) { s->cap = (s->len + n) * 2; s->buf = realloc(s->buf, s->cap); }
        memcpy(s->buf + s->len, PTR(p), n);
        s->len += n;
    }
    afs_run(c, s);
    RET(c, s->kind < 0 ? 0x66747970u /* 'typ?' */ : 0);
}
IMP(_AudioFileStreamGetProperty) {   /* (stream, id, &size, out) */
    AFS *s = afs_of(ARG(c, 0));
    uint32_t id = ARG(c, 1), sizep = ARG(c, 2), out = ARG(c, 3), n = sizep ? LD32(sizep) : 0;
    if (!s || s->state == 0 || !out) { RET(c, 0x756e6b3f /* 'unk?' */); return; }
    uint64_t v64 = 0; int is64 = 0;
    switch (id) {
    case 0x64666d74: {   /* 'dfmt': AudioStreamBasicDescription */
        if (n < 40) { RET(c, 0x2173697a); return; }
        uint64_t r; memcpy(&r, &s->rate, 8);
        uint32_t w[10] = {(uint32_t)r, (uint32_t)(r >> 32), s->fmt, s->flags, s->bpp, s->fpp, s->bpf, s->ch, s->bits, 0};
        for (int i = 0; i < 10; i++) ST32(out + 4 * i, w[i]);
        ST32(sizep, 40);
        RET(c, 0); return;
    }
    case 0x66666d74: if (n >= 4) { ST32(out, s->ffmt); ST32(sizep, 4); } RET(c, 0); return;
    case 0x6d676963:   /* 'mgic' */
        if ((int)n < s->cookie_len) { RET(c, 0x2173697a); return; }
        memcpy(PTR(out), s->cookie, (size_t)s->cookie_len); ST32(sizep, (uint32_t)s->cookie_len);
        RET(c, 0); return;
    case 0x62636e74: v64 = s->data_len; is64 = 1; break;   /* 'bcnt' */
    case 0x70636e74: v64 = s->kind == 2 ? s->npk : (s->bpf ? s->data_len / s->bpf : 0); is64 = 1; break;   /* 'pcnt' */
    case 0x646f6673: v64 = s->data_off; is64 = 1; break;   /* 'dofs' */
    case 0x70737a65: case 0x706b7562:   /* 'psze' / 'pkub': the biggest packet */
        if (n >= 4) { ST32(out, s->kind == 2 ? s->maxpk : s->bpf); ST32(sizep, 4); }
        RET(c, 0); return;
    case 0x62726174:   /* 'brat' */
        if (n >= 4) { ST32(out, s->kind == 2 ? 128000 : (uint32_t)(s->rate * s->bpf * 8)); ST32(sizep, 4); }
        RET(c, 0); return;
    case 0x72656479: if (n >= 4) { ST32(out, 1); ST32(sizep, 4); } RET(c, 0); return;   /* 'redy' */
    default: RET(c, 0x756e6b3f); return;
    }
    if (is64 && n >= 8) { ST32(out, (uint32_t)v64); ST32(out + 4, (uint32_t)(v64 >> 32)); ST32(sizep, 8); }
    RET(c, 0);
}
IMP(_AudioFileStreamGetPropertyInfo) {   /* (stream, id, &size, &writable) */
    AFS *s = afs_of(ARG(c, 0));
    uint32_t id = ARG(c, 1), sz = id == 0x64666d74 ? 40 : id == 0x6d676963 ? (s ? (uint32_t)s->cookie_len : 0) :
                  (id == 0x62636e74 || id == 0x70636e74 || id == 0x646f6673) ? 8 : 4;
    if (ARG(c, 2)) ST32(ARG(c, 2), sz);
    if (ARG(c, 3)) ST32(ARG(c, 3), 0);
    RET(c, s ? 0 : 0x21737464u);
}
IMP(_AudioFileStreamClose) {
    AFS *s = afs_of(ARG(c, 0));
    if (s) {
        for (int i = 0; i < 64; i++) if (streams[i] == s) streams[i] = NULL;
        free(s->buf); free(s->sizes); free(s->offs); free(s);
    }
    RET(c, 0);
}

/* ------------------------------------------------------------------ AudioFile: a whole file at once (Asphalt 4's
 * music), read with the AudioFileStream parsers above: WAV and MPEG-4 audio */
const char *ns_cstr(uint32_t s);
static AFS *files[32];
static AFS *af_of(uint32_t h) { for (int i = 0; i < 32; i++) if (files[i] && files[i]->handle == h) return files[i]; return NULL; }
IMP(_AudioFileOpenURL) {   /* (url, permissions, type hint, outFile) */
    uint32_t url = ARG(c, 0), out = ARG(c, 3);
    if (out) ST32(out, 0);
    const char *gp = url ? ns_cstr(LD32(url + 4)) : NULL;
    if (gp && !strncmp(gp, "file://", 7)) gp += 7;
    char hb[1200];
    const char *hp = gp ? host_path(gp, hb, sizeof hb) : NULL;
    FILE *f = hp ? fopen(hp, "rb") : NULL;
    if (!f) { rt_log("[audio] AudioFileOpenURL: can't open %s", gp ? gp : "(no path)"); RET(c, 0x666e663f /* 'fnf?' */); return; }
    AFS *s = calloc(1, sizeof *s);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    s->buf = malloc(n > 0 ? (size_t)n : 1); s->len = n > 0 && fread(s->buf, 1, (size_t)n, f) == (size_t)n ? (size_t)n : 0; s->cap = s->len;
    fclose(f);
    int r = 0;
    if (s->len >= 12 && !memcmp(s->buf, "RIFF", 4)) { s->kind = 1; r = wav_parse(s); }
    else if (s->len >= 8 && be32(s->buf + 4) == 0x66747970) { s->kind = 2; r = mp4_parse(s); }
    if (r <= 0) { rt_log("[audio] AudioFileOpenURL: %s isn't a file this can read", gp); free(s->buf); free(s->sizes); free(s->offs); free(s); RET(c, 0x7479703f); return; }
    s->ffmt = s->kind == 1 ? 0x57415645 : 0x6d346166; s->state = 1;
    if (s->kind == 1) s->npk = s->bpf ? (uint32_t)(s->data_len / s->bpf) : 0;
    s->handle = gmalloc(16);
    int slot = -1;
    for (int i = 0; i < 32; i++) if (!files[i]) { slot = i; break; }
    if (slot < 0) { free(s->buf); free(s); RET(c, 0x21707270u); return; }
    files[slot] = s;
    if (out) ST32(out, s->handle);
    rt_log("[audio] opened %s: %s, %u packets", gp, s->kind == 1 ? "WAV" : s->fmt == 0x616c6163 ? "Apple Lossless" : "AAC", s->npk);
    RET(c, 0);
}
IMP(_AudioFileClose) {
    AFS *s = af_of(ARG(c, 0));
    if (s) { for (int i = 0; i < 32; i++) if (files[i] == s) files[i] = NULL; free(s->buf); free(s->sizes); free(s->offs); free(s); }
    RET(c, 0);
}
static uint32_t af_prop_size(AFS *s, uint32_t id) {
    switch (id) {
    case 0x64666d74: return 40;
    case 0x6d676963: return (uint32_t)s->cookie_len;
    case 0x62636e74: case 0x70636e74: case 0x646f6673: return 8;
    case 0x70737a65: case 0x706b7562: case 0x66666d74: case 0x62726174: return 4;
    }
    return 0;
}
IMP(_AudioFileGetPropertyInfo) {   /* (file, id, &size, &writable) */
    AFS *s = af_of(ARG(c, 0));
    if (!s) { RET(c, 0x21636b66); return; }
    uint32_t n = af_prop_size(s, ARG(c, 1));
    if (!n) { RET(c, 0x7074793f /* 'pty?' */); return; }
    if (ARG(c, 2)) ST32(ARG(c, 2), n);
    if (ARG(c, 3)) ST32(ARG(c, 3), 0);
    RET(c, 0);
}
IMP(_AudioFileGetProperty) {   /* (file, id, &size, out): as the stream's */
    AFS *s = af_of(ARG(c, 0));
    uint32_t id = ARG(c, 1), sizep = ARG(c, 2), out = ARG(c, 3), n = sizep ? LD32(sizep) : 0;
    if (!s || !out) { RET(c, 0x21636b66); return; }
    uint32_t need = af_prop_size(s, id);
    if (!need) { RET(c, 0x7074793f); return; }
    if (n < need) { RET(c, 0x2173697a); return; }
    uint64_t r; memcpy(&r, &s->rate, 8);
    uint64_t v = 0;
    switch (id) {
    case 0x64666d74: {
        uint32_t w[10] = {(uint32_t)r, (uint32_t)(r >> 32), s->fmt, s->flags, s->bpp, s->fpp, s->bpf, s->ch, s->bits, 0};
        for (int i = 0; i < 10; i++) ST32(out + 4 * i, w[i]);
        ST32(sizep, 40); RET(c, 0); return;
    }
    case 0x6d676963: memcpy(PTR(out), s->cookie, (size_t)s->cookie_len); ST32(sizep, (uint32_t)s->cookie_len); RET(c, 0); return;
    case 0x62636e74: v = s->data_len; break;
    case 0x70636e74: v = s->npk; break;
    case 0x646f6673: v = s->data_off; break;
    case 0x70737a65: case 0x706b7562: ST32(out, s->kind == 2 ? s->maxpk : s->bpf); ST32(sizep, 4); RET(c, 0); return;
    case 0x66666d74: ST32(out, s->ffmt); ST32(sizep, 4); RET(c, 0); return;
    case 0x62726174: ST32(out, s->kind == 2 ? 128000 : (uint32_t)(s->rate * s->bpf * 8)); ST32(sizep, 4); RET(c, 0); return;
    }
    ST32(out, (uint32_t)v); ST32(out + 4, (uint32_t)(v >> 32)); ST32(sizep, 8);
    RET(c, 0);
}
/* (file, useCache, &outBytes, packetDescs, startPacket (64-bit, on the stack), &ioNumPackets, buffer) */
IMP(_AudioFileReadPackets) {
    AFS *s = af_of(ARG(c, 0));
    uint32_t outbytes = ARG(c, 2), descs = ARG(c, 3);
    uint64_t start = ARG(c, 4) | (uint64_t)ARG(c, 5) << 32;
    uint32_t iop = ARG(c, 6), buf = ARG(c, 7);
    if (!s || !iop) { RET(c, 0x21636b66); return; }
    uint32_t want = LD32(iop), got = 0, bytes = 0;
    if (start < s->npk) {
        uint64_t left = s->npk - start;
        if (want > left) want = (uint32_t)left;
        if (s->kind == 1) {
            bytes = want * s->bpf;
            if (s->data_off + start * s->bpf + bytes <= s->len) memcpy(PTR(buf), s->buf + s->data_off + start * s->bpf, bytes);
            else bytes = 0;
            got = s->bpf ? bytes / s->bpf : 0;
        } else {
            for (uint32_t i = 0; i < want; i++) {
                uint32_t k = (uint32_t)start + i;
                if (s->offs[k] + s->sizes[k] > s->len) break;
                memcpy((uint8_t *)PTR(buf) + bytes, s->buf + s->offs[k], s->sizes[k]);
                if (descs) { uint32_t e = descs + 16 * i; ST32(e, bytes); ST32(e + 4, 0); ST32(e + 8, 0); ST32(e + 12, s->sizes[k]); }
                bytes += s->sizes[k]; got++;
            }
        }
    }
    if (outbytes) ST32(outbytes, bytes);
    ST32(iop, got);
    RET(c, 0);
}

/* (file, useCache, startingByte (64-bit, r2:r3), &ioNumBytes, buffer): bytes of the audio data */
IMP(_AudioFileReadBytes) {
    AFS *s = af_of(ARG(c, 0));
    uint64_t start = ARG(c, 2) | (uint64_t)ARG(c, 3) << 32;
    uint32_t io = ARG(c, 4), buf = ARG(c, 5);
    if (!s || !io) { RET(c, 0x21636b66); return; }
    uint64_t from = s->data_off + start, end = s->data_off + s->data_len;
    if (end > s->len) end = s->len;
    uint32_t want = LD32(io), n = from < end ? (uint32_t)(end - from < want ? end - from : want) : 0;
    if (n) memcpy(PTR(buf), s->buf + from, n);
    ST32(io, n);
    RET(c, n < want ? (uint32_t)-39 : 0);   /* kAudioFileEndOfFileError at the end */
}

/* system sounds */
IMP(_AudioServicesPlaySystemSound) { (void)c; }
IMP(_AudioServicesCreateSystemSoundID) { if (ARG(c, 1)) ST32(ARG(c, 1), 1); RET(c, 0); }
IMP(_AudioServicesDisposeSystemSoundID) { RET(c, 0); }
IMP(_AudioServicesAddSystemSoundCompletion) { RET(c, 0); }
IMP(_AudioServicesRemoveSystemSoundCompletion) { (void)c; }

/* ------------------------------------------------------------------ the RemoteIO audio unit
 * One unit: its stream format (kAudioUnitProperty_StreamFormat, 8) and render callback
 * (kAudioUnitProperty_SetRenderCallback, 23) are kept; AudioOutputUnitStart starts a thread that asks the
 * callback for 512 frames at a time, as iOS does, and queues them on OpenAL. */
int al_stream_open(void);
void al_stream_queue(const int16_t *pcm, int frames, int channels, int rate);
static struct {
    double rate; uint32_t format_flags, bytes_per_frame, channels, bits;
    uint32_t proc, refcon;
    volatile int running;
    pthread_t thread;
} unit = {44100, 0xc, 4, 2, 16, 0, 0, 0, 0};
#define UNIT_HANDLE 0xa0d10u
IMP(_AudioComponentFindNext) { RET(c, ARG(c, 0) ? 0 : 0xc0b0u); }   /* one component: the output unit */
IMP(_AudioComponentInstanceNew) { ST32(ARG(c, 1), UNIT_HANDLE); RET(c, 0); }
IMP(_AudioComponentInstanceDispose) { unit.running = 0; RET(c, 0); }
IMP(_AudioUnitSetProperty) {   /* (unit, property, scope, element, data, size) */
    uint32_t prop = ARG(c, 1), data = ARG(c, 4);
    if (prop == 8 && data) {        /* AudioStreamBasicDescription */
        uint64_t r = LD32(data) | (uint64_t)LD32(data + 4) << 32; memcpy(&unit.rate, &r, 8);
        unit.format_flags = LD32(data + 12); unit.bytes_per_frame = LD32(data + 24);
        unit.channels = LD32(data + 28); unit.bits = LD32(data + 32);
        rt_log("[audio] audio unit format: %.0f Hz, %u channel(s), %u bits, flags %x", unit.rate, unit.channels, unit.bits, unit.format_flags);
    } else if (prop == 23 && data) {
        unit.proc = LD32(data); unit.refcon = LD32(data + 4);
    }
    RET(c, 0);
}
IMP(_AudioUnitGetProperty) {
    uint32_t prop = ARG(c, 1), data = ARG(c, 4), sizep = ARG(c, 5);
    if (prop == 8 && data) {
        uint64_t r; memcpy(&r, &unit.rate, 8);
        uint32_t w[10] = {(uint32_t)r, (uint32_t)(r >> 32), 0x6c70636d /* 'lpcm' */, unit.format_flags,
                          unit.bytes_per_frame, 1, unit.bytes_per_frame, unit.channels, unit.bits, 0};
        for (int i = 0; i < 10; i++) ST32(data + 4 * i, w[i]);
        if (sizep) ST32(sizep, 40);
    }
    RET(c, 0);
}
IMP(_AudioUnitInitialize) { RET(c, 0); }
IMP(_AudioUnitUninitialize) { RET(c, 0); }

static float sample_at(const uint8_t *p, uint32_t flags, uint32_t bits) {
    if (flags & 1) { float f; memcpy(&f, p, 4); return f; }          /* float */
    if (bits == 16) { int16_t v; memcpy(&v, p, 2); return v / 32768.0f; }
    if (bits == 32) {                                                /* 8.24 fixed point (the canonical unit format) or s32 */
        int32_t v; memcpy(&v, p, 4);
        int frac = (int)((flags >> 7) & 0x3f);              /* kLinearPCMFormatFlagsSampleFractionShift */
        return frac ? v / (float)(1u << frac) : v / 2147483648.0f;
    }
    if (bits == 8) return ((int)p[0] - 128) / 128.0f;
    return 0;
}
static void *unit_thread(void *arg) {
    (void)arg;
    CPU *c = cpu_new();
    current_cpu = c;
    /* Without a sound device the callback is still called in real time, the sound thrown away: games time
     * things by it (Gangstar Vegas's opening cutscene waits on its sound engine, which mixes in here) */
    int silent = !al_stream_open();
    if (silent) rt_log("[audio] no sound device: the audio unit still runs, silently");
    struct timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
    const uint32_t frames = 512;
    uint32_t ch = unit.channels ? unit.channels : 2, nonint = (unit.format_flags & 0x20) != 0;
    uint32_t bps = unit.bits / 8 ? unit.bits / 8 : 2;
    uint32_t nbuf = nonint ? ch : 1, per = nonint ? bps : bps * ch;
    uint32_t list = gcalloc(1, 8 + 16 * nbuf), flags = gcalloc(1, 4), stamp = gcalloc(1, 64);
    uint32_t data = gcalloc(nbuf, frames * per);
    int16_t *pcm = malloc(frames * 2 * sizeof(int16_t));
    double sample_time = 0;
    while (unit.running) {
        ST32(list, nbuf);
        for (uint32_t b = 0; b < nbuf; b++) {
            ST32(list + 4 + 12 * b, nonint ? 1 : ch);
            ST32(list + 8 + 12 * b, frames * per);
            ST32(list + 12 + 12 * b, data + b * frames * per);
        }
        memset(PTR(data), 0, nbuf * frames * per);
        ST32(flags, 0);
        uint64_t st; memcpy(&st, &sample_time, 8); ST32(stamp, (uint32_t)st); ST32(stamp + 4, (uint32_t)(st >> 32)); ST32(stamp + 56, 1);
        /* render(refCon, &flags, &timestamp, bus 0, frames, list): two arguments on the stack */
        c->r[13] -= 8;
        ST32(c->r[13], frames); ST32(c->r[13] + 4, list);
        call_guest4(c, unit.proc, unit.refcon, flags, stamp, 0);
        c->r[13] += 8;
        sample_time += frames;
        for (uint32_t f = 0; f < frames; f++)
            for (uint32_t k = 0; k < 2 && k < ch; k++) {
                const uint8_t *p = nonint ? (const uint8_t *)PTR(LD32(list + 12 + 12 * k)) + f * bps
                                          : (const uint8_t *)PTR(data) + f * per + k * bps;
                float v = sample_at(p, unit.format_flags, unit.bits);
                if (v > 1) v = 1; if (v < -1) v = -1;
                pcm[f * (ch > 1 ? 2 : 1) + k] = (int16_t)(v * 32767);
            }
        if (!silent) { al_stream_queue(pcm, (int)frames, ch > 1 ? 2 : 1, (int)unit.rate); continue; }
        long step = (long)(frames * 1e9 / (unit.rate > 0 ? unit.rate : 44100));
        next.tv_nsec += step;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    free(pcm);
    return NULL;
}
IMP(_AudioOutputUnitStart) {
    if (!unit.running && unit.proc) {
        unit.running = 1;
        pthread_create(&unit.thread, NULL, unit_thread, NULL);
        pthread_detach(unit.thread);
    }
    RET(c, 0);
}
IMP(_AudioOutputUnitStop) { unit.running = 0; RET(c, 0); }
