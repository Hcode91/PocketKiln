// PocketKiln - the phone side of the Unity host (relic/UnityEngine.java, UnityGameActivity.java): the game's main
// thread, its window, sound through AAudio, and input coming in from the activity.
#include "shims_gl.h"
#include "corona_game.h"
#include "shiva_game.h"

#include <aaudio/AAudio.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <condition_variable>
#include <jni.h>
#include <pthread.h>
#include <sys/resource.h>

using namespace po;

namespace {
JavaVM *g_vm = nullptr;
jclass g_cls = nullptr;

struct Host {
    std::unique_ptr<UnityGame> game;
    GlState gl;
    std::mutex mx;
    std::condition_variable cv;
    // wanted by the activity; the game thread catches up and sets `have…`
    ANativeWindow *window = nullptr, *have_window = nullptr;
    int width = 0, height = 0, have_w = 0, have_h = 0, view_w = 0, view_h = 0;
    bool paused = true, have_paused = true, quit = false, ended = false;
    bool first_frame = false;
    AAudioStream *audio = nullptr;
    int rate = 0;
};
Host *g_host = nullptr;

std::mutex g_log_mx;
std::string g_head, g_tail;
void log_line(const std::string &line) {
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "unity: %s", line.c_str());
    std::lock_guard<std::mutex> lk(g_log_mx);
    std::string &d = g_head.size() < 48 * 1024 ? g_head : g_tail;
    d += line + "\n";
    if (g_tail.size() > 64 * 1024) g_tail.erase(0, g_tail.size() - 32 * 1024);
}

std::string jstr(JNIEnv *env, jstring s) {
    if (!s) return {};
    const char *c = env->GetStringUTFChars(s, nullptr);
    std::string r(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}

// Calls a static method of UnityEngine.java from any thread.
template <typename F> void to_java(const char *name, const char *sig, F call) {
    JNIEnv *env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    env->PushLocalFrame(32);  // the game's thread never returns to Java, which would free these
    if (jmethodID m = env->GetStaticMethodID(g_cls, name, sig)) call(env, m);
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
    env->PopLocalFrame(nullptr);
    if (attached) g_vm->DetachCurrentThread();
}

// Copies a Bitmap's pixels out, row by row, and frees it.
bool take_bitmap(JNIEnv *env, jobject b, UnityPlatform::Picture &out) {
    if (!b) return false;
    AndroidBitmapInfo i{};
    void *p = nullptr;
    bool ok = AndroidBitmap_getInfo(env, b, &i) == 0 && (i.format == ANDROID_BITMAP_FORMAT_RGBA_8888 || i.format == ANDROID_BITMAP_FORMAT_A_8) && AndroidBitmap_lockPixels(env, b, &p) == 0;
    if (ok) {
        out.width = static_cast<int>(i.width);
        out.height = static_cast<int>(i.height);
        out.alpha_only = i.format == ANDROID_BITMAP_FORMAT_A_8;
        size_t row = i.width * (out.alpha_only ? 1u : 4u);
        out.pixels.resize(row * i.height);
        for (uint32_t y = 0; y < i.height; y++) std::memcpy(&out.pixels[y * row], static_cast<const uint8_t *>(p) + y * i.stride, row);
        AndroidBitmap_unlockPixels(env, b);
    }
    env->CallVoidMethod(b, env->GetMethodID(env->GetObjectClass(b), "recycle", "()V"));
    return ok;
}
jbyteArray jbytes(JNIEnv *env, const std::vector<uint8_t> &d) {
    jbyteArray a = env->NewByteArray(static_cast<jsize>(d.size()));
    if (a) env->SetByteArrayRegion(a, 0, static_cast<jsize>(d.size()), reinterpret_cast<const jbyte *>(d.data()));
    return a;
}
// Text from a game: NewStringUTF only takes well-formed (modified) UTF-8, so it goes through UTF-16.
jstring jtext(JNIEnv *env, const std::string &s) {
    std::vector<jchar> u;
    for (size_t i = 0; i < s.size();) {
        auto c = static_cast<unsigned char>(s[i]);
        int n = c < 0x80 ? 0 : c >= 0xc2 && c < 0xe0 ? 1 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xf0 && c < 0xf5 ? 3 : -1;
        uint32_t v = n <= 0 ? c : c & (0x3f >> n);
        bool good = n >= 0 && i + static_cast<size_t>(n) < s.size();
        for (int k = 1; good && k <= n; k++) {
            auto d = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
            good = (d & 0xc0) == 0x80;
            v = v << 6 | (d & 0x3f);
        }
        if (!good) { u.push_back('?'); i++; continue; }
        if (v >= 0x10000) { v -= 0x10000; u.push_back(static_cast<jchar>(0xd800 | v >> 10)); u.push_back(static_cast<jchar>(0xdc00 | (v & 0x3ff))); }
        else u.push_back(static_cast<jchar>(v));
        i += static_cast<size_t>(n) + 1;
    }
    return env->NewString(u.data(), static_cast<jsize>(u.size()));
}

bool audio_open(Host &h, int rate, int frames) {
    AAudioStreamBuilder *b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, rate);
    AAudioStreamBuilder_setBufferCapacityInFrames(b, std::max(frames * 4, rate / 8));
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &h.audio);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { h.audio = nullptr; return false; }
    AAudioStream_setBufferSizeInFrames(h.audio, std::max(frames * 3, rate / 20));
    h.rate = rate;
    return AAudioStream_requestStart(h.audio) == AAUDIO_OK;
}
void audio_close(Host &h) {
    if (!h.audio) return;
    AAudioStream_requestStop(h.audio);
    AAudioStream_close(h.audio);
    h.audio = nullptr;
}
void audio_write(Host &h, const int16_t *p, int frames) {
    while (frames > 0) {
        aaudio_result_t n = h.audio ? AAudioStream_write(h.audio, p, frames, 500000000) : AAUDIO_ERROR_DISCONNECTED;
        if (n < 0) {  // headphones came or went: open the new output
            audio_close(h);
            if (!audio_open(h, h.rate, frames)) { usleep(static_cast<useconds_t>(1000000ll * frames / std::max(h.rate, 8000))); return; }
            continue;
        }
        if (n == 0) return;
        p += 2 * n;
        frames -= n;
    }
}

void *game_thread(void *) {
    Host &h = *g_host;
    UnityGame &g = *h.game;
    pthread_setname_np(pthread_self(), "UnityMain");
    setpriority(PRIO_PROCESS, 0, -8);
    bool ok = g.boot();
    while (ok) {
        std::unique_lock<std::mutex> lk(h.mx);
        // nothing to draw on, or in the background: wait
        h.cv.wait(lk, [&] {
            return h.quit || h.window != h.have_window || (h.window && (h.width != h.have_w || h.height != h.have_h)) ||
                   h.paused != h.have_paused || (h.have_window && !h.have_paused);
        });
        if (h.quit) break;
        bool pause = h.paused;
        ANativeWindow *w = h.window;
        int width = h.width, height = h.height, view_w = h.view_w, view_h = h.view_h;
        lk.unlock();
        if (pause && !h.have_paused) g.pause();
        if (w != h.have_window || (w && (width != h.have_w || height != h.have_h))) {
            if (h.have_window && w != h.have_window) g.surface(false, 0, 0);
            g.egl.window = w;
            if (w) g.view_size(view_w, view_h);
            if (w && w == h.have_window) g.resize(width, height);
            else if (w) g.surface(true, width, height);
        }
        if (!pause && h.have_paused && w) g.resume();
        lk.lock();
        ANativeWindow *old = h.have_window;
        h.have_window = w;
        h.have_w = width;
        h.have_h = height;
        // resuming needs a window; until there is one, stay "paused" so it is tried again
        h.have_paused = pause || (!w && h.have_paused);
        if (old && old != w) ANativeWindow_release(old);
        h.cv.notify_all();
        bool draw = h.have_window && !h.have_paused;
        lk.unlock();
        if (draw) {
            ok = g.frame();
            if (g.video_playing()) usleep(10000);
        } else if (g.rt.stop_reason != StopReason::None) ok = false;
        else if (!w && !pause) usleep(5000);
    }
    bool error = g.rt.stop_reason != StopReason::None;
    std::string why = error ? g.rt.stop_message : "";
    g.close();
    {
        std::lock_guard<std::mutex> lk(h.mx);
        h.ended = true;
    }
    h.cv.notify_all();
    to_java("ended", "(Ljava/lang/String;)V", [&](JNIEnv *env, jmethodID m) { env->CallStaticVoidMethod(g_cls, m, error ? env->NewStringUTF(why.c_str()) : nullptr); });
    return nullptr;
}
}  // namespace

#define FN(ret, name) extern "C" JNIEXPORT ret JNICALL Java_com_hcode91_pocketkiln_relic_UnityEngine_##name

FN(void, start)(JNIEnv *env, jclass cls, jstring engine, jstring apk, jstring dir, jstring pkg, jint version_code, jstring version_name, jobjectArray done, jint dpi, jstring model, jstring maker,
                jstring lang, jstring iso3, jstring country) {
    if (g_host) return;
    env->GetJavaVM(&g_vm);
    g_cls = static_cast<jclass>(env->NewGlobalRef(cls));
    g_host = new Host;
    Host &h = *g_host;
    if (jstr(env, engine) == "corona") h.game = std::make_unique<CoronaGame>(jstr(env, apk), jstr(env, dir));
    else if (jstr(env, engine) == "shiva") h.game = std::make_unique<ShivaGame>(jstr(env, apk), jstr(env, dir));
    else h.game = std::make_unique<UnityGame>(jstr(env, apk), jstr(env, dir));
    UnityGame &g = *h.game;
    g.package = jstr(env, pkg);
    g.version_code = version_code;
    g.version_name = jstr(env, version_name);
    g.rt.log_sink = log_line;
    g.rt.trace_faults = true;
    UnityPlatform &p = g.platform;
    p.dpi = dpi;
    for (jsize i = 0, n = env->GetArrayLength(done); i < n; i++) p.achievements_done.push_back(jstr(env, static_cast<jstring>(env->GetObjectArrayElement(done, i))));
    p.model = jstr(env, model);
    p.manufacturer = jstr(env, maker);
    p.language = jstr(env, lang);
    p.locale_iso3 = jstr(env, iso3);
    p.country = jstr(env, country);
    g.gl_setup = [&h](Runtime &rt) { register_gl(rt, h.gl); };
    g.egl.before_swap = [&h] {
        if (h.first_frame) return;
        h.first_frame = true;
        to_java("firstFrame", "()V", [](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m); });
    };
    p.audio_open = [&h](int rate, int frames) { return audio_open(h, rate, frames); };
    p.audio_write = [&h](const int16_t *s, int n) { audio_write(h, s, n); };
    p.audio_close = [&h] { audio_close(h); };
    p.vibrate = [](int ms) { to_java("vibrate", "(I)V", [ms](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m, ms); }); };
    p.open_url = [](const std::string &u) { to_java("openUrl", "(Ljava/lang/String;)V", [&u](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m, e->NewStringUTF(u.c_str())); }); };
    p.stop_video = [] { to_java("stopVideo", "()V", [](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m); }); };
    p.achievement = [](const std::string &id, float percent, bool absolute) {
        to_java("achievement", "(Ljava/lang/String;FZ)V", [&](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m, e->NewStringUTF(id.c_str()), static_cast<double>(percent), absolute); });
    };
    p.show_achievements = [] { to_java("showAchievements", "()V", [](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m); }); };
    p.media = [](const std::string &op, int id, const std::string &path, float volume, bool loop, float pitch) {
        int r = 0;
        to_java("media", "(Ljava/lang/String;ILjava/lang/String;FZF)I", [&](JNIEnv *e, jmethodID m) {
            r = e->CallStaticIntMethod(g_cls, m, e->NewStringUTF(op.c_str()), id, e->NewStringUTF(path.c_str()), static_cast<double>(volume), loop, static_cast<double>(pitch));
        });
        return r;
    };
    p.decode_picture = [](const std::vector<uint8_t> &file, int sample, UnityPlatform::Picture &out) {
        bool ok = false;
        to_java("picture", "([BI)Landroid/graphics/Bitmap;", [&](JNIEnv *e, jmethodID m) {
            jobject b = e->CallStaticObjectMethod(g_cls, m, jbytes(e, file), sample);
            if (!e->ExceptionCheck()) ok = take_bitmap(e, b, out);
        });
        return ok;
    };
    p.draw_text = [](const UnityPlatform::Text &t, UnityPlatform::Picture &out) {
        bool ok = false;
        to_java("text", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;FZIIILjava/lang/String;)Landroid/graphics/Bitmap;", [&](JNIEnv *e, jmethodID m) {
            jobject b = e->CallStaticObjectMethod(g_cls, m, jtext(e, t.text), jtext(e, t.font), jtext(e, t.font_file), static_cast<double>(t.size), t.bold, t.wrap, t.clip_width,
                                                  t.clip_height, jtext(e, t.align));
            if (!e->ExceptionCheck()) ok = take_bitmap(e, b, out);
        });
        return ok;
    };
    p.digest = [](const std::string &kind, const std::string &key, const std::vector<uint8_t> &data) {
        std::vector<uint8_t> out;
        to_java("digest", "(Ljava/lang/String;Ljava/lang/String;[B)[B", [&](JNIEnv *e, jmethodID m) {
            auto r = static_cast<jbyteArray>(e->CallStaticObjectMethod(g_cls, m, jtext(e, kind), jtext(e, key), jbytes(e, data)));
            if (e->ExceptionCheck() || !r) return;
            out.resize(static_cast<size_t>(e->GetArrayLength(r)));
            e->GetByteArrayRegion(r, 0, static_cast<jsize>(out.size()), reinterpret_cast<jbyte *>(out.data()));
        });
        return out;
    };
    p.show_alert = [](const std::string &title, const std::string &text, const std::vector<std::string> &buttons) {
        to_java("alert", "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)V", [&](JNIEnv *e, jmethodID m) {
            jobjectArray b = e->NewObjectArray(static_cast<jsize>(buttons.size()), e->FindClass("java/lang/String"), nullptr);
            for (size_t i = 0; i < buttons.size(); i++) e->SetObjectArrayElement(b, static_cast<jsize>(i), jtext(e, buttons[i]));
            e->CallStaticVoidMethod(g_cls, m, jtext(e, title), jtext(e, text), b);
        });
    };
    p.scene = [](int n) { to_java("scene", "(I)V", [n](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m, n); }); };
    p.set_screen_size = [](int w, int h2) { to_java("screenSize", "(II)V", [w, h2](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m, w, h2); }); };
    p.play_video = [](const UnityPlatform::Video &v) {
        to_java("playVideo", "(Ljava/lang/String;JJIII)V", [&v](JNIEnv *e, jmethodID m) {
            e->CallStaticVoidMethod(g_cls, m, e->NewStringUTF(v.path.c_str()), static_cast<jlong>(v.offset), static_cast<jlong>(v.length),
                                    static_cast<jint>(v.background), v.control, v.scaling);
        });
    };
    p.show_keyboard = [](const std::string &text, int, bool multiline, bool secure, const std::string &hint) {
        to_java("showKeyboard", "(Ljava/lang/String;Ljava/lang/String;ZZ)V", [&](JNIEnv *e, jmethodID m) {
            e->CallStaticVoidMethod(g_cls, m, e->NewStringUTF(text.c_str()), e->NewStringUTF(hint.c_str()), multiline, secure);
        });
    };
    p.hide_keyboard = [] { to_java("hideKeyboard", "()V", [](JNIEnv *e, jmethodID m) { e->CallStaticVoidMethod(g_cls, m); }); };

    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8 << 20);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    pthread_create(&t, &a, game_thread, nullptr);
    pthread_attr_destroy(&a);
}

// The window, or null when it's going away: then this returns only once the game has let go of it.
FN(void, surface)(JNIEnv *env, jclass, jobject surface, jint w, jint h_, jint view_w, jint view_h) {
    if (!g_host) return;
    Host &h = *g_host;
    ANativeWindow *win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    std::unique_lock<std::mutex> lk(h.mx);
    if (win && win == h.window) { ANativeWindow_release(win); win = h.window; }
    else if (h.window && h.window != h.have_window) ANativeWindow_release(h.window);
    h.window = win;
    h.width = w;
    h.height = h_;
    h.view_w = view_w;
    h.view_h = view_h;
    h.cv.notify_all();
    if (!win) h.cv.wait_for(lk, std::chrono::seconds(4), [&] { return h.ended || !h.have_window; });
}

FN(void, pause)(JNIEnv *, jclass, jboolean paused) {
    if (!g_host) return;
    Host &h = *g_host;
    std::unique_lock<std::mutex> lk(h.mx);
    h.paused = paused;
    h.cv.notify_all();
    if (paused) h.cv.wait_for(lk, std::chrono::seconds(4), [&] { return h.ended || h.have_paused; });
}

FN(void, quit)(JNIEnv *, jclass) {
    if (!g_host) return;
    Host &h = *g_host;
    std::unique_lock<std::mutex> lk(h.mx);
    h.quit = true;
    h.cv.notify_all();
    h.cv.wait_for(lk, std::chrono::seconds(4), [&] { return h.ended; });
}

FN(void, touch)(JNIEnv *env, jclass, jint action, jint index, jintArray ids, jfloatArray xyp, jlong time) {
    if (!g_host) return;
    jint n = env->GetArrayLength(ids);
    std::vector<jint> id(static_cast<size_t>(n));
    std::vector<jfloat> v(static_cast<size_t>(n) * 3);
    env->GetIntArrayRegion(ids, 0, n, id.data());
    env->GetFloatArrayRegion(xyp, 0, n * 3, v.data());
    std::vector<UnityGame::Touch> t;
    for (size_t i = 0; i < id.size(); i++) t.push_back({id[i], v[i * 3], v[i * 3 + 1], v[i * 3 + 2]});
    g_host->game->touch(action, index, t, time);
}

FN(void, key)(JNIEnv *, jclass, jint device, jint action, jint code, jint unicode, jint repeat, jlong time) {
    if (g_host) g_host->game->key(device, action, code, unicode, repeat, time);
}

FN(void, joystick)(JNIEnv *env, jclass, jint device, jintArray axes, jfloatArray values, jlong time) {
    if (!g_host) return;
    jint n = env->GetArrayLength(axes);
    std::vector<jint> a(static_cast<size_t>(n));
    std::vector<jfloat> v(static_cast<size_t>(n));
    env->GetIntArrayRegion(axes, 0, n, a.data());
    env->GetFloatArrayRegion(values, 0, n, v.data());
    std::vector<std::pair<int, float>> p;
    for (size_t i = 0; i < a.size(); i++) p.emplace_back(a[i], v[i]);
    g_host->game->joystick(device, p, time);
}

// Connected controllers. axes[i]: axis, min, max, flat, fuzz for each axis of controller i.
FN(void, pads)(JNIEnv *env, jclass, jintArray ids, jobjectArray names, jobjectArray descriptors, jintArray sources, jobjectArray axes) {
    if (!g_host) return;
    jint n = env->GetArrayLength(ids);
    std::vector<UnityPad> out;
    for (jint i = 0; i < n; i++) {
        UnityPad p;
        jint id = 0, src = 0;
        env->GetIntArrayRegion(ids, i, 1, &id);
        env->GetIntArrayRegion(sources, i, 1, &src);
        p.id = id;
        p.sources = src;
        auto name = static_cast<jstring>(env->GetObjectArrayElement(names, i));
        auto desc = static_cast<jstring>(env->GetObjectArrayElement(descriptors, i));
        auto ax = static_cast<jfloatArray>(env->GetObjectArrayElement(axes, i));
        p.name = jstr(env, name);
        p.descriptor = jstr(env, desc);
        std::vector<jfloat> v(static_cast<size_t>(env->GetArrayLength(ax)));
        env->GetFloatArrayRegion(ax, 0, static_cast<jsize>(v.size()), v.data());
        for (size_t k = 0; k + 4 < v.size(); k += 5) p.axes.push_back({static_cast<int>(v[k]), v[k + 1], v[k + 2], v[k + 3], v[k + 4]});
        out.push_back(p);
        env->DeleteLocalRef(name);
        env->DeleteLocalRef(desc);
        env->DeleteLocalRef(ax);
    }
    g_host->game->pads(out);
}

FN(void, text)(JNIEnv *env, jclass, jstring s, jboolean done, jboolean canceled) { if (g_host) g_host->game->text_input(jstr(env, s), done, canceled); }
FN(void, alertResult)(JNIEnv *, jclass, jint button) { if (g_host) g_host->game->alert_result(button); }
FN(void, videoFinished)(JNIEnv *, jclass) { if (g_host) g_host->game->video_finished(); }

FN(jstring, log)(JNIEnv *env, jclass) {
    std::string s;
    {
        std::lock_guard<std::mutex> lk(g_log_mx);
        s = g_tail.empty() ? g_head : g_head + "\n[... skipped ...]\n\n" + g_tail;
    }
    for (char &c : s) if (static_cast<unsigned char>(c) >= 0x80) c = '?';  // NewStringUTF is strict about encodings
    return env->NewStringUTF(s.c_str());
}
