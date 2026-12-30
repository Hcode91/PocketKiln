// PocketKiln - EGL for the Unity host: Unity opens its own window surface and context, so the calls go to the phone's
// EGL, with small numbers standing in for its 64-bit handles.
#include "unity_egl.h"

#include "shims_gl.h"

#include <EGL/egl.h>
#include <set>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

namespace po {

namespace {
std::mutex g_mx;
std::vector<void *> g_handles{nullptr};
uint32_t handle(void *p) {
    if (!p) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    for (size_t i = 1; i < g_handles.size(); i++) if (g_handles[i] == p) return static_cast<uint32_t>(i);
    g_handles.push_back(p);
    return static_cast<uint32_t>(g_handles.size() - 1);
}
void *host(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_mx);
    return h < g_handles.size() ? g_handles[h] : nullptr;
}
std::vector<EGLint> attribs(Runtime &rt, gaddr p) {
    std::vector<EGLint> v;
    if (p) for (; rt.mem.read32(p) != EGL_NONE; p += 8) { v.push_back(static_cast<EGLint>(rt.mem.read32(p))); v.push_back(static_cast<EGLint>(rt.mem.read32(p + 4))); }
    return v;
}
}  // namespace

static void own_window(Runtime &rt, UnityEgl &st) {
    struct Own { EGLDisplay d = EGL_NO_DISPLAY; EGLConfig cfg = nullptr; EGLContext ctx = EGL_NO_CONTEXT; EGLSurface surf = EGL_NO_SURFACE; };
    auto o = std::make_shared<Own>();
    st.attach = [&rt, &st, o] {
        if (o->d == EGL_NO_DISPLAY) {
            o->d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            eglInitialize(o->d, nullptr, nullptr);
#ifdef __ANDROID__
            const EGLint type = EGL_WINDOW_BIT;
#else
            const EGLint type = EGL_PBUFFER_BIT;
#endif
            EGLint a[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, type, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                          EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
            EGLint n = 0;
            if (!eglChooseConfig(o->d, a, &o->cfg, 1, &n) || n < 1) { rt.log("graphics: no fitting screen format (0x%x)", eglGetError()); return false; }
            const EGLint v[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
            o->ctx = eglCreateContext(o->d, o->cfg, EGL_NO_CONTEXT, v);
        }
#ifdef __ANDROID__
        o->surf = eglCreateWindowSurface(o->d, o->cfg, static_cast<ANativeWindow *>(st.window), nullptr);
#else
        EGLint size[] = {EGL_WIDTH, st.width, EGL_HEIGHT, st.height, EGL_NONE};
        o->surf = eglCreatePbufferSurface(o->d, o->cfg, size);
#endif
        if (o->surf == EGL_NO_SURFACE || !eglMakeCurrent(o->d, o->surf, o->surf, o->ctx)) { rt.log("graphics: the window could not be opened (0x%x)", eglGetError()); return false; }
        return true;
    };
    st.detach = [o] {
        if (o->surf == EGL_NO_SURFACE) return;
        eglMakeCurrent(o->d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(o->d, o->surf);
        o->surf = EGL_NO_SURFACE;
    };
    st.present = [&st, o] {
        if (st.before_swap) st.before_swap();
        eglSwapBuffers(o->d, o->surf);
        st.frames++;
    };
}

void register_unity_egl(Runtime &rt, UnityEgl &st) {
    own_window(rt, st);
    rt.def("eglGetDisplay", [](Cpu &c) { c.ret(handle(eglGetDisplay(EGL_DEFAULT_DISPLAY))); });
    rt.def("eglGetError", [](Cpu &c) { c.ret(static_cast<uint32_t>(eglGetError())); });
    rt.def("eglInitialize", [&rt](Cpu &c) {
        EGLint a = 0, b = 0;
        c.ret(eglInitialize(host(c.arg(0)), &a, &b));
        if (c.arg(1)) rt.mem.write32(c.arg(1), static_cast<uint32_t>(a));
        if (c.arg(2)) rt.mem.write32(c.arg(2), static_cast<uint32_t>(b));
    });
    rt.def("eglTerminate", [](Cpu &c) { c.ret(1); });  // the display is the whole app's
    rt.def("eglChooseConfig", [&rt](Cpu &c) {
        std::vector<EGLint> a = attribs(rt, c.arg(1));
#ifndef __ANDROID__
        for (size_t i = 0; i < a.size(); i += 2) if (a[i] == EGL_SURFACE_TYPE) a[i + 1] = EGL_PBUFFER_BIT;
#endif
        a.push_back(EGL_NONE);
        EGLint max = static_cast<EGLint>(c.arg(3)), n = 0;
        std::vector<EGLConfig> cfg(static_cast<size_t>(std::max(max, 1)));
        gaddr out = c.arg(2), num = c.arg(4);
        EGLBoolean r = eglChooseConfig(host(c.arg(0)), a.data(), out ? cfg.data() : nullptr, max, &n);
        if (r && out) for (int i = 0; i < n && i < max; i++) rt.mem.write32(out + 4 * static_cast<uint32_t>(i), handle(cfg[static_cast<size_t>(i)]));
        if (num) rt.mem.write32(num, static_cast<uint32_t>(n));
        c.ret(r);
    });
    rt.def("eglGetConfigAttrib", [&rt](Cpu &c) {
        EGLint v = 0;
        c.ret(eglGetConfigAttrib(host(c.arg(0)), host(c.arg(1)), static_cast<EGLint>(c.arg(2)), &v));
        rt.mem.write32(c.arg(3), static_cast<uint32_t>(v));
    });
    rt.def("eglCreateContext", [&rt](Cpu &c) {
        std::vector<EGLint> a = attribs(rt, c.arg(3));
        a.push_back(EGL_NONE);
        c.ret(handle(eglCreateContext(host(c.arg(0)), host(c.arg(1)), host(c.arg(2)), a.data())));
    });
    rt.def("eglCreateWindowSurface", [&rt, &st](Cpu &c) {
        EGLDisplay d = host(c.arg(0));
        EGLConfig cfg = host(c.arg(1));
#ifdef __ANDROID__
        std::vector<EGLint> a = attribs(rt, c.arg(3));
        a.push_back(EGL_NONE);
        c.ret(handle(eglCreateWindowSurface(d, cfg, static_cast<ANativeWindow *>(st.window), a.data())));
#else
        (void)rt;
        EGLint a[] = {EGL_WIDTH, st.width, EGL_HEIGHT, st.height, EGL_NONE};
        c.ret(handle(eglCreatePbufferSurface(d, cfg, a)));
#endif
    });
    rt.def("eglDestroyContext", [](Cpu &c) { c.ret(eglDestroyContext(host(c.arg(0)), host(c.arg(1)))); });
    rt.def("eglDestroySurface", [](Cpu &c) { c.ret(eglDestroySurface(host(c.arg(0)), host(c.arg(1)))); });
    rt.def("eglMakeCurrent", [](Cpu &c) { c.ret(eglMakeCurrent(host(c.arg(0)), host(c.arg(1)), host(c.arg(2)), host(c.arg(3)))); });
    rt.def("eglSwapBuffers", [&st](Cpu &c) {
        if (st.before_swap) st.before_swap();
        c.ret(eglSwapBuffers(host(c.arg(0)), host(c.arg(1))));
        st.frames++;
    });
    rt.def("eglSwapInterval", [](Cpu &c) { c.ret(eglSwapInterval(host(c.arg(0)), static_cast<EGLint>(c.arg(1)))); });
    rt.def("eglQuerySurface", [&rt](Cpu &c) {
        EGLint v = 0;
        c.ret(eglQuerySurface(host(c.arg(0)), host(c.arg(1)), static_cast<EGLint>(c.arg(2)), &v));
        rt.mem.write32(c.arg(3), static_cast<uint32_t>(v));
    });
    rt.def("eglQueryString", [&rt](Cpu &c) {
        static std::map<uint32_t, gaddr> seen;
        const char *s = eglQueryString(host(c.arg(0)), static_cast<EGLint>(c.arg(1)));
        auto &g = seen[c.arg(1)];
        if (!g && s) g = rt.strdup(s);
        c.ret(g);
    });
    rt.def("eglGetProcAddress", [&rt](Cpu &c) {
        // Only functions the host side answers: a call through any other pointer would stop the game.
        std::string n = rt.read_string(c.arg(0));
        bool have = rt.thunks.has(n) && rt.host_fn(n);
        if (!have) {
            static std::set<std::string> told;
            if (told.insert(n).second) rt.log("graphics: %s isn't offered to the game", n.c_str());
        }
        c.ret(have ? rt.thunks.function(n, true) : 0);
    });

    // The list of extensions, without those whose functions the game wouldn't get.
    HostFn get_string = rt.host_fn("glGetString");
    rt.def("glGetString", [&rt, get_string](Cpu &c) {
        if (c.arg(0) != 0x1F03 || !get_string) { if (get_string) get_string(c); else c.ret(0); return; }
        static gaddr list = 0;
        if (!list) {
            get_string(c);
            std::string all = rt.read_string(c.reg(0)), keep, w;
            for (size_t i = 0; i <= all.size(); i++) {
                if (i < all.size() && all[i] != ' ') { w += all[i]; continue; }
                bool drop = w.empty();
                for (const char *n : {"map_buffer", "mapbuffer", "query", "debug", "program_binary", "vertex_array_object", "draw_buffers", "multi_draw",
                                      "discard_framebuffer", "instanced", "render_to_texture", "tiled_rendering", "fbo_color_attachments", "read_buffer",
                                      "EGL_sync", "EGL_image", "tessellation", "geometry", "parallel_shader"})
                    drop = drop || w.find(n) != std::string::npos;
                if (!drop) keep += w + " ";
                w.clear();
            }
            list = rt.strdup(keep);
        }
        c.ret(list);
    });

    rt.def("ANativeWindow_fromSurface", [](Cpu &c) { c.ret(c.arg(1) ? 0x2000 : 0); });
    rt.def("ANativeWindow_acquire", [](Cpu &) {});
    rt.def("ANativeWindow_release", [](Cpu &) {});
    rt.def("ANativeWindow_getWidth", [&st](Cpu &c) { c.ret(static_cast<uint32_t>(st.width)); });
    rt.def("ANativeWindow_getHeight", [&st](Cpu &c) { c.ret(static_cast<uint32_t>(st.height)); });
    rt.def("ANativeWindow_setBuffersGeometry", [&st](Cpu &c) {
#ifdef __ANDROID__
        ANativeWindow_setBuffersGeometry(static_cast<ANativeWindow *>(st.window), static_cast<int32_t>(c.arg(1)),
                                         static_cast<int32_t>(c.arg(2)), static_cast<int32_t>(c.arg(3)));
#else
        (void)st;
#endif
        c.ret(0);
    });
}

}  // namespace po
