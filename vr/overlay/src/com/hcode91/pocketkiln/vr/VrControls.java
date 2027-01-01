package com.hcode91.pocketkiln.vr;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.SystemClock;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;

/**
 * A VR game by touch. Drag on the left to move, drag anywhere else to look round, tap a thing to touch or click it, hold
 * a thing to reach out and take it. The rest is buttons, which can be moved, resized and hidden (Edit controls).
 * In a game for bare hands every finger is a hand or turns the view, and there is hardly a button (bare.cpp).
 */
final class VrControls extends View {
    /** x and y from 0 to 1 across the screen; r in dp. */
    static final class Btn {
        final String id, label; final int bit; final boolean latch;
        float x, y, r; boolean shown;
        final float x0, y0, r0; final boolean shown0;
        int finger = -1; boolean on;
        Btn(String id, String label, int bit, boolean latch, float x, float y, float r, boolean shown) {
            this.id = id; this.label = label; this.bit = bit; this.latch = latch; x0 = this.x = x; y0 = this.y = y; r0 = this.r = r; shown0 = this.shown = shown;
        }
    }
    private static final int GEAR = 1 << 30, MORE = 1 << 29;
    private static final int STICK = 1, LOOK = 2, REACH = 3, BUTTON = 4, IDLE = 5, BARE = 6;
    private static final class Finger { int what; float x0, y0, x, y; long down; Btn btn; int hand; }

    private final Activity activity;
    private final VrOverlay overlay;
    private final float dp;
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), line = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final List<Btn> buttons = new ArrayList<>();
    private final SparseArray<Finger> fingers = new SparseArray<>();
    private boolean editing, more;
    private Btn chosen;
    private float grabX, grabY;
    private String status;
    private long hint = SystemClock.uptimeMillis() + 9000;

    VrControls(Activity a, VrOverlay o) {
        super(a);
        activity = a; overlay = o;
        dp = getResources().getDisplayMetrics().density;
        line.setStyle(Paint.Style.STROKE); line.setStrokeWidth(1.5f * dp);
        text.setTextAlign(Paint.Align.CENTER); text.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        reload();
    }

    // ---------------------------------------------------------------- which buttons there are
    void reload() {
        letGo();
        buttons.clear();
        if (VrSettings.hands()) {
            add("menu", "Menu", Native.MENU, false, .935f, .10f, 24, true);
            buttons.add(new Btn("gear", "⚙", GEAR, false, .065f, .10f, 20, true));
            place();
            return;
        }
        if (VrSettings.arms()) {
            add("jump", "Jump", Native.JUMP, false, .915f, .77f, 40, true);
            add("climb", "Climb", Native.CLIMB, false, .80f, .87f, 32, true);
            add("useR", "Use", Native.TRIGGER_R, false, .93f, .50f, 28, true);
            add("grabR", "Grab", Native.GRIP_R, true, .845f, .60f, 28, true);
            add("useL", "Use", Native.TRIGGER_L, false, .07f, .36f, 26, true);
            add("grabL", "Grab", Native.GRIP_L, true, .145f, .27f, 26, true);
        } else {
            add("fireR", "Trigger", Native.TRIGGER_R, false, .915f, .74f, 40, true);
            add("gripR", "Grip", Native.GRIP_R, true, .81f, .85f, 30, true);
            add("fireL", "Trigger", Native.TRIGGER_L, false, .07f, .36f, 30, true);
            add("gripL", "Grip", Native.GRIP_L, true, .15f, .25f, 28, true);
        }
        boolean sticks = !VrSettings.arms();   // arm games seldom use these: they wait under the dots
        add("a", "A", Native.A, false, sticks ? .85f : .73f, sticks ? .50f : .42f, 23, sticks);
        add("b", "B", Native.B, false, sticks ? .925f : .80f, sticks ? .40f : .33f, 23, sticks);
        add("x", "X", Native.X, false, sticks ? .77f : .73f, sticks ? .33f : .22f, 23, false);
        add("y", "Y", Native.Y, false, sticks ? .84f : .80f, sticks ? .23f : .13f, 23, false);
        add("menu", "Menu", Native.MENU, false, .60f, .09f, 21, false);
        add("clickL", "L3", Native.CLICK_L, false, .33f, .09f, 21, false);
        add("clickR", "R3", Native.CLICK_R, false, .67f, .09f, 21, false);
        buttons.add(new Btn("more", "•••", MORE, false, .53f, .075f, 18, true));
        buttons.add(new Btn("gear", "⚙", GEAR, false, .46f, .075f, 18, true));
        place();
    }
    /** Where the player put them. */
    private void place() {
        try {
            JSONObject o = new JSONObject(VrSettings.prefs.getString(layoutKey(), "{}"));
            for (Btn b : buttons) {
                JSONObject s = o.optJSONObject(b.id);
                if (s == null) continue;
                b.x = clamp((float) s.optDouble("x", b.x), 0, 1); b.y = clamp((float) s.optDouble("y", b.y), 0, 1); b.r = clamp((float) s.optDouble("r", b.r), 14, 80);
                b.shown = s.optBoolean("shown", b.shown) || b.bit == GEAR;
            }
        } catch (JSONException e) { android.util.Log.w(VrProvider.TAG, "the saved controls can't be read", e); }
        hint = SystemClock.uptimeMillis() + 9000;
        invalidate();
    }
    private String layoutKey() { return VrSettings.hands() ? "layout_hands" : VrSettings.arms() ? "layout_arms" : "layout_sticks"; }
    private void add(String id, String label, int bit, boolean latch, float x, float y, float r, boolean shown) { buttons.add(new Btn(id, label, bit, latch, x, y, r, shown)); }
    private void save() {
        JSONObject o = new JSONObject();
        try { for (Btn b : buttons) o.put(b.id, new JSONObject().put("x", b.x).put("y", b.y).put("r", b.r).put("shown", b.shown)); } catch (JSONException ignored) {}
        VrSettings.prefs.edit().putString(layoutKey(), o.toString()).apply();
    }
    private static float clamp(float v, float a, float b) { return Math.max(a, Math.min(b, v)); }
    private boolean visible(Btn b) { return b.shown || more || editing; }

    void letGo() {
        for (Btn b : buttons) if (b.on) { Native.press(b.bit, false); b.on = false; b.finger = -1; }
        fingers.clear();
        Native.release();
        invalidate();
    }
    void say(String s) { if (s == null ? status != null : !s.equals(status)) { status = s; postInvalidate(); } }

    // ---------------------------------------------------------------- fingers
    private Btn at(float x, float y) {
        Btn best = null; float near = 1e9f;
        for (Btn b : buttons) {
            if (!visible(b)) continue;
            float d = (float) Math.hypot(x - b.x * getWidth(), y - b.y * getHeight()) - b.r * dp;
            if (d < 9 * dp && d < near) { near = d; best = b; }
        }
        return best;
    }
    private float nx(float x) { return x / getWidth() * 2 - 1; }
    private float ny(float y) { return 1 - y / getHeight() * 2; }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (editing) return edit(e);
        int i = e.getActionIndex(), id = e.getPointerId(i);
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_POINTER_DOWN: down(id, e.getX(i), e.getY(i)); break;
            case MotionEvent.ACTION_MOVE:
                for (int k = 0; k < e.getPointerCount(); k++) { Finger f = fingers.get(e.getPointerId(k)); if (f != null) { moved(f, e.getX(k), e.getY(k)); if (f.what == BARE) Native.finger(e.getPointerId(k), 1, nx(e.getX(k)), ny(e.getY(k))); } }
                break;
            case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP: up(id, true); break;
            case MotionEvent.ACTION_CANCEL: while (fingers.size() > 0) up(fingers.keyAt(0), false); break;
        }
        invalidate();
        return true;
    }

    private void down(int id, float x, float y) {
        Finger f = new Finger();
        f.x0 = f.x = x; f.y0 = f.y = y; f.down = SystemClock.uptimeMillis();
        fingers.put(id, f);
        Btn b = at(x, y);
        if (b != null) {
            f.what = BUTTON; f.btn = b;
            if (b.bit == GEAR) { f.what = IDLE; menu(); }
            else if (b.bit == MORE) { f.what = IDLE; more = !more; }
            else if (b.latch) press(b, !b.on);
            else if (b.finger < 0) { b.finger = id; press(b, true); }
            return;
        }
        if (VrSettings.hands()) { f.what = BARE; Native.finger(id, 0, nx(x), ny(y)); return; }
        boolean stick = false;
        for (int k = 0; k < fingers.size(); k++) stick |= fingers.valueAt(k).what == STICK;
        if (!stick && x < getWidth() * .40f && y > getHeight() * .30f) { f.what = STICK; return; }
        f.what = LOOK;
        postDelayed(() -> hold(id, f), 230);
    }
    /** Still there and hasn't moved: that hand reaches out, and takes hold of what it touches. */
    private void hold(int id, Finger f) {
        if (fingers.get(id) != f || f.what != LOOK || far(f)) return;
        f.what = REACH; f.hand = f.x < getWidth() * .5f ? 0 : 1;
        Native.reach(f.hand, true, nx(f.x), ny(f.y));
        performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY);
        postDelayed(() -> { if (fingers.get(id) == f && f.what == REACH) { Btn b = grab(f.hand); if (b != null && !b.on) press(b, true); } }, 220);
        invalidate();
    }
    private Btn grab(int hand) { for (Btn b : buttons) if (b.bit == (hand == 0 ? Native.GRIP_L : Native.GRIP_R)) return b; return null; }
    private boolean far(Finger f) { return Math.hypot(f.x - f.x0, f.y - f.y0) > 11 * dp; }
    private void press(Btn b, boolean on) { b.on = on; Native.press(b.bit, on); invalidate(); }

    private void moved(Finger f, float x, float y) {
        float dx = x - f.x, dy = y - f.y;
        f.x = x; f.y = y;
        switch (f.what) {
            case STICK: {
                float r = 58 * dp, mx = x - f.x0, my = y - f.y0, l = (float) Math.hypot(mx, my);
                if (l > r) { f.x0 += mx * (1 - r / l); f.y0 += my * (1 - r / l); mx *= r / l; my *= r / l; }   // the stick follows a finger that goes further
                Native.move(mx / r, -my / r);
                break;
            }
            case LOOK:
                if (!far(f) && SystemClock.uptimeMillis() - f.down < 200) return;   // it may be a tap
                float k = .0052f / dp * 1.25f * VrSettings.lookSpeed();
                Native.look(-dx * k, -dy * k);
                break;
            case REACH: Native.reach(f.hand, true, nx(x), ny(y)); break;
            case BARE: break;                                  // in onTouchEvent, which knows its number
        }
    }
    private void up(int id, boolean real) {
        Finger f = fingers.get(id);
        fingers.remove(id);
        if (f == null) return;
        switch (f.what) {
            case STICK: Native.move(0, 0); break;
            case REACH: Native.reach(f.hand, false, 0, 0); break;
            case BARE: Native.finger(id, real ? 2 : 3, 0, 0); break;
            case BUTTON: if (!f.btn.latch && f.btn.finger == id) { f.btn.finger = -1; press(f.btn, false); } break;
            case LOOK:
                if (real && !far(f) && SystemClock.uptimeMillis() - f.down < 230) Native.tap(VrSettings.arms() && f.x < getWidth() * .5f ? 0 : 1, nx(f.x0), ny(f.y0));
                break;
        }
    }

    // ---------------------------------------------------------------- moving the buttons about
    private final RectF smaller = new RectF(), bigger = new RectF(), hide = new RectF(), reset = new RectF(), done = new RectF();
    private boolean edit(MotionEvent e) {
        float x = e.getX(), y = e.getY();
        if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
            if (done.contains(x, y)) { editing = false; chosen = null; save(); }
            else if (reset.contains(x, y)) { for (Btn b : buttons) { b.x = b.x0; b.y = b.y0; b.r = b.r0; b.shown = b.shown0; } chosen = null; }
            else if (chosen != null && smaller.contains(x, y)) chosen.r = clamp(chosen.r - 3, 14, 80);
            else if (chosen != null && bigger.contains(x, y)) chosen.r = clamp(chosen.r + 3, 14, 80);
            else if (chosen != null && chosen.bit != GEAR && hide.contains(x, y)) chosen.shown = !chosen.shown;
            else { chosen = at(x, y); if (chosen != null) { grabX = x - chosen.x * getWidth(); grabY = y - chosen.y * getHeight(); } invalidate(); return true; }
            grabX = Float.NaN;
        } else if (e.getActionMasked() == MotionEvent.ACTION_MOVE && chosen != null && !Float.isNaN(grabX)) {
            chosen.x = clamp((x - grabX) / getWidth(), .02f, .98f); chosen.y = clamp((y - grabY) / getHeight(), .04f, .96f);
        }
        invalidate();
        return true;
    }

    // ---------------------------------------------------------------- the menu
    private void menu() {
        letGo();
        boolean cam = VrSettings.camera(), arms = VrSettings.arms(), bare = VrSettings.hands();
        String[] behinds = {"Night sky", "Day sky", "Your room (camera)\nThe back camera's picture, as a headset shows it. Uses more battery."};
        String[] items = {
                "Play with: " + (cam ? "Camera VR (experimental)" : "Touch"),
                "Move by: " + (bare ? "bare hands" : arms ? "arms (push off floors and walls)" : "thumbstick"),
                "Look speed: " + Math.round(VrSettings.lookSpeed() * 100) + "%",
                "Picture: " + VrSettings.quality() + "p",
                "Smoothness: " + VrSettings.hz() + " pictures a second",
                "Vibration: " + (VrSettings.vibrate() ? "on" : "off"),
                "Edit controls", "How to play", "Background: " + behinds[VrSettings.behind()].split("\n")[0] };
        if (!VrSettings.showsRoom()) items = java.util.Arrays.copyOf(items, items.length - 1);
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert).setTitle("VR controls").setItems(items, (d, i) -> {
            switch (i) {
                case 0: pick("Play with", new String[]{"Touch\nEverything on the screen, no camera", "Camera VR (experimental)\nThe front camera follows your real hands"}, cam ? 1 : 0, n -> { VrSettings.prefs.edit().putString("play", n == 1 ? "camera" : "touch").apply(); overlay.playChanged(); }); break;
                case 1: {
                    String[] ways = {"sticks", "arms", "hands"}, all = {"Thumbstick\nMost VR games", "Arms\nGames where you push off the floor and climb with your hands", "Bare hands (from the next start)\nGames without controllers, where your hands take hold of things in front of you"};
                    int many = VrSettings.knowsHands() ? 3 : 2;
                    pick("Move by", java.util.Arrays.copyOf(all, many), bare ? 2 : arms ? 1 : 0, n -> {
                        boolean other = (n == 2) != bare;
                        VrSettings.prefs.edit().putString("walk", ways[n]).commit();
                        if (!other) overlay.playChanged();
                        else new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert).setMessage("Close the game and open it again: it only looks for hands or controllers when it starts.").setPositiveButton("OK", null).show();
                    });
                    break;
                }
                case 2: { float[] v = {.5f, .75f, 1, 1.35f, 1.75f, 2.25f}; String[] s = new String[v.length]; int now = 2; for (int k = 0; k < v.length; k++) { s[k] = Math.round(v[k] * 100) + "%"; if (v[k] == VrSettings.lookSpeed()) now = k; } pick("Look speed", s, now, n -> { VrSettings.prefs.edit().putFloat("look", v[n]).apply(); VrSettings.apply(); }); break; }
                case 3: { int[] v = {720, 900, 1080, 1440}; pick("Picture (from the next start)", new String[]{"720p, fastest", "900p", "1080p", "1440p, sharpest"}, index(v, VrSettings.quality()), n -> { VrSettings.prefs.edit().putInt("quality", v[n]).apply(); }); break; }
                case 4: { int[] v = {60, 90, 120}; pick("Pictures a second", new String[]{"60, coolest", "90", "120"}, index(v, VrSettings.hz()), n -> { VrSettings.prefs.edit().putInt("hz", v[n]).apply(); VrSettings.apply(); }); break; }
                case 5: VrSettings.prefs.edit().putBoolean("vibrate", !VrSettings.vibrate()).apply(); break;
                case 6: editing = true; more = false; chosen = null; invalidate(); break;
                case 7: help(); break;
                case 8: pick("Background", behinds, VrSettings.behind(), n -> { VrSettings.prefs.edit().putInt("behind", n).apply(); VrSettings.apply(); overlay.roomChanged(); }); break;
            }
        }).setNegativeButton("Close", null).show();
    }
    private static int index(int[] v, int x) { for (int i = 0; i < v.length; i++) if (v[i] == x) return i; return 0; }
    private interface Picked { void at(int n); }
    private void pick(String title, String[] what, int now, Picked p) {
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert).setTitle(title)
                .setSingleChoiceItems(what, now, (d, n) -> { d.dismiss(); p.at(n); invalidate(); }).setNegativeButton("Cancel", null).show();
    }
    private void help() {
        String bare = "On the cube\nDrag with one finger: your hand takes it and carries it.\nTwo fingers, apart or together: both hands take it and stretch or shrink what is inside.\n\nBeside the cube\nDrag with one finger: go round it, or look from above.\nTwo fingers, apart or together: nearer or further away. Two fingers side by side: push the view along.\n\nTap a button to press it. Menu opens the game's own menu.";
        String s = VrSettings.hands() ? bare : "Move: drag on the left.\nLook: drag anywhere else.\nTouch or click something: tap it.\nPick something up: hold your finger on it. It stays in that hand until you tap Grab for that side.\n\n"
                + (VrSettings.arms() ? "Jump: Jump. Push the stick as well to leap that way.\nClimb: face a wall and hold Climb.\n" : "")
                + "The buttons on the left are the left hand, those on the right the right hand. ••• shows the rest.";
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert).setTitle("How to play").setMessage(s).setPositiveButton("OK", null).show();
    }

    // ---------------------------------------------------------------- drawing
    @Override protected void onDraw(Canvas c) {
        int w = getWidth(), h = getHeight();
        if (editing) c.drawColor(0x66000000);
        for (int i = 0; i < fingers.size(); i++) {
            Finger f = fingers.valueAt(i);
            if (f.what == STICK) {
                line.setColor(0x66FFFFFF); c.drawCircle(f.x0, f.y0, 58 * dp, line);
                fill.setColor(0x44FFFFFF); c.drawCircle(f.x, f.y, 25 * dp, fill);
            } else if (f.what == REACH) { line.setColor(0xAAFFFFFF); c.drawCircle(f.x, f.y, 30 * dp, line); }
        }
        for (Btn b : buttons) {
            if (!visible(b)) continue;
            float x = b.x * w, y = b.y * h, r = b.r * dp;
            boolean faint = editing && !b.shown;
            fill.setColor(b.on ? 0x88FFFFFF : faint ? 0x14FFFFFF : 0x30000000); c.drawCircle(x, y, r, fill);
            line.setColor(b == chosen ? 0xFFFFC857 : faint ? 0x33FFFFFF : 0x66FFFFFF); c.drawCircle(x, y, r, line);
            text.setTextSize(Math.min(r * .62f, 15 * dp) * (b.label.length() > 5 ? .8f : 1));
            text.setColor(b.on ? Color.BLACK : faint ? 0x66FFFFFF : 0xCCFFFFFF);
            c.drawText(b.on && b.latch ? "Drop" : b.label, x, y - (text.ascent() + text.descent()) / 2, text);
        }
        text.setTextSize(14 * dp);
        if (editing) {
            float y = h * .5f, bw = 86 * dp, bh = 42 * dp, gap = 8 * dp; int n = 5;
            RectF[] at = {smaller, bigger, hide, reset, done};
            String[] s = {"Smaller", "Bigger", chosen != null && !chosen.shown ? "Show" : "Hide", "Reset", "Done"};
            float x = w / 2f - (n * bw + (n - 1) * gap) / 2;
            for (int i = 0; i < n; i++, x += bw + gap) {
                at[i].set(x, y, x + bw, y + bh);
                boolean usable = i > 2 || chosen != null;
                fill.setColor(i == 4 ? 0xEEFFC857 : usable ? 0xCC2B2F36 : 0x552B2F36); c.drawRoundRect(at[i], 10 * dp, 10 * dp, fill);
                text.setColor(i == 4 ? Color.BLACK : usable ? Color.WHITE : 0x66FFFFFF); c.drawText(s[i], at[i].centerX(), at[i].centerY() - (text.ascent() + text.descent()) / 2, text);
            }
            text.setColor(Color.WHITE); c.drawText("Drag a button to move it. Tap one to change its size or hide it.", w / 2f, y - 14 * dp, text);
            return;
        }
        String s = status;
        if (s == null && SystemClock.uptimeMillis() < hint) { s = VrSettings.hands() ? "On the cube: drag it, or stretch it with two fingers   ·   Beside it: turn the view" : "Left: move   ·   Drag: look   ·   Tap: touch   ·   Hold: pick up"; postInvalidateDelayed(1000); }
        if (s != null) {
            float half = text.measureText(s) / 2 + 14 * dp, y = h - 26 * dp;
            fill.setColor(0x88000000); c.drawRoundRect(w / 2f - half, y - 17 * dp, w / 2f + half, y + 13 * dp, 15 * dp, 15 * dp, fill);
            text.setColor(0xEEFFFFFF); c.drawText(s, w / 2f, y + 3 * dp, text);
        }
    }
}
