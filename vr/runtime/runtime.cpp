// A headset for games that have none to look for: the OpenXR runtime a converted Quest game finds in place of the
// loader it came with (lib/arm64-v8a/libopenxr_loader.so). It draws the left eye's picture on the phone's screen and
// gives the game a head and two controllers moved by touch or by hands seen by the camera (controls.cpp).
// Written from the OpenXR specification. OpenGL ES games are shown from here, Vulkan ones from vulkan.inc.
#include "controls.h"
#include "hand.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <time.h>
#include <dlfcn.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/surface_texture.h>
#include <android/surface_texture_jni.h>
#include <jni.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "KilnVR", __VA_ARGS__)
#else
#include <cstdio>
#define LOG(...) (fprintf(stderr, "KilnVR: "), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
void kilnTestPicture(int, int);
#include <vulkan/vulkan.h>
void kilnTestVulkan(VkPhysicalDevice, VkDevice, VkQueue, uint32_t, VkImage, VkFormat, int, int);
struct ANativeWindow;
#undef EGL_WINDOW_BIT
#define EGL_WINDOW_BIT EGL_PBUFFER_BIT
#endif
#define XR_USE_GRAPHICS_API_OPENGL_ES
#ifdef __ANDROID__
#define XR_USE_PLATFORM_ANDROID
#else
#define XR_USE_PLATFORM_EGL
#endif
#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_TIMESPEC
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include <cstddef>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace vr;

namespace {

// ------------------------------------------------------------------ what the phone tells us
Controls controls;
std::mutex lock;                         // everything below that is reached from more than one thread
std::atomic<int> screenW{2340}, screenH{1080}, quality{1080}, hz{60};
std::atomic<bool> bareHands{false};      // played with bare hands: no controllers
std::atomic<bool> arms{false};   // walked by pushing off with the hands
std::atomic<bool> vulkan{false};         // the game is made for Vulkan headsets
std::atomic<uint64_t> framesShown{0};
std::atomic<int> state{0};               // 0 nothing asked for a headset yet, 1 started, 2 drawing, 3 wants Vulkan
std::atomic<float> buzz[2];
ANativeWindow *window = nullptr;         // guarded by windowLock
std::mutex windowLock;
std::atomic<int> windowSerial{0};

XrTime now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }

// ------------------------------------------------------------------ objects
struct Action { XrActionType type; std::string name; std::vector<XrPath> subs; };
struct ActionSet { std::string name; };
struct Space { int kind; Pose offset; int hand = -1; bool aim = false; };   // kind: XrReferenceSpaceType, or -1 for a controller
struct VkPics;
struct Swapchain { std::vector<GLuint> tex; int w, h, layers, faces; int64_t format; uint32_t next = 0, last = 0; std::deque<uint32_t> held; bool depth; int samples; std::unique_ptr<VkPics> vk; };   // tex: OpenGL's names, or just counted when vk has the pictures
struct Session {
    EGLDisplay display = EGL_NO_DISPLAY; EGLConfig config = nullptr; EGLContext context = EGL_NO_CONTEXT;
    XrSessionState state = XR_SESSION_STATE_IDLE; bool running = false, exiting = false;
    XrTime nextFrame = 0;
    bool vulkan = false;
};
struct Binding { XrAction action; int hand; std::string part; };   // part: "input/trigger/value"

bool instanceMade = false;
int instanceDummy;
std::unique_ptr<Session> session;
std::deque<XrEventDataBuffer> events;
std::vector<std::string> paths{""};
std::map<std::string, XrPath> pathIds;
std::map<XrPath, std::vector<XrActionSuggestedBinding>> suggested;
std::vector<Binding> bindings;
XrPath profile = 0;
bool attached = false;
int appSpace = XR_REFERENCE_SPACE_TYPE_STAGE; Pose appOffset;   // what the game measures its eyes from
Frame frame, before;                     // the pose of this frame, and the one before it
std::map<std::pair<XrAction, int>, std::pair<std::vector<float>, bool>> states;   // value(s), changed
float rate = 60;

XrPath pathOf(const std::string &s) {
    auto it = pathIds.find(s);
    if (it != pathIds.end()) return it->second;
    paths.push_back(s);
    return pathIds[s] = paths.size() - 1;
}
template <class T> void sendEvent(const T &e) { XrEventDataBuffer b{}; memcpy(&b, &e, sizeof(T)); events.push_back(b); }
void toState(XrSessionState s) {
    session->state = s;
    XrEventDataSessionStateChanged e{XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
    e.session = (XrSession)session.get(); e.state = s; e.time = now();
    sendEvent(e);
}
XrResult fill(uint32_t cap, uint32_t *n, uint32_t have) {
    if (!n) return XR_ERROR_VALIDATION_FAILURE;
    *n = have;
    return cap && cap < have ? XR_ERROR_SIZE_INSUFFICIENT : XR_SUCCESS;
}
XrResult text(const std::string &s, uint32_t cap, uint32_t *n, char *out) {
    XrResult r = fill(cap, n, s.size() + 1);
    if (r == XR_SUCCESS && cap && out) memcpy(out, s.c_str(), s.size() + 1);
    return r;
}
Pose from(const XrPosef &p) { return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}}; }
XrPosef to(const Pose &p) { return {{p.q.x, p.q.y, p.q.z, p.q.w}, {p.p.x, p.p.y, p.p.z}}; }

/** Half the picture's width and height at one metre: a 62 degree tall view (70 over a small world close by), as wide as the screen's shape makes it. */
void viewSize(float &tw, float &th) { th = bareHands ? .70f : .60f; tw = th * std::max(1, screenW.load()) / std::max(1, screenH.load()); }

// ------------------------------------------------------------------ extensions
const char *const EXTENSIONS[] = {
    XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME, "XR_KHR_android_create_instance", "XR_KHR_loader_init", "XR_KHR_loader_init_android",
    "XR_KHR_android_thread_settings", XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME, XR_EXT_LOCAL_FLOOR_EXTENSION_NAME,
    XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME, XR_FB_COLOR_SPACE_EXTENSION_NAME,
    XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME, XR_EXT_USER_PRESENCE_EXTENSION_NAME,
};
/** Meta's own plugin is in the game: it only works with a runtime and a headset that it knows by name. */
bool metaPlugin = false;
const char *const VULKAN_EXTENSIONS[] = {"XR_KHR_vulkan_enable", "XR_KHR_vulkan_enable2", XR_FB_FOVEATION_EXTENSION_NAME, XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME, XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME};
const std::vector<const char *> &extensions();

// ------------------------------------------------------------------ showing the picture
constexpr const char *VERTEX = R"(#version 300 es
uniform mat4 at; uniform vec4 part; out vec2 uv;
void main() { vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1); uv = part.xy + c * part.zw; gl_Position = at * vec4(c - .5, 0., 1.); })";
std::string fragment(bool array, bool encode) {
    return std::string("#version 300 es\nprecision highp float; precision highp sampler2DArray;\nin vec2 uv; out vec4 c; uniform float layer;\n") +
        (array ? "uniform sampler2DArray t;\n" : "uniform sampler2D t;\n") +
        "void main() { c = " + (array ? "texture(t, vec3(uv, layer))" : "texture(t, uv)") + ";\n" +
        (encode ? "c.rgb = mix(c.rgb * 12.92, 1.055 * pow(max(c.rgb, vec3(0.)), vec3(1. / 2.4)) - .055, step(.0031308, c.rgb));\n" : "") + "}";
}
// Where a game shows the room behind its world, the player chooses what is there: a night or a day sky, which turn with the
// head, or the real room through the phone's back camera (VrRoom.java gives its pictures as a SurfaceTexture).
enum Behind { NIGHT = 0, DAY = 1, ROOM = 2 };            // the same numbers as VrSettings.java
std::atomic<int> behind{NIGHT};
constexpr const char *SKY = R"(#version 300 es
precision highp float; in vec2 uv; out vec4 c; uniform vec3 x, y, z; uniform float day;
float h(vec3 p) { p = fract(p * vec3(.1031, .1030, .0973)); p += dot(p, p.yxz + 33.33); return fract((p.x + p.y) * p.z); }
void main() {
    vec3 d = normalize(x * (uv.x * 2. - 1.) + y * (uv.y * 2. - 1.) + z);
    if (day > .5) {
        vec3 up = mix(vec3(.87, .96, .97), mix(vec3(.60, .69, .84), vec3(.37, .44, .59), smoothstep(.15, .9, d.y)), smoothstep(.0, .28, d.y));
        c = vec4(mix(mix(vec3(.43, .42, .43), vec3(.39, .37, .35), smoothstep(0., -.5, d.y)), up, smoothstep(-.035, .01, d.y)), 1.);
        return;
    }
    vec3 g = d * 90., i = floor(g); float s = h(i), r = length(fract(g) - .5);
    vec3 sky = mix(vec3(.050, .062, .098), vec3(.018, .022, .042), smoothstep(-.7, .6, d.y));
    c = vec4(sky + step(.985, s) * smoothstep(.30, .0, r) * (.25 + .5 * fract(s * 977.)), 1.);
})";
constexpr const char *CAMERA = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float; uniform samplerExternalOES t; uniform mat4 st; uniform vec4 fit; in vec2 uv; out vec4 c;
void main() { vec2 s = uv - .5; c = vec4(texture(t, (st * vec4(vec2(dot(s, fit.xy), dot(s, fit.zw)) + .5, 0., 1.)).xy).rgb, 1.); })";
GLuint skyProgram = 0, cameraProgram = 0;

struct Show {
    EGLSurface surface = EGL_NO_SURFACE; int serial = -1; EGLConfig config = nullptr;
    GLuint program[4] = {}, vao = 0, sampler = 0;
    bool failed = false;
} show;

GLuint compile(GLenum type, const std::string &src) {
    GLuint s = glCreateShader(type); const char *p = src.c_str();
    glShaderSource(s, 1, &p, nullptr); glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512] = ""; glGetShaderInfoLog(s, sizeof log, nullptr, log); LOG("shader: %s", log); }
    return s;
}
GLuint programFor(bool array, bool encode) {
    GLuint &p = show.program[array * 2 + encode];
    if (p) return p;
    GLuint v = compile(GL_VERTEX_SHADER, VERTEX), f = compile(GL_FRAGMENT_SHADER, fragment(array, encode));
    p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
    glDeleteShader(v); glDeleteShader(f);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) LOG("the picture's program didn't link");
    return p;
}

/** A window of the same kind as the game's own drawing, so its context can draw there too. */
EGLConfig windowConfig(EGLDisplay d, EGLContext c) {
    EGLint id = 0, n = 0, type = 0; EGLConfig cfg = nullptr;
    eglQueryContext(d, c, EGL_CONFIG_ID, &id);
    if (id) { const EGLint a[]{EGL_CONFIG_ID, id, EGL_NONE}; eglChooseConfig(d, a, &cfg, 1, &n); if (n) eglGetConfigAttrib(d, cfg, EGL_SURFACE_TYPE, &type); }
    if (n && type & EGL_WINDOW_BIT) return cfg;
    const EGLint a[]{EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    n = 0; eglChooseConfig(d, a, &cfg, 1, &n);
    return n ? cfg : nullptr;
}

/** What the game had set, put back when the picture has been drawn. */
struct Kept {
    GLint program, vao, active, tex, texArray, sampler, draw, read, view[4], scissor[4]; GLboolean mask[4], depthMask; GLboolean on[7];
    static constexpr GLenum CAPS[7] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_RASTERIZER_DISCARD, GL_SAMPLE_ALPHA_TO_COVERAGE};
    Kept() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao); glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex); glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &texArray); glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_VIEWPORT, view); glGetIntegerv(GL_SCISSOR_BOX, scissor); glGetBooleanv(GL_COLOR_WRITEMASK, mask); glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        for (int i = 0; i < 7; ++i) on[i] = glIsEnabled(CAPS[i]), glDisable(CAPS[i]);
    }
    void restore() {
        glUseProgram(program); glBindVertexArray(vao); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex); glBindTexture(GL_TEXTURE_2D_ARRAY, texArray); glBindSampler(0, sampler);
        glActiveTexture(active); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw); glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        glViewport(view[0], view[1], view[2], view[3]); glScissor(scissor[0], scissor[1], scissor[2], scissor[3]); glColorMask(mask[0], mask[1], mask[2], mask[3]); glDepthMask(depthMask);
        for (int i = 0; i < 7; ++i) if (on[i]) glEnable(CAPS[i]);
    }
};

void quad(const XrSwapchainSubImage &sub, const float *matrix) {
    auto *c = (Swapchain *)sub.swapchain;
    if (!c || c->tex.empty() || c->samples > 1) return;
    bool array = c->layers > 1, encode = c->format == GL_SRGB8_ALPHA8;
    GLuint p = programFor(array, encode);
    glUseProgram(p);
    glUniformMatrix4fv(glGetUniformLocation(p, "at"), 1, GL_FALSE, matrix);
    const XrRect2Di &r = sub.imageRect;
    glUniform4f(glGetUniformLocation(p, "part"), (float)r.offset.x / c->w, (float)r.offset.y / c->h, (float)r.extent.width / c->w, (float)r.extent.height / c->h);
    glUniform1f(glGetUniformLocation(p, "layer"), sub.imageArrayIndex);
    glUniform1i(glGetUniformLocation(p, "t"), 0);
    glBindTexture(array ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D, c->tex[c->last]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

GLuint link(const char *fragment) {
    GLuint v = compile(GL_VERTEX_SHADER, VERTEX), f = compile(GL_FRAGMENT_SHADER, fragment), p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p); glDeleteShader(v); glDeleteShader(f);
    return p;
}
#ifdef __ANDROID__
// guarded by windowLock
ASurfaceTexture *roomNext = nullptr, *room = nullptr;     // given by the phone's side; being shown
bool roomNew = false;
int roomTurn = 0, roomW = 1, roomH = 1;                   // how far the screen is turned (quarters), the picture's size held upright
GLuint roomTexture = 0;
/** The camera's picture over the whole screen, or false while there is none. */
bool camera(int w, int h) {
    if (roomNew) {
        if (room) { ASurfaceTexture_detachFromGLContext(room); ASurfaceTexture_release(room); }
        room = roomNext; roomNext = nullptr; roomNew = false; roomTexture = 0;
        if (room) {
            glGenTextures(1, &roomTexture);
            if (ASurfaceTexture_attachToGLContext(room, roomTexture)) LOG("the camera's pictures can't be drawn here");
        }
    }
    if (!room) return false;
    GLint was = 0; glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &was);
    bool ok = !ASurfaceTexture_updateTexImage(room) && ASurfaceTexture_getTimestamp(room) != 0;
    if (ok) {
        if (!cameraProgram) cameraProgram = link(CAMERA);
        const float full[16]{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; float st[16], fit[4];
        ASurfaceTexture_getTransformMatrix(room, st); cover(roomTurn, (float)w / h, (float)roomW / roomH, fit);
        glUseProgram(cameraProgram); glBindTexture(GL_TEXTURE_EXTERNAL_OES, roomTexture); glBindSampler(0, 0); glDisable(GL_BLEND);
        glUniformMatrix4fv(glGetUniformLocation(cameraProgram, "at"), 1, GL_FALSE, full); glUniform4f(glGetUniformLocation(cameraProgram, "part"), 0, 0, 1, 1);
        glUniformMatrix4fv(glGetUniformLocation(cameraProgram, "st"), 1, GL_FALSE, st); glUniform4fv(glGetUniformLocation(cameraProgram, "fit"), 1, fit); glUniform1i(glGetUniformLocation(cameraProgram, "t"), 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindSampler(0, show.sampler);
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, was);
    return ok;
}
#else
bool camera(int, int) { return false; }
#endif
/** What is behind a game's world. */
void backdrop(const Pose &head, float tw, float th, int w, int h) {
    if (camera(w, h) && behind == ROOM) return;
    if (!skyProgram) skyProgram = link(SKY);
    const float full[16]{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    V3 x = rot(head.q, {tw, 0, 0}), y = rot(head.q, {0, th, 0}), z = rot(head.q, {0, 0, -1});
    auto at = [](const char *n) { return glGetUniformLocation(skyProgram, n); };
    glUseProgram(skyProgram);
    glUniformMatrix4fv(at("at"), 1, GL_FALSE, full); glUniform4f(at("part"), 0, 0, 1, 1); glUniform1f(at("day"), behind == DAY ? 1 : 0);
    glUniform3f(at("x"), x.x, x.y, x.z); glUniform3f(at("y"), y.x, y.y, y.z); glUniform3f(at("z"), z.x, z.y, z.z);
    glDisable(GL_BLEND);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

Pose spacePose(const Space &s, bool &tracked, const Frame &f) {
    Pose base{{}, {0, 0, 0}};
    if (s.kind == -1) { tracked = f.hand[s.hand].tracked; base = s.aim ? f.hand[s.hand].aim : f.hand[s.hand].grip; }
    else if (s.kind == XR_REFERENCE_SPACE_TYPE_VIEW) base = f.head;
    else if (s.kind == XR_REFERENCE_SPACE_TYPE_LOCAL) base.p.y = Controls::HEAD;
    return base * s.offset;
}

/** Where a layer goes on the screen, and its picture; null for a kind that isn't shown. */
const XrSwapchainSubImage *placed(const XrCompositionLayerBaseHeader *l, const Frame &at, float tw, float th, float *mat) {
    if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
        auto *p = (const XrCompositionLayerProjection *)l;
        const float full[16]{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(mat, full, sizeof full);
        return p->viewCount ? &p->views[0].subImage : nullptr;
    }
    if (l->type != XR_TYPE_COMPOSITION_LAYER_QUAD) return nullptr;
    auto *q = (const XrCompositionLayerQuad *)l;
    bool ok = true;
    Pose m = inverse(at.head) * (q->space ? spacePose(*(Space *)q->space, ok, at) : Pose{}) * from(q->pose);
    V3 x = rot(m.q, {q->size.width, 0, 0}), y = rot(m.q, {0, q->size.height, 0});
    const float panel[16]{x.x / tw, x.y / th, 0, -x.z, y.x / tw, y.y / th, 0, -y.z, 0, 0, 0, 0, m.p.x / tw, m.p.y / th, 0, -m.p.z};
    memcpy(mat, panel, sizeof panel);
    return &q->subImage;
}
VkInstance madeInstance = VK_NULL_HANDLE;                  // made for the game by CreateVulkanInstanceKHR

void present(const XrFrameEndInfo *info, const Frame &at) {
    Session &s = *session;
    EGLContext was = eglGetCurrentContext(); EGLSurface wasDraw = eglGetCurrentSurface(EGL_DRAW), wasRead = eglGetCurrentSurface(EGL_READ);
    EGLDisplay d = s.display; EGLContext c = was != EGL_NO_CONTEXT ? was : s.context;
    std::lock_guard<std::mutex> hold(windowLock);
    if (show.serial != windowSerial) {
        if (show.surface != EGL_NO_SURFACE) { eglDestroySurface(d, show.surface); show.surface = EGL_NO_SURFACE; }
        show.serial = windowSerial;
        if (window) {
            if (!show.config) show.config = windowConfig(d, c);
#ifdef __ANDROID__
            show.surface = eglCreateWindowSurface(d, show.config, (EGLNativeWindowType)window, nullptr);
#else
            const EGLint *wh = (const EGLint *)window, size[]{EGL_WIDTH, wh[0], EGL_HEIGHT, wh[1], EGL_NONE};
            show.surface = eglCreatePbufferSurface(d, show.config, size);
#endif
            if (show.surface == EGL_NO_SURFACE) LOG("no drawing surface: 0x%x", eglGetError());
        }
    }
    if (show.surface == EGL_NO_SURFACE) return;
    if (!eglMakeCurrent(d, show.surface, show.surface, c)) {
        if (!show.failed) LOG("can't draw on the screen: 0x%x", eglGetError());
        show.failed = true;
        eglMakeCurrent(d, wasDraw, wasRead, was);
        return;
    }
    show.failed = false;
    eglSwapInterval(d, 0);                                     // xrWaitFrame already keeps time
    Kept kept;
    if (!show.vao) { glGenVertexArrays(1, &show.vao); glGenSamplers(1, &show.sampler);
        for (GLenum f : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glSamplerParameteri(show.sampler, f, GL_LINEAR);
        for (GLenum f : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glSamplerParameteri(show.sampler, f, GL_CLAMP_TO_EDGE); }
    EGLint w = 1, h = 1; eglQuerySurface(d, show.surface, EGL_WIDTH, &w); eglQuerySurface(d, show.surface, EGL_HEIGHT, &h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0); glViewport(0, 0, w, h); glColorMask(1, 1, 1, 1); glDepthMask(0);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glBindVertexArray(show.vao); glBindSampler(0, show.sampler);
    float tw, th; viewSize(tw, th);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader *l = info->layers[i];
        if (!l) continue;
        if ((int)l->type == XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB) { backdrop(at.head, tw, th, w, h); continue; }
        if (l->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) {
            glEnable(GL_BLEND);
            glBlendFunc(l->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT ? GL_SRC_ALPHA : GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        } else glDisable(GL_BLEND);
        float mat[16]; const XrSwapchainSubImage *sub = placed(l, at, tw, th, mat);
        if (sub) quad(*sub, mat);
    }
#ifndef __ANDROID__
    ::kilnTestPicture(w, h);
#endif
    kept.restore();
    if (!eglSwapBuffers(d, show.surface)) { LOG("showing a picture failed: 0x%x", eglGetError()); show.serial = -1; }
    else ++framesShown;
    // back to the game's own surface: its default framebuffer goes with it
    if (was != EGL_NO_CONTEXT) eglMakeCurrent(d, wasDraw, wasRead, was);
    else eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

// ------------------------------------------------------------------ the controllers
/** What a control reads now: one number, or two for a stick. */
std::vector<float> control(int hand, const std::string &part) {
    const Hand &h = frame.hand[hand]; uint32_t b = frame.buttons;
    auto down = [&](uint32_t bit) { return std::vector<float>{b & bit ? 1.f : 0.f}; };
    auto is = [&](const char *p) { return part.compare(0, strlen(p), p) == 0; };
    if (is("input/trigger/touch") || is("input/trigger/proximity") || is("input/trigger_proximity")) return {1};   // a finger rests on it: hands look closed, not pointing
    if (is("input/trigger")) return {h.trigger};
    if (is("input/squeeze")) return {h.squeeze};
    if (is("input/thumbstick/x")) return {frame.stick[hand][0]};
    if (is("input/thumbstick/y")) return {frame.stick[hand][1]};
    if (is("input/thumbstick/click")) return down(hand ? CLICK_R : CLICK_L);
    if (is("input/thumbstick/touch")) return {std::hypot(frame.stick[hand][0], frame.stick[hand][1]) > .05f ? 1.f : 0.f};
    if (is("input/thumbstick")) return {frame.stick[hand][0], frame.stick[hand][1]};
    if (is("input/a/")) return down(BTN_A);
    if (is("input/b/")) return down(BTN_B);
    if (is("input/x/")) return down(BTN_X);
    if (is("input/y/")) return down(BTN_Y);
    if (is("input/menu")) return down(BTN_MENU);
    if (is("input/select")) return {h.trigger};
    if (is("input/thumbrest") || is("input/thumb_resting")) return {0};
    return {0};
}

const char *const PROFILES[] = {"/interaction_profiles/oculus/touch_controller", "/interaction_profiles/meta/touch_controller_plus",
    "/interaction_profiles/meta/touch_plus_controller", "/interaction_profiles/facebook/touch_controller_pro",
    "/interaction_profiles/meta/touch_pro_controller", "/interaction_profiles/khr/simple_controller"};

void chooseProfile() {
    profile = 0; bindings.clear();
    for (const char *p : PROFILES) {
        auto it = suggested.find(pathOf(p));
        if (it == suggested.end() || it->second.empty()) continue;
        profile = it->first;
        for (auto &b : it->second) {
            const std::string &s = paths[b.binding];
            int hand = s.compare(0, 15, "/user/hand/left") == 0 && s.size() > 16 ? 0 : s.compare(0, 16, "/user/hand/right") == 0 && s.size() > 17 ? 1 : -1;
            if (hand >= 0) bindings.push_back({b.action, hand, s.substr(hand ? 17 : 16)});
        }
        LOG("controllers: %s, %d controls", p, (int)bindings.size());
        return;
    }
    LOG("the game has no controls for a Touch controller");
}
int handOf(XrPath p) { return p == 0 || p >= paths.size() ? -1 : paths[p] == "/user/hand/left" ? 0 : paths[p] == "/user/hand/right" ? 1 : -2; }

/** An action's value for one hand (-1: whichever is pressed most). */
bool actionValue(XrAction a, int hand, std::vector<float> &v, bool &changed) {
    bool found = false; float best = -1; changed = false; v = {0, 0};
    for (int h = 0; h < 2; ++h) {
        if (hand >= 0 && h != hand) continue;
        auto it = states.find({a, h});
        if (it == states.end()) continue;
        found = true;
        float size = 0; for (float x : it->second.first) size += x * x;
        if (size > best) { best = size; v = it->second.first; changed = it->second.second; }
    }
    v.resize(2);
    return found;
}

// ------------------------------------------------------------------ OpenXR, function by function
#define XR XRAPI_ATTR XrResult XRAPI_CALL
#define NEED(x) if (!(x)) return XR_ERROR_HANDLE_INVALID
#define HOLD std::lock_guard<std::mutex> hold(lock)

#include "vulkan.inc"
#include "bare.inc"
#include "game.inc"

/** What this game may use. Bare hands are only offered to a game that is played with them: others would put the controllers away. */
const std::vector<const char *> &extensions() {
    static std::vector<const char *> all[4]; static std::once_flag once;
    std::call_once(once, [] {
        for (int k = 0; k < 4; ++k) {
            all[k].assign(std::begin(EXTENSIONS), std::end(EXTENSIONS));
            if (k & 1) all[k].insert(all[k].end(), std::begin(BARE_EXTENSIONS), std::end(BARE_EXTENSIONS));
            if (k & 2) all[k].insert(all[k].end(), std::begin(VULKAN_EXTENSIONS), std::end(VULKAN_EXTENSIONS));
        }
    });
    return all[bareHands + 2 * vulkan];
}

XR EnumerateApiLayerProperties(uint32_t, uint32_t *n, XrApiLayerProperties *) { return fill(0, n, 0); }
XR EnumerateInstanceExtensionProperties(const char *layer, uint32_t cap, uint32_t *n, XrExtensionProperties *out) {
    if (layer && *layer) return XR_ERROR_API_LAYER_NOT_PRESENT;
    XrResult r = fill(cap, n, extensions().size());
    if (r == XR_SUCCESS && cap && out) for (uint32_t i = 0; i < extensions().size(); ++i) { snprintf(out[i].extensionName, sizeof out[i].extensionName, "%s", extensions()[i]); out[i].extensionVersion = 1; }
    return r;
}
XR InitializeLoaderKHR(const void *) { return XR_SUCCESS; }
XR CreateInstance(const XrInstanceCreateInfo *i, XrInstance *out) {
    if (!i || !out) return XR_ERROR_VALIDATION_FAILURE;
    if (XR_VERSION_MAJOR(i->applicationInfo.apiVersion) != 1) return XR_ERROR_API_VERSION_UNSUPPORTED;
    HOLD;
    bool meta = strstr(i->applicationInfo.applicationName, "Oculus VR Plugin") != nullptr;   // Meta's plugin having a look round before the game does: it names Vulkan whatever the game draws with
    for (uint32_t k = 0; k < i->enabledExtensionCount; ++k) {
        const char *e = i->enabledExtensionNames[k]; bool vulkan = strstr(e, "vulkan") != nullptr, ok = meta && vulkan;
        for (const char *x : extensions()) ok |= !strcmp(x, e);
        if (!ok) { LOG("%s asks for %s, which there is none of here", i->applicationInfo.applicationName, e); if (vulkan) state = 3; return XR_ERROR_EXTENSION_NOT_PRESENT; }
    }
    metaPlugin |= meta;
    LOG("%s (%s) found its headset", i->applicationInfo.applicationName, i->applicationInfo.engineName);
    instanceMade = true; events.clear(); suggested.clear(); bindings.clear(); states.clear(); attached = false; profile = 0;
    if (state == 0) state = 1;
    *out = (XrInstance)&instanceDummy;
    return XR_SUCCESS;
}
XR DestroyInstance(XrInstance) { HOLD; instanceMade = false; return XR_SUCCESS; }
XR GetInstanceProperties(XrInstance, XrInstanceProperties *p) { p->runtimeVersion = XR_MAKE_VERSION(1, 0, 0); snprintf(p->runtimeName, sizeof p->runtimeName, metaPlugin ? "PocketKiln VR (Oculus compatible)" : "PocketKiln VR"); return XR_SUCCESS; }
XR PollEvent(XrInstance, XrEventDataBuffer *e) { HOLD; if (events.empty()) return XR_EVENT_UNAVAILABLE; *e = events.front(); events.pop_front(); return XR_SUCCESS; }
XR ResultToString(XrInstance, XrResult r, char *s) { snprintf(s, XR_MAX_RESULT_STRING_SIZE, r < 0 ? "XR_UNKNOWN_FAILURE_%d" : "XR_UNKNOWN_SUCCESS_%d", r < 0 ? -r : r); return XR_SUCCESS; }
XR StructureTypeToString(XrInstance, XrStructureType t, char *s) { snprintf(s, XR_MAX_STRUCTURE_NAME_SIZE, "XR_UNKNOWN_STRUCTURE_TYPE_%d", (int)t); return XR_SUCCESS; }
XR GetSystem(XrInstance, const XrSystemGetInfo *i, XrSystemId *id) { if (i->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED; *id = 1; return XR_SUCCESS; }
XR GetSystemProperties(XrInstance, XrSystemId, XrSystemProperties *p) {
    p->systemId = 1; p->vendorId = 0x4b49; snprintf(p->systemName, sizeof p->systemName, metaPlugin ? "Meta Quest 3" : "PocketKiln VR");
    p->graphicsProperties = {4096, 4096, 16}; p->trackingProperties = {XR_TRUE, XR_TRUE};
    for (auto *n = (XrBaseOutStructure *)p->next; n; n = n->next)
        switch ((int)n->type) {
            case XR_TYPE_SYSTEM_USER_PRESENCE_PROPERTIES_EXT: ((XrSystemUserPresencePropertiesEXT *)n)->supportsUserPresence = XR_TRUE; break;
            case XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT: ((XrSystemHandTrackingPropertiesEXT *)n)->supportsHandTracking = bareHands; break;
            case XR_TYPE_SYSTEM_HEADSET_ID_PROPERTIES_META: { const uint8_t quest3[]{0x08, 0x27, 0x46, 0xba, 0xa0, 0x71, 0x4c, 0xf7, 0x8f, 0x87, 0xba, 0xde, 0x5c, 0xce, 0x43, 0xce}; memcpy(((XrSystemHeadsetIdPropertiesMETA *)n)->id.data, quest3, 16); break; }
            case XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB: ((XrSystemPassthroughPropertiesFB *)n)->supportsPassthrough = bareHands; break;
            case XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES2_FB: ((XrSystemPassthroughProperties2FB *)n)->capabilities = bareHands ? XR_PASSTHROUGH_CAPABILITY_BIT_FB | XR_PASSTHROUGH_CAPABILITY_COLOR_BIT_FB : 0; break;
        }
    return XR_SUCCESS;
}
XR EnumerateEnvironmentBlendModes(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap, uint32_t *n, XrEnvironmentBlendMode *o) { XrResult r = fill(cap, n, 1); if (r == XR_SUCCESS && cap) *o = XR_ENVIRONMENT_BLEND_MODE_OPAQUE; return r; }
XR EnumerateViewConfigurations(XrInstance, XrSystemId, uint32_t cap, uint32_t *n, XrViewConfigurationType *o) { XrResult r = fill(cap, n, 1); if (r == XR_SUCCESS && cap) *o = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; return r; }
XR GetViewConfigurationProperties(XrInstance, XrSystemId, XrViewConfigurationType t, XrViewConfigurationProperties *p) { if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED; p->viewConfigurationType = t; p->fovMutable = XR_FALSE; return XR_SUCCESS; }
XR EnumerateViewConfigurationViews(XrInstance, XrSystemId, XrViewConfigurationType t, uint32_t cap, uint32_t *n, XrViewConfigurationView *v) {
    if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    XrResult r = fill(cap, n, 2);
    if (r == XR_SUCCESS && cap) for (int i = 0; i < 2; ++i) {
        uint32_t h = std::clamp(std::min(quality.load(), screenH.load()), 360, 2160) & ~15, w = std::min(4096u, uint32_t((uint64_t)h * screenW / std::max(1, screenH.load())) & ~15u);
        v[i].recommendedImageRectWidth = w; v[i].recommendedImageRectHeight = h; v[i].maxImageRectWidth = v[i].maxImageRectHeight = 4096;
        v[i].recommendedSwapchainSampleCount = 1; v[i].maxSwapchainSampleCount = 1;
    }
    return r;
}
XR GetOpenGLESGraphicsRequirementsKHR(XrInstance, XrSystemId, XrGraphicsRequirementsOpenGLESKHR *r) { r->minApiVersionSupported = XR_MAKE_VERSION(3, 0, 0); r->maxApiVersionSupported = XR_MAKE_VERSION(3, 2, 0); return XR_SUCCESS; }

XR CreateSession(XrInstance, const XrSessionCreateInfo *i, XrSession *out) {
    HOLD;
    if (session) return XR_ERROR_LIMIT_REACHED;
    auto s = std::make_unique<Session>();
    bool ok = false;
    for (auto *n = (const XrBaseInStructure *)i->next; n; n = n->next) {
        if (n->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
            std::lock_guard<std::mutex> w(windowLock);
            if (!vks.start(*(const XrGraphicsBindingVulkanKHR *)n)) { vks.stop(); return XR_ERROR_GRAPHICS_DEVICE_INVALID; }
            s->vulkan = ok = true; LOG("the game draws with Vulkan");
        }
#ifdef __ANDROID__
        if (n->type == XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR) { auto *b = (const XrGraphicsBindingOpenGLESAndroidKHR *)n; s->display = b->display; s->config = b->config; s->context = b->context; ok = true; }
#else
        if (n->type == XR_TYPE_GRAPHICS_BINDING_EGL_MNDX) { auto *b = (const XrGraphicsBindingEGLMNDX *)n; s->display = b->display; s->config = b->config; s->context = b->context; ok = true; }
#endif
    }
    if (!ok) { LOG("the game gave no OpenGL ES or Vulkan drawing to show"); return XR_ERROR_GRAPHICS_DEVICE_INVALID; }
    session = std::move(s);
    show.program[0] = show.program[1] = show.program[2] = show.program[3] = skyProgram = cameraProgram = show.vao = show.sampler = 0; show.config = nullptr; show.serial = -1;
    *out = (XrSession)session.get();
    toState(XR_SESSION_STATE_IDLE); toState(XR_SESSION_STATE_READY);
    LOG("session made");
    return XR_SUCCESS;
}
XR DestroySession(XrSession) {
    HOLD; if (!session) return XR_ERROR_HANDLE_INVALID;
    if (session->vulkan) { std::lock_guard<std::mutex> w(windowLock); vks.stop(); }
    else { std::lock_guard<std::mutex> w(windowLock); if (show.surface != EGL_NO_SURFACE) eglDestroySurface(session->display, show.surface); show.surface = EGL_NO_SURFACE; show.serial = -1; }
    session.reset(); attached = false; states.clear();
    return XR_SUCCESS;
}
XR BeginSession(XrSession, const XrSessionBeginInfo *) {
    HOLD; NEED(session); if (session->running) return XR_ERROR_SESSION_RUNNING;
    session->running = true;
    toState(XR_SESSION_STATE_SYNCHRONIZED); toState(XR_SESSION_STATE_VISIBLE); toState(XR_SESSION_STATE_FOCUSED);
    XrEventDataUserPresenceChangedEXT p{XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT}; p.session = (XrSession)session.get(); p.isUserPresent = XR_TRUE; sendEvent(p);
    LOG("the game is drawing for the headset");
    return XR_SUCCESS;
}
XR EndSession(XrSession) { HOLD; NEED(session); session->running = false; toState(XR_SESSION_STATE_IDLE); if (session->exiting) toState(XR_SESSION_STATE_EXITING); return XR_SUCCESS; }
XR RequestExitSession(XrSession) { HOLD; NEED(session); if (!session->running) return XR_ERROR_SESSION_NOT_RUNNING; session->exiting = true; toState(XR_SESSION_STATE_VISIBLE); toState(XR_SESSION_STATE_SYNCHRONIZED); toState(XR_SESSION_STATE_STOPPING); return XR_SUCCESS; }

XR EnumerateReferenceSpaces(XrSession, uint32_t cap, uint32_t *n, XrReferenceSpaceType *o) {
    const XrReferenceSpaceType all[]{XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL, XR_REFERENCE_SPACE_TYPE_STAGE, XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT};
    XrResult r = fill(cap, n, 4); if (r == XR_SUCCESS && cap) memcpy(o, all, sizeof all); return r;
}
XR CreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo *i, XrSpace *out) {
    // two of Meta's own, measured from the floor: its plugin asks for them without looking, and has nothing to measure from when refused
    bool metas = session && session->vulkan && (i->referenceSpaceType == 1000043000 || i->referenceSpaceType == 1000043001);
    if (metas) { *out = (XrSpace) new Space{XR_REFERENCE_SPACE_TYPE_STAGE, from(i->poseInReferenceSpace)}; return XR_SUCCESS; }
    if (i->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_VIEW && i->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL && i->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE && i->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT) return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    *out = (XrSpace) new Space{i->referenceSpaceType, from(i->poseInReferenceSpace)}; return XR_SUCCESS;
}
XR GetReferenceSpaceBoundsRect(XrSession, XrReferenceSpaceType t, XrExtent2Df *b) { if (t != XR_REFERENCE_SPACE_TYPE_STAGE) { *b = {}; return XR_SPACE_BOUNDS_UNAVAILABLE; } *b = {3, 3}; return XR_SUCCESS; }
XR CreateActionSpace(XrSession, const XrActionSpaceCreateInfo *i, XrSpace *out) {
    HOLD;
    auto *s = new Space{-1, from(i->poseInActionSpace)};
    s->hand = std::max(0, handOf(i->subactionPath));
    XrAction a = i->action; int hand = handOf(i->subactionPath);
    // which pose the action stands for is settled when the bindings are known: look there first, then at what was suggested
    auto look = [&](const std::vector<Binding> &from) { for (auto &b : from) if (b.action == a && (hand < 0 || b.hand == hand)) { s->hand = b.hand; s->aim = b.part.compare(0, 9, "input/aim") == 0; return true; } return false; };
    if (!look(bindings)) { chooseProfile(); look(bindings); }
    *out = (XrSpace)s; return XR_SUCCESS;
}
XR DestroySpace(XrSpace s) { delete (Space *)s; return XR_SUCCESS; }
XR LocateSpace(XrSpace s, XrSpace base, XrTime, XrSpaceLocation *l) {
    HOLD; NEED(s && base);
    if (frame.bare && (((Space *)s)->kind == -1 || ((Space *)base)->kind == -1)) { l->locationFlags = 0; l->pose = to(Pose{}); return XR_SUCCESS; }   // there are no controllers
    bool ok = true, dummy = true;
    Pose b = spacePose(*(Space *)base, dummy, frame), at = spacePose(*(Space *)s, ok, frame), p = inverse(b) * at;
    l->pose = to(p);
    l->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    for (auto *n = (XrBaseOutStructure *)l->next; n; n = n->next) if (n->type == XR_TYPE_SPACE_VELOCITY) {
        auto *v = (XrSpaceVelocity *)n;
        Pose was = spacePose(*(Space *)s, dummy, before);
        V3 lin = rot(conj(b.q), (at.p - was.p) * rate);
        Q turn = at.q * conj(was.q); if (turn.w < 0) turn = {-turn.x, -turn.y, -turn.z, -turn.w};
        V3 ang = rot(conj(b.q), V3{turn.x, turn.y, turn.z} * (2 * rate));
        v->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
        v->linearVelocity = {lin.x, lin.y, lin.z}; v->angularVelocity = {ang.x, ang.y, ang.z};
    }
    return XR_SUCCESS;
}
XR LocateViews(XrSession, const XrViewLocateInfo *i, XrViewState *st, uint32_t cap, uint32_t *n, XrView *v) {
    HOLD; NEED(session && i->space);
    XrResult r = fill(cap, n, 2);
    if (r != XR_SUCCESS) return r;
    st->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    if (!cap) return r;
    if (((Space *)i->space)->kind > 0 && ((Space *)i->space)->kind != XR_REFERENCE_SPACE_TYPE_VIEW) { appSpace = ((Space *)i->space)->kind; appOffset = ((Space *)i->space)->offset; }
    bool ok = true; Pose head = inverse(spacePose(*(Space *)i->space, ok, frame)) * frame.head;
    float tw, th; viewSize(tw, th);
    for (int e = 0; e < 2; ++e) {                              // both eyes in nearly one place: only the left one is shown
        v[e].pose = to(head * Pose{{}, {e ? .001f : 0, 0, 0}});
        v[e].fov = {-std::atan(tw), std::atan(tw), std::atan(th), -std::atan(th)};
    }
    return r;
}

XR EnumerateSwapchainFormats(XrSession, uint32_t cap, uint32_t *n, int64_t *o) {
    if (session && session->vulkan) {
        std::vector<int64_t> v;
        for (VkFormat f : {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT,
                           VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
            bool depth = f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM;
            VkFormatProperties p; vk.GetPhysicalDeviceFormatProperties(vks.gpu, f, &p); VkFormatFeatureFlags need = depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            if ((p.optimalTilingFeatures & need) == need) v.push_back(f);
        }
        XrResult r = fill(cap, n, v.size()); if (r == XR_SUCCESS && cap) std::copy(v.begin(), v.end(), o); return r;
    }
    const int64_t all[]{GL_SRGB8_ALPHA8, GL_RGBA8, GL_RGB10_A2, GL_R11F_G11F_B10F, GL_RGBA16F, GL_DEPTH24_STENCIL8, GL_DEPTH32F_STENCIL8, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT16};
    XrResult r = fill(cap, n, sizeof all / 8); if (r == XR_SUCCESS && cap) memcpy(o, all, sizeof all); return r;
}
XR CreateSwapchain(XrSession, const XrSwapchainCreateInfo *i, XrSwapchain *out) {
    HOLD; NEED(session);
    if (i->faceCount != 1) return XR_ERROR_FEATURE_UNSUPPORTED;
    auto *c = new Swapchain{}; c->w = i->width; c->h = i->height; c->layers = i->arraySize; c->faces = 1; c->format = i->format;
    c->depth = i->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT; c->samples = 1;
    if (session->vulkan) {
        c->tex.resize(i->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT ? 1 : 3);
        c->vk = vks.make(*i, c->tex.size());
        LOG("pictures: %d of %dx%d, %d deep, Vulkan format %d%s", (int)c->tex.size(), c->w, c->h, c->layers, (int)c->format, c->vk ? "" : " FAILED");
        if (!c->vk) { delete c; return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED; }
        *out = (XrSwapchain)c; return XR_SUCCESS;
    }
    bool borrowed = eglGetCurrentContext() == EGL_NO_CONTEXT;
    if (borrowed && !eglMakeCurrent(session->display, EGL_NO_SURFACE, EGL_NO_SURFACE, session->context)) LOG("no drawing here to make pictures with: 0x%x", eglGetError());
    while (glGetError()) {}
    c->tex.resize(i->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT ? 1 : 3);
    glGenTextures(c->tex.size(), c->tex.data());
    GLenum t = c->layers > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    GLint was = 0; glGetIntegerv(c->layers > 1 ? GL_TEXTURE_BINDING_2D_ARRAY : GL_TEXTURE_BINDING_2D, &was);
    for (GLuint x : c->tex) {
        glBindTexture(t, x);
        if (c->layers > 1) glTexStorage3D(t, std::max(1u, i->mipCount), c->format, c->w, c->h, c->layers); else glTexStorage2D(t, std::max(1u, i->mipCount), c->format, c->w, c->h);
        glTexParameteri(t, GL_TEXTURE_MIN_FILTER, c->depth ? GL_NEAREST : GL_LINEAR); glTexParameteri(t, GL_TEXTURE_MAG_FILTER, c->depth ? GL_NEAREST : GL_LINEAR);
        glTexParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(t, was);
    GLenum e = glGetError();
    LOG("pictures: %d of %dx%d, %d deep, format 0x%x, %u samples%s", (int)c->tex.size(), c->w, c->h, c->layers, (int)c->format, i->sampleCount, e ? " FAILED" : "");
    if (borrowed) eglMakeCurrent(session->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (e) { delete c; return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED; }
    *out = (XrSwapchain)c; return XR_SUCCESS;
}
XR DestroySwapchain(XrSwapchain s) { HOLD; NEED(s); auto *c = (Swapchain *)s; if (c->vk) vks.retire(std::move(c->vk)); else if (eglGetCurrentContext() != EGL_NO_CONTEXT) glDeleteTextures(c->tex.size(), c->tex.data()); delete c; return XR_SUCCESS; }
XR EnumerateSwapchainImages(XrSwapchain s, uint32_t cap, uint32_t *n, XrSwapchainImageBaseHeader *o) {
    NEED(s); auto *c = (Swapchain *)s; XrResult r = fill(cap, n, c->tex.size());
    if (r == XR_SUCCESS && cap && c->vk) { for (size_t i = 0; i < c->tex.size(); ++i) ((XrSwapchainImageVulkanKHR *)o)[i].image = c->vk->image[i]; return r; }
    if (r == XR_SUCCESS && cap) for (size_t i = 0; i < c->tex.size(); ++i) ((XrSwapchainImageOpenGLESKHR *)o)[i].image = c->tex[i];
    return r;
}
XR AcquireSwapchainImage(XrSwapchain s, const XrSwapchainImageAcquireInfo *, uint32_t *i) { HOLD; NEED(s); auto *c = (Swapchain *)s; if (c->held.size() >= c->tex.size()) return XR_ERROR_CALL_ORDER_INVALID; if (c->vk) vks.ready(*c->vk, c->next); *i = c->next; c->held.push_back(c->next); c->next = (c->next + 1) % c->tex.size(); return XR_SUCCESS; }
XR WaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo *) { return XR_SUCCESS; }
XR ReleaseSwapchainImage(XrSwapchain s, const XrSwapchainImageReleaseInfo *) { HOLD; NEED(s); auto *c = (Swapchain *)s; if (c->held.empty()) return XR_ERROR_CALL_ORDER_INVALID; c->last = c->held.front(); c->held.pop_front(); return XR_SUCCESS; }

XR WaitFrame(XrSession, const XrFrameWaitInfo *, XrFrameState *st) {
    XrTime period, due, passed;
    {
        HOLD; NEED(session); if (!session->running) return XR_ERROR_SESSION_NOT_RUNNING;
        rate = std::max(30, hz.load());
        if (arms) rate = std::min(rate, 60.f);                 // such a game works out its speed from its last few pictures: at 120 it walks at half speed
        period = XrTime(1e9 / rate);
        XrTime t = now(); due = session->nextFrame ? session->nextFrame + period : t;
        if (due < t - period) due = t;                         // fell behind: go on from here
        passed = session->nextFrame ? due - session->nextFrame : period;
        session->nextFrame = due;
    }
    timespec w{(time_t)(due / 1000000000), (long)(due % 1000000000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &w, nullptr) == EINTR) {}
    HOLD; NEED(session);
    float tw, th; viewSize(tw, th); controls.view(tw, th);
    before = frame; frame = controls.step(passed * 1e-9f);
    st->predictedDisplayTime = due + 2 * period; st->predictedDisplayPeriod = period; st->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XR BeginFrame(XrSession, const XrFrameBeginInfo *) { HOLD; NEED(session); return session->running ? XR_SUCCESS : XR_ERROR_SESSION_NOT_RUNNING; }
XR EndFrame(XrSession, const XrFrameEndInfo *i) {
    HOLD; NEED(session); if (!session->running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (i->layerCount) { if (session->vulkan) vks.present(i, frame); else present(i, frame); if (state != 2) { state = 2; LOG("first picture: %u layers", i->layerCount); } }
    return XR_SUCCESS;
}

XR StringToPath(XrInstance, const char *s, XrPath *p) { if (!s || *s != '/') return XR_ERROR_PATH_FORMAT_INVALID; HOLD; *p = pathOf(s); return XR_SUCCESS; }
XR PathToString(XrInstance, XrPath p, uint32_t cap, uint32_t *n, char *o) { HOLD; if (!p || p >= paths.size()) return XR_ERROR_PATH_INVALID; return text(paths[p], cap, n, o); }
XR CreateActionSet(XrInstance, const XrActionSetCreateInfo *i, XrActionSet *o) { *o = (XrActionSet) new ActionSet{i->actionSetName}; return XR_SUCCESS; }
XR DestroyActionSet(XrActionSet s) { delete (ActionSet *)s; return XR_SUCCESS; }
XR CreateAction(XrActionSet, const XrActionCreateInfo *i, XrAction *o) { *o = (XrAction) new Action{i->actionType, i->actionName, {i->subactionPaths, i->subactionPaths + (i->subactionPaths ? i->countSubactionPaths : 0)}}; return XR_SUCCESS; }
XR DestroyAction(XrAction) { return XR_SUCCESS; }              // the bindings may still name it
XR SuggestInteractionProfileBindings(XrInstance, const XrInteractionProfileSuggestedBinding *s) {
    HOLD; if (attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    if (s->interactionProfile >= paths.size()) return XR_ERROR_PATH_INVALID;
    suggested[s->interactionProfile].assign(s->suggestedBindings, s->suggestedBindings + s->countSuggestedBindings);
    return XR_SUCCESS;
}
XR AttachSessionActionSets(XrSession, const XrSessionActionSetsAttachInfo *) {
    HOLD; NEED(session); if (attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    attached = true; chooseProfile();
    XrEventDataInteractionProfileChanged e{XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED}; e.session = (XrSession)session.get(); sendEvent(e);
    return XR_SUCCESS;
}
XR GetCurrentInteractionProfile(XrSession, XrPath top, XrInteractionProfileState *s) { HOLD; s->interactionProfile = attached && !bareHands && handOf(top) >= 0 ? profile : 0; return XR_SUCCESS; }
XR SyncActions(XrSession, const XrActionsSyncInfo *) {
    if (bareHands) { Pose room, head; { HOLD; head = frame.head; bool ok; Space s{appSpace, appOffset}; room = spacePose(s, ok, frame); } asker.ask(room, head); }   // not while holding the lock: it runs the game's code
    HOLD; NEED(session);
    std::map<std::pair<XrAction, int>, std::vector<float>> fresh;
    for (auto &b : bindings) {
        auto v = control(b.hand, b.part); auto &have = fresh[{b.action, b.hand}];
        float a = 0, c = 0; for (float x : v) a += x * x; for (float x : have) c += x * x;
        if (have.empty() || a > c) have = v;
    }
    for (auto &[k, v] : fresh) { auto it = states.find(k); bool changed = it != states.end() && it->second.first != v; states[k] = {v, changed}; }
    return session->state == XR_SESSION_STATE_FOCUSED ? XR_SUCCESS : XR_SESSION_NOT_FOCUSED;
}
template <class S> XrResult get(XrSession, const XrActionStateGetInfo *i, S *s, std::vector<float> &v) {
    bool changed = false; bool found = actionValue(i->action, handOf(i->subactionPath), v, changed) && !bareHands;
    s->isActive = found; s->changedSinceLastSync = found && changed; s->lastChangeTime = found ? now() : 0;
    return XR_SUCCESS;
}
XR GetActionStateBoolean(XrSession s, const XrActionStateGetInfo *i, XrActionStateBoolean *o) { HOLD; std::vector<float> v; get(s, i, o, v); o->currentState = v[0] > .5f; return XR_SUCCESS; }
XR GetActionStateFloat(XrSession s, const XrActionStateGetInfo *i, XrActionStateFloat *o) { HOLD; std::vector<float> v; get(s, i, o, v); o->currentState = v[0]; return XR_SUCCESS; }
XR GetActionStateVector2f(XrSession s, const XrActionStateGetInfo *i, XrActionStateVector2f *o) { HOLD; std::vector<float> v; get(s, i, o, v); o->currentState = {v[0], v[1]}; return XR_SUCCESS; }
XR GetActionStatePose(XrSession, const XrActionStateGetInfo *i, XrActionStatePose *o) { HOLD; int h = handOf(i->subactionPath); o->isActive = XR_FALSE; if (!bareHands) for (auto &b : bindings) if (b.action == i->action && (h < 0 || h == b.hand)) o->isActive = XR_TRUE; return XR_SUCCESS; }
XR EnumerateBoundSourcesForAction(XrSession, const XrBoundSourcesForActionEnumerateInfo *i, uint32_t cap, uint32_t *n, XrPath *o) {
    HOLD; std::vector<XrPath> all; for (auto &b : bindings) if (b.action == i->action) all.push_back(pathOf((b.hand ? "/user/hand/right/" : "/user/hand/left/") + b.part));
    XrResult r = fill(cap, n, all.size()); if (r == XR_SUCCESS && cap) std::copy(all.begin(), all.end(), o); return r;
}
XR GetInputSourceLocalizedName(XrSession, const XrInputSourceLocalizedNameGetInfo *i, uint32_t cap, uint32_t *n, char *o) { HOLD; std::string s = i->sourcePath < paths.size() ? paths[i->sourcePath] : ""; return text(s.substr(s.rfind('/') == std::string::npos ? 0 : s.rfind('/') + 1), cap, n, o); }
XR ApplyHapticFeedback(XrSession, const XrHapticActionInfo *i, const XrHapticBaseHeader *h) {
    HOLD; if (h->type != XR_TYPE_HAPTIC_VIBRATION) return XR_SUCCESS;
    int hand = handOf(i->subactionPath); float a = ((const XrHapticVibration *)h)->amplitude;
    for (int k = 0; k < 2; ++k) if (hand < 0 || hand == k) buzz[k] = std::max(buzz[k].load(), a);
    return XR_SUCCESS;
}
XR StopHapticFeedback(XrSession, const XrHapticActionInfo *) { return XR_SUCCESS; }

XR EnumerateDisplayRefreshRatesFB(XrSession, uint32_t cap, uint32_t *n, float *o) { const float all[]{60, 72, 90, 120}; XrResult r = fill(cap, n, 4); if (r == XR_SUCCESS && cap) memcpy(o, all, sizeof all); return r; }
XR GetDisplayRefreshRateFB(XrSession, float *o) { *o = hz; return XR_SUCCESS; }
XR RequestDisplayRefreshRateFB(XrSession, float) { return XR_SUCCESS; }   // the player chooses it, not the game
XR PerfSettingsSetPerformanceLevelEXT(XrSession, XrPerfSettingsDomainEXT, XrPerfSettingsLevelEXT) { return XR_SUCCESS; }
XR EnumerateColorSpacesFB(XrSession, uint32_t cap, uint32_t *n, XrColorSpaceFB *o) { XrResult r = fill(cap, n, 1); if (r == XR_SUCCESS && cap) *o = XR_COLOR_SPACE_REC709_FB; return r; }
XR SetColorSpaceFB(XrSession, XrColorSpaceFB) { return XR_SUCCESS; }
XR SetAndroidApplicationThreadKHR(XrSession, int, uint32_t) { return XR_SUCCESS; }
XR ConvertTimespecTimeToTimeKHR(XrInstance, const timespec *t, XrTime *o) { *o = t->tv_sec * 1000000000ll + t->tv_nsec; return XR_SUCCESS; }
XR ConvertTimeToTimespecTimeKHR(XrInstance, XrTime t, timespec *o) { o->tv_sec = t / 1000000000; o->tv_nsec = t % 1000000000; return XR_SUCCESS; }

XR GetInstanceProcAddr(XrInstance, const char *name, PFN_xrVoidFunction *f);
const std::map<std::string, void *> &functions() {
    static const std::map<std::string, void *> all{
#define F(n) {"xr" #n, (void *)n},
#define CORE(X) X(GetInstanceProcAddr) X(EnumerateApiLayerProperties) X(EnumerateInstanceExtensionProperties) X(CreateInstance) X(DestroyInstance) X(GetInstanceProperties) X(PollEvent) \
    X(ResultToString) X(StructureTypeToString) X(GetSystem) X(GetSystemProperties) X(EnumerateEnvironmentBlendModes) X(CreateSession) X(DestroySession) X(EnumerateReferenceSpaces) \
    X(CreateReferenceSpace) X(GetReferenceSpaceBoundsRect) X(CreateActionSpace) X(LocateSpace) X(DestroySpace) X(EnumerateViewConfigurations) X(GetViewConfigurationProperties) \
    X(EnumerateViewConfigurationViews) X(EnumerateSwapchainFormats) X(CreateSwapchain) X(DestroySwapchain) X(EnumerateSwapchainImages) X(AcquireSwapchainImage) X(WaitSwapchainImage) \
    X(ReleaseSwapchainImage) X(BeginSession) X(EndSession) X(RequestExitSession) X(WaitFrame) X(BeginFrame) X(EndFrame) X(LocateViews) X(StringToPath) X(PathToString) X(CreateActionSet) \
    X(DestroyActionSet) X(CreateAction) X(DestroyAction) X(SuggestInteractionProfileBindings) X(AttachSessionActionSets) X(GetCurrentInteractionProfile) X(GetActionStateBoolean) \
    X(GetActionStateFloat) X(GetActionStateVector2f) X(GetActionStatePose) X(SyncActions) X(EnumerateBoundSourcesForAction) X(GetInputSourceLocalizedName) X(ApplyHapticFeedback) X(StopHapticFeedback)
        CORE(F) F(GetVulkanInstanceExtensionsKHR) F(GetVulkanDeviceExtensionsKHR) F(GetVulkanGraphicsDeviceKHR) F(GetVulkanGraphicsDevice2KHR) F(GetVulkanGraphicsRequirementsKHR) {"xrGetVulkanGraphicsRequirements2KHR", (void *)GetVulkanGraphicsRequirementsKHR},
        F(CreateVulkanInstanceKHR) F(CreateVulkanDeviceKHR) F(CreateFoveationProfileFB) F(DestroyFoveationProfileFB) F(UpdateSwapchainFB) F(GetSwapchainStateFB) F(InitializeLoaderKHR) F(GetOpenGLESGraphicsRequirementsKHR) F(EnumerateDisplayRefreshRatesFB) F(GetDisplayRefreshRateFB) F(RequestDisplayRefreshRateFB)
        F(CreateHandTrackerEXT) F(DestroyHandTrackerEXT) F(LocateHandJointsEXT) F(GetHandMeshFB) F(CreatePassthroughFB) F(DestroyPassthroughFB) F(PassthroughStartFB) F(PassthroughPauseFB)
        F(CreatePassthroughLayerFB) F(DestroyPassthroughLayerFB) F(PassthroughLayerPauseFB) F(PassthroughLayerResumeFB) F(PassthroughLayerSetStyleFB) F(CreateGeometryInstanceFB) F(DestroyGeometryInstanceFB) F(GeometryInstanceSetTransformFB)
        F(PerfSettingsSetPerformanceLevelEXT) F(EnumerateColorSpacesFB) F(SetColorSpaceFB) F(SetAndroidApplicationThreadKHR) F(ConvertTimespecTimeToTimeKHR) F(ConvertTimeToTimespecTimeKHR)
#undef F
    };
    return all;
}
XR GetInstanceProcAddr(XrInstance, const char *name, PFN_xrVoidFunction *f) {
    auto it = functions().find(name);
    *f = it == functions().end() ? nullptr : (PFN_xrVoidFunction)it->second;
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
}

// Games made without Unity call these by name.
#define PUBLIC extern "C" __attribute__((visibility("default")))
#include "exports.inc"

#ifdef __ANDROID__
// ------------------------------------------------------------------ from the overlay (VrOverlay.java)
#define JAVA(r, n) PUBLIC JNIEXPORT r JNICALL Java_com_hcode91_pocketkiln_vr_Native_##n
JAVA(void, screen)(JNIEnv *, jclass, jint w, jint h, jint q, jint r) { screenW = std::max(w, h); screenH = std::min(w, h); quality = q; hz = r; }
JAVA(void, surface)(JNIEnv *env, jclass, jobject s) {
    std::lock_guard<std::mutex> hold(windowLock);
    // the drawing side still has a surface on the old window: that keeps the window alive until it notices
    if (window) ANativeWindow_release(window);
    window = s ? ANativeWindow_fromSurface(env, s) : nullptr;
    ++windowSerial;
}
JAVA(void, vulkan)(JNIEnv *, jclass, jboolean on) { vulkan = on; }
JAVA(void, device)(JNIEnv *env, jclass) {                     // as the headset that the OpenXR side says it is
    jclass build = env->FindClass("android/os/Build");
    for (auto [field, value] : {std::pair<const char *, const char *>{"MANUFACTURER", "Oculus"}, {"BRAND", "oculus"}, {"MODEL", "Quest 3"}, {"DEVICE", "eureka"}, {"PRODUCT", "eureka"}}) {
        jfieldID f = build ? env->GetStaticFieldID(build, field, "Ljava/lang/String;") : nullptr;
        if (f) env->SetStaticObjectField(build, f, env->NewStringUTF(value));
        if (env->ExceptionCheck()) { env->ExceptionClear(); LOG("Android's %s stays as it is", field); }
    }
}
JAVA(jint, state)(JNIEnv *, jclass) { return state; }
JAVA(jlong, frames)(JNIEnv *, jclass) { return framesShown; }
JAVA(jfloat, buzz)(JNIEnv *, jclass, jint h) { return buzz[h & 1].exchange(0); }
JAVA(void, style)(JNIEnv *, jclass, jint s, jboolean clicks, jboolean camera) { controls.style(s); arms = s == vr::ARMS; bareHands = s == vr::HANDS; controls.tapClicks(clicks); controls.camera(camera); }
JAVA(void, move)(JNIEnv *, jclass, jfloat x, jfloat y) { controls.move(x, y); }
JAVA(void, turn)(JNIEnv *, jclass, jfloat x, jfloat y) { controls.turnStick(x, y); }
JAVA(void, look)(JNIEnv *, jclass, jfloat x, jfloat y) { controls.look(x, y); }
JAVA(void, press)(JNIEnv *, jclass, jint b, jboolean d) { controls.press(b, d); }
JAVA(void, reach)(JNIEnv *, jclass, jint h, jboolean on, jfloat x, jfloat y) { controls.reach(h, on, x, y); }
JAVA(void, tap)(JNIEnv *, jclass, jint h, jfloat x, jfloat y) { controls.tap(h, x, y); }
JAVA(void, finger)(JNIEnv *, jclass, jint id, jint what, jfloat x, jfloat y) { controls.finger(id, what, x, y); }
JAVA(void, behind)(JNIEnv *, jclass, jint what) { behind = what; }
JAVA(void, room)(JNIEnv *env, jclass, jobject texture, jint turn, jint w, jint h) {
    std::lock_guard<std::mutex> hold(windowLock);
    if (roomNext) ASurfaceTexture_release(roomNext);          // nobody took it
    roomNext = texture ? ASurfaceTexture_fromSurfaceTexture(env, texture) : nullptr; roomNew = true;
    roomTurn = turn; roomW = std::max(1, w); roomH = std::max(1, h);
}
JAVA(void, speed)(JNIEnv *, jclass, jfloat s) { controls.speed(s); }
JAVA(void, release)(JNIEnv *, jclass) { controls.release(); }
JAVA(void, hand)(JNIEnv *, jclass, jint h, jfloat x, jfloat y, jfloat z, jfloat yaw, jfloat pitch, jfloat roll, jfloat trigger, jfloat squeeze) { controls.cameraHand(h, true, {x, y, z}, yawPitch(yaw, pitch) * axis({0, 0, 1}, roll), trigger, squeeze); }
#else
// for the test on a computer
void kilnTestWindow(void *w) { std::lock_guard<std::mutex> hold(windowLock); window = (ANativeWindow *)w; ++windowSerial; }
void kilnTestStyle(bool v, bool hands) { vulkan = v; bareHands = hands; }
Controls &kilnTestControls() { return controls; }
uint64_t kilnTestFrames() { return framesShown; }
void kilnTestScreen(int w, int h, int q, int r) { screenW = w; screenH = h; quality = q; hz = r; }
void kilnTestBehind(int b) { behind = b; }
void kilnTestStyle(int s) { controls.style(s); arms = s == vr::ARMS; bareHands = s == vr::HANDS; }
#endif
