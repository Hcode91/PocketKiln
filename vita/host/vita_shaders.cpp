// PocketKiln - checks the PS Vita shader translator on a game: finds every GXP program in a file (the eboot,
// or a shader file), translates it to GLSL ES 3.2 and compiles it with the desktop's OpenGL ES (Mesa).
// usage: vita-shaders <file> [out dir for the .glsl files]
#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <util/log.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace vita3k_log {
void (*sink)(int, const std::string &) = [](int level, const std::string &m) { std::fprintf(stderr, "[vita3k %d] %s\n", level, m.c_str()); };
}

static bool gl_init() {
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, nullptr, nullptr)) {   // no window system: Mesa's surfaceless platform
        auto gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (gpd) dpy = gpd(0x31DD, EGL_DEFAULT_DISPLAY, nullptr);
        if (!eglInitialize(dpy, nullptr, nullptr)) return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig cfg; EGLint n;
    eglChooseConfig(dpy, ca, &cfg, 1, &n);
    EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb);
    EGLint cx[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cx);
    return c && eglMakeCurrent(dpy, s, s, c);
}

int main(int argc, char **argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <file> [out dir]\n", argv[0]); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::stringstream ss; ss << in.rdbuf();
    std::string d = ss.str();
    bool gl = gl_init();
    std::printf("GL: %s\n", gl ? (const char *)glGetString(GL_VERSION) : "none");
    FeatureState features{};
    features.support_unknown_format = true;
    features.support_rgb_attributes = true;
    shader::Hints hints{};
    hints.attributes = nullptr;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.vertex_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.fragment_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    int found = 0, translated = 0, compiled = 0;
    for (size_t at = d.find("GXP\0", 0, 4); at != std::string::npos; at = d.find("GXP\0", at + 4, 4)) {
        if (at + sizeof(SceGxmProgram) > d.size()) break;
        auto *p = reinterpret_cast<const SceGxmProgram *>(d.data() + at);
        if (p->size < sizeof(SceGxmProgram) || at + p->size > d.size()) continue;
        found++;
        char name[64]; std::snprintf(name, sizeof name, "%s_%08zx", p->is_fragment() ? "frag" : "vert", at);
        std::string glsl;
        try {
            glsl = shader::convert_gxp(*p, name, features, shader::Target::GLSLOpenGL, hints).glsl;
        } catch (const std::exception &e) { std::printf("%s: translation failed: %s\n", name, e.what()); continue; }
        if (glsl.empty()) { std::printf("%s: no output\n", name); continue; }
        translated++;
        if (argc > 2) { std::ofstream o(std::string(argv[2]) + "/" + name + ".glsl"); o << glsl; }
        if (!gl) continue;
        GLuint s = glCreateShader(p->is_fragment() ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char *src = glsl.c_str();
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (ok) compiled++;
        else { char log[2048]; glGetShaderInfoLog(s, sizeof log, nullptr, log); std::printf("%s: compile failed: %.300s\n", name, log); }
        glDeleteShader(s);
    }
    std::printf("%d programs, %d translated, %d compiled\n", found, translated, compiled);
    return 0;
}
