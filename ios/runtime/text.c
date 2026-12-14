/* The name-entry screen. The game loads TextEntry.nib: a view with a text field (the controller's
 * textField outlet) and OK / Cancel buttons wired to onCommitClicked: and onCancelClicked:. Instead of
 * drawing UIKit, the platform asks for the text with its own dialog, and the answer is handed to the
 * controller as if it had been typed and a button pressed. */
#include "objc.h"

static uint32_t S(const char *s) { return objc_sel(s); }

/* the platform's prompt: started with platform_text_prompt, polled with platform_text_poll
 * (0 = waiting, 1 = OK with the text in buf, -1 = cancelled) */
void platform_text_prompt(const char *initial);
int platform_text_poll(char *buf, size_t n);

static uint32_t cls_textfield;
static uint32_t pending_owner, pending_field;
static int prompting;

typedef struct { uint32_t text, delegate, range; int no_interaction, first; } Field;
static uint32_t cls_textpos;
static uint32_t return_field; static int return_wait;   /* Return is pressed a little after typing, once the game has read the text */
static Field *field_of(uint32_t o) { Field *f = native_state(o); if (!f) { f = calloc(1, sizeof *f); set_native_state(o, f); } return f; }

NM(tf_text) { Field *f = field_of(SELF); c->r[0] = f->text ? f->text : ns_string(""); }
NM(tf_set_text) {
    Field *f = field_of(SELF);
    extern uint32_t ns_string_new(const char *s);
    f->text = c->r[2] ? ns_string_new(ns_cstr(c->r[2])) : 0;
    f->range = 0;   /* a new selection object, so a game comparing it sees the change */
}
NM(tf_set_delegate) { field_of(SELF)->delegate = c->r[2]; }
NM(tf_delegate) { c->r[0] = field_of(SELF)->delegate; }
/* any field that becomes first responder brings up the platform's prompt (a game's own hidden field for
   its keyboard, as Gangstar Vegas has, as well as the name-entry nib's) */
NM(tf_become_first) {
    uint32_t self = SELF;
    Field *f = field_of(self);
    if (!f->first && f->delegate) {   /* the editing-begins calls a real field makes on its delegate */
        if (responds(f->delegate, S("textFieldShouldBeginEditing:"))
            && !(objc_send(c, f->delegate, S("textFieldShouldBeginEditing:"), 1, self) & 0xff)) { c->r[0] = 0; return; }
        if (responds(f->delegate, S("textFieldDidBeginEditing:"))) objc_send(c, f->delegate, S("textFieldDidBeginEditing:"), 1, self);
    }
    f->first = 1;
    if (!prompting && (self == pending_field || !pending_field)) {
        if (!pending_field) { pending_field = self; pending_owner = 0; }
        platform_text_prompt(f->text ? ns_cstr(f->text) : "");
        prompting = 1;
        rt_log("[text] asking for text (was \"%s\")", f->text ? ns_cstr(f->text) : "");
    }
    c->r[0] = 1;
}
NM(tf_resign) {
    uint32_t self = SELF;
    Field *f = field_of(self);
    if (f->first && f->delegate) {
        if (responds(f->delegate, S("textFieldShouldEndEditing:"))) objc_send(c, f->delegate, S("textFieldShouldEndEditing:"), 1, self);
        f->first = 0;
        if (responds(f->delegate, S("textFieldDidEndEditing:"))) objc_send(c, f->delegate, S("textFieldDidEndEditing:"), 1, self);
    }
    f->first = 0; c->r[0] = 1;
}
NM(tf_is_first) { c->r[0] = (uint32_t)field_of(SELF)->first; }
NM(tf_set_interaction) { field_of(SELF)->no_interaction = !(c->r[2] & 0xff); }
NM(tf_interaction) { c->r[0] = !field_of(SELF)->no_interaction; }
/* the caret: always at the end of the text (positions are plain objects; the offset is the text's length) */
NM(tf_range) { Field *f = field_of(SELF); if (!f->range) f->range = objc_alloc(cls_textpos); c->r[0] = f->range; }
NM(tf_begin) { static uint32_t b; if (!b) b = objc_alloc(cls_textpos); c->r[0] = b; }
/* the keyboard's language: games check it to turn away the emoji keyboard */
static uint32_t cls_inputmode;
NM(im_current) { static uint32_t m; if (!m) m = objc_alloc(cls_inputmode); c->r[0] = m; }
NM(im_language) { c->r[0] = ns_string("en-US"); }
NM(tf_zero) { c->r[0] = 0; }
NM(pos_self) { c->r[0] = SELF; }   /* a range's start and end are the range itself */
NM(tf_offset) { Field *f = field_of(SELF); c->r[0] = f->text ? (uint32_t)strlen(ns_cstr(f->text)) : 0; }
NM(tf_nop) { (void)c; }

static uint32_t ivar_offset(uint32_t cls, const char *name) {
    for (uint32_t k = cls; k; k = LD32(k + 4)) {
        uint32_t ro = LD32(k + 16) & ~3u, il = LD32(ro + 28);
        if (!il) continue;
        uint32_t es = LD32(il), n = LD32(il + 4);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t iv = il + 8 + es * i;
            if (!strcmp(STR(LD32(iv + 4)), name)) return LD32(LD32(iv));
        }
    }
    return 0;
}

void nib_load_text_entry(CPU *c, uint32_t owner) {
    extern int ui_width, ui_height;
    uint32_t viewcls = objc_class("UIView");
    uint32_t view = objc_send(c, objc_alloc(viewcls), S("initWithFrame:"), 4, 0, 0, f2u(480), f2u(320));
    uint32_t field = objc_send(c, objc_alloc(cls_textfield), S("initWithFrame:"), 4, 0, 0, f2u(234), f2u(31));
    objc_send(c, view, S("addSubview:"), 1, field);
    uint32_t off = ivar_offset(object_class(owner), "textField");
    if (off) ST32(owner + off, field);
    field_of(field)->delegate = owner;
    objc_send(c, owner, S("setView:"), 1, view);
    pending_owner = owner; pending_field = field;
    rt_log("[text] built the name entry view for %s", class_name(object_class(owner)));
    /* the keyboard comes up when the game makes the field first responder; ask now too, in case it doesn't */
    objc_send(c, field, S("becomeFirstResponder"), 0);
    (void)ui_width; (void)ui_height;
}

void text_input_pump(CPU *c) {
    if (return_field && --return_wait <= 0) {
        uint32_t field = return_field, d = field_of(field)->delegate;
        return_field = 0;
        if (d && responds(d, S("textFieldShouldReturn:"))) objc_send(c, d, S("textFieldShouldReturn:"), 1, field);
    }
    if (!prompting) return;
    char buf[256];
    int r = platform_text_poll(buf, sizeof buf);
    if (!r) return;
    prompting = 0;
    uint32_t owner = pending_owner, field = pending_field;
    pending_owner = pending_field = 0;
    if (!owner) {   /* a game's own field: the text is there for it to read, then Return is pressed */
        if (r > 0) {
            /* typed the way the keyboard does it: the old text deleted, then one character at a time, each
               offered to the delegate first and followed by the did-change notification */
            Field *f = field_of(field);
            uint32_t d = f->delegate, sel = S("textField:shouldChangeCharactersInRange:replacementString:");
            uint32_t nc = objc_send(c, objc_class("NSNotificationCenter"), S("defaultCenter"), 0);
            char cur[256]; snprintf(cur, sizeof cur, "%s", f->text ? ns_cstr(f->text) : "");
            size_t n = strlen(buf);
            for (size_t k = 0; k <= n; k++) {
                if (k == 0 && !cur[0]) continue;
                size_t len = strlen(cur);
                char rep[2] = { k ? buf[k - 1] : 0, 0 };
                uint32_t loc = k ? (uint32_t)len : 0, cnt = k ? 0 : (uint32_t)len;
                if (d && responds(d, sel) && !(objc_send(c, d, sel, 4, field, loc, cnt, ns_string(rep)) & 0xff)) continue;
                if (k) { if (len + 1 < sizeof cur) { cur[len] = rep[0]; cur[len + 1] = 0; } } else cur[0] = 0;
                objc_send(c, field, S("setText:"), 1, ns_string(cur));
                objc_send(c, nc, S("postNotificationName:object:"), 2, ns_string("UITextFieldTextDidChangeNotification"), field);
            }
        }
        rt_log(r > 0 ? "[text] typed: \"%s\"" : "[text] cancelled", buf);
        return_field = field; return_wait = 30;
        return;
    }
    if (r > 0) {
        objc_send(c, field, S("setText:"), 1, ns_string(buf));
        if (responds(owner, S("onEditingChanged:"))) objc_send(c, owner, S("onEditingChanged:"), 1, field);
        rt_log("[text] OK: \"%s\"", buf);
        objc_send(c, owner, S("onCommitClicked:"), 1, 0);
    } else {
        rt_log("[text] cancelled");
        objc_send(c, owner, S("onCancelClicked:"), 1, 0);
    }
}

static NClass *K;
#define DEF(sel, fn) native_method(K, sel, fn)
void text_setup(void) {
    K = native_class("UIControl", "UIView", 8);
    K = native_class("UITextField", "UIControl", 8); cls_textfield = native_class_addr(K);
    DEF("text", tf_text); DEF("setText:", tf_set_text); DEF("setDelegate:", tf_set_delegate);
    DEF("delegate", tf_delegate); DEF("becomeFirstResponder", tf_become_first);
    DEF("resignFirstResponder", tf_resign); DEF("isFirstResponder", tf_is_first);
    DEF("setUserInteractionEnabled:", tf_set_interaction); DEF("isUserInteractionEnabled", tf_interaction);
    DEF("setEnablesReturnKeyAutomatically:", tf_nop); DEF("setClearsOnBeginEditing:", tf_nop);
    DEF("selectedTextRange", tf_range); DEF("beginningOfDocument", tf_begin); DEF("endOfDocument", tf_range);
    DEF("offsetFromPosition:toPosition:", tf_offset); DEF("textRangeFromPosition:toPosition:", tf_range);
    DEF("setSelectedTextRange:", tf_nop); DEF("keyboardType", tf_zero);
    DEF("setSecureTextEntry:", tf_nop); DEF("setSpellCheckingType:", tf_nop); DEF("setPlaceholder:", tf_nop); DEF("setKeyboardType:", tf_nop);
    DEF("setReturnKeyType:", tf_nop); DEF("setAutocorrectionType:", tf_nop); DEF("setAutocapitalizationType:", tf_nop);
    K = native_class("UITextPosition", "NSObject", 4); cls_textpos = native_class_addr(K);
    DEF("start", pos_self); DEF("end", pos_self);
    K = native_class("UITextInputMode", "NSObject", 4); cls_inputmode = native_class_addr(K);
    DEF("+currentInputMode", im_current); DEF("primaryLanguage", im_language);
    K = native_class("UITextField", "UIControl", 8); DEF("textInputMode", im_current);
}
