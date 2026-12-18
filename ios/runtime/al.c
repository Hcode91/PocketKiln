/* OpenAL, passed to the host's OpenAL (OpenAL Soft). Without one, sound is silent. */
#include "rt.h"
#include <dlfcn.h>
#include <time.h>

#define IMP(n) void IMP_##n(CPU *c)
static void *al;
static int have(void) {
    static int tried;
    if (!tried) {
        tried = 1;
        al = dlopen("libopenal.so.1", RTLD_NOW);
        if (!al) al = dlopen("libopenal.so", RTLD_NOW);
        rt_log("[al] OpenAL %s", al ? "loaded" : "not found: silent");
    }
    return al != NULL;
}
#define F(name, type) static type name##_p; static int name##_ok; \
    static type get_##name(void) { if (!name##_ok) { name##_ok = 1; name##_p = have() ? (type)dlsym(al, #name) : NULL; } return name##_p; }

typedef void (*V_i_p)(uint32_t, void *);
typedef void (*V_i)(uint32_t);
typedef void (*V_i_i_i)(uint32_t, uint32_t, uint32_t);
typedef void (*V_i_i_f)(uint32_t, uint32_t, float);
typedef void (*V_i_f)(uint32_t, float);
typedef void (*V_i_i_p)(uint32_t, uint32_t, void *);
typedef void (*V_i_f_f_f)(uint32_t, float, float, float);
typedef void (*V_i_i_f_f_f)(uint32_t, uint32_t, float, float, float);
typedef void (*V_i_i_p_i_i)(uint32_t, uint32_t, void *, uint32_t, uint32_t);
typedef void (*V_i_p_p_p)(uint32_t, void *, void *, void *);
typedef uint32_t (*I_v)(void);
typedef uint32_t (*I_i)(uint32_t);
typedef void *(*P_p)(void *);
typedef void *(*P_p_p)(void *, void *);
typedef void *(*P_i)(uint32_t);
typedef uint32_t (*I_p)(void *);
typedef void (*V_p)(void *);
typedef void *(*P_v)(void);

F(alGenBuffers, V_i_p) F(alDeleteBuffers, V_i_p) F(alGenSources, V_i_p) F(alDeleteSources, V_i_p)
F(alBufferData, V_i_i_p_i_i) F(alDistanceModel, V_i) F(alEnable, V_i) F(alGetBufferi, V_i_i_p)
F(alGetError, I_v) F(alGetListener3f, V_i_p_p_p) F(alGetListenerf, V_i_p) F(alGetListeneri, V_i_p)
F(alGetSourcef, V_i_i_p) F(alGetSourcefv, V_i_i_p) F(alGetSourcei, V_i_i_p) F(alGetString, P_i)
F(alIsBuffer, I_i) F(alListener3f, V_i_f_f_f) F(alListenerf, V_i_f) F(alListenerfv, V_i_p)
F(alSource3f, V_i_i_f_f_f) F(alSourcePause, V_i) F(alSourcePlay, V_i) F(alSourceStop, V_i)
F(alSourcef, V_i_i_f) F(alSourcefv, V_i_i_p) F(alSourcei, V_i_i_i)
F(alSourceQueueBuffers, V_i_i_p) F(alSourceUnqueueBuffers, V_i_i_p)
F(alcOpenDevice, P_p) F(alcCloseDevice, I_p) F(alcCreateContext, P_p_p) F(alcDestroyContext, V_p)
F(alcGetCurrentContext, P_v) F(alcMakeContextCurrent, I_p)

void *al_out_new(void);
void al_out_queue(void *p, const int16_t *pcm, int frames, int channels, int rate, float gain);
void al_out_free(void *p);
typedef struct { uint32_t buf, gptr, size, fmt, freq; } StaticBuf;
static StaticBuf sbufs[64];
static int nsbufs;
static pthread_mutex_t static_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    uint32_t src, buf;
    int used, looping;
    float gain;
    volatile int playing, stop;
    volatile uint32_t pos;      /* bytes read so far (the reported offset is this within the buffer) */
    pthread_t th;
} StaticSrc;
static StaticSrc ssrcs[16];
static StaticBuf *static_buf(uint32_t b) { for (int i = 0; i < nsbufs; i++) if (sbufs[i].buf == b) return &sbufs[i]; return NULL; }
static StaticSrc *static_src(uint32_t s) { for (int i = 0; i < 16; i++) if (ssrcs[i].used && ssrcs[i].src == s) return &ssrcs[i]; return NULL; }
IMP(_alBufferDataStatic) {
    uint32_t b = ARG(c, 0), fmt = ARG(c, 1), p = ARG(c, 2), n = ARG(c, 3), f = ARG(c, 4);
    pthread_mutex_lock(&static_mu);
    StaticBuf *sb = static_buf(b);
    if (!sb && nsbufs < 64) sb = &sbufs[nsbufs++];
    if (sb) { sb->buf = b; sb->gptr = p; sb->size = n; sb->fmt = fmt; sb->freq = f; }
    pthread_mutex_unlock(&static_mu);
    if (get_alBufferData()) get_alBufferData()(b, fmt, PTR(p), n, f);   /* (a copy too, for a plain play) */
}
static void *static_feed(void *arg) {
    StaticSrc *s = arg;
    StaticBuf sb;
    pthread_mutex_lock(&static_mu);
    StaticBuf *p = static_buf(s->buf);
    if (p) sb = *p;
    pthread_mutex_unlock(&static_mu);
    void *out = p ? al_out_new() : NULL;
    if (!out || !sb.size) { s->playing = 0; return NULL; }
    int ch = (sb.fmt == 0x1102 || sb.fmt == 0x1103) ? 2 : 1, bits16 = (sb.fmt == 0x1101 || sb.fmt == 0x1103);
    uint32_t fb = (uint32_t)ch * (bits16 ? 2u : 1u);   /* bytes per frame */
    rt_log("[al] static buffer %u (%u bytes, %u Hz) played from the game's memory%s", sb.buf, sb.size, sb.freq, s->looping ? ", looping" : "");
    int chunk = 512;                                   /* frames per block: about 12 ms at 44 kHz */
    int16_t pcm[512 * 2];
    while (!s->stop) {
        for (int i = 0; i < chunk; i++) {
            uint32_t at = s->pos % sb.size;
            if (!s->looping && s->pos >= sb.size) { chunk = i; break; }
            for (int k = 0; k < ch; k++) {
                uint32_t a = sb.gptr + at + (uint32_t)k * (bits16 ? 2u : 1u);
                pcm[i * ch + k] = bits16 ? (int16_t)LD16(a) : (int16_t)(((int)LD8(a) - 128) << 8);
            }
            s->pos += fb;
        }
        if (chunk <= 0) break;
        al_out_queue(out, pcm, chunk, ch, (int)sb.freq, s->gain);   /* waits while enough is queued */
    }
    al_out_free(out);
    s->playing = 0;
    return NULL;
}
static void static_stop(StaticSrc *s) {
    if (!s->playing && !s->th) return;
    s->stop = 1;
    if (s->th) { pthread_join(s->th, NULL); s->th = 0; }
    s->playing = 0;
}

/* device and context handles are host pointers: the guest gets small ids */
static void *handles[16]; static int nhandles;
static uint32_t wrap(void *p) { if (!p) return 0; for (int i = 0; i < nhandles; i++) if (handles[i] == p) return 0x100 + (uint32_t)i; handles[nhandles] = p; return 0x100 + (uint32_t)nhandles++; }
static void *unwrap(uint32_t g) { return g >= 0x100 && g < 0x100 + (uint32_t)nhandles ? handles[g - 0x100] : NULL; }

static uint32_t fake_names = 1;
static void fake_gen(CPU *c) { for (uint32_t i = 0; i < ARG(c, 0); i++) ST32(ARG(c, 1) + 4 * i, fake_names++); }

IMP(_alGenBuffers) { if (get_alGenBuffers()) get_alGenBuffers()(ARG(c, 0), PTR(ARG(c, 1))); else fake_gen(c); }
IMP(_alGenSources) { if (get_alGenSources()) get_alGenSources()(ARG(c, 0), PTR(ARG(c, 1))); else fake_gen(c); }
IMP(_alDeleteBuffers) { if (get_alDeleteBuffers()) get_alDeleteBuffers()(ARG(c, 0), PTR(ARG(c, 1))); }
IMP(_alDeleteSources) {
    for (uint32_t i = 0; i < ARG(c, 0); i++) { StaticSrc *ss = static_src(LD32(ARG(c, 1) + 4 * i)); if (ss) { static_stop(ss); ss->used = 0; } }
    if (get_alDeleteSources()) get_alDeleteSources()(ARG(c, 0), PTR(ARG(c, 1)));
}
IMP(_alBufferData) { if (get_alBufferData()) get_alBufferData()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2)), ARG(c, 3), ARG(c, 4)); }
IMP(_alDistanceModel) { if (get_alDistanceModel()) get_alDistanceModel()(ARG(c, 0)); }
IMP(_alEnable) { if (get_alEnable()) get_alEnable()(ARG(c, 0)); }
IMP(_alGetBufferi) { if (get_alGetBufferi()) get_alGetBufferi()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); else ST32(ARG(c, 2), 0); }
/* with no current context, OpenAL Soft says AL_INVALID_OPERATION where iOS says no error (Asphalt 4 checks
   alGetError right after alcOpenDevice and gave up on sound) */
IMP(_alGetError) {
    if (!get_alGetError() || !get_alcGetCurrentContext() || !get_alcGetCurrentContext()()) { RET(c, 0); return; }
    RET(c, get_alGetError()());
}
IMP(_alGetListener3f) { if (get_alGetListener3f()) get_alGetListener3f()(ARG(c, 0), PTR(ARG(c, 1)), PTR(ARG(c, 2)), PTR(ARG(c, 3))); }
IMP(_alGetListenerf) { if (get_alGetListenerf()) get_alGetListenerf()(ARG(c, 0), PTR(ARG(c, 1))); else ST32(ARG(c, 1), 0); }
IMP(_alGetListeneri) { if (get_alGetListeneri()) get_alGetListeneri()(ARG(c, 0), PTR(ARG(c, 1))); else ST32(ARG(c, 1), 0); }
IMP(_alGetSourcef) { if (get_alGetSourcef()) get_alGetSourcef()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); else ST32(ARG(c, 2), 0); }
IMP(_alGetSourcefv) { if (get_alGetSourcefv()) get_alGetSourcefv()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); }
IMP(_alGetSourcei) {
    StaticSrc *ss = static_src(ARG(c, 0));
    if (ss && (ARG(c, 1) == 0x1026 || ARG(c, 1) == 0x1025 || ARG(c, 1) == 0x1010)) {
        StaticBuf *sb = static_buf(ss->buf);
        uint32_t size = sb && sb->size ? sb->size : 1, fb = sb && (sb->fmt == 0x1103) ? 4 : sb && (sb->fmt == 0x1101 || sb->fmt == 0x1102) ? 2 : 1;
        uint32_t off = ss->looping ? ss->pos % size : (ss->pos < size ? ss->pos : size);
        ST32(ARG(c, 2), ARG(c, 1) == 0x1026 ? off : ARG(c, 1) == 0x1025 ? off / fb : (ss->playing ? 0x1012 : 0x1014));
        return;
    }
    if (get_alGetSourcei()) get_alGetSourcei()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2)));
    else ST32(ARG(c, 2), ARG(c, 1) == 0x1010 ? 0x1014 : 0);   /* AL_SOURCE_STATE: stopped */
}
static uint32_t al_strings[8];
IMP(_alGetString) {
    uint32_t k = ARG(c, 0) & 7;
    if (!al_strings[k]) { const char *s = get_alGetString() ? get_alGetString()(ARG(c, 0)) : "WPR"; al_strings[k] = gstrdup(s ? s : ""); }
    RET(c, al_strings[k]);
}
IMP(_alIsBuffer) { RET(c, get_alIsBuffer() ? get_alIsBuffer()(ARG(c, 0)) : 1); }
IMP(_alListener3f) { if (get_alListener3f()) get_alListener3f()(ARG(c, 0), ARGF(c, 1), ARGF(c, 2), ARGF(c, 3)); }
IMP(_alListenerf) { if (get_alListenerf()) get_alListenerf()(ARG(c, 0), ARGF(c, 1)); }
IMP(_alListenerfv) { if (get_alListenerfv()) get_alListenerfv()(ARG(c, 0), PTR(ARG(c, 1))); }
IMP(_alSource3f) { if (get_alSource3f()) get_alSource3f()(ARG(c, 0), ARG(c, 1), ARGF(c, 2), ARGF(c, 3), ARGF(c, 4)); }
IMP(_alSourcePause) { if (get_alSourcePause()) get_alSourcePause()(ARG(c, 0)); }
/* streamed sound: buffers queued on a source. Without a device, unqueueing hands the same names back */
IMP(_alSourceQueueBuffers) { if (get_alSourceQueueBuffers()) get_alSourceQueueBuffers()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); }
IMP(_alSourceUnqueueBuffers) { if (get_alSourceUnqueueBuffers()) get_alSourceUnqueueBuffers()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); }
IMP(_alSourcePlay) {
    StaticSrc *ss = static_src(ARG(c, 0));
    if (ss) {   /* a static buffer: fed from the game's memory */
        if (ss->playing) return;
        static_stop(ss);
        ss->stop = 0; ss->pos = 0; ss->playing = 1;
        if (pthread_create(&ss->th, NULL, static_feed, ss) != 0) { ss->th = 0; ss->playing = 0; }
        return;
    }
    if (get_alSourcePlay()) get_alSourcePlay()(ARG(c, 0));
}
IMP(_alSourceStop) {
    StaticSrc *ss = static_src(ARG(c, 0));
    if (ss) static_stop(ss);
    if (get_alSourceStop()) get_alSourceStop()(ARG(c, 0));
}
IMP(_alSourcef) {
    StaticSrc *ss = static_src(ARG(c, 0));
    if (ss && ARG(c, 1) == 0x100A) ss->gain = ARGF(c, 2);   /* AL_GAIN */
    if (get_alSourcef()) get_alSourcef()(ARG(c, 0), ARG(c, 1), ARGF(c, 2));
}
IMP(_alSourcefv) { if (get_alSourcefv()) get_alSourcefv()(ARG(c, 0), ARG(c, 1), PTR(ARG(c, 2))); }
IMP(_alSourcei) {
    uint32_t src = ARG(c, 0), param = ARG(c, 1), v = ARG(c, 2);
    StaticSrc *ss = static_src(src);
    if (param == 0x1009) {   /* AL_BUFFER: a static buffer makes this source one fed from memory */
        pthread_mutex_lock(&static_mu);
        int is_static = static_buf(v) != NULL;
        pthread_mutex_unlock(&static_mu);
        if (ss && (!is_static || ss->buf != v)) { static_stop(ss); if (!is_static) ss->used = 0; }
        if (is_static) {
            if (!ss) for (int i = 0; i < 16 && !ss; i++) if (!ssrcs[i].used) {
                ss = &ssrcs[i]; memset(ss, 0, sizeof *ss); ss->used = 1; ss->src = src; ss->gain = 1.0f;
                /* looping and gain may have been set before the buffer: the source keeps them */
                int loop = 0; float g = 1.0f;
                if (get_alGetSourcei()) { get_alGetSourcei()(src, 0x1007, &loop); ss->looping = loop != 0; }
                if (get_alGetSourcef()) { get_alGetSourcef()(src, 0x100A, &g); ss->gain = g; }
            }
            if (ss) ss->buf = v;
        }
    } else if (param == 0x1007 && ss) ss->looping = v != 0;   /* AL_LOOPING */
    if (get_alSourcei()) get_alSourcei()(src, param, v);
}
static void *open_device;
IMP(_alcOpenDevice) {
    if (!get_alcOpenDevice()) { RET(c, 0x1ff); return; }
    void *d = get_alcOpenDevice()(NULL);
    static int told; if (!told++ || d) rt_log("[al] %s", d ? "sound device open" : "no sound device: silent");
    if (d) open_device = d;
    /* an iPhone always has one: with none here the game gets a stand-in and plays silently, rather than
       asking again and again (Blades of Fury) */
    RET(c, d ? wrap(d) : 0x1ff);
}
/* called when the app goes to the background and comes back: OpenAL keeps mixing on its own
 * thread, so without this a game's music would carry on playing while it's paused */
void al_stream_pause(int paused);
void al_pause(int paused) {
    al_stream_pause(paused);
    if (!open_device || !have()) return;
    void (*f)(void *) = (void (*)(void *))dlsym(al, paused ? "alcDevicePauseSOFT" : "alcDeviceResumeSOFT");
    if (f) f(open_device);
}
IMP(_alcCloseDevice) { if (unwrap(ARG(c, 0)) == open_device) open_device = NULL; RET(c, get_alcCloseDevice() ? get_alcCloseDevice()(unwrap(ARG(c, 0))) : 1); }
IMP(_alcCreateContext) {
    void *d = unwrap(ARG(c, 0));
    RET(c, get_alcCreateContext() && d ? wrap(get_alcCreateContext()(d, NULL)) : 0x1fe);   /* (the stand-in's) */
}
IMP(_alcDestroyContext) { if (get_alcDestroyContext()) get_alcDestroyContext()(unwrap(ARG(c, 0))); }
IMP(_alcGetCurrentContext) { RET(c, get_alcGetCurrentContext() ? wrap(get_alcGetCurrentContext()()) : 0x1fe); }
IMP(_alcProcessContext) { (void)c; }
IMP(_alcSuspendContext) { (void)c; }
IMP(_alcMakeContextCurrent) { RET(c, get_alcMakeContextCurrent() ? get_alcMakeContextCurrent()(unwrap(ARG(c, 0))) : 1); }
/* ------------------------------------------------------------------ alBufferDataStatic (Apple's): OpenAL plays the
 * caller's memory itself, so games use it as a ring: a looping static buffer the game keeps writing into, a little
 * ahead of AL_BYTE_OFFSET (Sonic Spinball's Mega Drive sound). OpenAL Soft copies buffer data, so a source playing
 * a static buffer is fed here instead: a thread reads the game's memory as it plays (through a source of its own,
 * paced by the device) and AL_BYTE_OFFSET is where it has read up to, so the game writes ahead of the reader. */
/* extension functions by name: alBufferDataStatic (above) */
static uint32_t al_proc(const char *name) {
    if (name && !strcmp(name, "alBufferDataStatic")) return native_address(IMP__alBufferDataStatic, "alBufferDataStatic");
    return 0;
}
IMP(_alcGetProcAddress) { RET(c, ARG(c, 1) ? al_proc(STR(ARG(c, 1))) : 0); }
IMP(_alGetProcAddress) { RET(c, ARG(c, 0) ? al_proc(STR(ARG(c, 0))) : 0); }
typedef void (*V_f)(float);
F(alDopplerFactor, V_f) F(alSpeedOfSound, V_f) F(alcGetContextsDevice, P_p)
IMP(_alDopplerFactor) { if (get_alDopplerFactor()) get_alDopplerFactor()(ARGF(c, 0)); }
IMP(_alSpeedOfSound) { if (get_alSpeedOfSound()) get_alSpeedOfSound()(ARGF(c, 0)); }
IMP(_alcGetContextsDevice) {
    RET(c, get_alcGetContextsDevice() ? wrap(get_alcGetContextsDevice()(unwrap(ARG(c, 0)))) : 0x1ff);
}

/* ------------------------------------------------------------------ a PCM stream of our own (for games that
 * play through an audio unit instead of OpenAL): its own device and context, current only on the thread
 * that feeds it (ALC_EXT_thread_local_context), so it never disturbs a game's own OpenAL use. */
static void *stream_dev, *stream_ctx;
static uint32_t stream_src, stream_bufs[8];
static int stream_nfree;
int al_stream_open(void) {
    if (!have()) return 0;
    void *(*open_dev)(const char *) = (void *(*)(const char *))dlsym(al, "alcOpenDevice");
    void *(*create)(void *, const int *) = (void *(*)(void *, const int *))dlsym(al, "alcCreateContext");
    int (*set_thread)(void *) = (int (*)(void *))dlsym(al, "alcSetThreadContext");
    if (!open_dev || !create || !set_thread) return 0;
    if (!stream_dev) stream_dev = open_dev(NULL);
    if (!stream_dev) { rt_log("[audio] no sound device: silent"); return 0; }
    if (!stream_ctx) stream_ctx = create(stream_dev, NULL);
    if (!stream_ctx || !set_thread(stream_ctx)) return 0;
    get_alGenSources()(1, &stream_src);
    get_alGenBuffers()(8, stream_bufs);
    stream_nfree = 8;
    rt_log("[audio] audio unit output through OpenAL");
    return 1;
}
/* queues one block of interleaved 16-bit PCM; waits while enough is queued (about 4 blocks) */
void al_stream_queue(const int16_t *pcm, int frames, int channels, int rate) {
    void (*unqueue)(uint32_t, int, uint32_t *) = (void (*)(uint32_t, int, uint32_t *))dlsym(al, "alSourceUnqueueBuffers");
    void (*queue)(uint32_t, int, const uint32_t *) = (void (*)(uint32_t, int, const uint32_t *))dlsym(al, "alSourceQueueBuffers");
    for (;;) {
        int processed = 0; get_alGetSourcei()(stream_src, 0x1016 /* AL_BUFFERS_PROCESSED */, &processed);
        while (processed-- > 0 && stream_nfree < 8) { uint32_t b; unqueue(stream_src, 1, &b); stream_bufs[stream_nfree++] = b; }
        if (stream_nfree > 4) break;
        struct timespec t = {0, 2000000}; nanosleep(&t, NULL);
    }
    uint32_t b = stream_bufs[--stream_nfree];
    get_alBufferData()(b, channels == 1 ? 0x1101 : 0x1103, (void *)pcm, (uint32_t)(frames * channels * 2), (uint32_t)rate);
    queue(stream_src, 1, &b);
    int state = 0; get_alGetSourcei()(stream_src, 0x1010 /* AL_SOURCE_STATE */, &state);
    if (state != 0x1012 /* AL_PLAYING */) get_alSourcePlay()(stream_src);
}
void al_stream_pause(int paused) {
    if (!stream_dev || !have()) return;
    void (*f)(void *) = (void (*)(void *))dlsym(al, paused ? "alcDevicePauseSOFT" : "alcDeviceResumeSOFT");
    if (f) f(stream_dev);
}

/* ------------------------------------------------------------------ PCM outputs of their own (audio queues): each is a
 * source on the stream device and context above, made current on the thread that feeds it */
typedef struct { uint32_t src, bufs[8]; int nfree; } ALOut;
static int stream_ctx_ready(void) {
    if (!have()) return 0;
    void *(*open_dev)(const char *) = (void *(*)(const char *))dlsym(al, "alcOpenDevice");
    void *(*create)(void *, const int *) = (void *(*)(void *, const int *))dlsym(al, "alcCreateContext");
    int (*set_thread)(void *) = (int (*)(void *))dlsym(al, "alcSetThreadContext");
    if (!open_dev || !create || !set_thread) return 0;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (!stream_dev) stream_dev = open_dev(NULL);
    if (stream_dev && !stream_ctx) stream_ctx = create(stream_dev, NULL);
    pthread_mutex_unlock(&m);
    return stream_ctx && set_thread(stream_ctx);
}
void *al_out_new(void) {
    if (!stream_ctx_ready()) return NULL;
    ALOut *o = calloc(1, sizeof *o);
    get_alGenSources()(1, &o->src);
    get_alGenBuffers()(8, o->bufs);
    o->nfree = 8;
    return o;
}
static void out_reclaim(ALOut *o) {
    void (*unqueue)(uint32_t, int, uint32_t *) = (void (*)(uint32_t, int, uint32_t *))dlsym(al, "alSourceUnqueueBuffers");
    int processed = 0; get_alGetSourcei()(o->src, 0x1016, &processed);
    while (processed-- > 0 && o->nfree < 8) { uint32_t b; unqueue(o->src, 1, &b); o->bufs[o->nfree++] = b; }
}
void al_out_queue(void *p, const int16_t *pcm, int frames, int channels, int rate, float gain) {
    ALOut *o = p;
    void (*queue)(uint32_t, int, const uint32_t *) = (void (*)(uint32_t, int, const uint32_t *))dlsym(al, "alSourceQueueBuffers");
    for (;;) {
        out_reclaim(o);
        if (o->nfree > 4) break;
        struct timespec t = {0, 2000000}; nanosleep(&t, NULL);
    }
    uint32_t b = o->bufs[--o->nfree];
    get_alBufferData()(b, channels == 1 ? 0x1101 : 0x1103, (void *)pcm, (uint32_t)(frames * channels * 2), (uint32_t)rate);
    queue(o->src, 1, &b);
    get_alSourcef()(o->src, 0x100A /* AL_GAIN */, gain);
    int state = 0; get_alGetSourcei()(o->src, 0x1010, &state);
    if (state != 0x1012) get_alSourcePlay()(o->src);
}
void al_out_stop(void *p, int flush) {
    ALOut *o = p;
    get_alSourceStop()(o->src);
    if (flush) { get_alSourcei()(o->src, 0x1009 /* AL_BUFFER */, 0); o->nfree = 8; }
    else out_reclaim(o);
}
void al_out_free(void *p) {
    ALOut *o = p;
    get_alSourceStop()(o->src);
    get_alDeleteSources()(1, &o->src);
    get_alDeleteBuffers()(8, o->bufs);
    free(o);
}
