// PocketKiln runtime - GLU's polygon tessellator (glu32.dll gluNewTess / gluTessVertex / ...): the game's
// contours are triangulated with libtess2 (SGI's tessellator, third_party/libtess2) when the polygon ends, and
// handed back through the game's callbacks as one GL_TRIANGLES primitive, as GLU does when an edge-flag callback
// asks for triangles only. Vertices the tessellator makes where edges cross go through the game's combine callback.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <cmath>
#include <cstring>
#include <vector>

extern "C" {
#include "tesselator.h"
}

namespace krt {

#define A(n) arg(c, n)

struct GluTess {
    uint32_t cb[12] = {};       // GLU_TESS_BEGIN (100100) .. GLU_TESS_COMBINE_DATA (100111)
    int winding = 0;            // TESS_WINDING_*
    bool boundary_only = false;
    uint32_t poly_data = 0;
    std::vector<std::vector<float>> contours;   // x, y, z per vertex
    std::vector<std::vector<uint32_t>> datas;   // the game's vertex data pointers
};
static std::vector<GluTess*> g_tess;   // index + 1 is the handle the game holds

static GluTess* tess(uint32_t h) { return h && h <= g_tess.size() ? g_tess[h - 1] : nullptr; }
static double rdd(uint32_t a) { double d; memcpy(&d, KMEM + a, 8); return d; }

static void gluNewTess(KCpu* c) {
    g_tess.push_back(new GluTess());
    ret(c, 0, (uint32_t)g_tess.size());
}
static void gluDeleteTess(KCpu* c) { if (GluTess* t = tess(A(0))) { delete t; g_tess[A(0) - 1] = nullptr; } ret(c, 1, 0); }
static void gluTessCallback(KCpu* c) {
    GluTess* t = tess(A(0));
    uint32_t which = A(1);
    if (t && which >= 100100 && which <= 100111) t->cb[which - 100100] = A(2);
    ret(c, 3, 0);
}
static void gluTessProperty(KCpu* c) {   // (tess, which, GLdouble value): the double is two stack words
    GluTess* t = tess(A(0));
    double v; uint32_t w[2] = {A(2), A(3)}; memcpy(&v, w, 8);
    if (t && A(1) == 100140) t->winding = std::max(0, std::min(4, (int)std::lround(v) - 100130));   // GLU_TESS_WINDING_RULE
    if (t && A(1) == 100141) t->boundary_only = v != 0;                                               // GLU_TESS_BOUNDARY_ONLY
    ret(c, 4, 0);
}
static void gluTessBeginPolygon(KCpu* c) {
    if (GluTess* t = tess(A(0))) { t->poly_data = A(1); t->contours.clear(); t->datas.clear(); }
    ret(c, 2, 0);
}
static void gluTessBeginContour(KCpu* c) {
    if (GluTess* t = tess(A(0))) { t->contours.emplace_back(); t->datas.emplace_back(); }
    ret(c, 1, 0);
}
static void gluTessVertex(KCpu* c) {
    GluTess* t = tess(A(0));
    if (t && !t->contours.empty()) {
        uint32_t p = A(1);
        t->contours.back().insert(t->contours.back().end(), {(float)rdd(p), (float)rdd(p + 8), (float)rdd(p + 16)});
        t->datas.back().push_back(A(2));
    }
    ret(c, 3, 0);
}
static void gluTessEndContour(KCpu* c) { ret(c, 1, 0); }

// the callbacks: the _DATA ones get the polygon's data as well
static void call_begin(KCpu* c, GluTess* t, uint32_t mode) {
    if (t->cb[6]) call_guest(c, t->cb[6], {mode, t->poly_data});
    else if (t->cb[0]) call_guest(c, t->cb[0], {mode});
}
static void call_vertex(KCpu* c, GluTess* t, uint32_t data) {
    if (t->cb[7]) call_guest(c, t->cb[7], {data, t->poly_data});
    else if (t->cb[1]) call_guest(c, t->cb[1], {data});
}
static void call_end(KCpu* c, GluTess* t) {
    if (t->cb[8]) call_guest(c, t->cb[8], {t->poly_data});
    else if (t->cb[2]) call_guest(c, t->cb[2], {});
}

static void gluTessEndPolygon(KCpu* c) {
    GluTess* t = tess(A(0));
    if (!t) { ret(c, 1, 0); return; }
    TESStesselator* ts = tessNewTess(nullptr);
    // every vertex's data, in the order they were added (contours under 3 points aren't added)
    std::vector<uint32_t> all;
    for (size_t i = 0; i < t->contours.size(); ++i) {
        if (t->contours[i].size() < 9) continue;
        tessAddContour(ts, 3, t->contours[i].data(), 12, (int)(t->contours[i].size() / 3));
        all.insert(all.end(), t->datas[i].begin(), t->datas[i].end());
    }
    std::vector<float> flat;
    for (auto& ct : t->contours) if (ct.size() >= 9) flat.insert(flat.end(), ct.begin(), ct.end());

    if (t->boundary_only) {
        if (tessTesselate(ts, t->winding, TESS_BOUNDARY_CONTOURS, 0, 3, nullptr)) {
            const TESSreal* vs = tessGetVertices(ts);
            const TESSindex* vi = tessGetVertexIndices(ts);
            const TESSindex* el = tessGetElements(ts);
            (void)vs;
            for (int e = 0; e < tessGetElementCount(ts); ++e) {
                call_begin(c, t, 2);   // GL_LINE_LOOP
                for (int k = 0; k < el[2 * e + 1]; ++k) {
                    TESSindex o = vi[el[2 * e] + k];
                    if (o != TESS_UNDEF && o < all.size()) call_vertex(c, t, all[o]);
                }
                call_end(c, t);
            }
        }
        tessDeleteTess(ts);
        ret(c, 1, 0);
        return;
    }
    if (tessTesselate(ts, t->winding, TESS_POLYGONS, 3, 3, nullptr)) {
        const TESSreal* vs = tessGetVertices(ts);
        const TESSindex* vi = tessGetVertexIndices(ts);
        const TESSindex* el = tessGetElements(ts);
        int nv = tessGetVertexCount(ts), ne = tessGetElementCount(ts);
        // the game's data for each output vertex; a vertex the tessellator made goes through the combine callback,
        // given the nearest of the game's own vertices
        std::vector<uint32_t> data(nv, 0);
        uint32_t combine = t->cb[11] ? t->cb[11] : t->cb[5];
        uint32_t scratch = 0;
        for (int v = 0; v < nv; ++v) {
            if (vi[v] != TESS_UNDEF && vi[v] < all.size()) { data[v] = all[vi[v]]; continue; }
            if (!combine || all.empty()) continue;
            size_t best = 0; float bd = 1e30f;
            for (size_t k = 0; k < all.size(); ++k) {
                float dx = flat[3 * k] - vs[3 * v], dy = flat[3 * k + 1] - vs[3 * v + 1], dz = flat[3 * k + 2] - vs[3 * v + 2];
                float d = dx * dx + dy * dy + dz * dz;
                if (d < bd) { bd = d; best = k; }
            }
            if (!scratch) scratch = galloc(64, true);
            double xyz[3] = {vs[3 * v], vs[3 * v + 1], vs[3 * v + 2]};
            memcpy(KMEM + scratch, xyz, 24);                       // coords[3]
            wr32(scratch + 24, all[best]); wr32(scratch + 28, 0); wr32(scratch + 32, 0); wr32(scratch + 36, 0);   // vertex data[4]
            float w[4] = {1, 0, 0, 0}; memcpy(KMEM + scratch + 40, w, 16);  // weight[4]
            wr32(scratch + 56, 0);                                 // out
            if (t->cb[11]) call_guest(c, combine, {scratch, scratch + 24, scratch + 40, scratch + 56, t->poly_data});
            else call_guest(c, combine, {scratch, scratch + 24, scratch + 40, scratch + 56});
            data[v] = rd32(scratch + 56);
        }
        if (scratch) gfree(scratch);
        if (ne) {
            call_begin(c, t, 4);   // GL_TRIANGLES
            for (int e = 0; e < ne; ++e) {   // a triangle with a vertex that has no data is left out whole
                const TESSindex* tri = el + 3 * e;
                if (tri[0] == TESS_UNDEF || tri[1] == TESS_UNDEF || tri[2] == TESS_UNDEF) continue;
                if (!data[tri[0]] || !data[tri[1]] || !data[tri[2]]) continue;
                for (int k = 0; k < 3; ++k) call_vertex(c, t, data[tri[k]]);
            }
            call_end(c, t);
        }
    }
    tessDeleteTess(ts);
    ret(c, 1, 0);
}

#undef A

void register_glu() {
    reg_import("glu32.dll", "gluNewTess", gluNewTess);
    reg_import("glu32.dll", "gluDeleteTess", gluDeleteTess);
    reg_import("glu32.dll", "gluTessCallback", gluTessCallback);
    reg_import("glu32.dll", "gluTessProperty", gluTessProperty);
    reg_import("glu32.dll", "gluTessBeginPolygon", gluTessBeginPolygon);
    reg_import("glu32.dll", "gluTessBeginContour", gluTessBeginContour);
    reg_import("glu32.dll", "gluTessVertex", gluTessVertex);
    reg_import("glu32.dll", "gluTessEndContour", gluTessEndContour);
    reg_import("glu32.dll", "gluTessEndPolygon", gluTessEndPolygon);
}

} // namespace krt
