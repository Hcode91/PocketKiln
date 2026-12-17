/* UIKit drawn by the player, for games that show views rather than draw with OpenGL themselves (menus of
 * buttons and pictures from .nib files, an emulator's screen as a layer's contents): colours, layers, image
 * views, buttons, labels and fonts, a view's own drawRect:, and a compositor that draws the window's views
 * and layers with OpenGL ES 1 each frame. Touches land on the view under the finger; a button handles its
 * own and sends its actions. */
#include "ui.h"
#include "cg.h"
#include <math.h>

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }
static float argf(CPU *c, int i) { return u2f(ARG(c, i)); }
static void put_floats(uint32_t g, const float *f, int n) { memcpy(M + g, f, 4 * (size_t)n); }
uint32_t ns_array(const uint32_t *items, uint32_t n);
uint32_t ns_string_new(const char *s);
void view_origin(uint32_t v, float *x, float *y);

int ui_uses_gl, ui_views_drawn;
static uint32_t cls_color, cls_layer, cls_control, cls_button, cls_label, cls_imageview, cls_font, cls_view, cls_content;

/* ------------------------------------------------------------------ UIColor {isa, r, g, b, a} (also a CGColor) */
static uint32_t color_new(float r, float g, float b, float a) {
    uint32_t o = objc_alloc(cls_color);
    ST32(o + 4, f2u(r)); ST32(o + 8, f2u(g)); ST32(o + 12, f2u(b)); ST32(o + 16, f2u(a));
    return o;
}
static int color_get(uint32_t o, float out[4]) {
    if (!o || !is_kind_of(o, cls_color)) return 0;
    for (int i = 0; i < 4; i++) out[i] = u2f(LD32(o + 4 + 4 * i));
    return 1;
}
NM(col_rgba) { c->r[0] = autorelease(color_new(argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5))); }
NM(col_init_rgba) { uint32_t o = SELF; for (int i = 0; i < 4; i++) ST32(o + 4 + 4 * i, ARG(c, 2 + i)); c->r[0] = o; }
NM(col_white) { float w = argf(c, 2); c->r[0] = autorelease(color_new(w, w, w, argf(c, 3))); }
NM(col_clear) { c->r[0] = autorelease(color_new(0, 0, 0, 0)); }
NM(col_black) { c->r[0] = autorelease(color_new(0, 0, 0, 1)); }
NM(col_white1) { c->r[0] = autorelease(color_new(1, 1, 1, 1)); }
NM(col_gray) { c->r[0] = autorelease(color_new(.5f, .5f, .5f, 1)); }
NM(col_dark_gray) { c->r[0] = autorelease(color_new(1 / 3.f, 1 / 3.f, 1 / 3.f, 1)); }
NM(col_light_gray) { c->r[0] = autorelease(color_new(2 / 3.f, 2 / 3.f, 2 / 3.f, 1)); }
NM(col_red) { c->r[0] = autorelease(color_new(1, 0, 0, 1)); }
NM(col_green) { c->r[0] = autorelease(color_new(0, 1, 0, 1)); }
NM(col_blue) { c->r[0] = autorelease(color_new(0, 0, 1, 1)); }
NM(col_yellow) { c->r[0] = autorelease(color_new(1, 1, 0, 1)); }
NM(col_pattern) { c->r[0] = autorelease(color_new(.5f, .5f, .5f, 1)); }   /* colorWithPatternImage: */
NM(col_self) { c->r[0] = SELF; }
NM(col_alpha) { float k[4]; color_get(SELF, k); c->r[0] = autorelease(color_new(k[0], k[1], k[2], argf(c, 2))); }
NM(col_set) { (void)c; }
NM(col_decode) {   /* initWithCoder: UIRed... or UIWhite */
    uint32_t o = SELF, d = c->r[2];
    float k[4] = {0, 0, 0, 1};
    if (objc_send(c, d, S("containsValueForKey:"), 1, ns_string("UIRed"))) {
        k[0] = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIRed")));
        k[1] = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIGreen")));
        k[2] = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIBlue")));
    } else if (objc_send(c, d, S("containsValueForKey:"), 1, ns_string("UIWhite"))) {
        k[0] = k[1] = k[2] = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIWhite")));
    }
    if (objc_send(c, d, S("containsValueForKey:"), 1, ns_string("UIAlpha"))) k[3] = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIAlpha")));
    for (int i = 0; i < 4; i++) ST32(o + 4 + 4 * i, f2u(k[i]));
    c->r[0] = o;
}
IMP(_CGColorGetComponents) { RET(c, ARG(c, 0) && is_kind_of(ARG(c, 0), cls_color) ? ARG(c, 0) + 4 : 0); }
IMP(_CGColorRetain) { if (ARG(c, 0)) obj_retain(ARG(c, 0)); RET(c, ARG(c, 0)); }
IMP(_CGColorRelease) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), S("release"), 0); }
IMP(_CGColorCreate) { uint32_t k = ARG(c, 1); RET(c, k ? color_new(u2f(LD32(k)), u2f(LD32(k + 4)), u2f(LD32(k + 8)), u2f(LD32(k + 12))) : 0); }

/* ------------------------------------------------------------------ CALayer {isa, drawable properties, view} */
enum { G_RESIZE, G_ASPECT, G_FILL, G_CENTER };
typedef struct {
    Rect frame; float opacity; int hidden, gravity, has_bg; float bg[4];
    uint32_t contents, super; uint32_t *subs; int nsubs, cap;
    Xform xf; int has_xf;
    float cr[4]; int has_cr;   /* contentsRect: the part of the contents shown, in 0..1 */
} Layer;
static Layer *layer_of(uint32_t l) {
    if (!l) return NULL;
    Layer *s = native_state(l);
    if (!s) { s = calloc(1, sizeof *s); s->opacity = 1; s->xf.a = s->xf.d = 1; set_native_state(l, s); }
    return s;
}
static uint32_t layer_view(uint32_t l) { return LD32(l + 8); }
static Rect layer_frame(uint32_t l) { uint32_t v = layer_view(l); return v ? view_of(v)->frame : layer_of(l)->frame; }
NM(lay_layer) { c->r[0] = autorelease(objc_send(c, objc_alloc(SELF), S("init"), 0)); }
NM(lay_init) { layer_of(SELF); c->r[0] = SELF; }
NM(lay_set_frame) {
    uint32_t l = SELF; Rect r = {argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)};
    if (layer_view(l)) objc_send(c, layer_view(l), S("setFrame:"), 4, f2u(r.x), f2u(r.y), f2u(r.w), f2u(r.h));
    else layer_of(l)->frame = r;
}
NM(lay_frame) { Rect r = layer_frame(c->r[1]); put_floats(c->r[0], &r.x, 4); }
NM(lay_bounds) { Rect r = layer_frame(c->r[1]); float b[4] = {0, 0, r.w, r.h}; put_floats(c->r[0], b, 4); }
NM(lay_set_bounds) {
    uint32_t l = SELF;
    if (layer_view(l)) { View *v = view_of(layer_view(l)); float cx = v->frame.x + v->frame.w / 2, cy = v->frame.y + v->frame.h / 2;
        v->frame.w = v->bounds.w = argf(c, 4); v->frame.h = v->bounds.h = argf(c, 5); v->frame.x = cx - v->frame.w / 2; v->frame.y = cy - v->frame.h / 2; }
    else { Layer *s = layer_of(l); float cx = s->frame.x + s->frame.w / 2, cy = s->frame.y + s->frame.h / 2;
        s->frame.w = argf(c, 4); s->frame.h = argf(c, 5); s->frame.x = cx - s->frame.w / 2; s->frame.y = cy - s->frame.h / 2; }
}
NM(lay_position) { Rect r = layer_frame(c->r[1]); float p[2] = {r.x + r.w / 2, r.y + r.h / 2}; put_floats(c->r[0], p, 2); }
NM(lay_set_position) {
    uint32_t l = SELF; float x = argf(c, 2), y = argf(c, 3);
    if (layer_view(l)) { View *v = view_of(layer_view(l)); v->frame.x = x - v->frame.w / 2; v->frame.y = y - v->frame.h / 2; }
    else { Layer *s = layer_of(l); s->frame.x = x - s->frame.w / 2; s->frame.y = y - s->frame.h / 2; }
}
NM(lay_set_contents) {
    Layer *s = layer_of(SELF); uint32_t o = c->r[2];
    if (o == s->contents) return;
    if (o) obj_retain(o);
    if (s->contents) objc_send(c, s->contents, S("release"), 0);
    s->contents = o;
}
NM(lay_contents) { c->r[0] = layer_of(SELF)->contents; }
NM(lay_set_hidden) { uint32_t l = SELF; if (layer_view(l)) view_of(layer_view(l))->hidden = (int)(c->r[2] & 0xff); else layer_of(l)->hidden = (int)(c->r[2] & 0xff); }
NM(lay_hidden) { uint32_t l = SELF; c->r[0] = (uint32_t)(layer_view(l) ? view_of(layer_view(l))->hidden : layer_of(l)->hidden); }
NM(lay_set_opacity) { uint32_t l = SELF; if (layer_view(l)) view_of(layer_view(l))->alpha = argf(c, 2); else layer_of(l)->opacity = argf(c, 2); }
NM(lay_opacity) { uint32_t l = SELF; RETF(c, layer_view(l) ? view_of(layer_view(l))->alpha : layer_of(l)->opacity); }
NM(lay_set_gravity) {
    const char *g = c->r[2] ? ns_cstr(c->r[2]) : "resize";
    layer_of(SELF)->gravity = !strcmp(g, "resizeAspect") ? G_ASPECT : !strcmp(g, "resizeAspectFill") ? G_FILL : !strcmp(g, "center") ? G_CENTER : G_RESIZE;
}
NM(lay_set_contents_rect) { Layer *s = layer_of(SELF); for (int i = 0; i < 4; i++) s->cr[i] = argf(c, 2 + i); s->has_cr = 1; }
NM(lay_set_bg) { Layer *s = layer_of(SELF); s->has_bg = color_get(c->r[2], s->bg) && s->bg[3] > 0; }
NM(lay_set_affine) { Layer *s = layer_of(SELF); float *f = &s->xf.a; for (int i = 0; i < 6; i++) f[i] = argf(c, 2 + i); s->has_xf = 1; }
NM(lay_add_sub) {
    uint32_t l = SELF, sub = c->r[2];
    if (!sub) return;
    Layer *s = layer_of(l), *t = layer_of(sub);
    if (t->super) objc_send(c, sub, S("removeFromSuperlayer"), 0);
    if (s->nsubs == s->cap) { s->cap = s->cap ? s->cap * 2 : 4; s->subs = realloc(s->subs, sizeof *s->subs * (size_t)s->cap); }
    obj_retain(sub); s->subs[s->nsubs++] = sub; t->super = l;
}
NM(lay_insert_sub) {   /* insertSublayer:atIndex: */
    uint32_t l = SELF, sub = c->r[2]; int at = (int)c->r[3];
    if (!sub) return;
    objc_send(c, l, S("addSublayer:"), 1, sub);
    Layer *s = layer_of(l);
    if (at < 0 || at >= s->nsubs) return;
    memmove(s->subs + at + 1, s->subs + at, sizeof *s->subs * (size_t)(s->nsubs - 1 - at));
    s->subs[at] = sub;
}
NM(lay_remove) {
    uint32_t l = SELF; Layer *t = layer_of(l);
    if (!t->super) return;
    Layer *s = layer_of(t->super);
    for (int i = 0; i < s->nsubs; i++) if (s->subs[i] == l) { memmove(s->subs + i, s->subs + i + 1, sizeof *s->subs * (size_t)(s->nsubs - 1 - i)); s->nsubs--; break; }
    t->super = 0;
    objc_send(c, l, S("release"), 0);
}
NM(lay_sublayers) { Layer *s = layer_of(SELF); c->r[0] = autorelease(ns_array(s->subs, (uint32_t)s->nsubs)); }
NM(lay_superlayer) { c->r[0] = layer_of(SELF)->super; }
NM(lay_delegate) { c->r[0] = layer_view(SELF); }
NM(lay_nop) { (void)c; }
NM(lay_dealloc) {
    uint32_t l = SELF; Layer *s = native_state(l);
    if (s) {
        if (s->contents) objc_send(c, s->contents, S("release"), 0);
        for (int i = 0; i < s->nsubs; i++) { layer_of(s->subs[i])->super = 0; objc_send(c, s->subs[i], S("release"), 0); }
        free(s->subs); free(s); set_native_state(l, NULL);
    }
    gfree(l);
}

/* ------------------------------------------------------------------ more of UIView */
NM(v_set_bg) { View *v = view_of(SELF); v->has_bg = color_get(c->r[2], v->bg) && v->bg[3] > 0; }
NM(v_bg) { View *v = view_of(SELF); c->r[0] = v->has_bg ? autorelease(color_new(v->bg[0], v->bg[1], v->bg[2], v->bg[3])) : 0; }
NM(v_set_tag) { view_of(SELF)->tag = (int)c->r[2]; }
NM(v_tag) { c->r[0] = (uint32_t)view_of(SELF)->tag; }
static uint32_t with_tag(uint32_t v, int tag, int depth) {
    if (!v || depth > 64) return 0;
    View *s = view_of(v);
    if (s->tag == tag) return v;
    if (s->subviews) { uint32_t n = LD32(s->subviews + 4), a = LD32(s->subviews + 8);
        for (uint32_t i = 0; i < n; i++) { uint32_t r = with_tag(LD32(a + 4 * i), tag, depth + 1); if (r) return r; } }
    return 0;
}
NM(v_with_tag) { c->r[0] = with_tag(SELF, (int)c->r[2], 0); }
NM(v_subviews) { View *v = view_of(SELF); c->r[0] = v->subviews ? v->subviews : autorelease(ns_array(NULL, 0)); }
NM(v_set_clips) { view_of(SELF)->clips = (int)(c->r[2] & 0xff); }
NM(v_set_interaction) { view_of(SELF)->no_touch = !(c->r[2] & 0xff); }
NM(v_interaction) { c->r[0] = !view_of(SELF)->no_touch; }
NM(v_is_hidden) { c->r[0] = (uint32_t)view_of(SELF)->hidden; }
NM(v_set_opaque) { view_of(SELF)->opaque = (int)(c->r[2] & 0xff); }
/* the window's root view counts as opaque: a game that fades out a see-through view it covers (Sonic Spinball
   fades the screen under a new one) would otherwise fade the root, and everything in it, away */
extern uint32_t ui_root_vc;
NM(v_is_opaque) {
    uint32_t self = SELF;
    if (ui_root_vc && self == objc_send(c, ui_root_vc, S("view"), 0)) { c->r[0] = 1; return; }
    c->r[0] = (uint32_t)view_of(self)->opaque;
}
NM(v_nothing) { (void)c; }
NM(v_set_needs_display) { view_of(SELF)->needs_display = 1; }
static void move_sub(CPU *c, uint32_t self, uint32_t sub, int to_front) {
    View *s = view_of(self);
    if (!s->subviews || !sub) return;
    uint32_t n = LD32(s->subviews + 4), a = LD32(s->subviews + 8);
    for (uint32_t i = 0; i < n; i++) if (LD32(a + 4 * i) == sub) {
        memmove(M + a + 4 * i, M + a + 4 * i + 4, 4 * (n - i - 1));
        if (to_front) ST32(a + 4 * (n - 1), sub);
        else { memmove(M + a + 4, M + a, 4 * (n - 1)); ST32(a, sub); }
        break;
    }
    (void)c;
}
NM(v_bring_front) { move_sub(c, SELF, c->r[2], 1); }
NM(v_send_back) { move_sub(c, SELF, c->r[2], 0); }
NM(v_insert_at) {   /* insertSubview:atIndex: */
    uint32_t self = SELF, sub = c->r[2]; uint32_t at = c->r[3];
    objc_send(c, self, S("addSubview:"), 1, sub);
    View *s = view_of(self);
    uint32_t n = LD32(s->subviews + 4), a = LD32(s->subviews + 8);
    if (at >= n - 1) return;
    memmove(M + a + 4 * at + 4, M + a + 4 * at, 4 * (n - 1 - at));
    ST32(a + 4 * at, sub);
}
NM(v_insert_below) {   /* insertSubview:belowSubview: */
    uint32_t self = SELF, sub = c->r[2], other = c->r[3];
    objc_send(c, self, S("addSubview:"), 1, sub);
    View *s = view_of(self);
    uint32_t n = LD32(s->subviews + 4), a = LD32(s->subviews + 8);
    for (uint32_t i = 0; i + 1 < n; i++) if (LD32(a + 4 * i) == other) {
        memmove(M + a + 4 * i + 4, M + a + 4 * i, 4 * (n - 1 - i)); ST32(a + 4 * i, sub); break;
    }
}
NM(v_insert_above) { objc_send(c, SELF, S("addSubview:"), 1, c->r[2]); }
/* +animateWithDuration:animations:(completion:) -- the changes at once, then the completion */
NM(v_animate) { uint32_t blk = LD32(c->r[13]); if (blk) call_guest4(c, LD32(blk + 12), blk, 0, 0, 0); }
NM(v_animate_done) {
    uint32_t blk = LD32(c->r[13]), done = LD32(c->r[13] + 4);
    if (blk) call_guest4(c, LD32(blk + 12), blk, 0, 0, 0);
    if (done) call_guest4(c, LD32(done + 12), done, 1, 0, 0);
}
/* the nib's view properties */
static uint32_t dec_obj(CPU *c, uint32_t d, const char *k) { return objc_send(c, d, S("decodeObjectForKey:"), 1, ns_string(k)); }
static int dec_has(CPU *c, uint32_t d, const char *k) { return (int)(objc_send(c, d, S("containsValueForKey:"), 1, ns_string(k)) & 0xff); }
static int dec_int(CPU *c, uint32_t d, const char *k) { return (int)objc_send(c, d, S("decodeIntForKey:"), 1, ns_string(k)); }
void ui_view_decode(CPU *c, uint32_t view, uint32_t d) {
    if (!d) return;
    View *v = view_of(view);
    uint32_t bg = dec_obj(c, d, "UIBackgroundColor");
    if (bg) v->has_bg = color_get(bg, v->bg) && v->bg[3] > 0;
    if (dec_has(c, d, "UITag")) v->tag = dec_int(c, d, "UITag");
    if (dec_has(c, d, "UIUserInteractionDisabled")) v->no_touch = dec_int(c, d, "UIUserInteractionDisabled") != 0;
    if (dec_has(c, d, "UIClipsToBounds")) v->clips = dec_int(c, d, "UIClipsToBounds") != 0;
    if (dec_has(c, d, "UIAlpha")) v->alpha = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIAlpha")));
    if (dec_has(c, d, "UIOpaque")) v->opaque = dec_int(c, d, "UIOpaque") != 0;
}

/* ------------------------------------------------------------------ UIImageView */
static void set_image(CPU *c, View *v, uint32_t img) {
    if (img == v->image) return;
    if (img) obj_retain(img);
    if (v->image) objc_send(c, v->image, S("release"), 0);
    v->image = img;
}
NM(iv_init_image) {
    uint32_t self = SELF, img = c->r[2];
    float w = 0, h = 0;
    uint32_t cg = cg_uiimage_cgimage(img); CGImg *m = cg_image(cg);
    if (m) { int iw, ih; float s = cg_uiimage_scale(img); cg_image_rgba(m, &iw, &ih); w = iw / s; h = ih / s; }
    self = objc_send(c, self, S("initWithFrame:"), 4, 0, 0, f2u(w), f2u(h));
    set_image(c, view_of(self), img);
    c->r[0] = self;
}
NM(iv_set_image) { set_image(c, view_of(SELF), c->r[2]); }
NM(iv_image) { c->r[0] = view_of(SELF)->image; }
NM(iv_decode) {   /* initWithCoder: the view, then its picture */
    uint32_t self = SELF, d = c->r[2];
    uint32_t sup = lookup_imp(cls_view, S("initWithCoder:"));
    c->r[0] = self; c->r[1] = S("initWithCoder:"); c->r[2] = d;
    call_guest(c, sup);
    set_image(c, view_of(self), dec_obj(c, d, "UIImage"));
    c->r[0] = self;
}
/* a picture in a nib: by resource name */
NM(imgph_decode) {
    uint32_t d = c->r[2], name = dec_obj(c, d, "UIResourceName");
    uint32_t img = name ? cg_uiimage_named(ns_cstr(name)) : 0;
    gfree(SELF);
    c->r[0] = img;
}

/* ------------------------------------------------------------------ UIControl, UIButton, UILabel */
#define NSTATE 5   /* normal, highlighted, disabled, selected, highlighted+selected */
typedef struct { uint32_t target, action, mask; } Action;
typedef struct {
    Action acts[16]; int nacts;
    int highlighted, selected, disabled;
    uint32_t image[NSTATE], bgimage[NSTATE], title[NSTATE];
    float title_color[4]; int has_title_color;
    uint32_t text; float text_color[4]; float font_size; int align;   /* UILabel */
    uint32_t label;   /* a button's titleLabel */
    int font_size_set;
} Ctl;
static Ctl *ctl_of(uint32_t v) { View *s = view_of(v); if (!s->ctl) { Ctl *t = calloc(1, sizeof *t); t->text_color[3] = 1; t->font_size = 17; s->ctl = t; } return s->ctl; }
static int state_slot(uint32_t st) { return st & 1 ? (st & 4 ? 4 : 1) : st & 2 ? 2 : st & 4 ? 3 : 0; }
NM(ct_add_target) {
    Ctl *t = ctl_of(SELF);
    if (t->nacts < 16) t->acts[t->nacts++] = (Action){c->r[2], c->r[3], LD32(c->r[13])};
}
NM(ct_remove_target) {
    Ctl *t = ctl_of(SELF);
    for (int i = 0; i < t->nacts; ) if ((!c->r[2] || t->acts[i].target == c->r[2]) && (!c->r[3] || t->acts[i].action == c->r[3])) t->acts[i] = t->acts[--t->nacts]; else i++;
}
static void send_actions(CPU *c, uint32_t ctl, uint32_t events) {
    Ctl *t = ctl_of(ctl);
    Action acts[16]; int n = t->nacts; memcpy(acts, t->acts, sizeof acts);
    for (int i = 0; i < n; i++) if (acts[i].mask & events) {
        uint32_t target = acts[i].target ? acts[i].target : ui_app;
        rt_log("[ui] %s sends %s to %s", class_name(object_class(ctl)), sel_name(acts[i].action), target ? class_name(object_class(target)) : "nil");
        if (target && responds(target, acts[i].action)) objc_send(c, target, acts[i].action, 2, ctl, 0);
    }
}
NM(ct_send) { send_actions(c, SELF, c->r[2]); }
NM(ct_set_enabled) { ctl_of(SELF)->disabled = !(c->r[2] & 0xff); }
NM(ct_enabled) { c->r[0] = !ctl_of(SELF)->disabled; }
NM(ct_set_selected) { ctl_of(SELF)->selected = (int)(c->r[2] & 0xff); }
NM(ct_selected) { c->r[0] = (uint32_t)ctl_of(SELF)->selected; }
NM(ct_set_highlighted) { ctl_of(SELF)->highlighted = (int)(c->r[2] & 0xff); }
NM(ct_highlighted) { c->r[0] = (uint32_t)ctl_of(SELF)->highlighted; }
NM(ct_state) { Ctl *t = ctl_of(SELF); c->r[0] = (uint32_t)(t->highlighted | t->disabled << 1 | t->selected << 2); }
static void keep(CPU *c, uint32_t *slot, uint32_t o) {
    if (o) obj_retain(o);
    if (*slot) objc_send(c, *slot, S("release"), 0);
    *slot = o;
}
NM(bt_with_type) { c->r[0] = autorelease(objc_send(c, objc_alloc(SELF), S("initWithFrame:"), 4, 0, 0, 0, 0)); }
NM(bt_set_image) { keep(c, &ctl_of(SELF)->image[state_slot(c->r[3])], c->r[2]); }
NM(bt_image) { c->r[0] = ctl_of(SELF)->image[state_slot(c->r[2])]; }
NM(bt_set_bg) { keep(c, &ctl_of(SELF)->bgimage[state_slot(c->r[3])], c->r[2]); }
NM(bt_bg) { c->r[0] = ctl_of(SELF)->bgimage[state_slot(c->r[2])]; }
NM(bt_set_title) { keep(c, &ctl_of(SELF)->title[state_slot(c->r[3])], c->r[2]); }
NM(bt_title) { c->r[0] = ctl_of(SELF)->title[state_slot(c->r[2])]; }
NM(bt_set_title_color) { Ctl *t = ctl_of(SELF); t->has_title_color = color_get(c->r[2], t->title_color); }
NM(bt_current_image) { Ctl *t = ctl_of(SELF); uint32_t i = t->image[t->highlighted ? 1 : 0]; c->r[0] = i ? i : t->image[0]; }
NM(bt_current_title) { Ctl *t = ctl_of(SELF); c->r[0] = t->title[0]; }
NM(bt_title_label) {
    uint32_t self = SELF; Ctl *t = ctl_of(self);
    if (!t->label) t->label = objc_send(c, objc_alloc(cls_label), S("initWithFrame:"), 4, 0, 0, 0, 0);
    c->r[0] = t->label;
}
/* UIButtonContent in a nib: {isa, image, background image, title} */
NM(bc_decode) {
    uint32_t o = SELF, d = c->r[2];
    uint32_t a = dec_obj(c, d, "UIImage"), b = dec_obj(c, d, "UIBackgroundImage"), t = dec_obj(c, d, "UITitle"), k = dec_obj(c, d, "UITitleColor");
    if (a) obj_retain(a); if (b) obj_retain(b); if (t) obj_retain(t); if (k) obj_retain(k);
    ST32(o + 4, a); ST32(o + 8, b); ST32(o + 12, t); ST32(o + 16, k);
    c->r[0] = o;
}
NM(bt_decode) {
    uint32_t self = SELF, d = c->r[2];
    uint32_t sup = lookup_imp(cls_view, S("initWithCoder:"));
    c->r[0] = self; c->r[1] = S("initWithCoder:"); c->r[2] = d;
    call_guest(c, sup);
    uint32_t dict = dec_obj(c, d, "UIButtonStatefulContent");
    Ctl *t = ctl_of(self);
    if (dict && LD32(dict + 8)) {
        uint32_t n = LD32(dict + 4), ka = LD32(LD32(dict + 8) + 8), va = LD32(LD32(dict + 12) + 8);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k = LD32(ka + 4 * i), v = LD32(va + 4 * i);
            if (!v || !is_kind_of(v, cls_content)) continue;
            int slot = state_slot(k ? LD32(k + 4) : 0);
            keep(c, &t->image[slot], LD32(v + 4)); keep(c, &t->bgimage[slot], LD32(v + 8)); keep(c, &t->title[slot], LD32(v + 12));
            if (slot == 0 && LD32(v + 16)) t->has_title_color = color_get(LD32(v + 16), t->title_color);
        }
    }
    uint32_t font = dec_obj(c, d, "UIFont");
    if (font && is_kind_of(font, cls_font)) { t->font_size = u2f(LD32(font + 4)); t->font_size_set = 1; }
    if (dec_has(c, d, "UIDisabled")) t->disabled = dec_int(c, d, "UIDisabled") != 0;
    if (dec_has(c, d, "UISelected")) t->selected = dec_int(c, d, "UISelected") != 0;
    c->r[0] = self;
}
NM(lb_set_text) { uint32_t self = SELF, t = c->r[2]; keep(c, &ctl_of(self)->text, t ? ns_string_new(ns_cstr(t)) : 0); if (t) objc_send(c, ctl_of(self)->text, S("release"), 0); }
NM(lb_text) { c->r[0] = ctl_of(SELF)->text; }
NM(lb_set_color) { Ctl *t = ctl_of(SELF); color_get(c->r[2], t->text_color); }
NM(lb_set_align) { ctl_of(SELF)->align = (int)c->r[2]; }
NM(lb_set_font) { Ctl *t = ctl_of(SELF); if (c->r[2] && is_kind_of(c->r[2], cls_font)) t->font_size = u2f(LD32(c->r[2] + 4)); }
NM(lb_font) { uint32_t f = objc_alloc(cls_font); ST32(f + 4, f2u(ctl_of(SELF)->font_size)); c->r[0] = autorelease(f); }
NM(lb_decode) {
    uint32_t self = SELF, d = c->r[2];
    uint32_t sup = lookup_imp(cls_view, S("initWithCoder:"));
    c->r[0] = self; c->r[1] = S("initWithCoder:"); c->r[2] = d;
    call_guest(c, sup);
    Ctl *t = ctl_of(self);
    uint32_t txt = dec_obj(c, d, "UIText"), col = dec_obj(c, d, "UITextColor"), font = dec_obj(c, d, "UIFont");
    if (txt) keep(c, &t->text, txt);
    color_get(col, t->text_color);
    if (font && is_kind_of(font, cls_font)) t->font_size = u2f(LD32(font + 4));
    if (dec_has(c, d, "UITextAlignment")) t->align = dec_int(c, d, "UITextAlignment");
    c->r[0] = self;
}
/* UIFont {isa, point size} */
static uint32_t font_new(float size) { uint32_t f = objc_alloc(cls_font); ST32(f + 4, f2u(size)); return f; }
NM(fn_system) { c->r[0] = autorelease(font_new(argf(c, 2))); }
NM(fn_named) { c->r[0] = autorelease(font_new(argf(c, 3))); }
NM(fn_size) { RETF(c, u2f(LD32(SELF + 4))); }
NM(fn_with_size) { c->r[0] = autorelease(font_new(argf(c, 2))); }
NM(fn_decode) { uint32_t o = SELF, d = c->r[2]; float s = 17;
    if (dec_has(c, d, "UIFontPointSize")) s = u2f(objc_send(c, d, S("decodeFloatForKey:"), 1, ns_string("UIFontPointSize")));
    ST32(o + 4, f2u(s)); c->r[0] = o; }
NM(fn_line_height) { RETF(c, u2f(LD32(SELF + 4)) * 1.2f); }

/* ------------------------------------------------------------------ text: a label's or a button's title, drawn
 * with the phone's own font (stb_truetype), at twice its point size for a sharp picture */
typedef struct Tex Tex;
static Tex *image_tex(CGImg *m);
static void quad(Xform m, float x, float y, float w, float h, Tex *t, float u0, float v0, float u1, float v1, const float col[4]);
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
static stbtt_fontinfo font; static int font_state;   /* 0 not tried, 1 loaded, -1 none */
static unsigned char *font_data;
static int font_load(void) {
    if (font_state) return font_state > 0;
    static const char *paths[] = {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/NotoSans-Regular.ttf", "/system/fonts/DroidSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"};
    font_state = -1;
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; i++) {
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        font_data = malloc((size_t)n);
        if (fread(font_data, 1, (size_t)n, f) == (size_t)n && stbtt_InitFont(&font, font_data, stbtt_GetFontOffsetForIndex(font_data, 0))) {
            font_state = 1; fclose(f); rt_log("[ui] text drawn with %s", paths[i]); break;
        }
        fclose(f); free(font_data); font_data = NULL;
    }
    if (font_state < 0) rt_log("[ui] no font for text");
    return font_state > 0;
}
static uint32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p; uint32_t c = *s++;
    if (c >= 0xf0 && s[0] && s[1] && s[2]) { c = (c & 7) << 18 | (s[0] & 63) << 12 | (s[1] & 63) << 6 | (s[2] & 63); s += 3; }
    else if (c >= 0xe0 && s[0] && s[1]) { c = (c & 15) << 12 | (s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (c >= 0xc0 && s[0]) { c = (c & 31) << 6 | (s[0] & 63); s += 1; }
    *p = (const char *)s; return c;
}
/* a picture of one line of text (premultiplied white, to be tinted), cached */
typedef struct { uint32_t key, img; int w, h; } TextPic;
static TextPic text_cache[256]; static int text_next;
static uint32_t text_picture(const char *str, float px, int *ow, int *oh) {
    uint32_t key = 2166136261u; for (const char *q = str; *q; q++) key = (key ^ (uint8_t)*q) * 16777619u;
    key = (key ^ (uint32_t)(px * 4)) * 16777619u;
    for (int i = 0; i < 256; i++) if (text_cache[i].img && text_cache[i].key == key) { *ow = text_cache[i].w; *oh = text_cache[i].h; return text_cache[i].img; }
    if (!font_load()) return 0;
    float sc = stbtt_ScaleForPixelHeight(&font, px);
    int asc, desc, gap; stbtt_GetFontVMetrics(&font, &asc, &desc, &gap);
    int base = (int)(asc * sc + 0.5f), h = (int)((asc - desc) * sc + 0.5f) + 2, w = 2;
    for (const char *q = str; *q; ) { int adv, lsb; stbtt_GetCodepointHMetrics(&font, (int)utf8_next(&q), &adv, &lsb); w += (int)(adv * sc + 1); }
    if (w > 4096) w = 4096;
    uint8_t *alpha = calloc((size_t)w * h, 1);
    float x = 1;
    for (const char *q = str; *q; ) {
        int cp = (int)utf8_next(&q), adv, lsb, x0, y0, x1, y1;
        stbtt_GetCodepointHMetrics(&font, cp, &adv, &lsb);
        stbtt_GetCodepointBitmapBox(&font, cp, sc, sc, &x0, &y0, &x1, &y1);
        int gx = (int)x + x0, gy = base + y0;
        if (gx >= 0 && gy >= 0 && gx + (x1 - x0) <= w && gy + (y1 - y0) <= h)
            stbtt_MakeCodepointBitmap(&font, alpha + (size_t)gy * w + gx, x1 - x0, y1 - y0, w, sc, sc, cp);
        x += adv * sc;
    }
    uint8_t *px4 = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) { px4[4 * i] = px4[4 * i + 1] = px4[4 * i + 2] = px4[4 * i + 3] = alpha[i]; }
    uint32_t img = cg_image_from_rgba(px4, w, h);
    free(alpha); free(px4);
    TextPic *e = &text_cache[text_next]; text_next = (text_next + 1) & 255;
    if (e->img) { extern int obj_release(uint32_t); obj_release(e->img); }   /* the oldest goes */
    *e = (TextPic){key, img, w, h};
    *ow = w; *oh = h;
    return img;
}
static void draw_text(Xform m, const char *str, float size, const float col[4], int align, float bw, float bh, float alpha) {
    if (!str || !*str || size <= 0) return;
    int w, h; uint32_t img = text_picture(str, size * 2, &w, &h);
    CGImg *g = cg_image(img); if (!g) return;
    Tex *t = image_tex(g);
    float tw = w / 2.f, th = h / 2.f;
    float x = align == 1 ? (bw - tw) / 2 : align == 2 ? bw - tw : 0, y = (bh - th) / 2;
    float k[4] = {col[0], col[1], col[2], col[3] * alpha};
    quad(m, x, y, tw, th, t, 0, 0, 1, 1, k);
}

/* ------------------------------------------------------------------ a view's own drawing (drawRect:) */
IMP(_CGBitmapContextCreate);
IMP(_CGBitmapContextCreateImage);
IMP(_UIGraphicsPushContext); IMP(_UIGraphicsPopContext);
IMP(_CGContextTranslateCTM); IMP(_CGContextScaleCTM);
static void redraw(CPU *c, uint32_t view, View *v) {
    int w = (int)ceilf(v->bounds.w), h = (int)ceilf(v->bounds.h);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    uint32_t saved[16]; memcpy(saved, c->r, sizeof saved);
    c->r[0] = 0; c->r[1] = (uint32_t)w; c->r[2] = (uint32_t)h; c->r[3] = 8;
    uint32_t sp = c->r[13]; c->r[13] -= 16; ST32(c->r[13], (uint32_t)w * 4); ST32(c->r[13] + 4, 0); ST32(c->r[13] + 8, 1 | 2 << 12);
    IMP__CGBitmapContextCreate(c);
    uint32_t ctx = c->r[0];
    c->r[13] = sp;
    if (!ctx) { memcpy(c->r, saved, sizeof saved); return; }
    /* UIKit's coordinates: the origin top left */
    c->r[0] = ctx; c->r[1] = f2u(0); c->r[2] = f2u((float)h); IMP__CGContextTranslateCTM(c);
    c->r[0] = ctx; c->r[1] = f2u(1); c->r[2] = f2u(-1); IMP__CGContextScaleCTM(c);
    c->r[0] = ctx; IMP__UIGraphicsPushContext(c);
    objc_send(c, view, S("drawRect:"), 4, f2u(0), f2u(0), f2u(v->bounds.w), f2u(v->bounds.h));
    IMP__UIGraphicsPopContext(c);
    c->r[0] = ctx; IMP__CGBitmapContextCreateImage(c);
    uint32_t img = c->r[0];
    objc_send(c, ctx, S("release"), 0);
    if (v->backing) objc_send(c, v->backing, S("release"), 0);
    v->backing = img;
    memcpy(c->r, saved, sizeof saved);
}

/* ------------------------------------------------------------------ the compositor (OpenGL ES 1) */
typedef unsigned GLuint; typedef int GLint; typedef unsigned GLenum; typedef float GLfloat; typedef int GLsizei;
#define GL_TEXTURE_2D 0x0DE1
#define GL_BLEND 0x0BE2
#define GL_ONE 1
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_FLOAT 0x1406
#define GL_UNSIGNED_BYTE 0x1401
#define GL_RGBA 0x1908
#define GL_TRIANGLE_STRIP 5
#define GL_VERTEX_ARRAY 0x8074
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_COLOR_ARRAY 0x8076
#define GL_PROJECTION 0x1701
#define GL_MODELVIEW 0x1700
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR 0x2601
#define GL_NEAREST 0x2600
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_SCISSOR_TEST 0x0C11
#define GL_DEPTH_TEST 0x0B71
#define GL_CULL_FACE 0x0B44
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_MODULATE 0x2100
static struct {
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei); void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat); void (*Clear)(GLenum);
    void (*Enable)(GLenum); void (*Disable)(GLenum); void (*BlendFunc)(GLenum, GLenum);
    void (*EnableClientState)(GLenum); void (*DisableClientState)(GLenum);
    void (*VertexPointer)(GLint, GLenum, GLsizei, const void *); void (*TexCoordPointer)(GLint, GLenum, GLsizei, const void *);
    void (*Color4f)(GLfloat, GLfloat, GLfloat, GLfloat); void (*MatrixMode)(GLenum); void (*LoadIdentity)(void); void (*LoadMatrixf)(const GLfloat *);
    void (*BindTexture)(GLenum, GLuint); void (*GenTextures)(GLsizei, GLuint *); void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (*TexParameteri)(GLenum, GLenum, GLint); void (*TexEnvi)(GLenum, GLenum, GLint);
    void (*DrawArrays)(GLenum, GLint, GLsizei); void (*Scissor)(GLint, GLint, GLsizei, GLsizei);
} gl;
static int gl_ready;
static void gl_load(void) {
#define L(n) gl.n = platform_gl_proc("gl" #n)
    L(Viewport); L(ClearColor); L(Clear); L(Enable); L(Disable); L(BlendFunc); L(EnableClientState); L(DisableClientState);
    L(VertexPointer); L(TexCoordPointer); L(Color4f); L(MatrixMode); L(LoadIdentity); L(LoadMatrixf); L(BindTexture);
    L(GenTextures); L(DeleteTextures); L(TexImage2D); L(TexSubImage2D); L(TexParameteri); L(TexEnvi); L(DrawArrays); L(Scissor);
#undef L
    gl_ready = gl.Viewport && gl.DrawArrays && gl.VertexPointer && gl.LoadMatrixf;
    if (!gl_ready) rt_log("[ui] no OpenGL ES 1 to draw the views with");
}
/* textures are made with power-of-two sizes; uv is the part the picture fills */
struct Tex { GLuint tex; int w, h, tw, th; unsigned serial; };
static HMap tex_info;   /* texture name -> Tex* */
void cg_forget_texture(unsigned tex) {
    uint64_t v;
    if (hmap_get(&tex_info, tex, &v)) { free((void *)(uintptr_t)v); hmap_del(&tex_info, tex); }
    if (gl_ready) { GLuint t = tex; gl.DeleteTextures(1, &t); }
}
static int pot(int v) { int p = 1; while (p < v) p <<= 1; return p; }
static Tex *image_tex(CGImg *m) {
    unsigned *slot = cg_image_tex(m);
    uint64_t v; Tex *t = NULL;
    if (*slot && hmap_get(&tex_info, *slot, &v)) t = (Tex *)(uintptr_t)v;
    int w, h; const uint8_t *px = NULL;
    if (!t || cg_image_live(m)) px = cg_image_rgba(m, &w, &h);
    if (!t) {
        t = calloc(1, sizeof *t);
        gl.GenTextures(1, &t->tex); *slot = t->tex;
        hmap_put(&tex_info, t->tex, (uint64_t)(uintptr_t)t);
        t->w = w; t->h = h; t->tw = pot(w); t->th = pot(h);
        gl.BindTexture(GL_TEXTURE_2D, t->tex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->tw, t->th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    } else gl.BindTexture(GL_TEXTURE_2D, t->tex);
    if (px) gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    return t;
}
/* 2D transforms: x' = a x + c y + tx, y' = b x + d y + ty */
static Xform xmul(Xform p, Xform q) {   /* p then applied after q: p x q */
    return (Xform){p.a * q.a + p.c * q.b, p.b * q.a + p.d * q.b, p.a * q.c + p.c * q.d, p.b * q.c + p.d * q.d,
                   p.a * q.tx + p.c * q.ty + p.tx, p.b * q.tx + p.d * q.ty + p.ty};
}
static Xform xtrans(float x, float y) { return (Xform){1, 0, 0, 1, x, y}; }
static void quad(Xform m, float x, float y, float w, float h, Tex *t, float u0, float v0, float u1, float v1, const float col[4]) {
    float p[8], uv[8], xs[4] = {x, x + w, x, x + w}, ys[4] = {y, y, y + h, y + h};
    for (int i = 0; i < 4; i++) { p[2 * i] = m.a * xs[i] + m.c * ys[i] + m.tx; p[2 * i + 1] = m.b * xs[i] + m.d * ys[i] + m.ty; }
    if (t) {
        float su = (float)t->w / t->tw, sv = (float)t->h / t->th;
        float us[4] = {u0, u1, u0, u1}, vs[4] = {v0, v0, v1, v1};
        for (int i = 0; i < 4; i++) { uv[2 * i] = us[i] * su; uv[2 * i + 1] = vs[i] * sv; }
        gl.Enable(GL_TEXTURE_2D); gl.BindTexture(GL_TEXTURE_2D, t->tex);
        gl.EnableClientState(GL_TEXTURE_COORD_ARRAY); gl.TexCoordPointer(2, GL_FLOAT, 0, uv);
    } else { gl.Disable(GL_TEXTURE_2D); gl.DisableClientState(GL_TEXTURE_COORD_ARRAY); }
    /* premultiplied: the colour is scaled by its alpha */
    gl.Color4f(col[0] * col[3], col[1] * col[3], col[2] * col[3], col[3]);
    gl.VertexPointer(2, GL_FLOAT, 0, p);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
/* a picture in a w x h box, as a layer's gravity says */
static void draw_picture_part(Xform m, uint32_t cgimage, float w, float h, int gravity, float alpha, float img_scale, const float *cr) {
    CGImg *img = cg_image(cgimage);
    if (!img || w <= 0 || h <= 0) return;
    Tex *t = image_tex(img);
    float u0 = cr ? cr[0] : 0, v0 = cr ? cr[1] : 0, u1 = cr ? cr[0] + cr[2] : 1, v1 = cr ? cr[1] + cr[3] : 1;
    float iw = t->w * (u1 - u0) / img_scale, ih = t->h * (v1 - v0) / img_scale, x = 0, y = 0, dw = w, dh = h;
    if (gravity == G_ASPECT || gravity == G_FILL) {
        float s = gravity == G_ASPECT ? fminf(w / iw, h / ih) : fmaxf(w / iw, h / ih);
        dw = iw * s; dh = ih * s; x = (w - dw) / 2; y = (h - dh) / 2;
    } else if (gravity == G_CENTER) { dw = iw; dh = ih; x = (w - dw) / 2; y = (h - dh) / 2; }
    float col[4] = {1, 1, 1, alpha};
    quad(m, x, y, dw, dh, t, u0, v0, u1, v1, col);
}
static void draw_picture(Xform m, uint32_t cgimage, float w, float h, int gravity, float alpha, float img_scale) {
    draw_picture_part(m, cgimage, w, h, gravity, alpha, img_scale, NULL);
}
static void draw_layer_tree(uint32_t l, Xform m, float alpha, int depth) {
    Layer *s = layer_of(l);
    if (depth > 32) return;
    Rect f = layer_frame(l);
    if (s->has_bg) { float col[4] = {s->bg[0], s->bg[1], s->bg[2], s->bg[3] * alpha}; quad(m, 0, 0, f.w, f.h, NULL, 0, 0, 0, 0, col); }
    if (s->contents) draw_picture_part(m, s->contents, f.w, f.h, s->gravity, alpha, 1, s->has_cr ? s->cr : NULL);
    for (int i = 0; i < s->nsubs; i++) {
        Layer *t = layer_of(s->subs[i]);
        if (t->hidden || t->opacity <= 0.003f) continue;
        Rect r = t->frame;
        Xform sm = xmul(m, xtrans(r.x, r.y));
        if (t->has_xf) sm = xmul(xmul(xmul(m, xtrans(r.x + r.w / 2, r.y + r.h / 2)), t->xf), xtrans(-r.w / 2, -r.h / 2));
        draw_layer_tree(s->subs[i], sm, alpha * t->opacity, depth + 1);
    }
}
/* a view's transform to the window: its center, its transform, then its bounds' origin */
static Xform view_xform(Xform parent, View *v) {
    Xform m = xmul(parent, xtrans(v->frame.x + v->frame.w / 2, v->frame.y + v->frame.h / 2));
    m = xmul(m, v->xf);
    return xmul(m, xtrans(-v->bounds.w / 2 - v->bounds.x, -v->bounds.h / 2 - v->bounds.y));
}
static void draw_view(CPU *c, uint32_t view, Xform parent, float alpha, int depth) {
    View *v = view_of(view);
    if (!v || v->hidden || depth > 64) return;
    alpha *= v->alpha;
    if (alpha <= 0.003f) return;
    Xform m = view_xform(parent, v);
    float w = v->bounds.w, h = v->bounds.h;
    if (v->has_bg) { float col[4] = {v->bg[0], v->bg[1], v->bg[2], v->bg[3] * alpha}; quad(m, v->bounds.x, v->bounds.y, w, h, NULL, 0, 0, 0, 0, col); }
    Xform lm = xmul(m, xtrans(v->bounds.x, v->bounds.y));
    if (v->needs_display || (!v->backing && lookup_imp(object_class(view), S("drawRect:")) && lookup_imp(object_class(view), S("drawRect:")) < NATIVE_BASE)) {
        v->needs_display = 0;
        redraw(c, view, v);
    }
    if (v->backing) draw_picture(lm, v->backing, w, h, G_RESIZE, alpha, 1);
    if (v->image) draw_picture(lm, cg_uiimage_cgimage(v->image), w, h, G_RESIZE, alpha, cg_uiimage_scale(v->image));
    if (v->ctl && is_kind_of(view, cls_button)) {
        Ctl *t = v->ctl;
        int s = t->highlighted ? 1 : t->disabled ? 2 : t->selected ? 3 : 0;
        uint32_t bg = t->bgimage[s] ? t->bgimage[s] : t->bgimage[0], im = t->image[s] ? t->image[s] : t->image[0];
        if (bg) draw_picture(lm, cg_uiimage_cgimage(bg), w, h, G_RESIZE, alpha, cg_uiimage_scale(bg));
        if (im) draw_picture(lm, cg_uiimage_cgimage(im), w, h, G_CENTER, alpha, cg_uiimage_scale(im));
        uint32_t title = t->title[s] ? t->title[s] : t->title[0];
        if (title) {
            float white[4] = {1, 1, 1, 1};
            float size = t->label ? ((Ctl *)view_of(t->label)->ctl ? ((Ctl *)view_of(t->label)->ctl)->font_size : 15) : t->font_size_set ? t->font_size : 15;
            draw_text(lm, ns_cstr(title), size, t->has_title_color ? t->title_color : white, 1, w, h, alpha);
        }
    } else if (v->ctl && is_kind_of(view, cls_label)) {
        Ctl *t = v->ctl;
        if (t->text) draw_text(lm, ns_cstr(t->text), t->font_size, t->text_color, t->align, w, h, alpha);
    }
    if (v->layer) draw_layer_tree(v->layer, lm, alpha, 0);
    if (v->subviews) {
        uint32_t n = LD32(v->subviews + 4), a = LD32(v->subviews + 8);
        for (uint32_t i = 0; i < n; i++) draw_view(c, LD32(a + 4 * i), m, alpha, depth + 1);
    }
}
static void dump_tree(uint32_t view, int depth) {
    View *v = view_of(view);
    if (!v || depth > 20) return;
    Layer *l = v->layer ? layer_of(v->layer) : NULL;
    rt_log("[ui-tree] %*s%s frame %.0f,%.0f %.0fx%.0f%s alpha %.2f%s%s%s layer-subs %d", depth * 2, "", class_name(object_class(view)),
           v->frame.x, v->frame.y, v->frame.w, v->frame.h, v->hidden ? " HIDDEN" : "", v->alpha, v->has_bg ? " bg" : "",
           v->image ? " image" : "", l && l->contents ? " contents" : "", l ? l->nsubs : 0);
    if (l) for (int i = 0; i < l->nsubs; i++) { Layer *t = layer_of(l->subs[i]);
        rt_log("[ui-tree] %*s  sublayer %.0f,%.0f %.0fx%.0f%s%s opacity %.2f", depth * 2, "", t->frame.x, t->frame.y, t->frame.w, t->frame.h, t->hidden ? " HIDDEN" : "", t->contents ? " contents" : "", t->opacity); }
    if (v->subviews) { uint32_t n = LD32(v->subviews + 4), a = LD32(v->subviews + 8); for (uint32_t i = 0; i < n; i++) dump_tree(LD32(a + 4 * i), depth + 1); }
}
static double last_draw;
double now_seconds(void);
extern int frames_presented;
int gl_present(void);
void gl_present_box(int *t, int *x, int *y, int *w, int *h, int *lw, int *lh);
int ui_composite(CPU *c) {
    if (ui_uses_gl || !ui_key_window) return 0;
    double t = now_seconds();
    if (t - last_draw < 1.0 / 60) return 1;
    last_draw = t;
    if (!gl_ready) { static int tried; if (tried) return 0; tried = 1; gl_load(); if (!gl_ready) return 0; }
    ui_views_drawn = 1;
    { static int dumps; static double next_dump; if (getenv("PPN_UI_DUMP") && dumps < 12 && t > next_dump) { dumps++; next_dump = t + 5; dump_tree(ui_key_window, 0); } }
    /* the screen is the window's, or a landscape root view's (turned for a landscape game): the picture
       and touches use that size */
    float W = (float)ui_width, H = (float)ui_height;
    { View *root = view_of(ui_key_window); if (root && root->subviews && LD32(root->subviews + 4)) {
        View *r = view_of(LD32(LD32(root->subviews + 8))); if (r && r->frame.w > W) { W = r->frame.w; H = r->frame.h; } } }
    extern void gl_logical(int *w, int *h), gl_set_logical(int w, int h);
    { int cw, ch; gl_logical(&cw, &ch); if (cw != (int)W || ch != (int)H) gl_set_logical((int)W, (int)H); }
    int turn, x, y, w, h, lw, lh;
    gl_present_box(&turn, &x, &y, &w, &h, &lw, &lh);
    { static int told; if (!told++) rt_log("[ui] drawing the views: turn %d, box %d,%d %dx%d, logical %dx%d", turn, x, y, w, h, lw, lh); }
    gl.Viewport(x, y, w, h);
    gl.Disable(GL_SCISSOR_TEST); gl.Disable(GL_DEPTH_TEST); gl.Disable(GL_CULL_FACE);
    gl.ClearColor(0, 0, 0, 1); gl.Clear(GL_COLOR_BUFFER_BIT);
    gl.MatrixMode(GL_PROJECTION);
    /* window points (y down) to the screen; a portrait window shown sideways is turned */
    float proj[16] = {0};
    if (turn == 0) { proj[0] = 2 / W; proj[5] = -2 / H; proj[12] = -1; proj[13] = 1; }
    else if (turn > 0) { proj[1] = -2 / W; proj[4] = -2 / H; proj[12] = 1; proj[13] = 1; }
    else { proj[1] = 2 / W; proj[4] = 2 / H; proj[12] = -1; proj[13] = -1; }
    proj[10] = 1; proj[15] = 1;
    gl.LoadMatrixf(proj);
    gl.MatrixMode(GL_MODELVIEW); gl.LoadIdentity();
    gl.Enable(GL_BLEND); gl.BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (gl.TexEnvi) gl.TexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    gl.EnableClientState(GL_VERTEX_ARRAY);
    draw_view(c, ui_key_window, (Xform){1, 0, 0, 1, 0, 0}, 1, 0);
    gl.DisableClientState(GL_TEXTURE_COORD_ARRAY);
    gl_present();
    (void)lw; (void)lh;
    return 1;
}

/* ------------------------------------------------------------------ touches: which view, and buttons */
static int view_hit(CPU *c, uint32_t view, Xform parent, float x, float y, uint32_t *out, int depth) {
    View *v = view_of(view);
    if (!v || v->hidden || v->alpha <= 0.01f || v->no_touch || depth > 64) return 0;
    Xform m = view_xform(parent, v);
    if (v->subviews) {
        uint32_t n = LD32(v->subviews + 4), a = LD32(v->subviews + 8);
        for (uint32_t i = n; i-- > 0; ) if (view_hit(c, LD32(a + 4 * i), m, x, y, out, depth + 1)) return 1;
    }
    float det = m.a * m.d - m.b * m.c;
    if (fabsf(det) < 1e-9f) return 0;
    float dx = x - m.tx, dy = y - m.ty, lx = (m.d * dx - m.c * dy) / det, ly = (-m.b * dx + m.a * dy) / det;
    if (lx < v->bounds.x || ly < v->bounds.y || lx >= v->bounds.x + v->bounds.w || ly >= v->bounds.y + v->bounds.h) return 0;
    *out = view;
    return 1;
}
uint32_t ui_hit(CPU *c, float x, float y) {   /* the deepest view under the finger (what UITouch.view says) */
    uint32_t v = 0;
    if (ui_key_window) view_hit(c, ui_key_window, (Xform){1, 0, 0, 1, 0, 0}, x, y, &v, 0);
    return v;
}
/* the responder chain, as UIKit walks it: a control handles its own; otherwise the first of the view, its view
   controller, then its superview (and so on) that has touchesBegan: of the game's own gets the touch
   (Sonic Spinball's on-screen pad is read by the GenesisConfig controller that owns the pad's view) */
uint32_t ui_responder(CPU *c, uint32_t view) {
    (void)c;
    for (uint32_t u = view; u; u = view_of(u)->superview) {
        if (is_kind_of(u, cls_control)) return u;
        uint32_t imp = lookup_imp(object_class(u), S("touchesBegan:withEvent:"));
        if (imp && imp < NATIVE_BASE) return u;
        uint32_t vc = view_of(u)->vc;
        if (vc) { imp = lookup_imp(object_class(vc), S("touchesBegan:withEvent:")); if (imp && imp < NATIVE_BASE) return vc; }
    }
    return 0;
}
int ui_button_touch(CPU *c, uint32_t view, int action, float x, float y) {
    if (!view || !is_kind_of(view, cls_control)) return 0;
    Ctl *t = ctl_of(view);
    float ox, oy; view_origin(view, &ox, &oy);
    View *v = view_of(view);
    int inside = x >= ox - 30 && y >= oy - 30 && x < ox + v->bounds.w + 30 && y < oy + v->bounds.h + 30;
    if (t->disabled) return 1;
    if (action == 0) { t->highlighted = 1; send_actions(c, view, 1 << 0); }           /* TouchDown */
    else if (action == 1) t->highlighted = inside;
    else { t->highlighted = 0; send_actions(c, view, inside ? 1 << 6 : 1 << 7); }   /* TouchUpInside / Outside */
    return 1;
}

/* ------------------------------------------------------------------ Core Animation's functions */
double now_seconds(void);
IMP(_CACurrentMediaTime) { RETD(c, now_seconds()); }
/* CATransform3D: 16 floats, passed in r1-r3 and the stack (r0 is where the result goes) */
static void t3d_args(CPU *c, int first, float *m) { for (int i = 0; i < 16; i++) m[i] = u2f(ARG(c, first + i)); }
static void t3d_mul(const float *a, const float *b, float *r) {   /* a then b, row vectors: a x b */
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += a[4 * i + k] * b[4 * k + j]; r[4 * i + j] = s; }
}
IMP(_CATransform3DConcat) { float a[16], b[16], r[16]; t3d_args(c, 1, a); t3d_args(c, 17, b); t3d_mul(a, b, r); put_floats(c->r[0], r, 16); }
IMP(_CATransform3DMakeRotation) {   /* (angle, x, y, z) */
    float a = argf(c, 1), x = argf(c, 2), y = argf(c, 3), z = argf(c, 4), l = sqrtf(x * x + y * y + z * z);
    float r[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (l > 0) {
        x /= l; y /= l; z /= l; float s = sinf(a), co = cosf(a), t = 1 - co;
        float m[16] = {t * x * x + co, t * x * y + z * s, t * x * z - y * s, 0, t * x * y - z * s, t * y * y + co, t * y * z + x * s, 0,
                       t * x * z + y * s, t * y * z - x * s, t * z * z + co, 0, 0, 0, 0, 1};
        memcpy(r, m, sizeof r);
    }
    put_floats(c->r[0], r, 16);
}
IMP(_CATransform3DMakeScale) { float r[16] = {argf(c, 1), 0, 0, 0, 0, argf(c, 2), 0, 0, 0, 0, argf(c, 3), 0, 0, 0, 0, 1}; put_floats(c->r[0], r, 16); }
IMP(_CATransform3DMakeTranslation) { float r[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, argf(c, 1), argf(c, 2), argf(c, 3), 1}; put_floats(c->r[0], r, 16); }
IMP(_CGRectContainsPoint) {   /* (rect, point) */
    float x = argf(c, 0), y = argf(c, 1), w = argf(c, 2), h = argf(c, 3), px = argf(c, 4), py = argf(c, 5);
    if (w < 0) { x += w; w = -w; } if (h < 0) { y += h; h = -h; }
    RET(c, px >= x && px < x + w && py >= y && py < y + h);
}
/* a layer's transform: a 3D one is kept as its 2D part */
NM(lay_set_transform) {
    Layer *s = layer_of(SELF); float m[16]; t3d_args(c, 2, m);
    s->xf = (Xform){m[0], m[1], m[4], m[5], m[12], m[13]}; s->has_xf = 1;
}

/* ------------------------------------------------------------------ CATransaction: nothing animates */
NM(ca_nothing) { (void)c; }
NM(ca_no) { c->r[0] = 0; }

static NClass *K;
#define DEF(sel, fn) native_method(K, sel, fn)
/* MPMoviePlayerController {isa, url}: intro and cut-scene movies aren't played yet; play() reports the movie finished
 * at once (MPMoviePlayerPlaybackDidFinishNotification), so games that wait for the end carry on */
NM(mp_init_url) { uint32_t self = SELF; ST32(self + 4, c->r[2]); obj_retain(c->r[2]); }
NM(mp_finished) {
    uint32_t self = SELF;
    uint32_t nc = objc_send(c, objc_class("NSNotificationCenter"), S("defaultCenter"), 0);
    objc_send(c, nc, S("postNotificationName:object:"), 2, ns_string("MPMoviePlayerPlaybackDidFinishNotification"), self);
}
NM(mp_play) {   /* the end is reported from the run loop a moment later, after the game has noted that it's playing */
    uint32_t self = SELF;
    rt_log("[media] movie skipped (playing movies isn't supported yet)");
    double iv = 0.1; uint32_t w[2]; memcpy(w, &iv, 8);
    objc_send(c, objc_class("NSTimer"), S("scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"), 6,
              w[0], w[1], self, S("kilnMovieFinished"), 0, 0);
    c->r[0] = self;
}
NM(mp_nothing) { c->r[0] = 0; }

void uiviews_setup(void) {
    cls_view = objc_class("UIView");
    K = native_class("UIColor", "NSObject", 20); cls_color = native_class_addr(K);
    DEF("+colorWithRed:green:blue:alpha:", col_rgba); DEF("+colorWithWhite:alpha:", col_white); DEF("+clearColor", col_clear);
    DEF("+blackColor", col_black); DEF("+whiteColor", col_white1); DEF("+grayColor", col_gray); DEF("+darkGrayColor", col_dark_gray);
    DEF("+lightGrayColor", col_light_gray); DEF("+redColor", col_red); DEF("+greenColor", col_green); DEF("+blueColor", col_blue);
    DEF("+yellowColor", col_yellow); DEF("+colorWithPatternImage:", col_pattern); DEF("+groupTableViewBackgroundColor", col_light_gray);
    DEF("initWithRed:green:blue:alpha:", col_init_rgba); DEF("CGColor", col_self); DEF("colorWithAlphaComponent:", col_alpha);
    DEF("set", col_set); DEF("setFill", col_set); DEF("setStroke", col_set); DEF("initWithCoder:", col_decode);

    K = native_class("CALayer", "NSObject", 16); cls_layer = native_class_addr(K);
    DEF("+layer", lay_layer); DEF("init", lay_init); DEF("setFrame:", lay_set_frame); DEF("frame", lay_frame); DEF("bounds", lay_bounds);
    DEF("setBounds:", lay_set_bounds); DEF("position", lay_position); DEF("setPosition:", lay_set_position);
    DEF("setContents:", lay_set_contents); DEF("contents", lay_contents); DEF("setHidden:", lay_set_hidden); DEF("isHidden", lay_hidden);
    DEF("setOpacity:", lay_set_opacity); DEF("opacity", lay_opacity); DEF("setContentsGravity:", lay_set_gravity);
    DEF("setBackgroundColor:", lay_set_bg); DEF("setAffineTransform:", lay_set_affine); DEF("addSublayer:", lay_add_sub);
    DEF("insertSublayer:atIndex:", lay_insert_sub); DEF("removeFromSuperlayer", lay_remove); DEF("sublayers", lay_sublayers);
    DEF("superlayer", lay_superlayer); DEF("delegate", lay_delegate); DEF("dealloc", lay_dealloc);
    DEF("setContentsRect:", lay_set_contents_rect); DEF("setTransform:", lay_set_transform);
    static const char *nops[] = {"setMinificationFilter:", "setMagnificationFilter:", "setEdgeAntialiasingMask:", "setNeedsDisplay",
        "setNeedsDisplayInRect:", "setMasksToBounds:", "setCornerRadius:", "setBorderWidth:", "setBorderColor:", "setDelegate:",
        "setContentsScale:", "setZPosition:", "setShouldRasterize:", "setRasterizationScale:", "setAnchorPoint:",
        "setShadowOpacity:", "setShadowColor:", "setShadowOffset:", "setShadowRadius:", "removeAllAnimations", "addAnimation:forKey:",
        "removeAnimationForKey:", "setName:", "setDoubleSided:", "layoutIfNeeded", "setNeedsLayout", "setActions:"};
    for (unsigned i = 0; i < sizeof nops / sizeof *nops; i++) DEF(nops[i], lay_nop);

    K = native_class("UIView", "UIResponder", 8);
    DEF("setBackgroundColor:", v_set_bg); DEF("backgroundColor", v_bg); DEF("setTag:", v_set_tag); DEF("tag", v_tag);
    DEF("viewWithTag:", v_with_tag); DEF("subviews", v_subviews); DEF("setClipsToBounds:", v_set_clips);
    DEF("setUserInteractionEnabled:", v_set_interaction); DEF("isUserInteractionEnabled", v_interaction); DEF("isHidden", v_is_hidden);
    DEF("setOpaque:", v_set_opaque); DEF("isOpaque", v_is_opaque); DEF("setNeedsDisplay", v_set_needs_display);
    DEF("setNeedsDisplayInRect:", v_set_needs_display); DEF("bringSubviewToFront:", v_bring_front); DEF("sendSubviewToBack:", v_send_back);
    DEF("insertSubview:atIndex:", v_insert_at); DEF("insertSubview:belowSubview:", v_insert_below); DEF("insertSubview:aboveSubview:", v_insert_above);
    DEF("+animateWithDuration:animations:", v_animate); DEF("+animateWithDuration:animations:completion:", v_animate_done);
    DEF("+animateWithDuration:delay:options:animations:completion:", v_animate_done);
    static const char *vnops[] = {"setClearsContextBeforeDrawing:", "setExclusiveTouch:", "setContentMode:", "setAutoresizingMask:",
        "setAutoresizesSubviews:", "sizeToFit", "+setAnimationsEnabled:", "+setAnimationCurve:", "+setAnimationDidStopSelector:",
        "+setAnimationDelay:", "+setAnimationRepeatCount:", "+setAnimationBeginsFromCurrentState:", "+setAnimationTransition:forView:cache:",
        "layoutIfNeeded", "setContentStretch:", "endEditing:"};
    for (unsigned i = 0; i < sizeof vnops / sizeof *vnops; i++) DEF(vnops[i], v_nothing);

    K = native_class("UIImageView", "UIView", 8); cls_imageview = native_class_addr(K);
    DEF("initWithImage:", iv_init_image); DEF("setImage:", iv_set_image); DEF("image", iv_image); DEF("initWithCoder:", iv_decode);
    DEF("setHighlightedImage:", v_nothing); DEF("setAnimationImages:", v_nothing); DEF("startAnimating", v_nothing); DEF("stopAnimating", v_nothing);
    K = native_class("UIImageNibPlaceholder", "NSObject", 8); DEF("initWithCoder:", imgph_decode);

    K = native_class("UIControl", "UIView", 8); cls_control = native_class_addr(K);
    DEF("addTarget:action:forControlEvents:", ct_add_target); DEF("removeTarget:action:forControlEvents:", ct_remove_target);
    DEF("sendActionsForControlEvents:", ct_send); DEF("setEnabled:", ct_set_enabled); DEF("isEnabled", ct_enabled);
    DEF("setSelected:", ct_set_selected); DEF("isSelected", ct_selected); DEF("setHighlighted:", ct_set_highlighted);
    DEF("isHighlighted", ct_highlighted); DEF("state", ct_state);
    DEF("setContentHorizontalAlignment:", v_nothing); DEF("setContentVerticalAlignment:", v_nothing);
    K = native_class("UIButton", "UIControl", 8); cls_button = native_class_addr(K);
    DEF("+buttonWithType:", bt_with_type); DEF("setImage:forState:", bt_set_image); DEF("imageForState:", bt_image);
    DEF("setBackgroundImage:forState:", bt_set_bg); DEF("backgroundImageForState:", bt_bg); DEF("setTitle:forState:", bt_set_title);
    DEF("titleForState:", bt_title); DEF("setTitleColor:forState:", bt_set_title_color); DEF("currentImage", bt_current_image);
    DEF("currentTitle", bt_current_title); DEF("titleLabel", bt_title_label); DEF("initWithCoder:", bt_decode);
    DEF("setTitleShadowColor:forState:", v_nothing); DEF("setAdjustsImageWhenHighlighted:", v_nothing); DEF("setShowsTouchWhenHighlighted:", v_nothing);
    DEF("setTitleEdgeInsets:", v_nothing); DEF("setImageEdgeInsets:", v_nothing); DEF("setContentEdgeInsets:", v_nothing);
    K = native_class("UIButtonContent", "NSObject", 20); cls_content = native_class_addr(K); DEF("initWithCoder:", bc_decode);
    K = native_class("UILabel", "UIView", 8); cls_label = native_class_addr(K);
    DEF("setText:", lb_set_text); DEF("text", lb_text); DEF("setTextColor:", lb_set_color); DEF("setTextAlignment:", lb_set_align);
    DEF("setFont:", lb_set_font); DEF("font", lb_font); DEF("initWithCoder:", lb_decode);
    DEF("setNumberOfLines:", v_nothing); DEF("setAdjustsFontSizeToFitWidth:", v_nothing); DEF("setMinimumFontSize:", v_nothing);
    DEF("setLineBreakMode:", v_nothing); DEF("setShadowColor:", v_nothing); DEF("setShadowOffset:", v_nothing); DEF("setHighlightedTextColor:", v_nothing);
    K = native_class("UIFont", "NSObject", 8); cls_font = native_class_addr(K);
    DEF("+systemFontOfSize:", fn_system); DEF("+boldSystemFontOfSize:", fn_system); DEF("+italicSystemFontOfSize:", fn_system);
    DEF("+fontWithName:size:", fn_named); DEF("pointSize", fn_size); DEF("fontWithSize:", fn_with_size); DEF("initWithCoder:", fn_decode);
    DEF("lineHeight", fn_line_height);

    K = native_class("MPMoviePlayerController", "NSObject", 8);
    DEF("initWithContentURL:", mp_init_url); DEF("play", mp_play); DEF("kilnMovieFinished", mp_finished); DEF("stop", mp_nothing); DEF("pause", mp_nothing);
    DEF("prepareToPlay", mp_nothing); DEF("setMovieControlMode:", mp_nothing); DEF("setScalingMode:", mp_nothing);
    DEF("setControlStyle:", mp_nothing); DEF("setShouldAutoplay:", mp_nothing); DEF("setFullscreen:", mp_nothing);
    DEF("setFullscreen:animated:", mp_nothing); DEF("setBackgroundColor:", mp_nothing); DEF("setUseApplicationAudioSession:", mp_nothing);
    DEF("view", mp_nothing); DEF("backgroundView", mp_nothing); DEF("setContentURL:", mp_init_url);

    K = native_class("CATransaction", "NSObject", 4);
    DEF("+begin", ca_nothing); DEF("+commit", ca_nothing); DEF("+flush", ca_nothing); DEF("+setValue:forKey:", ca_nothing);
    DEF("+setDisableActions:", ca_nothing); DEF("+setAnimationDuration:", ca_nothing); DEF("+disableActions", ca_no);
    DEF("+setCompletionBlock:", ca_nothing);
}
