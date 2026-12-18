package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.J2me;

/** A J2ME game screen the game draws itself, full screen. */
public abstract class Canvas extends Displayable {
    public static final int UP = 1, DOWN = 6, LEFT = 2, RIGHT = 5, FIRE = 8, GAME_A = 9, GAME_B = 10, GAME_C = 11, GAME_D = 12;
    public static final int KEY_NUM0 = 48, KEY_NUM1 = 49, KEY_NUM2 = 50, KEY_NUM3 = 51, KEY_NUM4 = 52, KEY_NUM5 = 53,
        KEY_NUM6 = 54, KEY_NUM7 = 55, KEY_NUM8 = 56, KEY_NUM9 = 57, KEY_STAR = 42, KEY_POUND = 35;

    /** The key codes of the phone the game was made for: the d-pad and its centre (Siemens by default). */
    public static int codeUp = -59, codeDown = -60, codeLeft = -61, codeRight = -62, codeFire = -26;
    /** The phone's soft keys: with commands on the screen they choose them, as the phone showed them over these keys. */
    public static int codeSoftLeft = -1, codeSoftRight = -4;

    private Image screen;
    private volatile boolean paintPending;

    protected Canvas() {}

    protected abstract void paint(Graphics g);

    public boolean isDoubleBuffered() { return true; }
    public boolean hasPointerEvents() { return J2me.touch; }
    public boolean hasPointerMotionEvents() { return J2me.touch; }
    public boolean hasRepeatEvents() { return false; }
    public void setFullScreenMode(boolean on) {}

    public int getGameAction(int code) {
        if (code == codeUp || code == KEY_NUM2) return UP;
        if (code == codeDown || code == KEY_NUM8) return DOWN;
        if (code == codeLeft || code == KEY_NUM4) return LEFT;
        if (code == codeRight || code == KEY_NUM6) return RIGHT;
        if (code == codeFire || code == KEY_NUM5) return FIRE;
        if (code == KEY_NUM7) return GAME_A;
        if (code == KEY_NUM9) return GAME_B;
        if (code == KEY_STAR) return GAME_C;
        if (code == KEY_POUND) return GAME_D;
        return 0;
    }

    public int getKeyCode(int action) {
        switch (action) {
            case UP: return codeUp;
            case DOWN: return codeDown;
            case LEFT: return codeLeft;
            case RIGHT: return codeRight;
            case FIRE: return codeFire;
            case GAME_A: return KEY_NUM7;
            case GAME_B: return KEY_NUM9;
            case GAME_C: return KEY_STAR;
            case GAME_D: return KEY_POUND;
            default: return 0;
        }
    }

    public String getKeyName(int code) { return code >= 32 && code < 127 ? String.valueOf((char) code) : "Key " + code; }

    protected void keyPressed(int code) {}
    protected void keyReleased(int code) {}
    protected void keyRepeated(int code) {}
    protected void pointerPressed(int x, int y) {}
    protected void pointerReleased(int x, int y) {}
    protected void pointerDragged(int x, int y) {}
    protected void showNotify() {}
    protected void hideNotify() {}

    public final void repaint() { repaint(0, 0, getWidth(), getHeight()); }

    public final void repaint(int x, int y, int w, int h) {
        Display d = Display.current();
        if (d == null || paintPending) return;
        paintPending = true;
        d.post(this::paintNow);
    }

    public final void serviceRepaints() {
        Display d = Display.current();
        if (d == null || !paintPending) return;
        d.runAndWait(() -> { if (paintPending) paintNow(); });
    }

    private void paintNow() {
        paintPending = false;
        if (!isShown()) return;
        if (screen == null) screen = Image.createImage(getWidth(), getHeight());
        Graphics g = new Graphics(screen);
        paint(g);
        J2me.platform.present(screen.px, screen.w * screen.s, screen.h * screen.s);
    }

    @Override
    void keyEvent(int code, boolean down) {
        // a soft key while the screen has commands: the command shown over it (Nokia's way: the right one takes Back,
        // Exit, Cancel or Stop; the left the rest, the most important first)
        if ((code == codeSoftLeft || code == codeSoftRight) && listener != null && !commands.isEmpty()) {
            if (down) {
                Command c = softCommand(code == codeSoftRight);
                if (c != null) { listener.commandAction(c, this); return; }
            } else if (softCommand(code == codeSoftRight) != null) return;
        }
        javax.microedition.lcdui.game.GameCanvas.keyState(this, code, down);
        if (down) keyPressed(code); else keyReleased(code);
    }

    private Command softCommand(boolean right) {
        Command best = null;
        for (Command c : commands) {
            int t = c.getCommandType();
            boolean negative = t == Command.BACK || t == Command.EXIT || t == Command.CANCEL || t == Command.STOP;
            if (negative != right) continue;
            if (best == null || c.getPriority() < best.getPriority()) best = c;
        }
        // one command only: whichever soft key is pressed
        if (best == null && commands.size() == 1) best = commands.get(0);
        return best;
    }

    @Override
    void pointerEvent(int type, int x, int y) {
        if (type == 0) pointerPressed(x, y); else if (type == 1) pointerDragged(x, y); else pointerReleased(x, y);
    }

    @Override
    void shownChanged(boolean shown) {
        if (shown) { showNotify(); repaint(); } else hideNotify();
    }
}
