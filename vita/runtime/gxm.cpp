#include <unordered_set>
// PocketKiln - the PS Vita runtime: SceGxm (the GPU library) on OpenGL ES 3.2.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Draws are recorded with copies of everything they read (state, uniform buffers, vertices, indices) and run
// later, in order, on one render thread that owns the GL context. Shaders are the game's GXP programs,
// translated to GLSL ES by Vita3K's shader recompiler (third_party/vita3k, GPL-2.0); much of the behaviour
// here follows Vita3K's SceGxm module and OpenGL renderer.
//
// Render targets are kept on the GPU: a color surface is a texture (and framebuffer) found by its address,
// so a frame drawn into a surface is shown by sceDisplaySetFrameBuf without a copy back to guest memory, and
// a texture whose data is a surface samples that surface.
extern "C" {
#include "vrt.h"
}
#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>
#include <shader/uniform_block.h>
#include <renderer/functions.h>
#include <renderer/pvrt-dec.h>
#include <util/log.h>

#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/native_window.h>
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <sys/stat.h>
#include <dirent.h>
#include <pthread.h>
#include <set>
#include <tuple>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>

namespace vita3k_log {
void (*sink)(int, const std::string &) = [](int level, const std::string &m) {
    if (level >= 3) rt_log("[shader] %s", m.c_str());
};
}

extern "C" void platform_make_current(void);
extern "C" void vrt_wait_vblank(void);

// ------------------------------------------------------------------ guest structures (the layouts Vita3K uses)
struct GColorSurface {
    uint32_t disabled : 1, downscale : 1, gamma : 2, : 28;
    uint32_t width, height, strideInPixels, data;
    uint32_t colorFormat, surfaceType, outputRegisterSize;
    SceGxmTexture backgroundTex;
};
static_assert(sizeof(GColorSurface) == 48);
struct GDepthStencil {
    uint32_t unk1 : 1, force_load : 1, force_store : 1, stride_ : 8, : 1, type_and_format : 20;
    uint32_t depth_data, stencil_data;
    float background_depth;
    uint32_t stencil : 8, mask : 1, unk2 : 1, : 22;
    uint32_t format() const { return (type_and_format & 0x7EEE) << 12; }
    bool disabled() const { return (type_and_format & 0x7EEE) == 0; }
};
static_assert(sizeof(GDepthStencil) == 20);
struct GNotification { uint32_t address, value; };

template <class T> static T *G_(uint32_t a) { return a ? reinterpret_cast<T *>(M + a) : nullptr; }

#define GXM_ERR_INVALID_POINTER 0x805b0005u
#define GXM_ERR_INVALID_VALUE   0x805b0004u

// ------------------------------------------------------------------ programs
using UBSizes = std::array<uint32_t, 15>;   // uniform buffer sizes in 32-bit words (0 is the default buffer)
// A registered program is a small guest block holding the GXP's address; vertex and fragment programs are
// guest blocks whose first word is the GXP address (so sceGxm*ProgramGetProgram is a load), then a host index.
struct VertexProgram {
    uint32_t guest, gxp;
    std::vector<SceGxmVertexAttribute> attributes;
    std::vector<SceGxmVertexStream> streams;
    UBSizes ub_sizes{}, ub_offsets{};
    uint32_t ub_total = 0;
    shader::usse::AttributeInformationMap attr_infos;
    gxp::TextureInfo textures_used;
};
struct FragmentProgram {
    uint32_t guest, gxp;
    SceGxmBlendInfo blend{};
    bool has_blend = false;
    uint32_t output_format = 0;
    UBSizes ub_sizes{}, ub_offsets{};
    uint32_t ub_total = 0;
    gxp::TextureInfo textures_used;
};
static std::mutex prog_lock;
static std::vector<std::unique_ptr<VertexProgram>> vprogs;
static std::vector<std::unique_ptr<FragmentProgram>> fprogs;
#define VP_MAGIC 0x56505247u
#define FP_MAGIC 0x46505247u

static void layout_ub(UBSizes &sizes, UBSizes &offsets, uint32_t &total) {
    uint32_t last = 0;
    for (size_t i = 0; i < sizes.size(); i++) {
        if (sizes[i]) { offsets[i] = last; last += (sizes[i] + 3) & ~3u; }
        else offsets[i] = 0xffffffffu;
    }
    total = last;
}
static VertexProgram *vp_of(uint32_t g) {
    if (!g || LD32(g + 4) != VP_MAGIC) return nullptr;
    std::lock_guard<std::mutex> l(prog_lock);
    uint32_t k = LD32(g + 8);
    return k < vprogs.size() ? vprogs[k].get() : nullptr;
}
static FragmentProgram *fp_of(uint32_t g) {
    if (!g || LD32(g + 4) != FP_MAGIC) return nullptr;
    std::lock_guard<std::mutex> l(prog_lock);
    uint32_t k = LD32(g + 8);
    return k < fprogs.size() ? fprogs[k].get() : nullptr;
}

/* a vertex / fragment program for a GXP (the patcher's work, without the guest object) */
static std::unique_ptr<VertexProgram> make_vertex_program(uint32_t gxp, const std::vector<SceGxmVertexAttribute> &attrs,
                                                          const std::vector<SceGxmVertexStream> &streams) {
    auto vp = std::make_unique<VertexProgram>();
    vp->gxp = gxp;
    vp->attributes = attrs;
    vp->streams = streams;
    vp->streams.resize(16);
    const SceGxmProgram &g = *reinterpret_cast<const SceGxmProgram *>(M + gxp);
    shader::usse::get_uniform_buffer_sizes(g, vp->ub_sizes);
    layout_ub(vp->ub_sizes, vp->ub_offsets, vp->ub_total);
    shader::usse::get_attribute_informations(g, vp->attr_infos);
    vp->textures_used = gxp::get_textures_used(g);
    if (vp->attr_infos.empty() && g.primary_reg_count)
        for (size_t i = 0; i < vp->attributes.size(); i++)
            vp->attr_infos.emplace(vp->attributes[i].regIndex, shader::usse::AttributeInformation((uint16_t)i, SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
    return vp;
}
static std::unique_ptr<FragmentProgram> make_fragment_program(uint32_t gxp) {
    auto fp = std::make_unique<FragmentProgram>();
    fp->gxp = gxp;
    const SceGxmProgram &g = *reinterpret_cast<const SceGxmProgram *>(M + gxp);
    shader::usse::get_uniform_buffer_sizes(g, fp->ub_sizes);
    layout_ub(fp->ub_sizes, fp->ub_offsets, fp->ub_total);
    fp->textures_used = gxp::get_textures_used(g);
    return fp;
}

/* ------------------------------------------------------------------ the shader list
   Every shader combination a renderer builds is written down (shader_cache/shader_list.txt, one line each), with
   the GXP programs it needs kept beside it (shader_cache/gxp/). At the next start, and on the first start with the
   list the catalogue ships (shipped_list.txt: only hashes and draw settings, no game code), the warm-up below
   builds them all before the game draws, so the shaders are ready the first time they're needed.
   A line: kind (gl / vk), vertex and fragment program hashes, colour format, then hex: the vertex attributes, the
   streams, the used fragment textures' formats (16), and for Vulkan the pipeline's fixed state. */
namespace slist {
static std::mutex lock;
static std::unordered_set<std::string> seen;
static std::string dir;   // the shader cache folder ("": none)
static FILE *out;
static uint64_t hash_of(uint32_t gxp) {   // (as gl::gxp_hash: the program's bytes)
    uint32_t size = std::min<uint32_t>(LD32(gxp + 8), 1u << 20);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < size; i++) h = (h ^ M[gxp + i]) * 1099511628211ull;
    return h;
}
static std::string hex(const void *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s; s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) { uint8_t b = ((const uint8_t *)p)[i]; s += d[b >> 4]; s += d[b & 15]; }
    return n ? s : "-";
}
static std::vector<uint8_t> unhex(const std::string &s) {
    std::vector<uint8_t> v;
    if (s == "-") return v;
    for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back((uint8_t)strtoul(s.substr(i, 2).c_str(), nullptr, 16));
    return v;
}
static void open_dir(const std::string &d) {
    std::lock_guard<std::mutex> l(lock);
    if (!dir.empty() || d.empty()) return;
    dir = d;
    mkdir(dir.c_str(), 0755);
    mkdir((dir + "/gxp").c_str(), 0755);
    if (FILE *f = fopen((dir + "/shader_list.txt").c_str(), "r")) {
        char line[8192];
        while (fgets(line, sizeof line, f)) { size_t n = strlen(line); while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0; if (n) seen.insert(line); }
        fclose(f);
    }
    out = fopen((dir + "/shader_list.txt").c_str(), "a");
}
static void keep_gxp(uint32_t gxp, uint64_t h) {
    char path[1200]; snprintf(path, sizeof path, "%s/gxp/%016llx.gxp", dir.c_str(), (unsigned long long)h);
    struct stat st;
    if (stat(path, &st) == 0) return;
    uint32_t size = std::min<uint32_t>(LD32(gxp + 8), 1u << 20);
    std::string tmp = std::string(path) + ".tmp";
    if (FILE *f = fopen(tmp.c_str(), "wb")) { fwrite(M + gxp, 1, size, f); fclose(f); rename(tmp.c_str(), path); }
}
static void texture_formats(const FragmentProgram *fp, const SceGxmTexture *tex, uint32_t f[16]) {
    for (int i = 0; i < 16; i++) f[i] = fp->textures_used[i] ? (uint32_t)gxm::get_format(tex[i]) : 0;
}
/* a combination a renderer is building (kind "gl" or "vk"; state: Vulkan's fixed state, or none) */
static void add(const char *kind, const VertexProgram *vp, const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex,
                const void *state, size_t state_size) {
    if (dir.empty()) return;
    uint64_t vh = hash_of(vp->gxp), fh = hash_of(fp->gxp);
    uint32_t tf[16]; texture_formats(fp, tex, tf);
    std::vector<SceGxmVertexStream> streams(vp->streams.begin(), vp->streams.begin() + std::min<size_t>(vp->streams.size(), 16));
    char head[96]; snprintf(head, sizeof head, "%s %016llx %016llx %08x ", kind, (unsigned long long)vh, (unsigned long long)fh, color_format);
    std::string line = head + hex(vp->attributes.data(), vp->attributes.size() * sizeof(SceGxmVertexAttribute)) + " " +
                       hex(streams.data(), streams.size() * sizeof(SceGxmVertexStream)) + " " + hex(tf, sizeof tf) + " " + hex(state, state_size);
    std::lock_guard<std::mutex> l(lock);
    if (!seen.insert(line).second) return;
    keep_gxp(vp->gxp, vh); keep_gxp(fp->gxp, fh);
    if (out) { fprintf(out, "%s\n", line.c_str()); fflush(out); }
}
} // namespace slist

// ------------------------------------------------------------------ recorded work for the render thread
struct StencilSide { uint32_t func = 0x0E000000u, sfail = 0, zfail = 0, zpass = 0; uint8_t cmask = 0xff, wmask = 0xff, ref = 0; };
struct DrawState {
    uint32_t vp = 0, fp = 0;                  // guest program blocks
    uint32_t cull = 0, two_sided = 0;
    uint32_t front_depth_func = 0x01C00000u, back_depth_func = 0x01C00000u, front_depth_write = 0, back_depth_write = 0;
    uint32_t front_poly = 0, back_poly = 0;
    uint32_t front_fp_mode = 0, back_fp_mode = 0;   // 0 enabled, 1 disabled
    int32_t front_bias_factor = 0, front_bias_units = 0;
    StencilSide front_stencil, back_stencil;
    bool viewport_enabled = true;
    float vp_off[3] = {0, 0, 0.5f}, vp_scale[3] = {1, 1, 0.5f};
    uint32_t clip_mode = 0, clip_xmin = 0, clip_ymin = 0, clip_xmax = 0, clip_ymax = 0;
    uint32_t point_line_width = 1;
};
struct Draw {
    DrawState st;
    uint32_t prim = 0, index_type = 0, index_count = 0, instances = 1;
    std::vector<uint8_t> indices;
    std::vector<uint8_t> streams[16];         // vertex data, from the stream's start
    std::vector<uint8_t> vert_ub, frag_ub;    // uniform buffers packed for the SSBOs
    SceGxmTexture textures[32];               // 0-15 fragment, 16-31 vertex
    gxp::TextureInfo frag_tex, vert_tex;
};
struct Scene {
    GColorSurface color{};
    GDepthStencil ds{};
    bool has_ds = false;
    uint32_t rt_w = 0, rt_h = 0;   // the render target's size (a scene drawing only depth has no colour surface to say)
    std::vector<Draw> draws;
    GNotification vnotif{}, fnotif{};
};
struct CommandList { std::vector<Draw> draws; };

// ------------------------------------------------------------------ contexts
struct Context {
    bool deferred = false;
    DrawState st;
    uint32_t vert_ub[15] = {}, frag_ub[15] = {};
    SceGxmTexture textures[32] = {};
    uint32_t stream_data[16] = {};
    // default uniform buffer ring buffers
    uint32_t vring = 0, vring_size = 0, vring_used = 0, fring = 0, fring_size = 0, fring_used = 0;
    bool vring_reserved = false, fring_reserved = false;
    uint32_t vdm_cb = 0, vertex_cb = 0, fragment_cb = 0, cb_user = 0;
    bool in_scene = false;
    std::unique_ptr<Scene> scene;
    std::vector<Draw> list;                   // a deferred context's command list being recorded
};
static std::mutex ctx_lock;
static std::vector<std::unique_ptr<Context>> contexts;
#define CTX_MAGIC 0x47435458u
static Context *ctx_of(uint32_t g) {
    if (!g || LD32(g) != CTX_MAGIC) return nullptr;
    std::lock_guard<std::mutex> l(ctx_lock);
    uint32_t k = LD32(g + 4);
    return k < contexts.size() ? contexts[k].get() : nullptr;
}

// ------------------------------------------------------------------ the render thread
static std::mutex rq_lock;
static std::condition_variable rq_cv, rq_done_cv;
static std::deque<std::function<void()>> rq;
static uint64_t rq_submitted, rq_completed;
static std::once_flag render_once;
static void render_thread_main();
static void render_start() {
    std::call_once(render_once, [] { std::thread(render_thread_main).detach(); });
}
static uint64_t submit(std::function<void()> fn) {
    render_start();
    std::lock_guard<std::mutex> l(rq_lock);
    rq.push_back(std::move(fn));
    rq_cv.notify_one();
    return ++rq_submitted;
}
static void wait_done(uint64_t ticket) {
    std::unique_lock<std::mutex> l(rq_lock);
    rq_done_cv.wait(l, [&] { return rq_completed >= ticket; });
}
static void wait_idle() {
    uint64_t t;
    { std::lock_guard<std::mutex> l(rq_lock); t = rq_submitted; }
    wait_done(t);
}

// ------------------------------------------------------------------ GL renderer (render thread only)
extern int screen_w, screen_h;
void vita_frame_shot(int w, int h);

static void perf_frame(double swap_secs);   // performance log, below
static int perf_shaders, perf_shaders_loaded;   // programs built from the Vita's code / loaded from the cache
static double perf_shader_secs;
static double perf_gpu;   // GPU time, from timer queries (GL_EXT_disjoint_timer_query)
static int perf_gpu_frames;
/* GPU profile: every 5 s one frame has each scene timed, and the next one each draw; the slowest go to the log */
static int prof_mode, prof_request, prof_next = 1;   // 0 off, 1 scenes, 2 draws
struct ProfQ { unsigned q; std::string what; };
static std::vector<ProfQ> prof_pending;
static int prof_pending_kind;
namespace gl {
static bool ready;
static GLuint vao, vbo[16], ibo, ssbo[2], info_ubo[2];
static bool fetch_ext;          // GL_EXT_shader_framebuffer_fetch: programmable blending
static bool norm16_ext;         // GL_EXT_texture_norm16: 16-bit normalised textures

struct Surface { GLuint tex = 0, fbo = 0; uint32_t w = 0, h = 0, format = 0; uint64_t used = 0, version = 0; };
/* a render target sampled through a texture bigger than itself (games draw at a lower resolution into a
   full-size buffer and scale the UVs): its pixels copied to the top-left of a texture that size */
struct SurfaceView { GLuint tex = 0, fbo = 0; uint64_t version = ~0ull; };
static std::unordered_map<uint32_t, Surface> surfaces;          // by color surface data address
struct DepthBuf { GLuint rb = 0; uint32_t w = 0, h = 0; };
static std::unordered_map<uint32_t, DepthBuf> depths;           // by depth data address
static std::map<std::pair<uint32_t, uint32_t>, GLuint> fbos;     // (color, depth) -> framebuffer
/* depth drawn with no colour (shadow maps), kept as textures the game then samples at the depth buffer's address */
struct DepthTex { GLuint tex = 0, fbo = 0; uint32_t w = 0, h = 0; };
static std::unordered_map<uint32_t, DepthTex> depth_textures;

struct TexEntry { GLuint tex = 0; uint64_t hash = 0; uint64_t frame = 0; SceGxmTexture desc{}; };
static std::unordered_map<uint64_t, TexEntry> textures;
static uint64_t frame_no = 1;

static std::map<std::string, GLuint> shader_cache;
static std::map<std::pair<GLuint, GLuint>, GLuint> program_cache;

static std::unordered_map<GLuint, std::string> shader_src;   // each compiled shader's GLSL
static GLuint compile(GLenum type, const std::string &src, const char *what) {
    GLuint s = glCreateShader(type);
    const char *p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetShaderInfoLog(s, sizeof log, nullptr, log);
        rt_log("[gxm] %s shader failed to compile: %.600s", what, log);
        glDeleteShader(s);
        return 0;
    }
    shader_src[s] = src;
    return s;
}
/* A fragment shader may read an output its vertex shader never writes (the Vita reads zero). Some drivers
   (Adreno) won't link that, so the vertex shader gets those outputs, set to zero. "" if nothing's missing. */
static std::string add_missing_outputs(const std::string &vs, const std::string &fs) {
    std::string decls, sets;
    size_t pos = 0;
    while ((pos = fs.find("layout(location = ", pos)) != std::string::npos) {
        size_t end = fs.find(';', pos);
        if (end == std::string::npos) break;
        std::string line = fs.substr(pos, end - pos);
        pos = end;
        size_t in = line.find(") in ");
        if (in == std::string::npos) continue;
        size_t name_at = line.find_last_of(' ');
        std::string name = line.substr(name_at + 1);
        if (name.rfind("v_", 0) != 0) continue;
        std::string type = line.find("vec4") != std::string::npos ? "vec4" : line.find("vec3") != std::string::npos ? "vec3" :
                           line.find("vec2") != std::string::npos ? "vec2" : "float";
        // already an output of the vertex shader?
        bool have = false;
        for (size_t q = 0; (q = vs.find(name, q)) != std::string::npos; q += name.size()) {
            size_t ls = vs.rfind('\n', q); ls = ls == std::string::npos ? 0 : ls + 1;
            std::string l = vs.substr(ls, q - ls);
            if (l.find(" out ") != std::string::npos) { have = true; break; }
        }
        if (have) continue;
        std::string loc = line.substr(0, in + 1);   // layout(location = N)
        decls += loc + " out " + type + " " + name + ";\n";
        sets += "    " + name + " = " + type + "(0.0);\n";
    }
    if (decls.empty()) return "";
    std::string out = vs;
    size_t main_at = out.find("void main()");
    if (main_at == std::string::npos) return "";
    out.insert(main_at, decls);
    size_t brace = out.find('{', main_at + decls.size());
    if (brace == std::string::npos) return "";
    out.insert(brace + 1, "\n" + sets);
    return out;
}

static FeatureState features() {
    FeatureState f{};
    f.direct_fragcolor = fetch_ext;
    f.support_unknown_format = false;
    f.support_rgb_attributes = true;
    f.support_scaled_attribute_formats = true;
    f.discard_disabled_side = true;
    return f;
}

/* The translator gives each shader its uniforms as a storage buffer (std430). On Adreno, storage buffers are read
   through the slow memory path, while uniform buffers come from fast constant memory, and the Vita's shaders read
   their uniforms often (one sea shader, dozens of times a pixel). Each block is only vec4 arrays, laid out the same
   either way, so it becomes a uniform buffer (bindings 4 and 5) when it fits one. */
static GLint max_ubo_size() {
    static GLint v = 0;
    if (!v) { glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &v); v = std::min<GLint>(std::max<GLint>(v, 16384), 65536); }
    return v;
}
static std::string ssbo_to_ubo(const std::string &glsl) {
    std::string out = glsl;
    for (int b = 0; b < 2; b++) {
        const std::string head = "layout(binding = " + std::to_string(b) + ", std430) restrict readonly buffer ";
        size_t at = out.find(head);
        if (at == std::string::npos) continue;
        size_t open = out.find('{', at), close = out.find('}', at);
        if (open == std::string::npos || close == std::string::npos || close < open) continue;
        // every member must be "vec4 name[N];"
        size_t bytes = 0; bool ok = true;
        std::string body = out.substr(open + 1, close - open - 1);
        size_t pos = 0;
        while (ok) {
            size_t e = body.find(';', pos);
            if (e == std::string::npos) { ok = body.find_first_not_of(" \t\r\n", pos) == std::string::npos; break; }
            std::string m = body.substr(pos, e - pos);
            size_t v = m.find("vec4 "), lb = m.find('['), rb = m.find(']');
            if (v == std::string::npos || m.find_first_not_of(" \t\r\n") != v || lb == std::string::npos || rb == std::string::npos || rb < lb) { ok = false; break; }
            long n = strtol(m.c_str() + lb + 1, nullptr, 10);
            if (n <= 0) { ok = false; break; }
            bytes += (size_t)n * 16;
            pos = e + 1;
        }
        if (!ok || bytes == 0 || bytes > (size_t)max_ubo_size()) continue;
        out.replace(at, head.size(), "layout(binding = " + std::to_string(4 + b) + ", std140) uniform ");
    }
    return out;
}

static GLuint vertex_shader(const VertexProgram *vp) {
    std::string key = "v" + std::to_string(vp->gxp) + "_" + std::to_string((uintptr_t)vp);
    auto it = shader_cache.find(key);
    if (it != shader_cache.end()) return it->second;
    shader::Hints hints{};
    hints.attributes = &vp->attributes;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.vertex_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.fragment_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    char name[32]; snprintf(name, sizeof name, "vert_%08x", vp->gxp);
    std::string glsl;
    try { glsl = shader::convert_gxp(*G_<SceGxmProgram>(vp->gxp), name, features(), shader::Target::GLSLOpenGL, hints).glsl; }
    catch (...) { rt_log("[gxm] %s: translation failed", name); }
    glsl = ssbo_to_ubo(glsl);
    if (getenv("VITA_DUMP_GLSL")) { std::string p = std::string(getenv("VITA_DUMP_GLSL")) + "/" + name + ".vert"; if (FILE *f = fopen(p.c_str(), "w")) { fputs(glsl.c_str(), f); fclose(f); } }
    GLuint s = glsl.empty() ? 0 : compile(GL_VERTEX_SHADER, glsl, name);
    shader_cache[key] = s;
    return s;
}
static GLuint fragment_shader(const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex) {
    std::string key = "f" + std::to_string(fp->gxp) + "_" + std::to_string(color_format);
    shader::Hints hints{};
    hints.attributes = nullptr;
    hints.color_format = (SceGxmColorFormat)color_format;
    for (int i = 0; i < 16; i++) {
        hints.fragment_textures[i] = fp->textures_used[i] ? gxm::get_format(tex[i]) : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        hints.vertex_textures[i] = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        if (fp->textures_used[i]) key += "_" + std::to_string(gxm::get_num_components(gxm::get_base_format(hints.fragment_textures[i])));
    }
    auto it = shader_cache.find(key);
    if (it != shader_cache.end()) return it->second;
    char name[32]; snprintf(name, sizeof name, "frag_%08x", fp->gxp);
    std::string glsl;
    try { glsl = shader::convert_gxp(*G_<SceGxmProgram>(fp->gxp), name, features(), shader::Target::GLSLOpenGL, hints).glsl; }
    catch (...) { rt_log("[gxm] %s: translation failed", name); }
    glsl = ssbo_to_ubo(glsl);
    if (getenv("VITA_DUMP_GLSL")) { std::string p = std::string(getenv("VITA_DUMP_GLSL")) + "/frag_" + std::to_string(fp->gxp) + "_" + std::to_string(color_format) + ".frag"; if (FILE *f = fopen(p.c_str(), "w")) { fputs(glsl.c_str(), f); fclose(f); } }
    GLuint s = glsl.empty() ? 0 : compile(GL_FRAGMENT_SHADER, glsl, name);
    shader_cache[key] = s;
    return s;
}
static GLuint program(GLuint vs, GLuint fs) {
    auto key = std::make_pair(vs, fs);
    auto it = program_cache.find(key);
    if (it != program_cache.end()) return it->second;
    GLuint p = glCreateProgram();
    glAttachShader(p, vs); glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048]; glGetProgramInfoLog(p, sizeof log, nullptr, log);
        rt_log("[gxm] program link failed: %.600s", log);
        glDeleteProgram(p); p = 0;
    }
    program_cache[key] = p;
    return p;
}

/* Programs saved to storage (glProgramBinary), so a shader the game has used before costs nothing the next time:
   no translation from the Vita's code, no compiling by the driver. Each is named after what it's made from (the
   Vita programs' code, the vertex formats, the colour and texture formats) and the GL driver it was made by; a
   driver that won't take one back (after an update) has it built again. Kept beside the save folder. */
static uint64_t fnv_full(const void *data, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static std::string cache_dir;
static uint64_t driver_id;
static uint64_t gxp_hash(uint32_t gxp) {
    static std::unordered_map<uint32_t, uint64_t> memo;
    auto it = memo.find(gxp);
    if (it != memo.end()) return it->second;
    uint32_t size = std::min<uint32_t>(LD32(gxp + 8), 1u << 20);   // SceGxmProgram.size
    return memo[gxp] = fnv_full(M + gxp, size);
}
/* builds a program from the Vita's shaders (translating them, the driver compiling them), saving it at path */
static GLuint build_program(const VertexProgram *vp, const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex,
                            const char *path) {
    double t0 = platform_time();
    GLuint vs = vertex_shader(vp), fs = fragment_shader(fp, color_format, tex);
    GLuint p = 0;
    if (vs && fs) {
        p = glCreateProgram();
        glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glAttachShader(p, vs); glAttachShader(p, fs);
        glLinkProgram(p);
        GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            // a fragment input the vertex shader doesn't write: give the vertex shader that output, and try again
            std::string fixed = add_missing_outputs(shader_src[vs], shader_src[fs]);
            GLuint vs2 = fixed.empty() ? 0 : compile(GL_VERTEX_SHADER, fixed, "vertex (with outputs added)");
            if (vs2) {
                glDetachShader(p, vs);
                glAttachShader(p, vs2);
                glLinkProgram(p);
                glGetProgramiv(p, GL_LINK_STATUS, &ok);
            }
            if (!ok) {
                char log[2048]; glGetProgramInfoLog(p, sizeof log, nullptr, log);
                rt_log("[gxm] program link failed: %.600s", log);
                glDeleteProgram(p); p = 0;
            }
        }
        if (ok && path[0]) {
            GLint len = 0; glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
            if (len > 0) {
                std::vector<uint8_t> b(len + 4);
                GLenum fmt = 0; GLsizei got = 0;
                glGetProgramBinary(p, len, &got, &fmt, b.data() + 4);
                memcpy(b.data(), &fmt, 4);
                std::string tmp = std::string(path) + ".tmp";
                if (got > 0) if (FILE *f = fopen(tmp.c_str(), "wb")) {
                    bool w = fwrite(b.data(), 1, got + 4, f) == (size_t)got + 4;
                    if (fclose(f) == 0 && w) rename(tmp.c_str(), path); else remove(tmp.c_str());
                }
            }
        }
    }
    perf_shaders++;
    perf_shader_secs += platform_time() - t0;
    return p;
}

static uint64_t program_key(const VertexProgram *vp, const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex) {
    uint64_t k = fnv_full("pk-v3", 5, driver_id);   // (v2: uniforms in uniform buffers; v3: the uniform copy unrolled)
    uint64_t vh = gxp_hash(vp->gxp), fh = gxp_hash(fp->gxp);
    k = fnv_full(&vh, 8, k);
    if (!vp->attributes.empty()) k = fnv_full(vp->attributes.data(), vp->attributes.size() * sizeof(SceGxmVertexAttribute), k);
    k = fnv_full(&fh, 8, k);
    k = fnv_full(&color_format, 4, k);
    for (int i = 0; i < 16; i++) if (fp->textures_used[i]) { uint32_t f = (uint32_t)gxm::get_format(tex[i]); k = fnv_full(&f, 4, k); }
    return k;
}

/* New programs are built on a thread of their own, with a GL context sharing the render thread's, so a scene's
   first frames don't stop while the driver compiles (on a phone, up to a second or more a shader): until its
   program is ready a draw is left out. Saved programs load at once. Without a second context, they're built
   where they're needed. */
struct BuildJob { uint64_t key; VertexProgram vp; FragmentProgram fp; uint32_t color_format; SceGxmTexture tex[16]; std::string path; };
static std::mutex prog_lock;
static std::condition_variable build_cv;
static std::unordered_map<uint64_t, GLuint> programs;   // 0: being built (or failed)
static std::deque<BuildJob> build_jobs;
static int build_thread_state;   // 0 not started, 1 ready, -1 no second context
static void build_thread_main() {
    int ok = platform_shared_context();
    {
        std::lock_guard<std::mutex> l(prog_lock);
        build_thread_state = ok ? 1 : -1;
        build_cv.notify_all();
    }
    if (!ok) { rt_log("[gxm] shaders are built on the render thread (no second GL context)"); return; }
    pthread_setname_np(pthread_self(), "shader builder");
    for (;;) {
        BuildJob j;
        {
            std::unique_lock<std::mutex> l(prog_lock);
            build_cv.wait(l, [] { return !build_jobs.empty(); });
            j = std::move(build_jobs.front());
            build_jobs.pop_front();
        }
        GLuint p = build_program(&j.vp, &j.fp, j.color_format, j.tex, j.path.c_str());
        glFinish();   // done before the render thread uses it
        std::lock_guard<std::mutex> l(prog_lock);
        programs[j.key] = p;
    }
}
static GLuint cached_program(const VertexProgram *vp, const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex) {
    uint64_t k = program_key(vp, fp, color_format, tex);
    {
        std::lock_guard<std::mutex> l(prog_lock);
        auto it = programs.find(k);
        if (it != programs.end()) return it->second;
    }
    slist::add("gl", vp, fp, color_format, tex, nullptr, 0);
    char path[1200] = "";
    if (!cache_dir.empty()) snprintf(path, sizeof path, "%s/%016llx.bin", cache_dir.c_str(), (unsigned long long)k);
    if (path[0]) if (FILE *f = fopen(path, "rb")) {
        std::vector<uint8_t> b;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 4 && n < (64 << 20)) { b.resize(n); if (fread(b.data(), 1, n, f) != (size_t)n) b.clear(); }
        fclose(f);
        if (b.size() > 4) {
            GLenum fmt; memcpy(&fmt, b.data(), 4);
            GLuint p = glCreateProgram();
            glProgramBinary(p, fmt, b.data() + 4, (GLsizei)(b.size() - 4));
            GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (ok) {
                perf_shaders_loaded++;
                std::lock_guard<std::mutex> l(prog_lock);
                return programs[k] = p;
            }
            glDeleteProgram(p);   // the driver won't take it: build it again
        }
    }
    {
        std::unique_lock<std::mutex> l(prog_lock);
        if (!build_thread_state) {
            build_thread_state = 2;   // starting
            std::thread(build_thread_main).detach();
        }
        build_cv.wait(l, [] { return build_thread_state != 2; });
        if (build_thread_state == 1) {
            BuildJob j;
            j.key = k; j.vp = *vp; j.fp = *fp; j.color_format = color_format; memcpy(j.tex, tex, sizeof j.tex); j.path = path;
            programs[k] = 0;   // left out until it's built
            build_jobs.push_back(std::move(j));
            build_cv.notify_all();
            return 0;
        }
    }
    GLuint p = build_program(vp, fp, color_format, tex, path);
    std::lock_guard<std::mutex> l(prog_lock);
    return programs[k] = p;
}

static void init() {
    if (ready) return;
    platform_make_current();
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(16, vbo);
    glGenBuffers(1, &ibo);
    glGenBuffers(2, ssbo);
    glGenBuffers(2, info_ubo);
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    fetch_ext = ext && strstr(ext, "GL_EXT_shader_framebuffer_fetch");
    norm16_ext = ext && strstr(ext, "GL_EXT_texture_norm16");

    rt_log("[gxm] GL: %s / %s; framebuffer fetch: %s", glGetString(GL_VERSION), glGetString(GL_RENDERER), fetch_ext ? "yes" : "no");
    {
        std::string drv = std::string((const char *)glGetString(GL_VERSION)) + "|" + (const char *)glGetString(GL_RENDERER);
        driver_id = fnv_full(drv.data(), drv.size());
        GLint nfmt = 0; glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
        std::string save = vrt_save_path;
        size_t slash = save.find_last_of('/');
        if (nfmt > 0 && slash != std::string::npos && slash > 0) {
            cache_dir = save.substr(0, slash) + "/shader_cache";
            mkdir(cache_dir.c_str(), 0755);
        }
        rt_log("[gxm] shader cache: %s", cache_dir.empty() ? "off (the driver can't save programs)" : cache_dir.c_str());
        slist::open_dir(slash != std::string::npos && slash > 0 ? save.substr(0, slash) + "/shader_cache" : "shader_cache");
    }
    ready = true;
}

// --- the stream ring: each scene's per-draw data (render info blocks, uniform buffers, vertex streams, indices)
// goes up in one piece, to a part of one large buffer the GPU is done with (fences), and the draws point into it.
// One upload a scene instead of several buffer re-specifications a draw, which make drivers wait for the GPU.
struct RingFence { GLsync f; size_t begin, end; };
static GLuint ring;
static size_t ring_size = 32u << 20, ring_head;
static std::deque<RingFence> ring_fences;
static GLint ring_align;
static std::vector<uint8_t> staging;
static size_t stage(const void *p, size_t n, size_t min = 0) {   // where it goes in the scene's block
    if (!ring_align) {   // the buffers' offset alignment
        GLint a = 16, u = 16;
        glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &a);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &u);
        ring_align = std::max({a, u, (GLint)16});
    }
    size_t off = (staging.size() + ring_align - 1) / ring_align * ring_align;
    size_t m = std::max(n, min);
    staging.resize(off + m);
    if (n) memcpy(staging.data() + off, p, n);
    if (m > n) memset(staging.data() + off + n, 0, m - n);
    return off;
}
static size_t ring_upload() {   // the staged block's offset in the ring
    size_t n = (staging.size() + ring_align - 1) / ring_align * ring_align;
    if (!ring || n > ring_size) {   // (bigger than the ring: a bigger one)
        while (n > ring_size) ring_size *= 2;
        if (!ring) glGenBuffers(1, &ring);
        glBindBuffer(GL_COPY_WRITE_BUFFER, ring);
        glBufferData(GL_COPY_WRITE_BUFFER, ring_size + 65536, nullptr, GL_STREAM_DRAW);   // (+ room for a uniform block read past the end)
        for (auto &f : ring_fences) glDeleteSync(f.f);
        ring_fences.clear();
        ring_head = 0;
    }
    if (ring_head + n > ring_size) ring_head = 0;
    size_t b = ring_head, e = b + n;
    // the newest part still in use that this overlaps: wait for it (and so everything before it)
    int last = -1;
    for (int i = 0; i < (int)ring_fences.size(); i++) if (ring_fences[i].begin < e && b < ring_fences[i].end) last = i;
    for (int i = 0; i <= last; i++) {
        if (i == last) glClientWaitSync(ring_fences[i].f, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(ring_fences[i].f);
    }
    if (last >= 0) ring_fences.erase(ring_fences.begin(), ring_fences.begin() + last + 1);
    glBindBuffer(GL_COPY_WRITE_BUFFER, ring);
    if (void *m = glMapBufferRange(GL_COPY_WRITE_BUFFER, b, n, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT)) {
        memcpy(m, staging.data(), staging.size());
        glUnmapBuffer(GL_COPY_WRITE_BUFFER);
    } else glBufferSubData(GL_COPY_WRITE_BUFFER, b, staging.size(), staging.data());
    ring_head = e;
    return b;
}
static void ring_fence(size_t begin, size_t end) {
    ring_fences.push_back({glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), begin, end});
}

// --- color surfaces
static GLenum surface_internal(uint32_t color_format, GLenum *fmt, GLenum *type) {
    switch (gxm::get_base_format((SceGxmColorFormat)color_format)) {
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16: *fmt = GL_RGBA; *type = GL_HALF_FLOAT; return GL_RGBA16F;
    case SCE_GXM_COLOR_BASE_FORMAT_F32: *fmt = GL_RED; *type = GL_FLOAT; return GL_R32F;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16: *fmt = GL_RG; *type = GL_HALF_FLOAT; return GL_RG16F;
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10: *fmt = GL_RGB; *type = GL_UNSIGNED_INT_10F_11F_11F_REV; return GL_R11F_G11F_B10F;
    default: *fmt = GL_RGBA; *type = GL_UNSIGNED_BYTE; return GL_RGBA8;
    }
}
static Surface &surface(const GColorSurface &cs) {
    Surface &s = surfaces[cs.data];
    if (!s.tex || s.w != cs.width || s.h != cs.height || s.format != cs.colorFormat) {
        if (s.tex) glDeleteTextures(1, &s.tex);
        if (s.fbo) { glDeleteFramebuffers(1, &s.fbo); s.fbo = 0; }
        s.version++;
        glGenTextures(1, &s.tex);
        glBindTexture(GL_TEXTURE_2D, s.tex);
        GLenum f, t, in = surface_internal(cs.colorFormat, &f, &t);
        glTexStorage2D(GL_TEXTURE_2D, 1, in, cs.width, cs.height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        s.w = cs.width; s.h = cs.height; s.format = cs.colorFormat;
        for (auto it = fbos.begin(); it != fbos.end();) {
            if (it->first.first == cs.data) { glDeleteFramebuffers(1, &it->second); it = fbos.erase(it); } else ++it;
        }
        // start black, not undefined
        GLuint tmp; glGenFramebuffers(1, &tmp);
        glBindFramebuffer(GL_FRAMEBUFFER, tmp);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
        glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, 0); glDeleteFramebuffers(1, &tmp);
    }
    return s;
}
static GLuint framebuffer(const GColorSurface &cs, const GDepthStencil *ds) {
    Surface &s = surface(cs);
    uint32_t daddr = ds && !ds->disabled() ? (ds->depth_data ? ds->depth_data : ds->stencil_data ? ds->stencil_data : 1) : 0;
    auto key = std::make_pair(cs.data, daddr);
    auto it = fbos.find(key);
    if (it != fbos.end()) return it->second;
    GLuint fbo; glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
    if (daddr) {
        DepthBuf &d = depths[daddr];
        if (!d.rb || d.w < cs.width || d.h < cs.height) {
            if (d.rb) glDeleteRenderbuffers(1, &d.rb);
            glGenRenderbuffers(1, &d.rb);
            glBindRenderbuffer(GL_RENDERBUFFER, d.rb);
            d.w = std::max(d.w, cs.width); d.h = std::max(d.h, cs.height);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, d.w, d.h);
        }
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, d.rb);
    }
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) rt_log("[gxm] framebuffer for %08x incomplete (%#x)", cs.data, st);
    fbos[key] = fbo;
    return fbo;
}

// --- textures
static const GLint SW_R[4] = {GL_RED, GL_ZERO, GL_ZERO, GL_ONE}, SW_000R[4] = {GL_RED, GL_ZERO, GL_ZERO, GL_ZERO},
    SW_111R[4] = {GL_RED, GL_ONE, GL_ONE, GL_ONE}, SW_RRRR[4] = {GL_RED, GL_RED, GL_RED, GL_RED},
    SW_0RRR[4] = {GL_RED, GL_RED, GL_RED, GL_ZERO}, SW_1RRR[4] = {GL_RED, GL_RED, GL_RED, GL_ONE},
    SW_R000[4] = {GL_ZERO, GL_ZERO, GL_ZERO, GL_RED}, SW_R111[4] = {GL_ONE, GL_ONE, GL_ONE, GL_RED},
    SW_GR[4] = {GL_RED, GL_GREEN, GL_ZERO, GL_ONE}, SW_00GR[4] = {GL_RED, GL_GREEN, GL_ZERO, GL_ZERO},
    SW_GRRR[4] = {GL_RED, GL_RED, GL_RED, GL_GREEN}, SW_RGGG[4] = {GL_GREEN, GL_GREEN, GL_GREEN, GL_RED},
    SW_GRGR[4] = {GL_RED, GL_GREEN, GL_RED, GL_GREEN}, SW_00RG[4] = {GL_GREEN, GL_RED, GL_ZERO, GL_ZERO},
    SW_RGB[4] = {GL_BLUE, GL_GREEN, GL_RED, GL_ONE}, SW_BGR[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ONE},
    SW_ABGR[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA}, SW_ARGB[4] = {GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA},
    SW_RGBA[4] = {GL_ALPHA, GL_BLUE, GL_GREEN, GL_RED}, SW_BGRA[4] = {GL_GREEN, GL_BLUE, GL_ALPHA, GL_RED},
    SW_1BGR[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ONE}, SW_1RGB[4] = {GL_BLUE, GL_GREEN, GL_RED, GL_ONE},
    SW_1GBA[4] = {GL_ALPHA, GL_BLUE, GL_GREEN, GL_ONE}, SW_1ABG[4] = {GL_GREEN, GL_BLUE, GL_ALPHA, GL_ONE};
static const GLint *sw1(uint32_t m) { const GLint *t[] = {SW_R, SW_000R, SW_111R, SW_RRRR, SW_0RRR, SW_1RRR, SW_R000, SW_R111}; return m < 8 ? t[m] : SW_R; }
static const GLint *sw2(uint32_t m) { const GLint *t[] = {SW_GR, SW_00GR, SW_GRRR, SW_RGGG, SW_GRGR, SW_00RG}; return m < 6 ? t[m] : SW_GR; }
static const GLint *sw4(uint32_t m) { const GLint *t[] = {SW_ABGR, SW_ARGB, SW_RGBA, SW_BGRA, SW_1BGR, SW_1RGB, SW_1GBA, SW_1ABG}; return m < 8 ? t[m] : SW_ABGR; }
static const GLint *sw4_4444(uint32_t m) { const GLint *t[] = {SW_RGBA, SW_BGRA, SW_ABGR, SW_ARGB, SW_1GBA, SW_1ABG, SW_1BGR, SW_1RGB}; return m < 8 ? t[m] : SW_RGBA; }
static const GLint *sw4_1555(uint32_t m) { const GLint *t[] = {SW_ARGB, SW_ABGR, SW_ABGR, SW_ARGB, SW_1RGB, SW_1BGR, SW_1BGR, SW_1RGB}; return m < 8 ? t[m] : SW_ABGR; }

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    // sample long buffers: every 8th 64-bit word, plus both ends
    if (n > 65536) {
        for (size_t i = 0; i + 8 <= n; i += 64) { uint64_t v; memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; }
        uint64_t v; memcpy(&v, p + n - 8, 8); h = (h ^ v) * 1099511628211ull;
        return h ^ n;
    }
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

struct Upload { GLenum internal, format, type; const GLint *swizzle; uint32_t out_bpp; };

// decodes one texture (mip 0) into a GL texture; returns false if the format isn't handled
static bool upload_texture(GLuint tex, const SceGxmTexture &t) {
    const uint32_t width = gxm::get_width(t), height = gxm::get_height(t);
    const SceGxmTextureFormat fmt = gxm::get_format(t);
    const SceGxmTextureBaseFormat base = gxm::get_base_format(fmt);
    const uint32_t swz = (fmt & 0x7000) >> 12;
    const auto type = t.texture_type();
    const uint8_t *src = M + ((uint32_t)t.data_addr << 2);
    uint32_t bpp = gxm::bits_per_pixel(base);
    const bool swizzled = type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_CUBE || type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    auto [bw, bh] = gxm::get_block_size(base);
    uint32_t align_w = bw, align_h = bh;
    if (type == SCE_GXM_TEXTURE_LINEAR) align_w = std::max(align_w, 8u);
    else if (type == SCE_GXM_TEXTURE_TILED) { align_w = std::max(align_w, 32u); align_h = std::max(align_h, 32u); }
    uint32_t stride = width, mem_h = height;
    auto pow2 = [](uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; };
    if (type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY) { stride = pow2(width); mem_h = pow2(height); }
    if (type == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        stride = gxm::get_stride_in_bytes(t) / std::max(1u, (bpp + 7) / 8);
        if (base == SCE_GXM_TEXTURE_BASE_FORMAT_P4) stride *= 2;
    }
    stride = (stride + align_w - 1) / align_w * align_w;
    mem_h = (mem_h + align_h - 1) / align_h * align_h;

    std::vector<uint8_t> a, b;
    bool type_done = false;   // converted (and unswizzled) already
    const uint8_t *pix = src;
    Upload up{GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, SW_ABGR, 32};

    // conversions to a format GL ES has
    if (base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 || base == SCE_GXM_TEXTURE_BASE_FORMAT_P4) {
        const uint32_t *pal = (const uint32_t *)(M + ((uint32_t)t.palette_addr << 6));
        a.resize((size_t)stride * mem_h * 4);
        uint32_t *o = (uint32_t *)a.data();
        for (size_t i = 0; i < (size_t)stride * mem_h; i++) {
            uint32_t idx = base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 ? src[i] : (src[i / 2] >> ((i & 1) * 4)) & 15;
            o[i] = pal[idx];
        }
        pix = a.data(); bpp = 32;
        up.swizzle = sw4(swz);
    } else if (gxm::is_pvrt_format(base)) {
        a.resize((size_t)stride * mem_h * 4);
        renderer::texture::decompress_compressed_texture(base, a.data(), src, stride, mem_h);   // also unswizzles
        pix = a.data(); bpp = 32;
        up.swizzle = sw4(swz);
    } else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10) {
        // three unsigned 10-bit floats (5-bit exponent, 5-bit mantissa) and a 2-bit alpha: to RGBA16F
        if (type != SCE_GXM_TEXTURE_LINEAR && type != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
            b.resize((size_t)stride * mem_h * 4 + 64);
            if (swizzled) renderer::texture::swizzled_texture_to_linear_texture(b.data(), src, stride, mem_h, 32);
            else renderer::texture::tiled_texture_to_linear_texture(b.data(), src, stride, mem_h, 32);
            src = b.data();
        }
        a.resize((size_t)stride * mem_h * 8);
        uint16_t *o = (uint16_t *)a.data();
        for (size_t i = 0; i < (size_t)stride * mem_h; i++) {
            uint32_t v; memcpy(&v, src + i * 4, 4);
            for (int k = 0; k < 3; k++) { uint32_t f = (v >> (10 * k)) & 0x3ff; o[i * 4 + k] = (uint16_t)(f << 5); }
            static const uint16_t alpha[4] = {0x0000, 0x3555, 0x3955, 0x3c00};   // 0, 1/3, 2/3, 1 as halves
            o[i * 4 + 3] = alpha[v >> 30];
        }
        pix = a.data(); bpp = 64;
        up = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, sw4(swz), 64};
        type_done = true;
    } else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2) {
        a.resize((size_t)stride * mem_h * 4);
        renderer::texture::convert_U8U3U3U2_to_U8U8U8U8(a.data(), src, stride, mem_h);
        pix = a.data(); bpp = 32; up.swizzle = sw4(swz);
    }
    if (!type_done && !gxm::is_pvrt_format(base) && type != SCE_GXM_TEXTURE_LINEAR && type != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        b.resize((size_t)stride * mem_h * std::max(1u, (bpp + 7) / 8) + 64);
        if (swizzled && gxm::is_bcn_format(base))
            renderer::texture::resolve_z_order_compressed_texture(base, b.data(), pix, stride, mem_h);
        else if (swizzled)
            renderer::texture::swizzled_texture_to_linear_texture(b.data(), pix, stride, mem_h, (uint8_t)bpp);
        else
            renderer::texture::tiled_texture_to_linear_texture(b.data(), pix, stride, mem_h, (uint8_t)bpp);
        pix = b.data();
    }
    if (gxm::is_bcn_format(base)) {   // decompressed on the CPU: S3TC isn't in GL ES
        std::vector<uint8_t> d((size_t)stride * mem_h * 4);
        renderer::texture::decompress_compressed_texture(base, d.data(), pix, stride, mem_h);
        a.swap(d); pix = a.data();
        if (getenv("VITA_DUMP_TEX")) {
            static int dumped;
            char path[256]; snprintf(path, sizeof path, "%s/tex_%03d_%ux%u_%08x.ppm", getenv("VITA_DUMP_TEX"), dumped++, stride, mem_h, (uint32_t)t.data_addr << 2);
            if (dumped < 40) if (FILE *f = fopen(path, "wb")) {
                fprintf(f, "P6\n%u %u\n255\n", stride, mem_h);
                for (size_t i = 0; i < (size_t)stride * mem_h; i++) fwrite(pix + i * 4, 1, 3, f);
                fclose(f);
            }
        }
        uint32_t nc = gxm::get_num_components(base);
        if (nc == 1) { up = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, sw1(swz), 8}; }
        else if (nc == 2) { up = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, sw2(swz), 16}; }
        else up = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, sw4(swz), 32};
    } else if (!type_done && !(base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 || base == SCE_GXM_TEXTURE_BASE_FORMAT_P4 || gxm::is_pvrt_format(base) || base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2)) {
        switch (base) {
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8: up = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, sw4(swz), 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8: up = {GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, sw4(swz), 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8: up = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, sw1(swz), 8}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8: up = {GL_R8_SNORM, GL_RED, GL_BYTE, sw1(swz), 8}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8: up = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, sw2(swz), 16}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8: up = {GL_RG8_SNORM, GL_RG, GL_BYTE, sw2(swz), 16}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5: up = {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, swz == 1 ? SW_RGB : SW_BGR, 16}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4: up = {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, sw4_4444(swz), 16}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5: {
            // GL ES has 5_5_5_1 (alpha in bit 0): move a bit-15 alpha down
            if (!renderer::texture::is_u5u5u5u1(fmt)) {
                std::vector<uint8_t> d((size_t)stride * mem_h * 2);
                renderer::texture::convert_u1u5u5u5_to_u5u5u5u1(d.data(), pix, stride, mem_h);
                a.swap(d); pix = a.data();
            }
            up = {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, sw4_1555(swz), 16};
            break;
        }
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16: up = {GL_R16F, GL_RED, GL_HALF_FLOAT, sw1(swz), 16}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16: up = {GL_RG16F, GL_RG, GL_HALF_FLOAT, sw2(swz), 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16: up = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, sw4(swz), 64}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32: up = {GL_R32F, GL_RED, GL_FLOAT, sw1(swz), 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32: up = {GL_RG32F, GL_RG, GL_FLOAT, sw2(swz), 64}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10: up = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, sw4(swz), 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10: up = {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, swz == 1 ? SW_RGB : SW_BGR, 32}; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
            // normalised (as every GXM U format is: depth maps for shadows are this), not an integer texture: with
            // GL_EXT_texture_norm16 as R16, else as floats
            if (norm16_ext) { up = {0x822A /* GL_R16_EXT */, GL_RED, GL_UNSIGNED_SHORT, sw1(swz), 16}; break; }
            {
                std::vector<uint8_t> d((size_t)stride * mem_h * 4);
                for (size_t i = 0; i < (size_t)stride * mem_h; i++) { uint16_t v; memcpy(&v, pix + i * 2, 2); float f = v / 65535.0f; memcpy(&d[i * 4], &f, 4); }
                a.swap(d); pix = a.data();
            }
            up = {GL_R32F, GL_RED, GL_FLOAT, sw1(swz), 32};
            break;
        default: {
            static int told; if (told++ < 20) rt_log("[gxm] texture format %#x is not handled yet", (unsigned)fmt);
            return false;
        }
        }
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
    glTexImage2D(GL_TEXTURE_2D, 0, up.internal, width, height, 0, up.format, up.type, pix);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, up.swizzle[0]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, up.swizzle[1]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, up.swizzle[2]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, up.swizzle[3]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    return true;
}

static GLenum wrap(uint32_t m) {
    switch (m) { case SCE_GXM_TEXTURE_ADDR_REPEAT: case SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER: return GL_REPEAT;
    case SCE_GXM_TEXTURE_ADDR_MIRROR: return GL_MIRRORED_REPEAT; default: return GL_CLAMP_TO_EDGE; }
}

static void bind_texture(int unit, const SceGxmTexture &t) {
    glActiveTexture(GL_TEXTURE0 + unit);
    const uint32_t addr = (uint32_t)t.data_addr << 2;
    GLuint tex = 0;
    auto dit = depth_textures.find(addr);
    if (dit != depth_textures.end() && dit->second.tex) {   // a shadow map the GPU drew: its depth, 0-1, in red
        glBindTexture(GL_TEXTURE_2D, dit->second.tex);
        const GLint *sw = sw1((gxm::get_format(t) & 0x7000) >> 12);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, sw[0]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, sw[1]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, sw[2]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, sw[3]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap(t.uaddr_mode));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap(t.vaddr_mode));
        return;
    }
    auto sit = surfaces.find(addr);
    if (sit != surfaces.end() && sit->second.tex) {    // a render target
        Surface &rs = sit->second;
        const uint32_t tw = gxm::get_width(t), th = gxm::get_height(t);
        tex = rs.tex;
        if ((tw > rs.w || th > rs.h) && tw <= 4096 && th <= 4096) {
            static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, SurfaceView> views;
            SurfaceView &v = views[{addr, tw, th}];
            if (!v.tex) {
                glGenTextures(1, &v.tex);
                glBindTexture(GL_TEXTURE_2D, v.tex);
                GLenum f, ty, in = surface_internal(rs.format, &f, &ty);
                glTexStorage2D(GL_TEXTURE_2D, 1, in, tw, th);
                glGenFramebuffers(1, &v.fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, v.fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, v.tex, 0);
                glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
            }
            if (v.version != rs.version) {
                GLint prev_draw = 0; glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw);
                if (!rs.fbo) {
                    glGenFramebuffers(1, &rs.fbo);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, rs.fbo);
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rs.tex, 0);
                }
                glBindFramebuffer(GL_READ_FRAMEBUFFER, rs.fbo);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, v.fbo);
                GLboolean sc = glIsEnabled(GL_SCISSOR_TEST); glDisable(GL_SCISSOR_TEST);
                glBlitFramebuffer(0, 0, rs.w, rs.h, 0, 0, rs.w, rs.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                if (sc) glEnable(GL_SCISSOR_TEST);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prev_draw);
                v.version = rs.version;
            }
            tex = v.tex;
        }
    } else {
        uint64_t key;
        memcpy(&key, &t, 8);
        key ^= (uint64_t)addr << 20 ^ ((uint64_t)gxm::get_format(t) << 1);
        uint64_t key2; memcpy(&key2, (const uint8_t *)&t + 8, 8);
        key ^= key2 * 31;
        TexEntry &e = textures[key];
        const uint32_t w = gxm::get_width(t), h = gxm::get_height(t);
        if (!e.tex || e.frame != frame_no) {
            uint32_t bpp = gxm::bits_per_pixel(gxm::get_base_format(gxm::get_format(t)));
            size_t sz = std::min<size_t>((size_t)((w + 31) & ~31u) * ((h + 31) & ~31u) * bpp / 8, 64u << 20);
            uint64_t hsh = addr ? fnv(M + addr, sz) : 0;
            bool need = !e.tex || hsh != e.hash || memcmp(&e.desc, &t, sizeof t);
            if (!e.tex) glGenTextures(1, &e.tex);
            if (need && addr) { if (!upload_texture(e.tex, t)) { e.hash = 0; } else e.hash = hsh; e.desc = t; }
            e.frame = frame_no;
        }
        tex = e.tex;
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    GLenum mag = t.mag_filter == SCE_GXM_TEXTURE_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
    GLenum min = (t.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED ? t.mag_filter : t.min_filter) == SCE_GXM_TEXTURE_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
    if (gxm::get_base_format(gxm::get_format(t)) == SCE_GXM_TEXTURE_BASE_FORMAT_U16 && !norm16_ext) mag = min = GL_NEAREST;   // (floats: not filtered in GL ES)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap(t.uaddr_mode));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap(t.vaddr_mode));
}

static GLenum blend_func(uint32_t f) {
    switch (f) { case SCE_GXM_BLEND_FUNC_SUBTRACT: return GL_FUNC_SUBTRACT; case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT: return GL_FUNC_REVERSE_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_MIN: return GL_MIN; case SCE_GXM_BLEND_FUNC_MAX: return GL_MAX; default: return GL_FUNC_ADD; }
}
static GLenum blend_factor(uint32_t f) {
    static const GLenum t[] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_COLOR,
                               GL_ONE_MINUS_DST_COLOR, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_SRC_ALPHA_SATURATE, GL_DST_ALPHA};
    return f < 12 ? t[f] : GL_ZERO;
}
static GLenum depth_func(uint32_t f) {
    static const GLenum t[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    return t[(f >> 22) & 7];
}
static GLenum stencil_func(uint32_t f) {
    static const GLenum t[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    return t[(f >> 25) & 7];
}
static GLenum stencil_op(uint32_t o, int shift) {
    static const GLenum t[] = {GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return t[(o >> shift) & 7];
}
static GLenum prim(uint32_t p) {
    switch (p >> 26) { case 1: return GL_LINES; case 2: return GL_POINTS; case 3: return GL_TRIANGLE_STRIP; case 4: return GL_TRIANGLE_FAN; default: return GL_TRIANGLES; }
}

static GLenum attr_type(uint32_t f, bool *norm) {
    *norm = false;
    switch (f) {
    case SCE_GXM_ATTRIBUTE_FORMAT_U8: return GL_UNSIGNED_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_S8: return GL_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_U16: return GL_UNSIGNED_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_S16: return GL_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_U8N: *norm = true; return GL_UNSIGNED_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_S8N: *norm = true; return GL_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_U16N: *norm = true; return GL_UNSIGNED_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_S16N: *norm = true; return GL_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_F16: return GL_HALF_FLOAT;
    case SCE_GXM_ATTRIBUTE_FORMAT_F32: return GL_FLOAT;
    default: return GL_UNSIGNED_BYTE;   // untyped
    }
}

static GColorSurface cur_color;
static uint32_t cur_fb_h;
static int stat_scenes, stat_draws, stat_drawn;   // VITA_GXM_LOG: per-frame counts
static bool gxm_log = getenv("VITA_GXM_LOG") != nullptr;

struct DrawOffs { size_t vi, fi, ub[2], ub_size[2], stream[16], idx; };
static void make_info(const Draw &d, shader::RenderVertUniformBlock &vi, shader::RenderFragUniformBlock &fi) {
    vi = {};
    vi.viewport_flip = {1.0f, d.st.viewport_enabled ? (d.st.vp_scale[1] < 0 ? -1.0f : 1.0f) : -1.0f, 1.0f, 1.0f};
    vi.viewport_flag = d.st.viewport_enabled ? 1.0f : 0.0f;
    vi.screen_width = (float)cur_color.width;
    vi.screen_height = (float)cur_color.height;
    vi.z_offset = d.st.viewport_enabled ? d.st.vp_off[2] : 0.0f;
    vi.z_scale = d.st.viewport_enabled ? d.st.vp_scale[2] : 1.0f;
    vi.unclamped_depth = 0;
    fi = {};
    fi.front_disabled = d.st.front_fp_mode ? 1.0f : 0.0f;
    fi.back_disabled = d.st.two_sided ? (d.st.back_fp_mode ? 1.0f : 0.0f) : fi.front_disabled;
    fi.res_multiplier = 1.0f;
    fi.surface_mask = 0;
}
static GLuint last_program;
static void run_draw(const Draw &d, const DrawOffs &o, size_t base) {
    VertexProgram *vp = vp_of(d.st.vp);
    FragmentProgram *fp = fp_of(d.st.fp);
    stat_draws++;
    if (!vp || !fp) return;
    static uint32_t skip_fp = getenv("VITA_GXM_SKIPFP") ? strtoul(getenv("VITA_GXM_SKIPFP"), nullptr, 16) : 0;
    if (skip_fp && (d.st.fp == skip_fp || fp->gxp == skip_fp)) return;
    GLuint p = cached_program(vp, fp, cur_color.colorFormat, d.textures);
    if (!p) return;
    if (p != last_program) { glUseProgram(p); last_program = p; }
    stat_drawn++;

    // render info blocks (bindings 2 and 3) and uniform buffers (bindings 0 and 1), from the scene's block
    glBindBufferRange(GL_UNIFORM_BUFFER, 2, ring, base + o.vi, sizeof(shader::RenderVertUniformBlock));
    glBindBufferRange(GL_UNIFORM_BUFFER, 3, ring, base + o.fi, sizeof(shader::RenderFragUniformBlock));
    for (int k = 0; k < 2; k++) {
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, k, ring, base + o.ub[k], o.ub_size[k]);
        // as a uniform buffer: the block's full declared size from there (the ring has room past its end for it)
        glBindBufferRange(GL_UNIFORM_BUFFER, 4 + k, ring, base + o.ub[k], max_ubo_size());
    }

    // textures: fragment units 0-15, vertex units 16-31
    for (int i = 0; i < 16; i++) {
        if (d.frag_tex[i]) bind_texture(i, d.textures[i]);
        if (d.vert_tex[i]) bind_texture(16 + i, d.textures[16 + i]);
    }
    glActiveTexture(GL_TEXTURE0);
    static bool dlog = getenv("VITA_GXM_DRAWS") != nullptr;
    if (dlog) {
        std::string tx;
        for (int i = 0; i < 16; i++) if (d.frag_tex[i]) {
            uint32_t a = (uint32_t)d.textures[i].data_addr << 2; char b[96];
            snprintf(b, sizeof b, " t%d=%08x %ux%u fmt %08x%s", i, a, gxm::get_width(d.textures[i]), gxm::get_height(d.textures[i]),
                     (uint32_t)gxm::get_format(d.textures[i]), surfaces.count(a) ? "(RT)" : "");
            tx += b;
        }
        if (!d.st.viewport_enabled && !d.streams[0].empty()) {
            std::string vs_;
            for (size_t i = 0; i < std::min<size_t>(d.streams[0].size() / 4, 24); i++) { uint32_t w; memcpy(&w, &d.streams[0][i * 4], 4); char b[24]; snprintf(b, sizeof b, "%s%08x", i % 4 ? " " : " | ", w); vs_ += b; }
            const SceGxmVertexStream &st0 = vp->streams[0];
            std::string at;
            for (const SceGxmVertexAttribute &a : vp->attributes) { char b[64]; snprintf(b, sizeof b, " [s%u off %u fmt %u n %u reg %u]", a.streamIndex, a.offset, a.format, a.componentCount, a.regIndex); at += b; }
            std::string vu;
            for (size_t i = 0; i < std::min<size_t>(d.vert_ub.size() / 4, 24); i++) { float f; memcpy(&f, &d.vert_ub[i * 4], 4); char b[24]; snprintf(b, sizeof b, " %g", f); vu += b; }
            std::string ix;
            for (size_t i = 0; i < std::min<size_t>(d.indices.size() / 2, 6); i++) { uint16_t v; memcpy(&v, &d.indices[i * 2], 2); char b[12]; snprintf(b, sizeof b, " %u", v); ix += b; }
            rt_log("[draw]   gxp %08x stride %u%s verts%s | vub%s | idx%s (type %u)", vp->gxp, st0.stride, at.c_str(), vs_.c_str(), vu.c_str(), ix.c_str(), d.index_type);
        }
        std::string fu;
        for (size_t i = 0; i < std::min<size_t>(d.frag_ub.size() / 4, 8); i++) { float f; memcpy(&f, &d.frag_ub[i * 4], 4); char b[24]; snprintf(b, sizeof b, " %g", f); fu += b; }
        rt_log("[draw] rt %08x %ux%u prim %u n %u vp %08x fp %08x blend %d viewport %d off %g,%g scale %g,%g%s | fub%s", cur_color.data, cur_color.width, cur_color.height,
               d.prim >> 26, d.index_count, d.st.vp, d.st.fp, (int)fp->has_blend, (int)d.st.viewport_enabled, d.st.vp_off[0], d.st.vp_off[1], d.st.vp_scale[0], d.st.vp_scale[1], tx.c_str(), fu.c_str());
    }

    // vertex attributes
    for (int l = 0; l < 16; l++) glDisableVertexAttribArray(l);
    glBindBuffer(GL_ARRAY_BUFFER, ring);
    for (const SceGxmVertexAttribute &a : vp->attributes) {
        auto info = vp->attr_infos.find(a.regIndex);
        if (info == vp->attr_infos.end() || a.streamIndex >= 16) continue;
        const SceGxmVertexStream &s = vp->streams[a.streamIndex];
        bool norm;
        GLenum type = attr_type(a.format, &norm);
        uint32_t comps = a.componentCount;
        bool integral = false;
        const auto &ai = info->second;
        if (ai.regformat) {
            comps = ai.component_count;
            switch (ai.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8: case SCE_GXM_PARAMETER_TYPE_S8: case SCE_GXM_PARAMETER_TYPE_C10: type = GL_UNSIGNED_BYTE; break;
            case SCE_GXM_PARAMETER_TYPE_U16: case SCE_GXM_PARAMETER_TYPE_S16: case SCE_GXM_PARAMETER_TYPE_F16: type = GL_UNSIGNED_SHORT; break;
            default: type = GL_UNSIGNED_INT; break;
            }
            integral = true;
            if (ai.gxm_type == SCE_GXM_PARAMETER_TYPE_C10) comps = (comps * 10 + 7) / 8;
        } else {
            switch (ai.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8: case SCE_GXM_PARAMETER_TYPE_S8: case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16: case SCE_GXM_PARAMETER_TYPE_U32: case SCE_GXM_PARAMETER_TYPE_S32: integral = true; break;
            default: break;
            }
        }
        if (a.format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED) integral = true;
        static bool alog = getenv("VITA_GXM_ATTRS") != nullptr;
        if (alog) { static std::set<std::pair<uint32_t, uint32_t>> seen; if (seen.insert({vp->gxp, a.regIndex}).second)
            rt_log("[attr] gxp %08x reg %u loc %u regformat %d gxm_type %d count %u -> comps %u type %#x integral %d (attr fmt %u n %u)", vp->gxp, a.regIndex, ai.location, (int)ai.regformat, (int)ai.gxm_type, ai.component_count, comps, type, (int)integral, a.format, a.componentCount); }
        uint32_t arrays = 1, elem = 0;
        if (comps > 4) { arrays = (comps + 3) / 4; elem = 4 * gxm::attribute_format_size((SceGxmAttributeFormat)a.format); comps = 4; }
        const GLuint divisor = gxm::is_stream_instancing((SceGxmIndexSource)s.indexSource) ? 1 : 0;
        for (uint32_t k = 0; k < arrays; k++) {
            GLuint loc = ai.location + k;
            if (loc >= 16) continue;
            glEnableVertexAttribArray(loc);
            const void *off = (const void *)(uintptr_t)(base + o.stream[a.streamIndex] + a.offset + k * elem);
            if (integral) glVertexAttribIPointer(loc, comps, type, s.stride, off);
            else glVertexAttribPointer(loc, comps, type, norm, s.stride, off);
            glVertexAttribDivisor(loc, divisor);
        }
    }

    // fixed-function state
    const SceGxmBlendInfo &bi = fp->blend;
    if (fp->has_blend) {
        glColorMask(!!(bi.colorMask & SCE_GXM_COLOR_MASK_R), !!(bi.colorMask & SCE_GXM_COLOR_MASK_G), !!(bi.colorMask & SCE_GXM_COLOR_MASK_B), !!(bi.colorMask & SCE_GXM_COLOR_MASK_A));
        if (bi.colorFunc || bi.alphaFunc) {
            glEnable(GL_BLEND);
            glBlendEquationSeparate(blend_func(bi.colorFunc), blend_func(bi.alphaFunc));
            glBlendFuncSeparate(blend_factor(bi.colorSrc), blend_factor(bi.colorDst), blend_factor(bi.alphaSrc), blend_factor(bi.alphaDst));
        } else glDisable(GL_BLEND);
    } else { glColorMask(1, 1, 1, 1); glDisable(GL_BLEND); }
    if (d.st.front_fp_mode && (!d.st.two_sided || d.st.back_fp_mode)) glColorMask(0, 0, 0, 0);
    switch (d.st.cull) {
    case 2: glEnable(GL_CULL_FACE); glCullFace(GL_BACK); break;    // SCE_GXM_CULL_CCW
    case 1: glEnable(GL_CULL_FACE); glCullFace(GL_FRONT); break;   // SCE_GXM_CULL_CW
    default: glDisable(GL_CULL_FACE); break;
    }
    // depth
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(depth_func(d.st.front_depth_func));
    glDepthMask(d.st.front_depth_write == 0 ? GL_TRUE : GL_FALSE);   // SCE_GXM_DEPTH_WRITE_ENABLED is 0
    if (d.st.front_bias_factor || d.st.front_bias_units) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset((float)d.st.front_bias_factor, (float)d.st.front_bias_units); }
    else glDisable(GL_POLYGON_OFFSET_FILL);
    // stencil
    auto stencil = [](GLenum face, const StencilSide &s) {
        glStencilFuncSeparate(face, stencil_func(s.func), s.ref, s.cmask);
        glStencilOpSeparate(face, stencil_op(s.sfail, 0), stencil_op(s.zfail, 0), stencil_op(s.zpass, 0));
        glStencilMaskSeparate(face, s.wmask);
    };
    glEnable(GL_STENCIL_TEST);
    stencil(GL_FRONT, d.st.front_stencil);
    stencil(GL_BACK, d.st.two_sided ? d.st.back_stencil : d.st.front_stencil);
    // viewport
    if (d.st.viewport_enabled) {
        float w = std::abs(2 * d.st.vp_scale[0]), h = std::abs(2 * d.st.vp_scale[1]);
        float x = d.st.vp_off[0] - std::abs(d.st.vp_scale[0]), y = d.st.vp_off[1] - std::abs(d.st.vp_scale[1]);
        glViewport((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h);
    } else glViewport(0, (GLint)cur_fb_h - (GLint)cur_color.height, cur_color.width, cur_color.height);
    static bool vlog = getenv("VITA_GXM_VPLOG") != nullptr;
    if (vlog && !d.st.viewport_enabled) { GLint v[4]; glGetIntegerv(GL_VIEWPORT, v); static int n; if (n++ < 6) rt_log("[vp] disabled-viewport draw: GL viewport %d,%d %dx%d, fb_h %u, color %ux%u", v[0], v[1], v[2], v[3], cur_fb_h, cur_color.width, cur_color.height); }
    // region clip
    float flip_y = d.st.viewport_enabled ? (d.st.vp_scale[1] < 0 ? -1.0f : 1.0f) : -1.0f;
    if (d.st.clip_mode == SCE_GXM_REGION_CLIP_OUTSIDE) {
        glEnable(GL_SCISSOR_TEST);
        GLint sy = flip_y == -1.0f ? (GLint)d.st.clip_ymin : (GLint)cur_fb_h - (GLint)d.st.clip_ymax - 1;
        glScissor(d.st.clip_xmin, sy, d.st.clip_xmax - d.st.clip_xmin + 1, d.st.clip_ymax - d.st.clip_ymin + 1);
    } else if (d.st.clip_mode == SCE_GXM_REGION_CLIP_ALL) { glEnable(GL_SCISSOR_TEST); glScissor(0, 0, 0, 0); }
    else glDisable(GL_SCISSOR_TEST);

    // indices
    const GLenum itype = d.index_type == SCE_GXM_INDEX_FORMAT_U32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    const void *ioff = (const void *)(uintptr_t)(base + o.idx);
    GLuint draw_q = 0;
    if (prof_mode == 2) { glGenQueries(1, &draw_q); glBeginQuery(0x88BF, draw_q); }
    if (d.instances > 1) glDrawElementsInstanced(prim(d.prim), d.index_count, itype, ioff, d.instances);
    else glDrawElements(prim(d.prim), d.index_count, itype, ioff);
    if (draw_q) {
        glEndQuery(0x88BF);
        int ntex = 0; for (int k = 0; k < 16; k++) if (d.textures[k].data_addr) ntex++;
        char w[200]; snprintf(w, sizeof w, "draw on %ux%u: vertex %08x fragment %08x, %u indices x%u, %d textures, blend %s",
                              cur_color.width, cur_color.height, vp->gxp, fp->gxp, d.index_count, d.instances, ntex,
                              glIsEnabled(GL_BLEND) ? "on" : "off");
        prof_pending.push_back({draw_q, w});
    }
}

static void run_scene(Scene &sc) {
    init();
    stat_scenes++;
    if (gxm_log) rt_log("[gxm] scene: surface %08x %ux%u format %08x, depth %08x, %zu draws", sc.color.data, sc.color.width, sc.color.height,
                        sc.color.colorFormat, sc.has_ds ? sc.ds.depth_data : 0, sc.draws.size());
    cur_color = sc.color;
    cur_fb_h = sc.color.height;
    const bool depth_only = !sc.color.data && sc.has_ds && !sc.ds.disabled() && sc.ds.depth_data && sc.rt_w && sc.rt_h;
    if (!sc.color.data && !depth_only) return;   // (nothing to draw to)
    GLuint scene_q = 0;
    if (prof_mode == 1) { glGenQueries(1, &scene_q); glBeginQuery(0x88BF /* TIME_ELAPSED */, scene_q); }
    GLuint fbo;
    if (depth_only) {
        DepthTex &dt = depth_textures[sc.ds.depth_data];
        if (!dt.tex || dt.w != sc.rt_w || dt.h != sc.rt_h) {
            if (dt.tex) glDeleteTextures(1, &dt.tex);
            if (!dt.fbo) glGenFramebuffers(1, &dt.fbo);
            glGenTextures(1, &dt.tex);
            glBindTexture(GL_TEXTURE_2D, dt.tex);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, sc.rt_w, sc.rt_h);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            dt.w = sc.rt_w; dt.h = sc.rt_h;
            glBindFramebuffer(GL_FRAMEBUFFER, dt.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dt.tex, 0);
            const GLenum none = GL_NONE;
            glDrawBuffers(1, &none); glReadBuffer(GL_NONE);
            GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (st != GL_FRAMEBUFFER_COMPLETE) rt_log("[gxm] depth-only framebuffer for %08x incomplete (%#x)", sc.ds.depth_data, st);
        }
        fbo = dt.fbo;
        cur_color.width = sc.rt_w; cur_color.height = sc.rt_h;   // (the size the draws see)
        cur_fb_h = sc.rt_h;
    } else fbo = framebuffer(sc.color, sc.has_ds ? &sc.ds : nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glBindVertexArray(vao);
    static bool debug_clear = getenv("VITA_GXM_CLEAR") != nullptr;   // testing: each scene starts magenta
    if (debug_clear) { glDisable(GL_SCISSOR_TEST); glColorMask(1, 1, 1, 1); glClearColor(1, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT); }
    // the depth and stencil start from the surface's background values unless they're loaded
    if (sc.has_ds && !sc.ds.disabled() && !sc.ds.force_load) {
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE); glStencilMask(0xff);
        glClearDepthf(std::clamp(sc.ds.background_depth, 0.0f, 1.0f));
        glClearStencil(sc.ds.stencil);
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    // (with no depth buffer attached, the depth and stencil tests pass)
    static bool nodraw = getenv("VITA_GXM_NODRAW") != nullptr;
    if (!nodraw && !sc.draws.empty()) {
        // every draw's data, staged and sent up in one piece
        staging.clear();
        std::vector<DrawOffs> offs(sc.draws.size());
        for (size_t i = 0; i < sc.draws.size(); i++) {
            const Draw &d = sc.draws[i];
            DrawOffs &o = offs[i];
            shader::RenderVertUniformBlock vi; shader::RenderFragUniformBlock fi;
            make_info(d, vi, fi);
            o.vi = stage(&vi, sizeof vi);
            o.fi = stage(&fi, sizeof fi);
            o.ub[0] = stage(d.vert_ub.data(), d.vert_ub.size(), 16); o.ub_size[0] = std::max<size_t>(d.vert_ub.size(), 16);
            o.ub[1] = stage(d.frag_ub.data(), d.frag_ub.size(), 16); o.ub_size[1] = std::max<size_t>(d.frag_ub.size(), 16);
            for (int k = 0; k < 16; k++) o.stream[k] = d.streams[k].empty() ? 0 : stage(d.streams[k].data(), d.streams[k].size());
            o.idx = stage(d.indices.data(), d.indices.size(), 4);
        }
        size_t base = ring_upload();
        glBindVertexArray(vao);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ring);
        last_program = 0;
        static long step_frame = getenv("VITA_STEP_FRAME") ? atol(getenv("VITA_STEP_FRAME")) : -1;   // testing: the picture after each draw
        const bool steps = (long)frame_no == step_frame && sc.draws.size() > 40;
        for (size_t i = 0; i < sc.draws.size(); i++) {
            run_draw(sc.draws[i], offs[i], base);
            if (steps) {
                { VertexProgram *v_ = vp_of(sc.draws[i].st.vp); FragmentProgram *f_ = fp_of(sc.draws[i].st.fp);
                  std::string tx; for (int k = 0; k < 16; k++) { char b_[80]; snprintf(b_, sizeof b_, " u%d%s=%08x/%ux%u/%08x", k, sc.draws[i].frag_tex[k] ? "*" : "",
                      (uint32_t)sc.draws[i].textures[k].data_addr << 2, gxm::get_width(sc.draws[i].textures[k]), gxm::get_height(sc.draws[i].textures[k]), (uint32_t)gxm::get_format(sc.draws[i].textures[k])); if (sc.draws[i].textures[k].data_addr) tx += b_; }
                  { uint32_t a_ = (uint32_t)sc.draws[i].textures[11].data_addr << 2; if (a_ && i < 3) { uint32_t nz = 0; uint16_t mn = 0xffff, mx = 0; for (uint32_t q = 0; q < 512 * 512; q++) { uint16_t v; memcpy(&v, M + a_ + q * 2, 2); nz += v != 0; mn = std::min(mn, v); mx = std::max(mx, v); }
                    rt_log("[step] u11 memory: %u of 262144 nonzero, min %04x max %04x", nz, mn, mx); } }
                  rt_log("[step] %zu: vertex gxp %08x fragment gxp %08x, %u indices%s", i, v_ ? v_->gxp : 0, f_ ? f_->gxp : 0, sc.draws[i].index_count, tx.c_str()); }
                std::vector<uint8_t> px((size_t)sc.color.width * sc.color.height * 4);
                glReadPixels(0, 0, sc.color.width, sc.color.height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                char path[300]; snprintf(path, sizeof path, "%s/step_%03zu.ppm", getenv("VITA_STEP_DIR") ? getenv("VITA_STEP_DIR") : ".", i);
                if (FILE *f = fopen(path, "wb")) { fprintf(f, "P6\n%u %u\n255\n", sc.color.width, sc.color.height);
                    for (uint32_t y = 0; y < sc.color.height; y++) for (uint32_t x = 0; x < sc.color.width; x++) fwrite(&px[((size_t)y * sc.color.width + x) * 4], 1, 3, f);
                    fclose(f); }
            }
        }
        ring_fence(base, base + staging.size());
    }
    // a depth buffer not stored to memory is not needed after the scene: a tiled GPU (Adreno) then skips writing it out
    static std::unordered_set<uint32_t> loaded_depths;   // (never for a depth buffer a scene has loaded)
    if (sc.has_ds && sc.ds.force_load) loaded_depths.insert(sc.ds.depth_data);
    if (!depth_only && sc.has_ds && !sc.ds.disabled() && !sc.ds.force_store && !loaded_depths.count(sc.ds.depth_data)) {
        const GLenum att[] = {GL_DEPTH_STENCIL_ATTACHMENT};
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, att);
    }
    if (scene_q) {
        glEndQuery(0x88BF);
        char w[160]; snprintf(w, sizeof w, "scene %08x %ux%u format %08x, %zu draws%s", sc.color.data, sc.color.width, sc.color.height,
                              sc.color.colorFormat, sc.draws.size(), sc.has_ds && !sc.ds.disabled() ? ", depth" : "");
        prof_pending.push_back({scene_q, w});
    }
    if (depth_only) return;
    surfaces[sc.color.data].used = frame_no;
    surfaces[sc.color.data].version++;
    if (const char *dd = getenv("VITA_SCENE_DUMP")) {
        static int n;
        if (n++ % 50 == 10 && n < 600) {
            std::vector<uint8_t> px((size_t)sc.color.width * sc.color.height * 4);
            glReadPixels(0, 0, sc.color.width, sc.color.height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            char path[300]; snprintf(path, sizeof path, "%s/scene_%04d_%08x_%ux%u.ppm", dd, n, sc.color.data, sc.color.width, sc.color.height);
            if (FILE *f = fopen(path, "wb")) { fprintf(f, "P6\n%u %u\n255\n", sc.color.width, sc.color.height);
                for (uint32_t y = 0; y < sc.color.height; y++) for (uint32_t x = 0; x < sc.color.width; x++) fwrite(&px[((size_t)y * sc.color.width + x) * 4], 1, 3, f);
                fclose(f); }
        }
    }
}

// shows a frame: a render target if one has this address, else the guest memory as pixels
static GLuint blit_prog, blit_vao, mem_tex;
/* the GPU's time for each frame (from one present to the next), read a few frames later so nothing waits */
static void gpu_timer(bool begin) {
    const GLenum TIME_ELAPSED = 0x88BF, QUERY_RESULT = 0x8866, QUERY_RESULT_AVAILABLE = 0x8867;
    static int state;   // 0 unknown, 1 on, -1 no timer queries
    static GLuint q[4];
    static bool pending[4], active;
    static int next;
    while (glGetError()) {}   // (errors the game's draws left are not the timer's)
    if (!state) {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        state = ext && strstr(ext, "GL_EXT_disjoint_timer_query") ? 1 : -1;
        if (state > 0) glGenQueries(4, q);
        while (glGetError()) {}
    }
    if (state < 0) return;
    if (!begin) {
        if (active) { glEndQuery(TIME_ELAPSED); active = false; pending[(next + 3) % 4] = true; }
        for (int i = 0; i < 4; i++) if (pending[i]) {
            GLuint avail = 0; glGetQueryObjectuiv(q[i], QUERY_RESULT_AVAILABLE, &avail);
            if (!avail) continue;
            GLuint ns = 0; glGetQueryObjectuiv(q[i], QUERY_RESULT, &ns);
            perf_gpu += ns / 1e9; perf_gpu_frames++;
            pending[i] = false;
        }
    } else if (!pending[next]) {
        glBeginQuery(TIME_ELAPSED, q[next]);
        active = true;
        next = (next + 1) % 4;
    }
    if (glGetError()) state = -1;   // (a driver that lists it but won't do it)
}
/* the profiled frame's times, logged once the GPU has them all (slowest first) */
static void prof_collect() {
    if (prof_pending.empty()) return;
    GLuint avail = 0;
    glGetQueryObjectuiv(prof_pending.back().q, 0x8867 /* RESULT_AVAILABLE */, &avail);
    if (!avail) return;
    std::vector<std::pair<double, std::string>> t;
    double total = 0;
    for (auto &p : prof_pending) {
        GLuint ns = 0; glGetQueryObjectuiv(p.q, 0x8866 /* RESULT */, &ns);
        glDeleteQueries(1, &p.q);
        t.push_back({ns / 1e6, p.what}); total += ns / 1e6;
    }
    size_t n = t.size();
    std::sort(t.begin(), t.end(), [](auto &a, auto &b) { return a.first > b.first; });
    rt_log("[gpu] %s: %zu timed, %.1f ms in all", prof_pending_kind == 1 ? "scenes" : "draws", n, total);
    for (size_t i = 0; i < t.size() && i < (prof_pending_kind == 1 ? 8u : 12u); i++) rt_log("[gpu]   %.2f ms  %s", t[i].first, t[i].second.c_str());
    prof_pending.clear();
}
static void present(uint32_t base, uint32_t pitch, uint32_t fmt, uint32_t w, uint32_t h) {
    init();
    static GLuint vs_, fs_;
    if (!blit_prog) {
        const char *vsrc = "#version 300 es\nout vec2 uv; void main(){ vec2 p = vec2((gl_VertexID & 1) * 2, (gl_VertexID >> 1) * 2);"
                           " uv = vec2(p.x, 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }";   // the screen is p in [0,1]
        const char *fsrc = "#version 300 es\nprecision mediump float; in vec2 uv; uniform sampler2D t; out vec4 c;"
                           " void main(){ c = vec4(texture(t, uv).rgb, 1.0); }";
        vs_ = compile(GL_VERTEX_SHADER, vsrc, "blit"); fs_ = compile(GL_FRAGMENT_SHADER, fsrc, "blit");
        blit_prog = glCreateProgram(); glAttachShader(blit_prog, vs_); glAttachShader(blit_prog, fs_); glLinkProgram(blit_prog);
        glGenVertexArrays(1, &blit_vao);
        glGenTextures(1, &mem_tex);
        GLint ok = 0; glGetProgramiv(blit_prog, GL_LINK_STATUS, &ok);
        if (!ok) { char b[1024]; glGetProgramInfoLog(blit_prog, sizeof b, nullptr, b); rt_log("[gxm] blit program failed: %s", b); }
    }
    if (gxm_log) rt_log("[gxm] present %08x %ux%u (pitch %u, format %u): %s; %d scenes, %d of %d draws drawn", base, w, h, pitch, fmt,
                        surfaces.count(base) ? "a render target" : "memory", stat_scenes, stat_drawn, stat_draws);
    stat_scenes = stat_draws = stat_drawn = 0;
    GLuint tex;
    auto it = surfaces.find(base);
    if (it != surfaces.end() && it->second.tex) tex = it->second.tex;
    else {
        tex = mem_tex;
        glBindTexture(GL_TEXTURE_2D, mem_tex);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, M + base);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        (void)fmt;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(1, 1, 1, 1);
    // letterbox to the Vita's 16:9
    int vw = screen_w, vh = screen_w * 544 / 960;
    if (vh > screen_h) { vh = screen_h; vw = screen_h * 960 / 544; }
    glViewport(0, 0, screen_w, screen_h);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glViewport((screen_w - vw) / 2, (screen_h - vh) / 2, vw, vh);
    glUseProgram(blit_prog);
    glBindVertexArray(blit_vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    // scaled up smoothly (the game's own sampling of this surface, if any, sets its filter again when it binds it)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (gxm_log) { GLenum e = glGetError(); if (e) rt_log("[gxm] GL error %#x at present (texture %u)", e, tex); }
    glBindVertexArray(vao);
    vita_frame_shot(screen_w, screen_h);
    if (prof_mode) { prof_pending_kind = prof_mode; prof_mode = 0; }
    gpu_timer(false);
    prof_collect();
    { double t0 = platform_time(); platform_frame(); perf_frame(platform_time() - t0); }
    if (prof_request && prof_pending.empty()) { prof_mode = prof_request; prof_request = 0; }
    else gpu_timer(true);
    frame_no++;
}
/* the warm-up's progress: a bar across the middle of the screen */
static void progress(float frac) {
    init();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glColorMask(1, 1, 1, 1);
    glViewport(0, 0, screen_w, screen_h);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    int bw = screen_w * 6 / 10, bh = std::max(8, screen_h / 60), x = (screen_w - bw) / 2, y = screen_h / 2 - bh / 2;
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, y, bw, bh); glClearColor(0.22f, 0.22f, 0.22f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glScissor(x, y, (int)(bw * std::clamp(frac, 0.0f, 1.0f)), bh); glClearColor(0.9f, 0.9f, 0.9f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    platform_frame();
}
} // namespace gl

int screen_w = 960, screen_h = 544;

/* the renderer: OpenGL ES (gl, above), or Vulkan (the game page's setting: VITA_RENDERER=vulkan) */
static bool use_vulkan() { static int v = getenv("VITA_RENDERER") && !strcmp(getenv("VITA_RENDERER"), "vulkan"); return v; }
#include "gxm_vk.inc"

/* performance, logged every few seconds: frames shown, and how busy the render thread was (its time in the
   swap, which waits for the screen, counted apart) */
static double perf_busy, perf_swap;
static int perf_frames;
static void perf_frame(double swap_secs) {
    static double since = platform_time();
    perf_frames++;
    perf_swap += swap_secs;
    double now = platform_time(), span = now - since;
    if (span < 5) return;
    rt_log("[perf] %.1f fps; render thread busy %.0f%% (%.1f ms a frame), waiting for the screen %.1f ms a frame; "
           "shaders: %d built (%.0f ms), %d from the cache; GPU %.1f ms a frame",
           perf_frames / span, 100 * (perf_busy - perf_swap) / span, 1000 * (perf_busy - perf_swap) / std::max(perf_frames, 1),
           1000 * perf_swap / std::max(perf_frames, 1), perf_shaders, 1000 * perf_shader_secs, perf_shaders_loaded,
           perf_gpu_frames ? 1000 * perf_gpu / perf_gpu_frames : 0.0);
    if (perf_gpu_frames) { prof_request = prof_next; prof_next = 3 - prof_next; }   // (only where the timer works)
    since = now; perf_frames = 0; perf_busy = perf_swap = 0;
    perf_shaders = perf_shaders_loaded = 0; perf_shader_secs = 0; perf_gpu = 0; perf_gpu_frames = 0;
}

/* ------------------------------------------------------------------ the warm-up: the shader list built first
   (see slist). The programs come from the GXPs kept beside the list, else from the game itself: its eboot (loaded
   already) and its files, searched once for GXP programs. */
namespace warm {
struct Rec { uint64_t vh, fh; uint32_t cf; std::vector<uint8_t> attrs, streams, tf, state; };
static void read_list(const std::string &path, const char *kind, std::set<std::string> &lines) {
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return;
    char line[8192];
    size_t klen = strlen(kind);
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line); while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n > klen && !strncmp(line, kind, klen) && line[klen] == ' ') lines.insert(line);
    }
    fclose(f);
}
static bool parse(const std::string &line, Rec &r) {
    char kind[8], vh[24], fh[24], cf[16];
    std::vector<std::string> w;
    size_t p = 0;
    while (p < line.size()) { size_t q = line.find(' ', p); if (q == std::string::npos) q = line.size(); w.push_back(line.substr(p, q - p)); p = q + 1; }
    if (w.size() != 8) return false;
    (void)kind; (void)vh; (void)fh; (void)cf;
    r.vh = strtoull(w[1].c_str(), nullptr, 16); r.fh = strtoull(w[2].c_str(), nullptr, 16); r.cf = (uint32_t)strtoul(w[3].c_str(), nullptr, 16);
    r.attrs = slist::unhex(w[4]); r.streams = slist::unhex(w[5]); r.tf = slist::unhex(w[6]); r.state = slist::unhex(w[7]);
    return r.attrs.size() % sizeof(SceGxmVertexAttribute) == 0 && r.streams.size() % sizeof(SceGxmVertexStream) == 0 && r.tf.size() == 64;
}
static std::unordered_map<uint64_t, uint32_t> programs;   // hash -> the program in guest memory
static void take(const uint8_t *p, uint32_t size, uint64_t h) {
    uint32_t g = gmalloc(size + 16);
    memcpy(M + g, p, size);
    programs[h] = g;
}
static uint64_t hash_bytes(const uint8_t *p, uint32_t n) { uint64_t h = 1469598103934665603ull; for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
/* GXP programs in a block of bytes: the wanted ones taken (and kept beside the list) */
static void search(const uint8_t *d, size_t n, std::unordered_set<uint64_t> &wanted) {
    for (size_t o = 0; o + 16 <= n && !wanted.empty();) {
        const uint8_t *hit = (const uint8_t *)memmem(d + o, n - o, "GXP\0", 4);
        if (!hit) break;
        size_t at = hit - d;
        uint32_t size; memcpy(&size, d + at + 8, 4);
        if (size >= 0x20 && size <= (1u << 20) && at + size <= n) {
            uint64_t h = hash_bytes(d + at, size);
            if (wanted.erase(h)) {
                take(d + at, size, h);
                char path[1200]; snprintf(path, sizeof path, "%s/gxp/%016llx.gxp", slist::dir.c_str(), (unsigned long long)h);
                if (FILE *f = fopen(path, "wb")) { fwrite(d + at, 1, size, f); fclose(f); }
            }
        }
        o = at + 4;
    }
}
static void search_folder(const std::string &dir, std::unordered_set<uint64_t> &wanted, int depth = 0) {
    if (depth > 8 || wanted.empty()) return;
    DIR *dp = opendir(dir.c_str());
    if (!dp) return;
    while (struct dirent *e = readdir(dp)) {
        if (e->d_name[0] == '.') continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st)) continue;
        if (S_ISDIR(st.st_mode)) { search_folder(p, wanted, depth + 1); continue; }
        if (!S_ISREG(st.st_mode) || st.st_size < 32) continue;
        size_t nl = strlen(e->d_name);
        if (nl > 6 && !strcasecmp(e->d_name + nl - 6, ".psarc")) {   // an archive: each file in it
            vrt_psarc_each(p.c_str(), 64u << 20, [](const uint8_t *d, uint64_t n, void *u) {
                search(d, n, *(std::unordered_set<uint64_t> *)u);
            }, &wanted);
            if (wanted.empty()) break;
            continue;
        }
        if (st.st_size > (64 << 20)) continue;   // (shaders aren't in the big files)
        std::vector<uint8_t> d(st.st_size);
        if (FILE *f = fopen(p.c_str(), "rb")) { size_t got = fread(d.data(), 1, d.size(), f); fclose(f); d.resize(got); }
        search(d.data(), d.size(), wanted);
        if (wanted.empty()) break;
    }
    closedir(dp);
}
static void run() {
    const bool vk = use_vulkan();
    if (vk) { if (!vkr::init()) return; } else gl::init();
    if (slist::dir.empty()) return;
    std::set<std::string> lines;
    read_list(slist::dir + "/shader_list.txt", vk ? "vk" : "gl", lines);
    read_list(slist::dir + "/shipped_list.txt", vk ? "vk" : "gl", lines);
    if (lines.empty()) return;
    double t0 = platform_time();
    std::vector<Rec> recs;
    std::unordered_set<uint64_t> wanted;
    for (const std::string &l : lines) { Rec r; if (parse(l, r)) { recs.push_back(std::move(r)); wanted.insert(recs.back().vh); wanted.insert(recs.back().fh); } }
    // the programs: kept ones first, then searched for
    for (auto it = wanted.begin(); it != wanted.end();) {
        char path[1200]; snprintf(path, sizeof path, "%s/gxp/%016llx.gxp", slist::dir.c_str(), (unsigned long long)*it);
        std::vector<uint8_t> d;
        if (FILE *f = fopen(path, "rb")) { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); if (n > 0) { d.resize(n); if (fread(d.data(), 1, n, f) != (size_t)n) d.clear(); } fclose(f); }
        if (!d.empty() && hash_bytes(d.data(), (uint32_t)d.size()) == *it) { take(d.data(), (uint32_t)d.size(), *it); it = wanted.erase(it); }
        else ++it;
    }
    size_t searched_for = wanted.size();
    if (!wanted.empty() && vrt_image_end > IMAGE_BASE) search(M + IMAGE_BASE, vrt_image_end - IMAGE_BASE, wanted);
    if (!wanted.empty()) search_folder(vrt_game_path, wanted);
    rt_log("[shaders] %zu on the list for %s; %zu programs looked for in the game (%zu not found) in %.1f s", recs.size(), vk ? "Vulkan" : "OpenGL",
           searched_for, wanted.size(), platform_time() - t0);
    // built, with the bar showing
    static std::vector<std::unique_ptr<VertexProgram>> vps;     // (kept: the renderers' caches point at them)
    static std::vector<std::unique_ptr<FragmentProgram>> fps;
    int built = 0, had = 0, skipped = 0;
    double last_bar = 0;
    for (size_t i = 0; i < recs.size(); i++) {
        const Rec &r = recs[i];
        if (platform_time() - last_bar > 0.1) { if (vk) vkr::progress((float)i / recs.size()); else gl::progress((float)i / recs.size()); last_bar = platform_time(); }
        auto vg = programs.find(r.vh), fg = programs.find(r.fh);
        if (vg == programs.end() || fg == programs.end()) { skipped++; continue; }
        std::vector<SceGxmVertexAttribute> attrs(r.attrs.size() / sizeof(SceGxmVertexAttribute));
        memcpy(attrs.data(), r.attrs.data(), r.attrs.size());
        std::vector<SceGxmVertexStream> streams(r.streams.size() / sizeof(SceGxmVertexStream));
        memcpy(streams.data(), r.streams.data(), r.streams.size());
        vps.push_back(make_vertex_program(vg->second, attrs, streams));
        fps.push_back(make_fragment_program(fg->second));
        VertexProgram *vp = vps.back().get(); FragmentProgram *fp = fps.back().get();
        SceGxmTexture tex[16]; memset(tex, 0, sizeof tex);
        for (int k = 0; k < 16; k++) {
            uint32_t f; memcpy(&f, r.tf.data() + 4 * k, 4);
            tex[k].base_format = (f >> 24) & 0x1f; tex[k].format0 = f >> 31; tex[k].swizzle_format = (f >> 12) & 7;
        }
        if (vk) {
            if (r.state.size() != sizeof(vkr::PipeState)) { skipped++; continue; }
            vkr::PipeState st; memcpy(&st, r.state.data(), sizeof st);
            if (vkr::warm(st, vp, fp, r.cf, tex)) built++; else had++;
        } else {
            uint64_t k = gl::program_key(vp, fp, r.cf, tex);
            char path[1200] = "";
            if (!gl::cache_dir.empty()) snprintf(path, sizeof path, "%s/%016llx.bin", gl::cache_dir.c_str(), (unsigned long long)k);
            struct stat st;
            bool cached = false;
            { std::lock_guard<std::mutex> l(gl::prog_lock); cached = gl::programs.count(k) != 0; }
            if (cached || (path[0] && stat(path, &st) == 0)) { had++; continue; }
            GLuint p = gl::build_program(vp, fp, r.cf, tex, path);
            std::lock_guard<std::mutex> l(gl::prog_lock);
            gl::programs[k] = p;
            built++;
        }
    }
    if (vk) vkr::save_pipeline_cache();
    rt_log("[shaders] ready: %d built now, %d were built already, %d left out, in %.1f s", built, had, skipped, platform_time() - t0);
}
} // namespace warm

static void render_thread_main() {
    platform_init(screen_w, screen_h);
    warm::run();
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> l(rq_lock);
            rq_cv.wait(l, [] { return !rq.empty(); });
            fn = std::move(rq.front());
            rq.pop_front();
        }
        double t0 = platform_time();
        fn();
        perf_busy += platform_time() - t0;
        {
            std::lock_guard<std::mutex> l(rq_lock);
            rq_completed++;
            rq_done_cv.notify_all();
        }
    }
}

// VITA_SHOTS=dir: saves frames (VITA_SHOT_EVERY=n, default every 30th) as PPM pictures
void vita_frame_shot(int w, int h) {
    static const char *dir = getenv("VITA_SHOTS");
    static int every = getenv("VITA_SHOT_EVERY") ? atoi(getenv("VITA_SHOT_EVERY")) : 30;
    static int n;
    if (!dir || (n++ % (every > 0 ? every : 30))) return;
    std::vector<uint8_t> px((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    char path[1100]; snprintf(path, sizeof path, "%s/frame_%05d.ppm", dir, n - 1);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--) for (int x = 0; x < w; x++) fwrite(&px[((size_t)y * w + x) * 4], 1, 3, f);
    fclose(f);
}

// ------------------------------------------------------------------ initialisation
static uint32_t display_cb, display_cb_size, notif_region;
static uint32_t dq_max = 2;   // displayQueueMaxPendingCount
static bool gxm_log_on() { static int v = getenv("VITA_GXM_LOG") != nullptr; return v; }

/* sceGxmInitialize(params): flags, displayQueueMaxPendingCount, displayQueueCallback, displayQueueCallbackDataSize,
   parameterBufferSize */
HLE(sceGxmInitialize) {
    uint32_t p = ARG(c, 0);
    display_cb = LD32(p + 8); display_cb_size = LD32(p + 12);
    dq_max = std::clamp<uint32_t>(LD32(p + 4), 1, 3);   // displayQueueMaxPendingCount
    if (!notif_region) notif_region = rtdata(512 * 4, 4096);
    rt_log("[gxm] initialised (display callback %08x, %u bytes of data)", display_cb, display_cb_size);
    render_start();
    RET(c, 0);
}
HLE(sceGxmTerminate) { wait_idle(); RET(c, 0); }
HLE(sceGxmGetNotificationRegion) { if (!notif_region) notif_region = rtdata(512 * 4, 4096); RET(c, notif_region); }
HLE(sceGxmMapMemory) { RET(c, 0); }
HLE(sceGxmUnmapMemory) { RET(c, 0); }
HLE(sceGxmMapVertexUsseMemory) { if (ARG(c, 2)) ST32(ARG(c, 2), ARG(c, 0)); RET(c, 0); }
HLE(sceGxmMapFragmentUsseMemory) { if (ARG(c, 2)) ST32(ARG(c, 2), ARG(c, 0)); RET(c, 0); }
HLE(sceGxmUnmapVertexUsseMemory) { RET(c, 0); }
HLE(sceGxmUnmapFragmentUsseMemory) { RET(c, 0); }
HLE(sceGxmPadHeartbeat) { RET(c, 0); }
HLE(sceGxmSetValidationEnable) { RET(c, 0); }

// ------------------------------------------------------------------ shader patcher and programs
HLE(sceGxmShaderPatcherCreate) { ST32(ARG(c, 1), rtdata(64, 16)); RET(c, 0); }
HLE(sceGxmShaderPatcherDestroy) { RET(c, 0); }
HLE(sceGxmShaderPatcherSetUserData) { RET(c, 0); }
/* sceGxmShaderPatcherRegisterProgram(patcher, programHeader, &id) */
HLE(sceGxmShaderPatcherRegisterProgram) {
    uint32_t prog = ARG(c, 1);
    if (!prog || memcmp(M + prog, "GXP", 4)) { RET(c, GXM_ERR_INVALID_VALUE); return; }
    uint32_t id = gmalloc(16);
    ST32(id, prog);
    ST32(ARG(c, 2), id);
    RET(c, 0);
}
HLE(sceGxmShaderPatcherUnregisterProgram) { RET(c, 0); }
HLE(sceGxmShaderPatcherGetProgramFromId) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0)) : 0); }
/* sceGxmShaderPatcherCreateVertexProgram(patcher, id, attributes, attributeCount, streams, streamCount, &out) */
HLE(sceGxmShaderPatcherCreateVertexProgram) {
    uint32_t id = ARG(c, 1), attrs = ARG(c, 2), nattr = ARG(c, 3), streams = ARG(c, 4), nstream = ARG(c, 5), out = ARG(c, 6);
    if (!id || !out) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    std::vector<SceGxmVertexAttribute> av;
    for (uint32_t i = 0; i < nattr; i++) av.push_back(*G_<SceGxmVertexAttribute>(attrs + 8 * i));
    std::vector<SceGxmVertexStream> sv(16);
    for (uint32_t i = 0; i < nstream && i < 16; i++) sv[i] = *G_<SceGxmVertexStream>(streams + 4 * i);
    auto vp = make_vertex_program(LD32(id), av, sv);
    uint32_t g_obj = gmalloc(32);
    vp->guest = g_obj;
    std::lock_guard<std::mutex> l(prog_lock);
    ST32(g_obj, vp->gxp); ST32(g_obj + 4, VP_MAGIC); ST32(g_obj + 8, (uint32_t)vprogs.size());
    vprogs.push_back(std::move(vp));
    ST32(out, g_obj);
    RET(c, 0);
}
/* sceGxmShaderPatcherCreateFragmentProgram(patcher, id, outputFormat, multisampleMode, blendInfo, vertexProgram, &out) */
HLE(sceGxmShaderPatcherCreateFragmentProgram) {
    uint32_t id = ARG(c, 1), blend = ARG(c, 4), out = ARG(c, 6);
    if (!id || !out) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    auto fp = make_fragment_program(LD32(id));
    fp->output_format = ARG(c, 2);
    if (blend) { memcpy(&fp->blend, M + blend, 4); fp->has_blend = true; }
    uint32_t g_obj = gmalloc(32);
    fp->guest = g_obj;
    std::lock_guard<std::mutex> l(prog_lock);
    ST32(g_obj, fp->gxp); ST32(g_obj + 4, FP_MAGIC); ST32(g_obj + 8, (uint32_t)fprogs.size());
    fprogs.push_back(std::move(fp));
    ST32(out, g_obj);
    RET(c, 0);
}
HLE(sceGxmShaderPatcherCreateMaskUpdateFragmentProgram) { RET(c, 0x805b0010); }
HLE(sceGxmShaderPatcherReleaseVertexProgram) { RET(c, 0); }
HLE(sceGxmShaderPatcherReleaseFragmentProgram) { RET(c, 0); }
HLE(sceGxmShaderPatcherAddRefVertexProgram) { RET(c, 0); }
HLE(sceGxmShaderPatcherAddRefFragmentProgram) { RET(c, 0); }
HLE(sceGxmVertexProgramGetProgram) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0)) : 0); }
HLE(sceGxmFragmentProgramGetProgram) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0)) : 0); }

/* GXP queries */
static const SceGxmProgram *gxp_(uint32_t a) { return G_<SceGxmProgram>(a); }
HLE(sceGxmProgramCheck) { uint32_t p = ARG(c, 0); RET(c, !p ? GXM_ERR_INVALID_POINTER : memcmp(M + p, "GXP", 4) ? 0x805b0011u : 0); }
HLE(sceGxmProgramGetSize) { RET(c, gxp_(ARG(c, 0))->size); }
HLE(sceGxmProgramGetType) { RET(c, (uint32_t)gxp_(ARG(c, 0))->get_type()); }
HLE(sceGxmProgramGetDefaultUniformBufferSize) { RET(c, gxp_(ARG(c, 0))->default_uniform_buffer_count * 4); }
HLE(sceGxmProgramGetParameterCount) { RET(c, gxp_(ARG(c, 0))->parameter_count); }
static uint32_t param_addr(uint32_t prog, uint32_t index) {
    const SceGxmProgram *g = gxp_(prog);
    if (index >= g->parameter_count) return 0;
    const SceGxmProgramParameter *p = g->program_parameters() + index;
    return prog + (uint32_t)((const uint8_t *)p - (const uint8_t *)g);
}
HLE(sceGxmProgramGetParameter) { RET(c, param_addr(ARG(c, 0), ARG(c, 1))); }
HLE(sceGxmProgramFindParameterByName) {
    uint32_t prog = ARG(c, 0); const char *name = STR(ARG(c, 1));
    const SceGxmProgram *g = gxp_(prog);
    if (!g || !name) { RET(c, 0); return; }
    for (uint32_t i = 0; i < g->parameter_count; i++) {
        const SceGxmProgramParameter &p = g->program_parameters()[i];
        if (!strcmp(p.name(), name)) { RET(c, param_addr(prog, i)); return; }
    }
    RET(c, 0);
}
HLE(sceGxmProgramFindParameterBySemantic) {
    uint32_t prog = ARG(c, 0), sem = ARG(c, 1), idx = ARG(c, 2);
    const SceGxmProgram *g = gxp_(prog);
    if (!g || !sem) { RET(c, 0); return; }
    for (uint32_t i = 0; i < g->parameter_count; i++) {
        const SceGxmProgramParameter &p = g->program_parameters()[i];
        if (p.semantic == sem && p.semantic_index == idx) { RET(c, param_addr(prog, i)); return; }
    }
    RET(c, 0);
}
static const SceGxmProgramParameter *par_(uint32_t a) { return G_<SceGxmProgramParameter>(a); }
HLE(sceGxmProgramParameterGetArraySize) { RET(c, par_(ARG(c, 0))->array_size); }
HLE(sceGxmProgramParameterGetCategory) { RET(c, par_(ARG(c, 0))->category); }
HLE(sceGxmProgramParameterGetComponentCount) { RET(c, par_(ARG(c, 0))->component_count); }
HLE(sceGxmProgramParameterGetContainerIndex) { RET(c, par_(ARG(c, 0))->container_index); }
HLE(sceGxmProgramParameterGetIndex) {
    const SceGxmProgram *g = gxp_(ARG(c, 0));
    RET(c, (uint32_t)(par_(ARG(c, 1)) - g->program_parameters()));
}
HLE(sceGxmProgramParameterGetName) { uint32_t a = ARG(c, 0); RET(c, a ? a + (uint32_t)par_(a)->name_offset : 0); }
HLE(sceGxmProgramParameterGetResourceIndex) { RET(c, par_(ARG(c, 0))->resource_index); }
HLE(sceGxmProgramParameterGetSemantic) { auto p = par_(ARG(c, 0)); RET(c, p->category == SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE ? p->semantic : 0); }
HLE(sceGxmProgramParameterGetSemanticIndex) { RET(c, par_(ARG(c, 0))->semantic_index & 0xf); }
HLE(sceGxmProgramParameterGetType) { RET(c, par_(ARG(c, 0))->type); }
HLE(sceGxmProgramParameterIsSamplerCube) { RET(c, par_(ARG(c, 0))->is_sampler_cube()); }
HLE(sceGxmProgramParameterIsRegFormat) {
    const SceGxmProgram *g = gxp_(ARG(c, 0)); auto p = par_(ARG(c, 1));
    if (g->is_fragment() || p->category != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) { RET(c, 0); return; }
    RET(c, (g->vertex_varyings()->untyped_pa_regs >> p->resource_index) & 1);
}
HLE(sceGxmProgramIsDiscardUsed) { RET(c, gxp_(ARG(c, 0))->is_discard_used()); }
HLE(sceGxmProgramIsDepthReplaceUsed) { RET(c, gxp_(ARG(c, 0))->is_depth_replace_used()); }
HLE(sceGxmProgramIsFragColorUsed) { RET(c, gxp_(ARG(c, 0))->is_frag_color_used()); }
HLE(sceGxmProgramIsNativeColorUsed) { RET(c, gxp_(ARG(c, 0))->is_native_color()); }
HLE(sceGxmProgramIsSpriteCoordUsed) { RET(c, gxp_(ARG(c, 0))->is_sprite_coord_used()); }
HLE(sceGxmProgramGetVertexProgramOutputs) { RET(c, (uint32_t)gxp::get_vertex_outputs(*gxp_(ARG(c, 0)))); }
HLE(sceGxmProgramGetFragmentProgramInputs) { RET(c, (uint32_t)gxp::get_fragment_inputs(*gxp_(ARG(c, 0)))); }

/* sceGxmSetUniformDataF(uniformBuffer, parameter, componentOffset, componentCount, sourceData) */
HLE(sceGxmSetUniformDataF) {
    uint32_t ub = ARG(c, 0), par = ARG(c, 1), off = ARG(c, 2), count = ARG(c, 3), srcp = ARG(c, 4);
    if (!ub || !par || !srcp) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    const SceGxmProgramParameter *p = par_(par);
    if (p->category != SCE_GXM_PARAMETER_CATEGORY_UNIFORM) { RET(c, GXM_ERR_INVALID_VALUE); return; }
    const float *src = (const float *)(M + srcp);
    std::vector<uint8_t> conv;
    int comp = gxp::get_parameter_type_size((SceGxmParameterType)p->type);
    bool is_float = false;
    const uint8_t *s = (const uint8_t *)src;
    auto convert = [&](auto zero) {
        using T = decltype(zero);
        conv.resize(count * sizeof(T));
        for (uint32_t i = 0; i < count; i++) { T v = (T)src[i]; memcpy(&conv[i * sizeof(T)], &v, sizeof(T)); }
        s = conv.data();
    };
    switch (p->type) {
    case SCE_GXM_PARAMETER_TYPE_S8: convert((int8_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_U8: convert((uint8_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_U16: convert((uint16_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_S16: convert((int16_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_U32: convert((uint32_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_S32: convert((int32_t)0); break;
    case SCE_GXM_PARAMETER_TYPE_F16: {
        conv.resize(((count + 7) / 8) * 8 * 2);
        for (uint32_t i = 0; i < count; i++) {   // float -> half
            uint32_t x; memcpy(&x, &src[i], 4);
            uint32_t sign = (x >> 16) & 0x8000, e = (x >> 23) & 0xff, m = x & 0x7fffff; uint16_t h;
            if (e == 255) h = (uint16_t)(sign | 0x7c00 | (m ? 0x200 : 0));
            else if (e > 142) h = (uint16_t)(sign | 0x7c00);
            else if (e < 113) h = (uint16_t)(e < 103 ? sign : sign | ((m | 0x800000) >> (126 - e)));
            else h = (uint16_t)(sign | ((e - 112) << 10) | (m >> 13));
            memcpy(&conv[i * 2], &h, 2);
        }
        s = conv.data(); is_float = true; break;
    }
    default: is_float = true; break;
    }
    uint8_t *dst = M + ub;
    if (p->array_size == 1 || p->component_count == 1) {
        if (p->component_count == 1) comp = 4;
        memcpy(dst + p->resource_index * 4 + off * comp, s, count * comp);
    } else {
        int size = p->component_count * comp, pad = 0;
        if (is_float) { if (size & 7) pad = 8 - (size & 7); } else { if (size & 3) pad = 4 - (size & 3); }
        int vec = off / p->component_count, inside = off % p->component_count;
        uint8_t *d = dst + p->resource_index * 4 + vec * (size + pad) + inside * comp;
        int remain = p->component_count - inside, left = (int)count;
        while (left > 0) {
            int n = std::min(remain, left);
            memcpy(d, s, n * comp);
            d += comp * remain + pad; s += n * comp;
            left -= remain;
            remain = std::min<int>(4, p->component_count);
        }
    }
    RET(c, 0);
}

// ------------------------------------------------------------------ contexts
/* sceGxmCreateContext(params, &context): params = hostMem, hostMemSize, vdmRingBufferMem, size, vertexRingBufferMem,
   size, fragmentRingBufferMem, size, fragmentUsseRingBufferMem, size, offset */
HLE(sceGxmCreateContext) {
    uint32_t p = ARG(c, 0), host = LD32(p);
    auto cx = std::make_unique<Context>();
    cx->vring = LD32(p + 16); cx->vring_size = LD32(p + 20);
    cx->fring = LD32(p + 24); cx->fring_size = LD32(p + 28);
    std::lock_guard<std::mutex> l(ctx_lock);
    ST32(host, CTX_MAGIC); ST32(host + 4, (uint32_t)contexts.size());
    contexts.push_back(std::move(cx));
    ST32(ARG(c, 1), host);
    RET(c, 0);
}
/* sceGxmCreateDeferredContext(params, &context): hostMem, hostMemSize, vdmCallback, vertexCallback, fragmentCallback,
   userData, vdmBufferMem, size, vertexBufferMem, size, fragmentBufferMem, size */
HLE(sceGxmCreateDeferredContext) {
    uint32_t p = ARG(c, 0), host = LD32(p);
    auto cx = std::make_unique<Context>();
    cx->deferred = true;
    cx->vdm_cb = LD32(p + 8); cx->vertex_cb = LD32(p + 12); cx->fragment_cb = LD32(p + 16); cx->cb_user = LD32(p + 20);
    cx->vring = LD32(p + 32); cx->vring_size = LD32(p + 36);
    cx->fring = LD32(p + 40); cx->fring_size = LD32(p + 44);
    std::lock_guard<std::mutex> l(ctx_lock);
    ST32(host, CTX_MAGIC); ST32(host + 4, (uint32_t)contexts.size());
    contexts.push_back(std::move(cx));
    ST32(ARG(c, 1), host);
    RET(c, 0);
}
HLE(sceGxmDestroyContext) { RET(c, 0); }
HLE(sceGxmDestroyDeferredContext) { RET(c, 0); }
HLE(sceGxmSetDeferredContextVdmBuffer) { RET(c, 0); }
HLE(sceGxmSetDeferredContextVertexBuffer) { Context *cx = ctx_of(ARG(c, 0)); if (cx) { cx->vring = ARG(c, 1); cx->vring_size = ARG(c, 2); cx->vring_used = 0; } RET(c, 0); }
HLE(sceGxmSetDeferredContextFragmentBuffer) { Context *cx = ctx_of(ARG(c, 0)); if (cx) { cx->fring = ARG(c, 1); cx->fring_size = ARG(c, 2); cx->fring_used = 0; } RET(c, 0); }

/* render targets: a host-side size record */
HLE(sceGxmGetRenderTargetMemSize) { ST32(ARG(c, 1), 4096); RET(c, 0); }
HLE(sceGxmCreateRenderTarget) {
    uint32_t p = ARG(c, 0), rt = gmalloc(32);
    memcpy(M + rt, M + p, 20);
    ST32(ARG(c, 1), rt);
    RET(c, 0);
}
HLE(sceGxmDestroyRenderTarget) { RET(c, 0); }
HLE(sceGxmRenderTargetGetDriverMemBlock) { if (ARG(c, 1)) ST32(ARG(c, 1), LD32(ARG(c, 0) + 16)); RET(c, 0); }

/* sync objects: nothing to track, since frames are presented in order */
HLE(sceGxmSyncObjectCreate) { ST32(ARG(c, 0), gmalloc(16)); RET(c, 0); }
HLE(sceGxmSyncObjectDestroy) { RET(c, 0); }

// ------------------------------------------------------------------ surfaces
HLE(sceGxmColorSurfaceInit) {
    uint32_t s = ARG(c, 0), fmt = ARG(c, 1), type = ARG(c, 2), scale = ARG(c, 3), ors = ARG(c, 4);
    uint32_t w = ARG(c, 5), h = ARG(c, 6), stride = ARG(c, 7), data = ARG(c, 8);
    if (!s) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    GColorSurface *cs = G_<GColorSurface>(s);
    memset(cs, 0, sizeof *cs);
    cs->downscale = scale == 1;
    cs->width = w; cs->height = h; cs->strideInPixels = stride; cs->data = data;
    cs->colorFormat = fmt; cs->surfaceType = type; cs->outputRegisterSize = ors;
    SceGxmTextureFormat tf;
    if (gxm::convert_color_format_to_texture_format((SceGxmColorFormat)fmt, tf)) {
        SceGxmTexture &t = cs->backgroundTex;
        memset(&t, 0, sizeof t);
        t.mip_count = 0; t.format0 = (tf & 0x80000000) >> 31; t.lod_bias = 31;
        t.height = h - 1; t.width = w - 1;
        t.uaddr_mode = t.vaddr_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
        t.base_format = (tf & 0x1F000000) >> 24;
        t.type = (type == 1 ? SCE_GXM_TEXTURE_TILED : type == 2 ? SCE_GXM_TEXTURE_SWIZZLED : SCE_GXM_TEXTURE_LINEAR) >> 29;
        t.data_addr = data >> 2; t.swizzle_format = (tf & 0x7000) >> 12; t.normalize_mode = 1;
    }
    RET(c, 0);
}
HLE(sceGxmColorSurfaceInitDisabled) { if (ARG(c, 0)) { memset(M + ARG(c, 0), 0, 48); G_<GColorSurface>(ARG(c, 0))->disabled = 1; } RET(c, 0); }
HLE(sceGxmColorSurfaceIsEnabled) { RET(c, !G_<GColorSurface>(ARG(c, 0))->disabled); }
HLE(sceGxmColorSurfaceGetData) { RET(c, G_<GColorSurface>(ARG(c, 0))->data); }
HLE(sceGxmColorSurfaceSetData) {
    GColorSurface *cs = G_<GColorSurface>(ARG(c, 0));
    cs->data = ARG(c, 1); cs->backgroundTex.data_addr = ARG(c, 1) >> 2;
    RET(c, 0);
}
HLE(sceGxmColorSurfaceGetFormat) { RET(c, G_<GColorSurface>(ARG(c, 0))->colorFormat); }
HLE(sceGxmColorSurfaceSetFormat) { G_<GColorSurface>(ARG(c, 0))->colorFormat = ARG(c, 1); RET(c, 0); }
HLE(sceGxmColorSurfaceGetType) { RET(c, G_<GColorSurface>(ARG(c, 0))->surfaceType); }
HLE(sceGxmColorSurfaceGetStrideInPixels) { RET(c, G_<GColorSurface>(ARG(c, 0))->strideInPixels); }
HLE(sceGxmColorSurfaceGetScaleMode) { RET(c, G_<GColorSurface>(ARG(c, 0))->downscale); }
HLE(sceGxmColorSurfaceSetScaleMode) { G_<GColorSurface>(ARG(c, 0))->downscale = ARG(c, 1) == 1; RET(c, 0); }
HLE(sceGxmColorSurfaceGetGammaMode) { RET(c, (uint32_t)G_<GColorSurface>(ARG(c, 0))->gamma << 12); }
HLE(sceGxmColorSurfaceSetGammaMode) { G_<GColorSurface>(ARG(c, 0))->gamma = (ARG(c, 1) >> 12) & 3; RET(c, 0); }
HLE(sceGxmColorSurfaceGetDitherMode) { RET(c, 0); }
HLE(sceGxmColorSurfaceSetDitherMode) { RET(c, 0); }
HLE(sceGxmColorSurfaceGetClip) {
    GColorSurface *cs = G_<GColorSurface>(ARG(c, 0));
    if (ARG(c, 1)) ST32(ARG(c, 1), 0);
    if (ARG(c, 2)) ST32(ARG(c, 2), 0);
    if (ARG(c, 3)) ST32(ARG(c, 3), cs->width - 1);
    if (ARG(c, 4)) ST32(ARG(c, 4), cs->height - 1);
}
HLE(sceGxmColorSurfaceSetClip) { }
/* sceGxmDepthStencilSurfaceInit(surface, format, type, strideInSamples, depthData, stencilData) */
HLE(sceGxmDepthStencilSurfaceInit) {
    GDepthStencil *ds = G_<GDepthStencil>(ARG(c, 0));
    uint32_t fmt = ARG(c, 1), type = ARG(c, 2), stride = ARG(c, 3);
    memset(ds, 0, sizeof *ds);
    ds->unk1 = 1; ds->unk2 = 1;
    ds->stride_ = (stride >> 5) - 1;
    ds->type_and_format = ((type >> 12) & 0x11) | 0x100 | ((fmt >> 12) & 0x7EEE);
    ds->depth_data = ARG(c, 4); ds->stencil_data = ARG(c, 5);
    ds->background_depth = 1.0f; ds->mask = 1;
    RET(c, 0);
}
HLE(sceGxmDepthStencilSurfaceInitDisabled) {
    GDepthStencil *ds = G_<GDepthStencil>(ARG(c, 0));
    memset(ds, 0, sizeof *ds); ds->background_depth = 1.0f; ds->mask = 1; ds->unk2 = 1;
    RET(c, 0);
}
HLE(sceGxmDepthStencilSurfaceIsEnabled) { RET(c, !G_<GDepthStencil>(ARG(c, 0))->disabled()); }
HLE(sceGxmDepthStencilSurfaceGetBackgroundDepth) { RETF(c, G_<GDepthStencil>(ARG(c, 0))->background_depth); }
HLE(sceGxmDepthStencilSurfaceSetBackgroundDepth) { G_<GDepthStencil>(ARG(c, 0))->background_depth = ARGF(c, 0); }
HLE(sceGxmDepthStencilSurfaceGetBackgroundStencil) { RET(c, G_<GDepthStencil>(ARG(c, 0))->stencil); }
HLE(sceGxmDepthStencilSurfaceSetBackgroundStencil) { G_<GDepthStencil>(ARG(c, 0))->stencil = ARG(c, 1) & 0xff; }
HLE(sceGxmDepthStencilSurfaceGetBackgroundMask) { RET(c, G_<GDepthStencil>(ARG(c, 0))->mask); }
HLE(sceGxmDepthStencilSurfaceSetBackgroundMask) { G_<GDepthStencil>(ARG(c, 0))->mask = ARG(c, 1) & 1; }
HLE(sceGxmDepthStencilSurfaceGetForceLoadMode) { RET(c, G_<GDepthStencil>(ARG(c, 0))->force_load << 1); }
HLE(sceGxmDepthStencilSurfaceSetForceLoadMode) { G_<GDepthStencil>(ARG(c, 0))->force_load = (ARG(c, 1) >> 1) & 1; }
HLE(sceGxmDepthStencilSurfaceGetForceStoreMode) { RET(c, G_<GDepthStencil>(ARG(c, 0))->force_store << 2); }
HLE(sceGxmDepthStencilSurfaceSetForceStoreMode) { G_<GDepthStencil>(ARG(c, 0))->force_store = (ARG(c, 1) >> 2) & 1; }
HLE(sceGxmDepthStencilSurfaceGetFormat) { RET(c, G_<GDepthStencil>(ARG(c, 0))->format()); }
HLE(sceGxmDepthStencilSurfaceGetStrideInSamples) { RET(c, (G_<GDepthStencil>(ARG(c, 0))->stride_ + 1) << 5); }

// ------------------------------------------------------------------ textures (the 16-byte hardware descriptor)
static uint32_t init_texture(uint32_t tp, uint32_t data, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips, uint32_t type) {
    if (w > 4096 || h > 4096 || mips > 13) return GXM_ERR_INVALID_VALUE;
    SceGxmTexture *t = G_<SceGxmTexture>(tp);
    memset(t, 0, sizeof *t);
    t->mip_count = std::min<uint32_t>(15, mips - 1);
    t->format0 = (fmt & 0x80000000) >> 31;
    t->lod_bias = 31;
    if (type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_CUBE) {
        auto bw = [](uint32_t v) { uint32_t n = 0; while (v) { n++; v >>= 1; } return n; };
        t->height_base2 = bw(h) - 1; t->width_base2 = bw(w) - 1;
    } else { t->height = h - 1; t->width = w - 1; }
    t->uaddr_mode = t->vaddr_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
    t->base_format = (fmt & 0x1F000000) >> 24;
    t->type = type >> 29;
    t->data_addr = data >> 2;
    t->swizzle_format = (fmt & 0x7000) >> 12;
    t->normalize_mode = 1;
    return 0;
}
HLE(sceGxmTextureInitLinear) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_LINEAR)); }
HLE(sceGxmTextureInitSwizzled) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_SWIZZLED)); }
HLE(sceGxmTextureInitSwizzledArbitrary) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY)); }
HLE(sceGxmTextureInitTiled) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_TILED)); }
HLE(sceGxmTextureInitCube) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_CUBE)); }
HLE(sceGxmTextureInitCubeArbitrary) { RET(c, init_texture(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), ARG(c, 5), SCE_GXM_TEXTURE_CUBE_ARBITRARY)); }
static void set_stride(SceGxmTexture &t, uint32_t bs) {
    uint32_t s = (bs >> 2) - 1;
    t.mip_filter = s & 1; t.min_filter = (s >> 1) & 3; t.mip_count = (s >> 3) & 15; t.lod_bias = (s >> 7) & 63; t.stride_hi = s >> 13;
}
/* sceGxmTextureInitLinearStrided(texture, data, format, width, height, byteStride) */
HLE(sceGxmTextureInitLinearStrided) {
    SceGxmTexture *t = G_<SceGxmTexture>(ARG(c, 0));
    uint32_t fmt = ARG(c, 2), bs = ARG(c, 5);
    memset(t, 0, sizeof *t);
    set_stride(*t, bs);
    t->base_format = (fmt & 0x1F000000) >> 24;
    t->type = SCE_GXM_TEXTURE_LINEAR_STRIDED >> 29;
    t->data_addr = ARG(c, 1) >> 2;
    t->swizzle_format = (fmt & 0x7000) >> 12;
    t->normalize_mode = 1;
    t->format0 = (fmt & 0x80000000) >> 31;
    t->uaddr_mode = t->vaddr_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
    t->height = ARG(c, 4) - 1; t->width = ARG(c, 3) - 1;
    RET(c, 0);
}
static SceGxmTexture *tx_(uint32_t a) { return G_<SceGxmTexture>(a); }
static bool strided(const SceGxmTexture *t) { return ((uint32_t)t->type << 29) == SCE_GXM_TEXTURE_LINEAR_STRIDED; }
HLE(sceGxmTextureGetData) { RET(c, (uint32_t)tx_(ARG(c, 0))->data_addr << 2); }
HLE(sceGxmTextureSetData) { tx_(ARG(c, 0))->data_addr = ARG(c, 1) >> 2; RET(c, 0); }
HLE(sceGxmTextureGetFormat) { RET(c, (uint32_t)gxm::get_format(*tx_(ARG(c, 0)))); }
HLE(sceGxmTextureSetFormat) {
    SceGxmTexture *t = tx_(ARG(c, 0)); uint32_t f = ARG(c, 1);
    t->base_format = (f & 0x1F000000) >> 24; t->swizzle_format = (f & 0x7000) >> 12; t->format0 = (f & 0x80000000) >> 31;
    RET(c, 0);
}
HLE(sceGxmTextureGetGammaMode) { RET(c, (uint32_t)tx_(ARG(c, 0))->gamma_mode << 27); }
HLE(sceGxmTextureSetGammaMode) { tx_(ARG(c, 0))->gamma_mode = ARG(c, 1) >> 27; RET(c, 0); }
HLE(sceGxmTextureGetHeight) { RET(c, gxm::get_height(*tx_(ARG(c, 0)))); }
HLE(sceGxmTextureGetWidth) { RET(c, gxm::get_width(*tx_(ARG(c, 0)))); }
HLE(sceGxmTextureSetHeight) {
    SceGxmTexture *t = tx_(ARG(c, 0));
    uint32_t ty = (uint32_t)t->type << 29;
    if (ty != SCE_GXM_TEXTURE_SWIZZLED && ty != SCE_GXM_TEXTURE_TILED) t->height = ARG(c, 1) - 1;
    RET(c, 0);
}
HLE(sceGxmTextureSetWidth) {
    SceGxmTexture *t = tx_(ARG(c, 0));
    uint32_t ty = (uint32_t)t->type << 29;
    if (ty != SCE_GXM_TEXTURE_SWIZZLED && ty != SCE_GXM_TEXTURE_TILED) t->width = ARG(c, 1) - 1;
    RET(c, 0);
}
HLE(sceGxmTextureGetLodMin) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? 0 : t->true_lod_min()); }
HLE(sceGxmTextureSetLodMin) { SceGxmTexture *t = tx_(ARG(c, 0)); if (!strided(t)) { t->lod_min0 = ARG(c, 1) >> 2; t->lod_min1 = ARG(c, 1) & 3; } RET(c, 0); }
HLE(sceGxmTextureGetLodBias) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? 0 : t->lod_bias); }
HLE(sceGxmTextureSetLodBias) { SceGxmTexture *t = tx_(ARG(c, 0)); if (!strided(t) && ARG(c, 1) <= 63) t->lod_bias = ARG(c, 1); RET(c, 0); }
HLE(sceGxmTextureGetMagFilter) { RET(c, tx_(ARG(c, 0))->mag_filter); }
HLE(sceGxmTextureSetMagFilter) { tx_(ARG(c, 0))->mag_filter = ARG(c, 1); RET(c, 0); }
HLE(sceGxmTextureGetMinFilter) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? t->mag_filter : t->min_filter); }
HLE(sceGxmTextureSetMinFilter) { SceGxmTexture *t = tx_(ARG(c, 0)); if (!strided(t)) t->min_filter = ARG(c, 1); RET(c, 0); }
HLE(sceGxmTextureGetMipFilter) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? 0 : t->mip_filter); }
HLE(sceGxmTextureSetMipFilter) { SceGxmTexture *t = tx_(ARG(c, 0)); if (!strided(t)) t->mip_filter = ARG(c, 1) != 0; RET(c, 0); }
HLE(sceGxmTextureGetMipmapCount) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? 0 : (t->mip_count + 1) & 0xf); }
HLE(sceGxmTextureGetStride) { SceGxmTexture *t = tx_(ARG(c, 0)); RET(c, strided(t) ? gxm::get_stride_in_bytes(*t) : 0); }
HLE(sceGxmTextureSetStride) { SceGxmTexture *t = tx_(ARG(c, 0)); if (strided(t)) set_stride(*t, ARG(c, 1)); RET(c, 0); }
HLE(sceGxmTextureGetType) { RET(c, (uint32_t)tx_(ARG(c, 0))->type << 29); }
HLE(sceGxmTextureGetUAddrMode) { RET(c, tx_(ARG(c, 0))->uaddr_mode); }
HLE(sceGxmTextureSetUAddrMode) { tx_(ARG(c, 0))->uaddr_mode = ARG(c, 1); RET(c, 0); }
HLE(sceGxmTextureGetVAddrMode) { RET(c, tx_(ARG(c, 0))->vaddr_mode); }
HLE(sceGxmTextureSetVAddrMode) { tx_(ARG(c, 0))->vaddr_mode = ARG(c, 1); RET(c, 0); }
HLE(sceGxmTextureSetPalette) { tx_(ARG(c, 0))->palette_addr = ARG(c, 1) >> 6; RET(c, 0); }
HLE(sceGxmTextureGetPalette) { RET(c, (uint32_t)tx_(ARG(c, 0))->palette_addr << 6); }

// ------------------------------------------------------------------ state
#define CTX(name) Context *cx = ctx_of(ARG(c, 0)); if (!cx) { RET(c, GXM_ERR_INVALID_POINTER); return; } (void)cx
HLE(sceGxmSetVertexProgram) { CTX(); cx->st.vp = ARG(c, 1); }
HLE(sceGxmSetFragmentProgram) { CTX(); cx->st.fp = ARG(c, 1); }
HLE(sceGxmSetVertexStream) { CTX(); if (ARG(c, 1) < 16) cx->stream_data[ARG(c, 1)] = ARG(c, 2); RET(c, 0); }
HLE(sceGxmSetFragmentTexture) { CTX(); if (ARG(c, 1) < 16) memcpy(&cx->textures[ARG(c, 1)], M + ARG(c, 2), 16); RET(c, 0); }
HLE(sceGxmSetVertexTexture) { CTX(); if (ARG(c, 1) < 16) memcpy(&cx->textures[16 + ARG(c, 1)], M + ARG(c, 2), 16); RET(c, 0); }
HLE(sceGxmSetVertexUniformBuffer) { CTX(); if (ARG(c, 1) < 14) cx->vert_ub[ARG(c, 1) + 1] = ARG(c, 2); RET(c, 0); }
HLE(sceGxmSetFragmentUniformBuffer) { CTX(); if (ARG(c, 1) < 14) cx->frag_ub[ARG(c, 1) + 1] = ARG(c, 2); RET(c, 0); }
HLE(sceGxmSetVertexDefaultUniformBuffer) { CTX(); cx->vert_ub[0] = ARG(c, 1); RET(c, 0); }
HLE(sceGxmSetFragmentDefaultUniformBuffer) { CTX(); cx->frag_ub[0] = ARG(c, 1); RET(c, 0); }
static uint32_t reserve(Context *cx, bool vertex) {
    uint32_t prog = vertex ? cx->st.vp : cx->st.fp;
    uint32_t gxp = prog ? LD32(prog) : 0;
    uint32_t size = gxp ? gxp_(gxp)->default_uniform_buffer_count * 4 : 0;
    uint32_t &used = vertex ? cx->vring_used : cx->fring_used, ring = vertex ? cx->vring : cx->fring, rsize = vertex ? cx->vring_size : cx->fring_size;
    if (!size) { (vertex ? cx->vert_ub : cx->frag_ub)[0] = 0; return 0; }
    used = (used + 3) & ~3u;
    if (used + size > rsize) used = 0;
    uint32_t a = ring + used;
    (vertex ? cx->vring_reserved : cx->fring_reserved) = true;
    (vertex ? cx->vert_ub : cx->frag_ub)[0] = a;
    return a;
}
HLE(sceGxmReserveVertexDefaultUniformBuffer) { CTX(); ST32(ARG(c, 1), reserve(cx, true)); RET(c, 0); }
HLE(sceGxmReserveFragmentDefaultUniformBuffer) { CTX(); ST32(ARG(c, 1), reserve(cx, false)); RET(c, 0); }
HLE(sceGxmSetCullMode) { CTX(); cx->st.cull = ARG(c, 1); }
HLE(sceGxmSetTwoSidedEnable) { CTX(); cx->st.two_sided = ARG(c, 1); }
HLE(sceGxmSetFrontDepthFunc) { CTX(); cx->st.front_depth_func = ARG(c, 1); }
HLE(sceGxmSetBackDepthFunc) { CTX(); cx->st.back_depth_func = ARG(c, 1); }
HLE(sceGxmSetFrontDepthWriteEnable) { CTX(); cx->st.front_depth_write = ARG(c, 1); }
HLE(sceGxmSetBackDepthWriteEnable) { CTX(); cx->st.back_depth_write = ARG(c, 1); }
HLE(sceGxmSetFrontPolygonMode) { CTX(); cx->st.front_poly = ARG(c, 1); }
HLE(sceGxmSetBackPolygonMode) { CTX(); cx->st.back_poly = ARG(c, 1); }
/* SCE_GXM_FRAGMENT_PROGRAM_ENABLED is 0, DISABLED 0x00200000 */
HLE(sceGxmSetFrontFragmentProgramEnable) { CTX(); cx->st.front_fp_mode = ARG(c, 1) ? 1 : 0; }
HLE(sceGxmSetBackFragmentProgramEnable) { CTX(); cx->st.back_fp_mode = ARG(c, 1) ? 1 : 0; }
HLE(sceGxmSetFrontDepthBias) { CTX(); cx->st.front_bias_factor = (int32_t)ARG(c, 1); cx->st.front_bias_units = (int32_t)ARG(c, 2); }
HLE(sceGxmSetBackDepthBias) { CTX(); }
HLE(sceGxmSetFrontPointLineWidth) { CTX(); cx->st.point_line_width = ARG(c, 1); }
HLE(sceGxmSetBackPointLineWidth) { CTX(); }
/* sceGxmSetFrontStencilFunc(context, func, stencilFail, depthFail, depthPass, compareMask, writeMask) */
static void set_stencil(CPU *c, StencilSide &s) {
    s.func = ARG(c, 1); s.sfail = ARG(c, 2); s.zfail = ARG(c, 3); s.zpass = ARG(c, 4);
    s.cmask = (uint8_t)ARG(c, 5); s.wmask = (uint8_t)ARG(c, 6);
}
HLE(sceGxmSetFrontStencilFunc) { CTX(); set_stencil(c, cx->st.front_stencil); }
HLE(sceGxmSetBackStencilFunc) { CTX(); set_stencil(c, cx->st.back_stencil); }
HLE(sceGxmSetFrontStencilRef) { CTX(); cx->st.front_stencil.ref = (uint8_t)ARG(c, 1); }
HLE(sceGxmSetBackStencilRef) { CTX(); cx->st.back_stencil.ref = (uint8_t)ARG(c, 1); }
/* sceGxmSetViewport(context, xOffset, xScale, yOffset, yScale, zOffset, zScale): floats in s0-s5 */
HLE(sceGxmSetViewport) {
    CTX();
    cx->st.vp_off[0] = ARGF(c, 0); cx->st.vp_scale[0] = ARGF(c, 1);
    cx->st.vp_off[1] = ARGF(c, 2); cx->st.vp_scale[1] = ARGF(c, 3);
    cx->st.vp_off[2] = ARGF(c, 4); cx->st.vp_scale[2] = ARGF(c, 5);
}
HLE(sceGxmSetViewportEnable) { CTX(); cx->st.viewport_enabled = ARG(c, 1) == 0; }   /* SCE_GXM_VIEWPORT_ENABLED is 0 */
/* sceGxmSetRegionClip(context, mode, xMin, yMin, xMax, yMax) */
HLE(sceGxmSetRegionClip) {
    CTX();
    cx->st.clip_mode = ARG(c, 1);
    cx->st.clip_xmin = ARG(c, 2); cx->st.clip_ymin = ARG(c, 3); cx->st.clip_xmax = ARG(c, 4); cx->st.clip_ymax = ARG(c, 5);
}
HLE(sceGxmSetDefaultRegionClipAndViewport) {
    CTX();
    uint32_t xmax = ARG(c, 1), ymax = ARG(c, 2);
    cx->st.clip_mode = SCE_GXM_REGION_CLIP_OUTSIDE;
    cx->st.clip_xmin = 0; cx->st.clip_ymin = 0; cx->st.clip_xmax = xmax; cx->st.clip_ymax = ymax;
    cx->st.vp_off[0] = 0.5f * (1.0f + xmax); cx->st.vp_scale[0] = 0.5f * (1.0f + xmax);
    cx->st.vp_off[1] = 0.5f * (1.0f + ymax); cx->st.vp_scale[1] = -0.5f * (1.0f + ymax);
    cx->st.vp_off[2] = 0.5f; cx->st.vp_scale[2] = 0.5f;
}
HLE(sceGxmSetFrontVisibilityTestEnable) { }
HLE(sceGxmSetFrontVisibilityTestIndex) { }
HLE(sceGxmSetFrontVisibilityTestOp) { }
HLE(sceGxmSetBackVisibilityTestEnable) { }
HLE(sceGxmSetBackVisibilityTestIndex) { }
HLE(sceGxmSetBackVisibilityTestOp) { }
HLE(sceGxmSetVisibilityBuffer) { RET(c, 0); }
HLE(sceGxmSetFrontLineFillLastPixelEnable) { }
HLE(sceGxmSetBackLineFillLastPixelEnable) { }

// ------------------------------------------------------------------ draws
static void pack_ub(std::vector<uint8_t> &out, const UBSizes &sizes, const UBSizes &offs,
                    uint32_t total, const uint32_t *bufs) {
    out.assign((size_t)total * 4, 0);
    for (size_t i = 0; i < sizes.size(); i++) {
        if (!sizes[i] || !bufs[i] || offs[i] == 0xffffffffu) continue;
        uint32_t bytes = sizes[i] * 4;
        if (sizes[i] == SCE_GXM_MAX_UB_IN_FLOAT_UNIT) {   // an unknown size: up to the next buffer
            for (size_t j = 0; j < sizes.size(); j++) if (j != i && bufs[j] > bufs[i]) bytes = std::min(bytes, bufs[j] - bufs[i]);
        }
        bytes = std::min<uint32_t>(bytes, (uint32_t)out.size() - offs[i] * 4);
        memcpy(out.data() + offs[i] * 4, M + bufs[i], bytes);
    }
}

static void record_draw(Context *cx, uint32_t prim, uint32_t itype, uint32_t idata, uint32_t count, uint32_t instances) {
    VertexProgram *vp = vp_of(cx->st.vp);
    FragmentProgram *fp = fp_of(cx->st.fp);
    if (!vp || !fp || !idata || !count) return;
    Draw d;
    d.st = cx->st;
    d.prim = prim; d.index_type = itype & 0xFF000000u; d.index_count = count; d.instances = instances;
    const uint32_t base_vertex = itype & 0x00FFFFFFu;
    const bool u32 = d.index_type == SCE_GXM_INDEX_FORMAT_U32;
    d.indices.resize((size_t)count * (u32 ? 4 : 2));
    memcpy(d.indices.data(), M + idata, d.indices.size());
    uint32_t max_index = 0;
    if (u32) { const uint32_t *ix = (const uint32_t *)d.indices.data(); for (uint32_t i = 0; i < count; i++) max_index = std::max(max_index, ix[i]); }
    else { const uint16_t *ix = (const uint16_t *)d.indices.data(); for (uint32_t i = 0; i < count; i++) max_index = std::max<uint32_t>(max_index, ix[i]); }
    if (base_vertex) {   // vitaGL's base vertex: added to the indices here
        if (u32) { uint32_t *ix = (uint32_t *)d.indices.data(); for (uint32_t i = 0; i < count; i++) ix[i] += base_vertex; }
        else { d.index_type = SCE_GXM_INDEX_FORMAT_U32; std::vector<uint8_t> w((size_t)count * 4); for (uint32_t i = 0; i < count; i++) { uint32_t v = ((uint16_t *)d.indices.data())[i] + base_vertex; memcpy(&w[i * 4], &v, 4); } d.indices.swap(w); }
        max_index += base_vertex;
    }
    size_t len[16] = {};
    for (const SceGxmVertexAttribute &a : vp->attributes) {
        if (a.streamIndex >= 16) continue;
        const SceGxmVertexStream &s = vp->streams[a.streamIndex];
        size_t asz = gxm::attribute_format_size((SceGxmAttributeFormat)a.format) * a.componentCount;
        size_t n = gxm::is_stream_instancing((SceGxmIndexSource)s.indexSource) ? (size_t)(instances - 1) * s.stride : (size_t)max_index * s.stride;
        len[a.streamIndex] = std::max(len[a.streamIndex], a.offset + n + asz);
    }
    for (int i = 0; i < 16; i++) {
        if (!len[i] || !cx->stream_data[i]) continue;
        size_t n = std::min<size_t>(len[i], 0x100000000ull - cx->stream_data[i]);
        d.streams[i].assign(M + cx->stream_data[i], M + cx->stream_data[i] + n);
    }
    pack_ub(d.vert_ub, vp->ub_sizes, vp->ub_offsets, vp->ub_total, cx->vert_ub);
    pack_ub(d.frag_ub, fp->ub_sizes, fp->ub_offsets, fp->ub_total, cx->frag_ub);
    memcpy(d.textures, cx->textures, sizeof d.textures);
    d.frag_tex = fp->textures_used;
    d.vert_tex = vp->textures_used;
    if (cx->vring_reserved) { cx->vring_used += gxp_(vp->gxp)->default_uniform_buffer_count * 4; cx->vring_reserved = false; }
    if (cx->fring_reserved) { cx->fring_used += gxp_(fp->gxp)->default_uniform_buffer_count * 4; cx->fring_reserved = false; }
    if (cx->deferred) cx->list.push_back(std::move(d));
    else if (cx->scene) cx->scene->draws.push_back(std::move(d));
}
/* sceGxmDraw(context, primType, indexType, indexData, indexCount) */
HLE(sceGxmDraw) { CTX(); record_draw(cx, ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), 1); RET(c, 0); }
/* sceGxmDrawInstanced(context, primType, indexType, indexData, indexCount, indexWrap) */
HLE(sceGxmDrawInstanced) {
    CTX();
    uint32_t count = ARG(c, 4), wrap = ARG(c, 5);
    record_draw(cx, ARG(c, 1), ARG(c, 2), ARG(c, 3), wrap, wrap ? count / wrap : 1);
    RET(c, 0);
}

// ------------------------------------------------------------------ precomputed state
// SceGxmPrecomputedDraw (11 words): vertexProgram, prim, indexType, indexData, indexCount, instances, streams (extra memory),
// stream count. SceGxmPrecomputedVertexState / FragmentState (7 / 9 words): program, extra memory (textures then uniform
// buffer addresses), default uniform buffer.
HLE(sceGxmGetPrecomputedDrawSize) { RET(c, 16 * 4); }
HLE(sceGxmGetPrecomputedVertexStateSize) { RET(c, 16 * 16 + 15 * 4); }
HLE(sceGxmGetPrecomputedFragmentStateSize) { RET(c, 16 * 16 + 15 * 4); }
/* sceGxmPrecomputedDrawInit(state, vertexProgram, extraMemory) */
HLE(sceGxmPrecomputedDrawInit) {
    uint32_t s = ARG(c, 0);
    memset(M + s, 0, 44);
    ST32(s, ARG(c, 1)); ST32(s + 24, ARG(c, 2));
    if (ARG(c, 2)) memset(M + ARG(c, 2), 0, 64);
    ST32(s + 20, 1);
    RET(c, 0);
}
/* sceGxmPrecomputedDrawSetParams(state, primType, indexType, indexData, indexCount) */
HLE(sceGxmPrecomputedDrawSetParams) {
    uint32_t s = ARG(c, 0);
    ST32(s + 4, ARG(c, 1)); ST32(s + 8, ARG(c, 2)); ST32(s + 12, ARG(c, 3)); ST32(s + 16, ARG(c, 4)); ST32(s + 20, 1);
    RET(c, 0);
}
HLE(sceGxmPrecomputedDrawSetParamsInstanced) {
    uint32_t s = ARG(c, 0), count = ARG(c, 4), wrap = ARG(c, 5);
    ST32(s + 4, ARG(c, 1)); ST32(s + 8, ARG(c, 2)); ST32(s + 12, ARG(c, 3)); ST32(s + 16, wrap); ST32(s + 20, wrap ? count / wrap : 1);
    RET(c, 0);
}
HLE(sceGxmPrecomputedDrawSetVertexStream) {
    uint32_t s = ARG(c, 0), ex = LD32(s + 24);
    if (ex && ARG(c, 1) < 16) ST32(ex + 4 * ARG(c, 1), ARG(c, 2));
    RET(c, 0);
}
HLE(sceGxmPrecomputedDrawSetAllVertexStreams) {
    uint32_t s = ARG(c, 0), ex = LD32(s + 24), src = ARG(c, 1);
    uint32_t vpg = LD32(s);
    VertexProgram *vp = vp_of(vpg);
    int n = 0;
    if (vp) for (auto &a : vp->attributes) n = std::max(n, a.streamIndex + 1);
    for (int i = 0; i < n && ex; i++) ST32(ex + 4 * i, LD32(src + 4 * i));
    RET(c, 0);
}
static void state_init(uint32_t s, uint32_t prog, uint32_t ex, int words) {
    memset(M + s, 0, words * 4);
    ST32(s, prog); ST32(s + 4, ex);
    if (ex) memset(M + ex, 0, 16 * 16 + 15 * 4);
}
HLE(sceGxmPrecomputedVertexStateInit) { state_init(ARG(c, 0), ARG(c, 1), ARG(c, 2), 7); RET(c, 0); }
HLE(sceGxmPrecomputedFragmentStateInit) { state_init(ARG(c, 0), ARG(c, 1), ARG(c, 2), 9); RET(c, 0); }
#define PS_TEX(s, i) (LD32((s) + 4) + 16 * (i))
#define PS_UB(s, i) (LD32((s) + 4) + 256 + 4 * (i))
static void ps_set_texture(CPU *c) { uint32_t s = ARG(c, 0); if (LD32(s + 4) && ARG(c, 1) < 16) memcpy(M + PS_TEX(s, ARG(c, 1)), M + ARG(c, 2), 16); RET(c, 0); }
static void ps_set_all_textures(CPU *c) { uint32_t s = ARG(c, 0); if (LD32(s + 4)) memcpy(M + PS_TEX(s, 0), M + ARG(c, 1), 256); RET(c, 0); }
static void ps_set_ub(CPU *c) { uint32_t s = ARG(c, 0); if (LD32(s + 4) && ARG(c, 1) < 14) ST32(PS_UB(s, ARG(c, 1) + 1), ARG(c, 2)); RET(c, 0); }
static void ps_set_all_ub(CPU *c) { uint32_t s = ARG(c, 0); if (LD32(s + 4)) for (int i = 0; i < 14; i++) ST32(PS_UB(s, i + 1), LD32(ARG(c, 1) + 4 * i)); RET(c, 0); }
static void ps_set_default_ub(CPU *c) { uint32_t s = ARG(c, 0); ST32(s + 8, ARG(c, 1)); if (LD32(s + 4)) ST32(PS_UB(s, 0), ARG(c, 1)); RET(c, 0); }
static void ps_get_default_ub(CPU *c) { RET(c, LD32(ARG(c, 0) + 8)); }
HLE(sceGxmPrecomputedVertexStateSetTexture) { ps_set_texture(c); }
HLE(sceGxmPrecomputedVertexStateSetAllTextures) { ps_set_all_textures(c); }
HLE(sceGxmPrecomputedVertexStateSetUniformBuffer) { ps_set_ub(c); }
HLE(sceGxmPrecomputedVertexStateSetAllUniformBuffers) { ps_set_all_ub(c); }
HLE(sceGxmPrecomputedVertexStateSetDefaultUniformBuffer) { ps_set_default_ub(c); }
HLE(sceGxmPrecomputedVertexStateGetDefaultUniformBuffer) { ps_get_default_ub(c); }
HLE(sceGxmPrecomputedFragmentStateSetTexture) { ps_set_texture(c); }
HLE(sceGxmPrecomputedFragmentStateSetAllTextures) { ps_set_all_textures(c); }
HLE(sceGxmPrecomputedFragmentStateSetUniformBuffer) { ps_set_ub(c); }
HLE(sceGxmPrecomputedFragmentStateSetAllUniformBuffers) { ps_set_all_ub(c); }
HLE(sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer) { ps_set_default_ub(c); }
HLE(sceGxmPrecomputedFragmentStateGetDefaultUniformBuffer) { ps_get_default_ub(c); }
HLE(sceGxmPrecomputedFragmentStateSetAllAuxiliarySurfaces) { RET(c, 0); }
/* setting a precomputed state copies its programs, textures and buffers into the context */
HLE(sceGxmSetPrecomputedVertexState) {
    CTX(); uint32_t s = ARG(c, 1);
    if (!s) return;
    if (LD32(s)) cx->st.vp = LD32(s);
    if (LD32(s + 4)) {
        for (int i = 0; i < 16; i++) memcpy(&cx->textures[16 + i], M + PS_TEX(s, i), 16);
        for (int i = 0; i < 15; i++) cx->vert_ub[i] = LD32(PS_UB(s, i));
    }
    if (LD32(s + 8)) cx->vert_ub[0] = LD32(s + 8);
}
HLE(sceGxmSetPrecomputedFragmentState) {
    CTX(); uint32_t s = ARG(c, 1);
    if (!s) return;
    if (LD32(s)) cx->st.fp = LD32(s);
    if (LD32(s + 4)) {
        for (int i = 0; i < 16; i++) memcpy(&cx->textures[i], M + PS_TEX(s, i), 16);
        for (int i = 0; i < 15; i++) cx->frag_ub[i] = LD32(PS_UB(s, i));
    }
    if (LD32(s + 8)) cx->frag_ub[0] = LD32(s + 8);
}
/* sceGxmDrawPrecomputed(context, draw) */
HLE(sceGxmDrawPrecomputed) {
    CTX(); uint32_t d = ARG(c, 1);
    if (!d) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    uint32_t saved_vp = cx->st.vp, saved_streams[16];
    memcpy(saved_streams, cx->stream_data, sizeof saved_streams);
    if (LD32(d)) cx->st.vp = LD32(d);
    uint32_t ex = LD32(d + 24);
    if (ex) for (int i = 0; i < 16; i++) cx->stream_data[i] = LD32(ex + 4 * i);
    record_draw(cx, LD32(d + 4), LD32(d + 8), LD32(d + 12), LD32(d + 16), std::max<uint32_t>(1, LD32(d + 20)));
    cx->st.vp = saved_vp;
    memcpy(cx->stream_data, saved_streams, sizeof saved_streams);
    RET(c, 0);
}

// ------------------------------------------------------------------ scenes
/* sceGxmBeginScene(context, flags, renderTarget, validRegion, vertexSyncObject, fragmentSyncObject, colorSurface, depthStencil) */
HLE(sceGxmBeginScene) {
    CTX();
    uint32_t cs = ARG(c, 6), ds = ARG(c, 7);
    cx->scene = std::make_unique<Scene>();
    if (uint32_t rt = ARG(c, 2)) {   // SceGxmRenderTargetParams: flags, then width and height (16 bits each)
        uint16_t wh[2]; memcpy(wh, M + rt + 4, 4);
        cx->scene->rt_w = wh[0]; cx->scene->rt_h = wh[1];
    }
    if (cs) memcpy(&cx->scene->color, M + cs, sizeof(GColorSurface));
    if (ds) { memcpy(&cx->scene->ds, M + ds, sizeof(GDepthStencil)); cx->scene->has_ds = true; }
    cx->in_scene = true;
    // a new scene starts with the default region clip for its surface
    if (cs) {
        GColorSurface *s = G_<GColorSurface>(cs);
        cx->st.clip_mode = SCE_GXM_REGION_CLIP_OUTSIDE;
        cx->st.clip_xmin = 0; cx->st.clip_ymin = 0; cx->st.clip_xmax = s->width - 1; cx->st.clip_ymax = s->height - 1;
    }
    RET(c, 0);
}
HLE_ALIAS(sceGxmBeginSceneEx, sceGxmBeginScene)
static void write_notification(const GNotification &n) {
    if (!n.address) return;
    __atomic_store_n((uint32_t *)(M + n.address), n.value, __ATOMIC_SEQ_CST);
}
static std::mutex notif_lock;
static std::condition_variable notif_cv;
/* sceGxmEndScene(context, vertexNotification, fragmentNotification) */
HLE(sceGxmEndScene) {
    CTX();
    if (!cx->scene) { RET(c, 0x805b0007); return; }   /* SCE_GXM_ERROR_NOT_WITHIN_SCENE */
    std::shared_ptr<Scene> sc(cx->scene.release());
    if (ARG(c, 1)) memcpy(&sc->vnotif, M + ARG(c, 1), 8);
    if (ARG(c, 2)) memcpy(&sc->fnotif, M + ARG(c, 2), 8);
    cx->in_scene = false;
    if (gxm_log_on()) rt_log("[gxm] end scene: notifications {%08x, %08x} {%08x, %08x}", sc->vnotif.address, sc->vnotif.value, sc->fnotif.address, sc->fnotif.value);
    write_notification(sc->vnotif);
    submit([sc] {
        if (use_vulkan()) vkr::run_scene(*sc); else gl::run_scene(*sc);
        write_notification(sc->fnotif);
        std::lock_guard<std::mutex> l(notif_lock);
        notif_cv.notify_all();
    });
    RET(c, 0);
}
HLE(sceGxmMidSceneFlush) { RET(c, 0); }
/* sceGxmNotificationWait(notification): until the word holds the value */
HLE(sceGxmNotificationWait) {
    uint32_t n = ARG(c, 0);
    if (!n) { RET(c, GXM_ERR_INVALID_POINTER); return; }
    uint32_t addr = LD32(n), val = LD32(n + 4);
    std::unique_lock<std::mutex> l(notif_lock);
    notif_cv.wait_for(l, std::chrono::seconds(2), [&] { return __atomic_load_n((uint32_t *)(M + addr), __ATOMIC_SEQ_CST) == val; });
    RET(c, 0);
}
HLE(sceGxmFinish) { wait_idle(); RET(c, 0); }
HLE(sceGxmWaitEvent) {
    static int n;
    if (getenv("VITA_GXM_LOG") && n++ < 5) rt_log("[gxm] wait event: r7=%08x -> {%08x, %08x} now %08x", c->r[7], LD32(c->r[7]), LD32(c->r[7] + 4), LD32(LD32(c->r[7])));
    usleep(1000);
    RET(c, 0);
}

// deferred contexts: a command list is the recorded draws, executed into the immediate context's scene
HLE(sceGxmBeginCommandList) { CTX(); cx->list.clear(); cx->in_scene = true; RET(c, 0); }
/* sceGxmEndCommandList(deferredContext, &commandList) */
HLE(sceGxmEndCommandList) {
    CTX();
    auto *cl = new CommandList{std::move(cx->list)};
    cx->list.clear();
    cx->in_scene = false;
    uint32_t out = ARG(c, 1);
    memset(M + out, 0, 32);
    ST32(out, 0x434d444cu);
    *(CommandList **)(M + out + 8) = cl;
    RET(c, 0);
}
HLE(sceGxmExecuteCommandList) {
    CTX();
    uint32_t cl = ARG(c, 1);
    if (!cl || LD32(cl) != 0x434d444cu || !cx->scene) { RET(c, GXM_ERR_INVALID_VALUE); return; }
    CommandList *l = *(CommandList **)(M + cl + 8);
    for (const Draw &d : l->draws) cx->scene->draws.push_back(d);
    RET(c, 0);
}
HLE(sceGxmGetContextType) { CTX(); ST32(ARG(c, 1), cx->deferred ? 1 : 0); RET(c, 0); }

// ------------------------------------------------------------------ display
/* sceGxmDisplayQueueAddEntry(oldBuffer, newBuffer, callbackData): once the frame is drawn, the game's display
   callback runs (it calls sceDisplaySetFrameBuf) */
/* The display queue, as the Vita has it: a thread of its own calls the game's display callback for each entry
   once the frame's drawing is done, while the game goes on with the next frame; the game waits only when
   displayQueueMaxPendingCount entries are waiting already. */
struct DqEntry { std::vector<uint8_t> data; uint64_t ticket; };
static std::mutex dq_lock;
static std::condition_variable dq_cv;
static std::deque<DqEntry> dq;
static int dq_busy;
static void display_thread_main() {
    CPU *cpu = cpu_new(0x10000);
    current_cpu = cpu;
    pthread_setname_np(pthread_self(), "display queue");
    uint32_t data = rtdata(std::max<uint32_t>(display_cb_size, 16), 16);
    for (;;) {
        DqEntry e;
        {
            std::unique_lock<std::mutex> l(dq_lock);
            dq_cv.wait(l, [] { return !dq.empty(); });
            e = std::move(dq.front());
            dq.pop_front();
            dq_busy = 1;
        }
        wait_done(e.ticket);   // the frame is drawn
        if (!e.data.empty()) memcpy(M + data, e.data.data(), e.data.size());
        call_guest4(cpu, display_cb, data, 0, 0, 0);
        {
            std::lock_guard<std::mutex> l(dq_lock);
            dq_busy = 0;
            dq_cv.notify_all();
        }
    }
}
HLE(sceGxmDisplayQueueAddEntry) {
    if (!display_cb) { RET(c, 0); return; }
    static std::once_flag once;
    std::call_once(once, [] { std::thread(display_thread_main).detach(); });
    DqEntry e;
    e.data.assign(M + ARG(c, 2), M + ARG(c, 2) + display_cb_size);
    std::unique_lock<std::mutex> l(dq_lock);
    dq_cv.wait(l, [] { return dq.size() + dq_busy < dq_max; });
    { std::lock_guard<std::mutex> r(rq_lock); e.ticket = rq_submitted; }
    dq.push_back(std::move(e));
    dq_cv.notify_all();
    RET(c, 0);
}
HLE(sceGxmDisplayQueueFinish) {
    { std::unique_lock<std::mutex> l(dq_lock); dq_cv.wait(l, [] { return dq.empty() && !dq_busy; }); }
    wait_idle();
    RET(c, 0);
}
/* sceDisplaySetFrameBuf(param, sync): param = size, base, pitch, pixelformat, width, height */
extern "C" void vita_watch_words(void);
HLE(sceDisplaySetFrameBuf) {
    vita_watch_words();
    uint32_t p = ARG(c, 0);
    if (!p) { RET(c, 0); return; }
    uint32_t base = LD32(p + 4), pitch = LD32(p + 8), fmt = LD32(p + 12), w = LD32(p + 16), h = LD32(p + 20);
    // shown at the next vblank (the render thread's swap waits for the screen); the caller doesn't wait for it
    submit([=] { if (use_vulkan()) vkr::present(base, pitch, fmt, w, h); else gl::present(base, pitch, fmt, w, h); });
    RET(c, 0);
}
