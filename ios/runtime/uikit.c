/* UIKit, EAGL and the application's run loop. */
#include "objc.h"
#include <unistd.h>

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }
double now_seconds(void);
double run_timers(CPU *c);
void pool_push(void);
void pool_pop(CPU *c);
uint32_t ns_array(const uint32_t *items, uint32_t n);
uint32_t ns_set(const uint32_t *items, uint32_t n);
uint32_t ns_string_new(const char *s);

/* the screen the game sees, in points */
int ui_width = 320, ui_height = 480;

#include "ui.h"

static void put_floats(uint32_t g, const float *f, int n) { memcpy(M + g, f, 4 * (size_t)n); }
static float argf(CPU *c, int i) { return u2f(ARG(c, i)); }

static uint32_t cls_view, cls_window, cls_layer, cls_eagl_layer, cls_touch, cls_event, cls_acceleration;
uint32_t ui_app, ui_key_window, ui_touch_view;

View *view_of(uint32_t v) {
    View *s = native_state(v);
    if (!s && v) {
        s = calloc(1, sizeof *s);
        s->alpha = 1; s->xf.a = s->xf.d = 1; s->opaque = 1;
        set_native_state(v, s);
    }
    return s;
}

static void view_set_frame(View *s, Rect r) {
    s->frame = r;
    s->bounds.w = r.w; s->bounds.h = r.h;
}

static void view_init(CPU *c, uint32_t self, Rect r) {
    View *s = view_of(self);
    view_set_frame(s, r);
    uint32_t lc = objc_send(c, object_class(self), S("layerClass"), 0);
    if (!lc) lc = cls_layer;
    s->layer = objc_send(c, objc_send(c, lc, S("alloc"), 0), S("init"), 0);
    if (s->layer) ST32(s->layer + 8, self);
}
NM(v_init_with_frame) {
    uint32_t self = SELF;
    view_init(c, self, (Rect){argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)});
    c->r[0] = self;
}
/* a view in a .nib (nib.c): its frame and subviews come from the file */
int nib_frame(float r[4]);
void nib_view_finish(CPU *c, uint32_t view);
uint32_t nib_view_of_controller(CPU *c);
NM(v_init_with_coder) {
    uint32_t self = SELF, coder = c->r[2];
    float f[4] = {0, 0, (float)ui_width, (float)ui_height};
    nib_frame(f);
    view_init(c, self, (Rect){f[0], f[1], f[2], f[3]});
    extern void ui_view_decode(CPU *c, uint32_t view, uint32_t coder);
    ui_view_decode(c, self, coder);
    nib_view_finish(c, self);
    c->r[0] = self;
}
NM(v_init) { uint32_t self = SELF; c->r[0] = objc_send(c, self, S("initWithFrame:"), 4, 0, 0, 0, 0); }
NM(v_layer_class) { c->r[0] = cls_layer; }
NM(v_layer) { c->r[0] = view_of(SELF)->layer; }
NM(v_frame) { View *s = view_of(c->r[1]); put_floats(c->r[0], &s->frame.x, 4); }
NM(v_bounds) { View *s = view_of(c->r[1]); put_floats(c->r[0], &s->bounds.x, 4); }
/* a view's origin in window coordinates (transforms other than the frame aren't applied) */
void view_origin(uint32_t v, float *x, float *y) {
    *x = *y = 0;
    for (int depth = 0; v && depth < 64; depth++) {
        View *s = view_of(v);
        if (!s) break;
        *x += s->frame.x - s->bounds.x; *y += s->frame.y - s->bounds.y;
        v = s->superview;
    }
}
/* convertPoint:toView: / convertPoint:fromView: (a CGPoint comes back through r0: out, r1: self,
 * r3 and the stack: the point, then the other view) */
static void convert_point(CPU *c, int to) {
    float px = u2f(c->r[3]), py = u2f(LD32(c->r[13])), ax, ay, bx, by;
    uint32_t other = LD32(c->r[13] + 4);
    view_origin(c->r[1], &ax, &ay);
    view_origin(other, &bx, &by);
    float r[2] = {to ? px + ax - bx : px + bx - ax, to ? py + ay - by : py + by - ay};
    put_floats(c->r[0], r, 2);
}
NM(v_convert_to) { convert_point(c, 1); }
NM(v_convert_from) { convert_point(c, 0); }
NM(v_set_frame) { Rect r = {argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)}; view_set_frame(view_of(SELF), r); }
NM(v_set_bounds) { View *s = view_of(SELF); s->bounds = (Rect){argf(c, 2), argf(c, 3), argf(c, 4), argf(c, 5)}; }
NM(v_center) { View *s = view_of(c->r[1]); float p[2] = {s->frame.x + s->frame.w / 2, s->frame.y + s->frame.h / 2}; put_floats(c->r[0], p, 2); }
NM(v_set_center) {
    View *s = view_of(SELF); float x = argf(c, 2), y = argf(c, 3);
    s->frame.x = x - s->frame.w / 2; s->frame.y = y - s->frame.h / 2;
}
NM(v_transform) { View *s = view_of(c->r[1]); put_floats(c->r[0], &s->xf.a, 6); }
NM(v_set_transform) {
    View *s = view_of(SELF);
    float f[6]; for (int i = 0; i < 6; i++) f[i] = argf(c, 2 + i);
    memcpy(&s->xf, f, sizeof f);

}
NM(v_alpha) { RETF(c, view_of(SELF)->alpha); }
NM(v_set_alpha) { view_of(SELF)->alpha = argf(c, 2); }
NM(v_set_hidden) { view_of(SELF)->hidden = (int)c->r[2]; }
NM(v_set_multitouch) { view_of(SELF)->multitouch = (int)c->r[2]; }
NM(v_nop) { (void)c; }
NM(v_yes) { c->r[0] = 1; }
static int launching, n_pending_layout;
static uint32_t pending_layout[16];
NM(v_add_subview) {
    uint32_t self = SELF, sub = c->r[2];
    View *s = view_of(self);
    if (!s->subviews) s->subviews = ns_array(NULL, 0);
    extern void ns_array_add(uint32_t a, uint32_t item);
    ns_array_add(s->subviews, sub);
    view_of(sub)->superview = self;
    rt_log("[ui] %s addSubview: %s", class_name(object_class(self)), class_name(object_class(sub)));
    /* touches go to the newest view that handles them: one with the game's own touchesBegan: wins over
       a plain one (a hidden UITextField a game adds for its keyboard must not take the touches) */
    {
        uint32_t imp = lookup_imp(object_class(sub), S("touchesBegan:withEvent:"));
        uint32_t cur = ui_touch_view ? lookup_imp(object_class(ui_touch_view), S("touchesBegan:withEvent:")) : 0;
        if (imp && (!ui_touch_view || imp < NATIVE_BASE || cur >= NATIVE_BASE)) ui_touch_view = sub;
    }
    /* as UIKit does when a view joins the hierarchy: it hears about it, then is laid out (GL views
     * often make their framebuffers in layoutSubviews) */
    if (responds(sub, S("didMoveToSuperview"))) objc_send(c, sub, S("didMoveToSuperview"), 0);
    if (responds(sub, S("didMoveToWindow"))) objc_send(c, sub, S("didMoveToWindow"), 0);
    if (responds(sub, S("layoutSubviews"))) {
        /* while the app is launching, layout waits until the delegate's launch method returns, as UIKit's
           first layout pass comes after it (Blades of Fury's view needs the game set up by then) */
        if (launching && n_pending_layout < 16) pending_layout[n_pending_layout++] = sub;
        else objc_send(c, sub, S("layoutSubviews"), 0);
    }
}
NM(v_remove) {
    uint32_t self = SELF; View *s = view_of(self);
    if (s->superview) {
        View *p = view_of(s->superview);
        if (p->subviews) {
            uint32_t n = LD32(p->subviews + 4), arr = LD32(p->subviews + 8);
            for (uint32_t i = 0; i < n; i++) if (LD32(arr + 4 * i) == self) {
                memmove(M + arr + 4 * i, M + arr + 4 * i + 4, 4 * (n - i - 1));
                ST32(p->subviews + 4, n - 1);
                objc_send(c, self, S("release"), 0);
                break;
            }
        }
        s->superview = 0;
    }
    if (ui_touch_view == self) ui_touch_view = 0;
}
NM(v_superview) { c->r[0] = view_of(SELF)->superview; }
NM(v_window) { c->r[0] = ui_key_window; }
NM(v_dealloc) {
    uint32_t self = SELF; View *s = native_state(self);
    if (s) { if (s->layer) objc_send(c, s->layer, S("release"), 0); free(s); set_native_state(self, NULL); }
    if (ui_touch_view == self) ui_touch_view = 0;
    gfree(self);
}
NM(w_make_key) { ui_key_window = SELF; rt_log("[ui] window is key and visible"); }

/* ------------------------------------------------------------------ view controllers */
typedef struct { uint32_t view; uint32_t nib; char nib_name[128]; } VC;
static VC *vc_of(uint32_t o) { VC *v = native_state(o); if (!v) { v = calloc(1, sizeof *v); set_native_state(o, v); } return v; }
static void vc_owns(uint32_t vc, uint32_t view) { if (view && is_kind_of(view, cls_view)) view_of(view)->vc = vc; }
NM(vc_init_nib) {
    uint32_t self = SELF; VC *v = vc_of(self);
    v->nib = c->r[2]; if (c->r[2]) { obj_retain(c->r[2]); snprintf(v->nib_name, sizeof v->nib_name, "%s", ns_cstr(c->r[2])); }
    c->r[0] = self;
}
NM(vc_view) {
    uint32_t self = SELF; VC *v = vc_of(self);
    if (!v->view) {   /* as UIKit: load it, then tell the controller */
        objc_send(c, self, S("loadView"), 0);
        if (responds(self, S("viewDidLoad"))) objc_send(c, self, S("viewDidLoad"), 0);
    }
    c->r[0] = v->view;
}
NM(vc_is_loaded) { c->r[0] = vc_of(SELF)->view != 0; }
NM(vc_view_if_loaded) { c->r[0] = vc_of(SELF)->view; }
NM(vc_nil) { c->r[0] = 0; }
NM(vc_yes) { c->r[0] = 1; }
NM(vc_all_orientations) { c->r[0] = 30; }   /* UIInterfaceOrientationMaskAll */
NM(vc_landscape) { c->r[0] = 4; }           /* UIInterfaceOrientationLandscapeRight */
NM(vc_present) {   /* presentViewController:animated:completion: -- shown at once (nothing animates) */
    uint32_t done = LD32(c->r[13]);
    if (c->r[2]) { uint32_t vc = c->r[2]; objc_send(c, vc, S("view"), 0); }
    if (done) call_guest4(c, LD32(done + 12), done, 0, 0, 0);
}
NM(vc_dismiss) { uint32_t done = c->r[3]; if (done) call_guest4(c, LD32(done + 12), done, 0, 0, 0); }
uint32_t ui_root_vc;
NM(w_set_root) {
    uint32_t win = SELF, vc = c->r[2];
    if (vc == ui_root_vc) return;
    if (vc) obj_retain(vc);
    ui_root_vc = vc;
    if (!vc) return;
    uint32_t view = objc_send(c, vc, S("view"), 0);
    rt_log("[ui] root view controller %s, view %s", class_name(object_class(vc)), view ? class_name(object_class(view)) : "(none)");
    /* a landscape app's root view controller turns its view, as UIKit does: the view is landscape-sized, so
       what it draws needs no turning (ARMv7 games; older ones keep what they were tested with) */
    extern int app_start_landscape(void), game_is_armv7(void);
    if (view && app_start_landscape() && game_is_armv7()) {
        extern void gl_set_orientation(int);
        objc_send(c, view, S("setFrame:"), 4, 0, 0, f2u((float)ui_height), f2u((float)ui_width));
        gl_set_orientation(0);
        rt_log("[ui] the root view is turned for landscape: %dx%d", ui_height, ui_width);
    }
    if (view) objc_send(c, win, S("addSubview:"), 1, view);
    if (responds(vc, S("viewWillAppear:"))) objc_send(c, vc, S("viewWillAppear:"), 1, 1);
    if (responds(vc, S("viewDidAppear:"))) objc_send(c, vc, S("viewDidAppear:"), 1, 1);
}
NM(w_root) { c->r[0] = ui_root_vc; }
NM(vc_init_coder) {
    extern const char *nib_controller_nib_name(char *buf, size_t n);
    uint32_t self = SELF;
    char name[128];
    if (nib_controller_nib_name(name, sizeof name)) snprintf(vc_of(self)->nib_name, sizeof vc_of(self)->nib_name, "%s", name);
    uint32_t view = nib_view_of_controller(c);
    if (view) { obj_retain(view); vc_of(self)->view = view; vc_owns(self, view); }
    c->r[0] = self;
}
NM(vc_set_view) { uint32_t self = SELF; VC *v = vc_of(self); if (c->r[2]) obj_retain(c->r[2]); v->view = c->r[2]; vc_owns(self, c->r[2]); }
void nib_load_text_entry(CPU *c, uint32_t owner);
NM(vc_load_view) {
    uint32_t self = SELF; VC *v = vc_of(self);
    if (v->nib_name[0] && strcmp(v->nib_name, "TextEntry")) {   /* its nib, with the controller as File's Owner
                                                                  (a name-entry screen is text.c's own) */
        extern int nib_load_named(CPU *c, const char *name, uint32_t owner, uint32_t *tops, int max);
        if (nib_load_named(c, v->nib_name, self, NULL, 0) >= 0 && v->view) { vc_owns(self, v->view); return; }
    }
    if (v->nib) { nib_load_text_entry(c, self); if (v->view) { vc_owns(self, v->view); return; } }
    uint32_t view = objc_send(c, objc_alloc(cls_view), S("initWithFrame:"), 4, 0, 0, f2u((float)ui_width), f2u((float)ui_height));
    v->view = view; vc_owns(self, view);
}

/* ------------------------------------------------------------------ the application */
typedef struct { uint32_t delegate; int orientation, status_hidden, status_style, idle; } App;
static App app_state = {0, 1, 0, 0, 0};
NM(a_shared) { c->r[0] = ui_app; }
NM(a_delegate) { c->r[0] = app_state.delegate; }
NM(a_set_delegate) { app_state.delegate = c->r[2]; }
NM(a_set_orient) {
    extern void gl_set_orientation(int);
    int o = (int)c->r[2];
    app_state.orientation = o; rt_log("[ui] status bar orientation %d", o);
    gl_set_orientation(o == 3 ? 1 : o == 4 ? -1 : 0);   /* UIInterfaceOrientationLandscapeRight / Left */
}
NM(a_orient) { c->r[0] = (uint32_t)app_state.orientation; }
NM(a_set_hidden) { app_state.status_hidden = (int)c->r[2]; }
NM(a_hidden) { c->r[0] = (uint32_t)app_state.status_hidden; }
NM(a_set_style) { app_state.status_style = (int)c->r[2]; }
NM(a_style) { c->r[0] = (uint32_t)app_state.status_style; }
NM(a_set_idle) { app_state.idle = (int)c->r[2]; }
NM(a_idle) { c->r[0] = (uint32_t)app_state.idle; }
NM(a_open_url) { rt_log("[ui] openURL: %s", ns_cstr(LD32(c->r[2] + 4))); c->r[0] = 0; }
NM(a_key_window) { c->r[0] = ui_key_window; }

NM(scr_main) { static uint32_t s; if (!s) s = objc_alloc(objc_class("UIScreen")); c->r[0] = s; }
NM(scr_bounds) { float r[4] = {0, 0, (float)ui_width, (float)ui_height}; put_floats(c->r[0], r, 4); }
NM(scr_app_frame) { float r[4] = {0, 0, (float)ui_width, (float)ui_height}; put_floats(c->r[0], r, 4); }
/* The render resolution the player picked for an OpenGL ES 2 game (PPN_RENDER_SCALE 2-4, else 1): the window's
   picture is drawn that many times sharper, without the game knowing (gl2.c: the window's drawable, its depth buffer,
   and viewports and scissor boxes while it's bound are that many times bigger), as emulators' internal resolution */
int ios_render_scale(void) {
    static int s = -1;
    if (s < 0) {
        extern int gl_es2;
        const char *e = getenv("PPN_RENDER_SCALE");
        s = e && gl_es2 ? atoi(e) : 1;
        if (s < 1 || s > 4) s = 1;
        if (s > 1) rt_log("[ui] render resolution %dx", s);
    }
    return s;
}
NM(scr_scale) { RETF(c, 1.0f); }

NM(dev_current) { static uint32_t d; if (!d) d = objc_alloc(objc_class("UIDevice")); c->r[0] = d; }
NM(dev_version) { c->r[0] = ns_string("3.1.3"); }
NM(dev_device_name) { c->r[0] = ns_string(ui_width == 768 ? "iPad" : "iPhone"); }
NM(dev_name) { c->r[0] = ns_string("iPhone OS"); }
NM(dev_model) { c->r[0] = ns_string(ui_width == 768 ? "iPad" : "iPhone"); }
NM(dev_orient) { c->r[0] = 1; }

NM(ui_nothing) { (void)c; }
NM(v_scale) { c->r[0] = f2u(1.0f); }

/* ------------------------------------------------------------------ accelerometer */
static uint32_t accel_obj, accel_delegate;
static double accel_interval = 1.0 / 30;
static double accel_next;
float accel_x, accel_y, accel_z = -1;
NM(acc_shared) { if (!accel_obj) accel_obj = objc_alloc(objc_class("UIAccelerometer")); c->r[0] = accel_obj; }
NM(acc_set_delegate) { accel_delegate = c->r[2]; }
NM(acc_delegate) { c->r[0] = accel_delegate; }
NM(acc_set_interval) { double d; uint32_t w[2] = {c->r[2], c->r[3]}; memcpy(&d, w, 8); if (d > 0.001) accel_interval = d; }
NM(acv_x) { RETD(c, (double)u2f(LD32(SELF + 4))); }
NM(acv_y) { RETD(c, (double)u2f(LD32(SELF + 8))); }
NM(acv_z) { RETD(c, (double)u2f(LD32(SELF + 12))); }

static void deliver_accel(CPU *c) {
    if (!accel_delegate || now_seconds() < accel_next) return;
    accel_next = now_seconds() + accel_interval;
    uint32_t a = objc_alloc(cls_acceleration);
    ST32(a + 4, f2u(accel_x)); ST32(a + 8, f2u(accel_y)); ST32(a + 12, f2u(accel_z));
    objc_send(c, accel_delegate, S("accelerometer:didAccelerate:"), 2, accel_obj, a);
    gfree(a);
}

/* ------------------------------------------------------------------ touches */
typedef struct { float x, y; int phase, taps; uint32_t view; } TouchState;
void view_origin(uint32_t v, float *x, float *y);
NM(t_location) {   /* stret: r0 result, r1 self, r2 sel, r3 view */
    TouchState *t = native_state(c->r[1]);
    float ox = 0, oy = 0;
    if (c->r[3]) view_origin(c->r[3], &ox, &oy);
    float p[2] = {t ? t->x - ox : 0, t ? t->y - oy : 0};
    put_floats(c->r[0], p, 2);
}
NM(t_tap_count) { TouchState *t = native_state(SELF); c->r[0] = t ? (uint32_t)t->taps : 1; }
NM(t_phase) { TouchState *t = native_state(SELF); c->r[0] = t ? (uint32_t)t->phase : 0; }
NM(t_view) { TouchState *t = native_state(SELF); c->r[0] = t ? t->view : 0; }

#define MAXT 10
static struct { int id, active, control; uint32_t obj, recv; TouchState st; double down; } touches[MAXT];
typedef struct { int id, action; float x, y; } TouchEvent;   /* action: 0 down, 1 move, 2 up */
static TouchEvent tq[256]; static int tq_n;
static pthread_mutex_t tq_lock = PTHREAD_MUTEX_INITIALIZER;

NM(ev_all) { c->r[0] = LD32(SELF + 4); }
void ui_touch(int id, int action, float x, float y) {   /* from the platform, any thread, in points */
    pthread_mutex_lock(&tq_lock);
    if (tq_n < 256) tq[tq_n++] = (TouchEvent){id, action, x, y};
    pthread_mutex_unlock(&tq_lock);
}

static void deliver_touches(CPU *c) {
    TouchEvent ev[256]; int n;
    pthread_mutex_lock(&tq_lock); n = tq_n; memcpy(ev, tq, sizeof(TouchEvent) * (size_t)n); tq_n = 0; pthread_mutex_unlock(&tq_lock);
    extern int ui_views_drawn;
    if (!n || (!ui_touch_view && !ui_views_drawn)) return;
    for (int i = 0; i < n; i++) {
        uint32_t view = ui_touch_view;
        int k = -1;
        for (int j = 0; j < MAXT; j++) if (touches[j].active && touches[j].id == ev[i].id) k = j;
        if (ev[i].action == 0 && k < 0)
            for (int j = 0; j < MAXT; j++) if (!touches[j].active) { k = j; break; }
        if (k < 0) continue;
        if (ev[i].action == 0) {
            /* a game drawn with views: the view under the finger gets it, and a button handles its own */
            uint32_t recv = view;
            if (ui_views_drawn) {
                uint32_t hit = ui_hit(c, ev[i].x, ev[i].y);
                if (hit) { view = hit; recv = ui_responder(c, hit); if (!recv) recv = ui_touch_view; }   /* nothing that handles touches: none gets it */
            }
            if (!view || !recv) continue;
            if (getenv("PPN_TOUCH_LOG")) rt_log("[touch] %.0f,%.0f on %s, to %s", ev[i].x, ev[i].y, class_name(object_class(view)), class_name(object_class(recv)));
            touches[k].recv = recv;
            touches[k].control = ui_button_touch(c, recv, 0, ev[i].x, ev[i].y);
            touches[k].active = 1; touches[k].id = ev[i].id;
            touches[k].obj = objc_alloc(cls_touch);
            touches[k].st.taps = 1; touches[k].st.view = view;
            set_native_state(touches[k].obj, &touches[k].st);
        }
        view = touches[k].recv;
        if (touches[k].control) {
            if (ev[i].action) ui_button_touch(c, view, ev[i].action, ev[i].x, ev[i].y);
            if (ev[i].action == 2) { set_native_state(touches[k].obj, NULL); touches[k].active = 0; }
            continue;
        }
        touches[k].st.x = ev[i].x; touches[k].st.y = ev[i].y;
        touches[k].st.phase = ev[i].action == 0 ? 0 : ev[i].action == 1 ? 1 : 3;
        uint32_t set = ns_set(&touches[k].obj, 1);
        uint32_t event = objc_alloc(cls_event);
        {   /* the event knows every touch that is down (plus this one) */
            uint32_t all[MAXT]; uint32_t na = 0;
            for (int j = 0; j < MAXT; j++) if (touches[j].active) all[na++] = touches[j].obj;
            ST32(event + 4, ns_set(all, na));
        }
        const char *sel = ev[i].action == 0 ? "touchesBegan:withEvent:" : ev[i].action == 1 ? "touchesMoved:withEvent:" : "touchesEnded:withEvent:";
        objc_send(c, view, S(sel), 2, set, event);
        objc_send(c, set, S("release"), 0);
        objc_send(c, LD32(event + 4), S("release"), 0);
        gfree(event);
        if (ev[i].action == 2) {
            set_native_state(touches[k].obj, NULL);
            touches[k].active = 0;
            /* the touch object is leaked on purpose: a game may keep a pointer to it */
        }
    }
}

/* ------------------------------------------------------------------ text input (filled in by text.c) */
void text_input_pump(CPU *c);

/* ------------------------------------------------------------------ EAGL */
extern int gl_present(void);
extern void gl_drawable_size(int *w, int *h);
static __thread uint32_t current_context;   /* per thread, as on iOS */
NM(eagl_init_api) {
    /* OpenGL ES 3 (iOS 7) isn't offered: such games fall back to ES 2, which is what's set up for them */
    extern int gl_es2;
    if (c->r[2] >= 3 || (c->r[2] == 2 && !gl_es2)) { rt_log("[eagl] context for API %u: not offered", c->r[2]); c->r[0] = 0; return; }
    ST32(SELF + 4, c->r[2]);
    extern int ui_uses_gl; ui_uses_gl = 1;
    c->r[0] = SELF; rt_log("[eagl] context, API %u", c->r[2]);
}
NM(eagl_api) { c->r[0] = LD32(SELF + 4) ? LD32(SELF + 4) : 1; }
/* one GL context underneath: a second context sharing the first is the same one here */
NM(eagl_sharegroup) { static uint32_t g; if (!g) g = objc_alloc(objc_class("NSObject")); c->r[0] = g; }
static uint32_t window_context;   /* the context drawing into the window (its renderbuffer is the layer's) */
NM(eagl_set_current) {
    /* the game's thread draws in the one real context; another thread (loading textures in the background, in a
       context of the same sharegroup) gets one of its own that shares the game's textures and buffers */
    current_context = c->r[2];
    /* the window's context made current on another thread: the game draws from there (see platform_gl_take_over) */
    if (!platform_gl_is_main_thread() && current_context && current_context == window_context) {
        extern int platform_gl_take_over(void);
        c->r[0] = (uint32_t)platform_gl_take_over();
        return;
    }
    if (!platform_gl_is_main_thread()) { if (current_context) c->r[0] = (uint32_t)platform_gl_thread_attach(); else { platform_gl_thread_detach(); c->r[0] = 1; } return; }
    c->r[0] = 1;
}
NM(eagl_current) { c->r[0] = current_context; }
NM(eagl_storage) {   /* renderbufferStorage:fromDrawable: */
    uint32_t layer = c->r[3];
    window_context = SELF;
    /* the window's context was made current on another thread before it had the window (Asphalt 4 does it in this
       order): until now that thread drew into a context of its own with no window, so it takes the window's over */
    if (!platform_gl_is_main_thread() && current_context == SELF) { extern int platform_gl_take_over(void); platform_gl_take_over(); }
    View *v = layer ? view_of(LD32(layer + 8)) : NULL;
    extern void gl_set_logical(int w, int h);
    if (v && v->bounds.w > 0 && v->bounds.h > 0) gl_set_logical((int)v->bounds.w, (int)v->bounds.h);
    extern void gl_window_renderbuffer(void);
    gl_window_renderbuffer();
    c->r[0] = 1;
}
NM(eagl_present) { gl_present(); c->r[0] = 1; }
NM(lay_bounds) { View *s = view_of(LD32(c->r[1] + 8)); float r[4] = {0, 0, s ? s->bounds.w : 0, s ? s->bounds.h : 0}; put_floats(c->r[0], r, 4); }
NM(lay_frame) { View *s = view_of(LD32(c->r[1] + 8)); put_floats(c->r[0], &s->frame.x, 4); }
NM(lay_set_props) { uint32_t self = SELF; if (c->r[2]) obj_retain(c->r[2]); ST32(self + 4, c->r[2]); }
NM(lay_props) { c->r[0] = LD32(SELF + 4); }

/* ------------------------------------------------------------------ CoreGraphics */
static void xf_store(uint32_t g, Xform x) { put_floats(g, &x.a, 6); }
IMP(_CGAffineTransformMakeRotation) { float a = argf(c, 1); xf_store(c->r[0], (Xform){cosf(a), sinf(a), -sinf(a), cosf(a), 0, 0}); }
IMP(_CGAffineTransformMakeTranslation) { xf_store(c->r[0], (Xform){1, 0, 0, 1, argf(c, 1), argf(c, 2)}); }
IMP(_CGAffineTransformRotate) {
    Xform t; for (int i = 0; i < 6; i++) ((float *)&t)[i] = argf(c, 1 + i);
    float a = argf(c, 7), s = sinf(a), co = cosf(a);
    Xform r = {co * t.a + s * t.c, co * t.b + s * t.d, -s * t.a + co * t.c, -s * t.b + co * t.d, t.tx, t.ty};
    xf_store(c->r[0], r);
}
IMP(_CGColorSpaceRelease) { (void)c; }

/* ------------------------------------------------------------------ alerts */
NM(al_init) {   /* initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles: */
    uint32_t self = SELF;
    ST32(self + 4, c->r[2] ? ns_string_new(ns_cstr(c->r[2])) : 0);
    ST32(self + 8, c->r[3] ? ns_string_new(ns_cstr(c->r[3])) : 0);
    ST32(self + 12, LD32(c->r[13]));
    c->r[0] = self;
}
NM(al_show) {
    uint32_t self = SELF;
    rt_log("[ui] alert \"%s\": %s (answered with the first button)", ns_cstr(LD32(self + 4)), ns_cstr(LD32(self + 8)));
    uint32_t d = LD32(self + 12);
    if (d && responds(d, S("alertView:clickedButtonAtIndex:"))) objc_send(c, d, S("alertView:clickedButtonAtIndex:"), 2, self, 0);
    if (d && responds(d, S("alertView:didDismissWithButtonIndex:"))) objc_send(c, d, S("alertView:didDismissWithButtonIndex:"), 2, self, 0);
}

NM(anim_begin) { (void)c; }

/* ------------------------------------------------------------------ the run loop */
int platform_pump(void);   /* events; returns 0 when the app should quit */

/* CFRunLoopRunInMode (mode, seconds, returnAfterSourceHandled): a game that runs its own frame loop inside
   a timer callback (Gangstar Vegas's event pump) calls this for its input: the events are handled here
   (touches, accelerometer, text, the main queue), not the timers, which would call back into the game's
   loop. It returns "timed out" (3), which ends such a loop's wait for more input. */
IMP(_CFRunLoopRunInMode) {
    if (!platform_pump()) exit(0);
    pool_push();
    deliver_touches(c);
    deliver_accel(c);
    text_input_pump(c);
    pool_pop(c);
    extern void dispatch_drain_main(CPU *c); dispatch_drain_main(c);
    RET(c, 3);
}

void run_loop_once(CPU *c, double max_wait) {
    if (!platform_pump()) exit(0);
    pool_push();
    deliver_touches(c);
    deliver_accel(c);
    text_input_pump(c);
    pool_pop(c);
    extern void dispatch_drain_main(CPU *c); dispatch_drain_main(c);
    double wait = run_timers(c);
    if (ui_composite(c) && wait > 1.0 / 60) wait = 1.0 / 60;
    if (wait > max_wait) wait = max_wait;
    if (wait > 0.0005) usleep((useconds_t)(wait * 1e6));
}

IMP(_UIApplicationMain) {
    uint32_t dname = ARG(c, 3);
    ui_app = objc_alloc(objc_class("UIApplication"));
    uint32_t dcls = dname ? objc_class(ns_cstr(dname)) : 0;
    rt_log("[ui] UIApplicationMain, delegate %s%s%s", dcls ? class_name(dcls) : "(none)", dname && !dcls ? " - asked for " : "", dname && !dcls ? ns_cstr(dname) : "");
    pool_push();
    launching = 1;   /* (the main window file's views too) */
    if (dcls) {
        /* a real +alloc message: some delegates override it to set up their fields */
        app_state.delegate = objc_send(c, objc_send(c, dcls, S("alloc"), 0), S("init"), 0);
    } else {
        /* the delegate comes from the main window file (NSMainNibFile), as UIKit does */
        extern int nib_load_main(CPU *c, uint32_t app);
        nib_load_main(c, ui_app);
        rt_log("[ui] delegate from the main window file: %s",
               app_state.delegate ? class_name(object_class(app_state.delegate)) : "(none)");
    }
    if (responds(app_state.delegate, S("application:didFinishLaunchingWithOptions:")))
        objc_send(c, app_state.delegate, S("application:didFinishLaunchingWithOptions:"), 2, ui_app, 0);
    else if (responds(app_state.delegate, S("applicationDidFinishLaunching:")))
        objc_send(c, app_state.delegate, S("applicationDidFinishLaunching:"), 1, ui_app);
    launching = 0;
    for (int i = 0; i < n_pending_layout; i++) {
        rt_log("[ui] layout of %s after launch", class_name(object_class(pending_layout[i])));
        objc_send(c, pending_layout[i], S("layoutSubviews"), 0);
    }
    n_pending_layout = 0;
    /* then, as on the iPhone, the app becomes active (games often start their frame loop here) */
    if (responds(app_state.delegate, S("applicationDidBecomeActive:")))
        objc_send(c, app_state.delegate, S("applicationDidBecomeActive:"), 1, ui_app);
    pool_pop(c);
    rt_log("[ui] launched; running");
    for (;;) run_loop_once(c, 0.05);
}

/* ------------------------------------------------------------------ setup */
static NClass *K;
#define DEF(sel, fn) native_method(K, sel, fn)
void uikit_setup(void) {
    K = native_class("UIResponder", "NSObject", 8);
    DEF("becomeFirstResponder", v_yes); DEF("resignFirstResponder", v_yes);
    K = native_class("UIView", "UIResponder", 8); cls_view = native_class_addr(K);
    DEF("+layerClass", v_layer_class); DEF("initWithFrame:", v_init_with_frame); DEF("initWithCoder:", v_init_with_coder); DEF("init", v_init);
    DEF("layer", v_layer); DEF("frame", v_frame); DEF("bounds", v_bounds);
    DEF("convertPoint:toView:", v_convert_to); DEF("convertPoint:fromView:", v_convert_from); DEF("setFrame:", v_set_frame);
    DEF("setBounds:", v_set_bounds); DEF("center", v_center); DEF("setCenter:", v_set_center);
    DEF("transform", v_transform); DEF("setTransform:", v_set_transform); DEF("alpha", v_alpha);
    DEF("setContentScaleFactor:", ui_nothing); DEF("contentScaleFactor", v_scale);
    DEF("setAlpha:", v_set_alpha); DEF("setHidden:", v_set_hidden); DEF("setMultipleTouchEnabled:", v_set_multitouch);
    DEF("setUserInteractionEnabled:", v_nop); DEF("setOpaque:", v_nop); DEF("setBackgroundColor:", v_nop);
    DEF("addSubview:", v_add_subview); DEF("removeFromSuperview", v_remove); DEF("superview", v_superview);
    DEF("window", v_window); DEF("layoutSubviews", v_nop); DEF("setNeedsLayout", v_nop); DEF("dealloc", v_dealloc);
    DEF("+beginAnimations:context:", anim_begin); DEF("+commitAnimations", anim_begin);
    DEF("+setAnimationDuration:", anim_begin); DEF("+setAnimationDelegate:", anim_begin);
    K = native_class("UIWindow", "UIView", 8); cls_window = native_class_addr(K);
    DEF("makeKeyAndVisible", w_make_key); DEF("makeKeyWindow", w_make_key);
    DEF("setRootViewController:", w_set_root); DEF("rootViewController", w_root);
    K = native_class("UIViewController", "UIResponder", 8);
    DEF("initWithNibName:bundle:", vc_init_nib); DEF("initWithCoder:", vc_init_coder); DEF("view", vc_view); DEF("setView:", vc_set_view);
    DEF("loadView", vc_load_view); DEF("isViewLoaded", vc_is_loaded); DEF("viewIfLoaded", vc_view_if_loaded);
    DEF("navigationController", vc_nil); DEF("parentViewController", vc_nil); DEF("presentingViewController", vc_nil);
    DEF("presentedViewController", vc_nil); DEF("shouldAutorotate", vc_yes); DEF("supportedInterfaceOrientations", vc_all_orientations);
    DEF("interfaceOrientation", vc_landscape); DEF("presentViewController:animated:completion:", vc_present);
    DEF("dismissViewControllerAnimated:completion:", vc_dismiss); DEF("setNeedsStatusBarAppearanceUpdate", vc_nil);
    DEF("prefersStatusBarHidden", vc_yes);
    K = native_class("UIApplication", "UIResponder", 8);
    DEF("setApplicationIconBadgeNumber:", ui_nothing); DEF("registerForRemoteNotificationTypes:", ui_nothing);
    DEF("+sharedApplication", a_shared); DEF("delegate", a_delegate); DEF("setDelegate:", a_set_delegate);
    DEF("setStatusBarOrientation:", a_set_orient); DEF("setStatusBarOrientation:animated:", a_set_orient);
    DEF("statusBarOrientation", a_orient); DEF("setStatusBarHidden:", a_set_hidden);
    DEF("setStatusBarHidden:animated:", a_set_hidden); DEF("isStatusBarHidden", a_hidden);
    DEF("setStatusBarStyle:", a_set_style); DEF("statusBarStyle", a_style); DEF("setIdleTimerDisabled:", a_set_idle);
    DEF("isIdleTimerDisabled", a_idle); DEF("openURL:", a_open_url); DEF("keyWindow", a_key_window);
    K = native_class("UIScreen", "NSObject", 8);
    DEF("+mainScreen", scr_main); DEF("bounds", scr_bounds); DEF("applicationFrame", scr_app_frame); DEF("scale", scr_scale);
    K = native_class("UIDevice", "NSObject", 8);
    DEF("+currentDevice", dev_current); DEF("systemVersion", dev_version); DEF("systemName", dev_name); DEF("name", dev_device_name);
    DEF("model", dev_model); DEF("orientation", dev_orient);
    K = native_class("UIAccelerometer", "NSObject", 8);
    DEF("+sharedAccelerometer", acc_shared); DEF("setDelegate:", acc_set_delegate); DEF("delegate", acc_delegate);
    DEF("setUpdateInterval:", acc_set_interval);
    K = native_class("UIAcceleration", "NSObject", 24); cls_acceleration = native_class_addr(K);
    DEF("x", acv_x); DEF("y", acv_y); DEF("z", acv_z);
    K = native_class("UITouch", "NSObject", 8); cls_touch = native_class_addr(K);
    DEF("locationInView:", t_location); DEF("previousLocationInView:", t_location); DEF("tapCount", t_tap_count);
    DEF("phase", t_phase); DEF("view", t_view);
    K = native_class("UIEvent", "NSObject", 8); cls_event = native_class_addr(K);
    DEF("allTouches", ev_all); DEF("touchesForView:", ev_all); DEF("touchesForWindow:", ev_all);
    K = native_class("UIAlertView", "UIView", 16);
    DEF("initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:", al_init); DEF("show", al_show);
    K = native_class("CALayer", "NSObject", 16); cls_layer = native_class_addr(K);
    DEF("setOpaque:", v_nop); DEF("bounds", lay_bounds); DEF("frame", lay_frame);
    K = native_class("CAEAGLLayer", "CALayer", 16); cls_eagl_layer = native_class_addr(K);
    DEF("setDrawableProperties:", lay_set_props); DEF("drawableProperties", lay_props);
    K = native_class("EAGLContext", "NSObject", 8);
    DEF("initWithAPI:", eagl_init_api); DEF("+setCurrentContext:", eagl_set_current);
    DEF("+currentContext", eagl_current); DEF("renderbufferStorage:fromDrawable:", eagl_storage);
    DEF("presentRenderbuffer:", eagl_present);
    DEF("initWithAPI:sharegroup:", eagl_init_api); DEF("API", eagl_api); DEF("sharegroup", eagl_sharegroup);
    (void)cls_window; (void)cls_eagl_layer;
    uiviews_setup();
}
