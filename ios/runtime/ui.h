/* What uikit.c and uiviews.c share: views' geometry and state */
#pragma once
#include "objc.h"
typedef struct { float x, y, w, h; } Rect;
typedef struct { float a, b, c, d, tx, ty; } Xform;
typedef struct View {
    Rect frame, bounds;
    Xform xf;
    float alpha;
    uint32_t layer, superview, subviews;   /* subviews: an NSArray we own */
    int hidden, multitouch;
    float bg[4]; int has_bg;               /* backgroundColor */
    int tag, no_touch, clips, opaque;
    uint32_t image;                        /* UIImageView: its UIImage (retained) */
    void *ctl;                             /* UIControl / UIButton / UILabel state */
    uint32_t backing;                      /* what the game's drawRect: drew: a CGImage */
    int needs_display;
    uint32_t vc;                           /* the view controller whose view this is: next in the responder chain */
} View;
View *view_of(uint32_t v);
extern uint32_t ui_app, ui_key_window, ui_touch_view;
uint32_t ui_responder(CPU *c, uint32_t view);   /* who gets a touch on this view: it, its controller, or one up the tree */
extern int ui_width, ui_height;
/* uiviews.c */
void uiviews_setup(void);
int ui_composite(CPU *c);                         /* draws the window's views for a game without GL; 1 if it did */
uint32_t ui_hit(CPU *c, float x, float y);        /* the view a touch at a window point lands on */
int ui_button_touch(CPU *c, uint32_t view, int action, float x, float y);   /* a control took it */
