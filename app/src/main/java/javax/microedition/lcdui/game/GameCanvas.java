package javax.microedition.lcdui.game;

import com.hcode91.pocketkiln.j2me.J2me;

import javax.microedition.lcdui.Canvas;
import javax.microedition.lcdui.Graphics;
import javax.microedition.lcdui.Image;

/** A J2ME game screen with its own off-screen picture, which flushGraphics() shows. */
public abstract class GameCanvas extends Canvas {
    public static final int UP_PRESSED = 1 << UP, DOWN_PRESSED = 1 << DOWN, LEFT_PRESSED = 1 << LEFT,
        RIGHT_PRESSED = 1 << RIGHT, FIRE_PRESSED = 1 << FIRE, GAME_A_PRESSED = 1 << GAME_A, GAME_B_PRESSED = 1 << GAME_B,
        GAME_C_PRESSED = 1 << GAME_C, GAME_D_PRESSED = 1 << GAME_D;

    private final Image buffer;
    private final boolean suppress;
    private volatile int held, latched;

    protected GameCanvas(boolean suppressKeyEvents) {
        suppress = suppressKeyEvents;
        buffer = Image.createImage(getWidth(), getHeight());
    }

    protected Graphics getGraphics() { return buffer.getGraphics(); }

    public void flushGraphics() {
        if (!isShown()) return;
        J2me.platform.present(javax.microedition.lcdui.ImageAccess.pixels(buffer), buffer.getWidth() * J2me.scale, buffer.getHeight() * J2me.scale);
    }

    public void flushGraphics(int x, int y, int w, int h) { flushGraphics(); }

    public int getKeyStates() {
        int s = held | latched;
        latched = 0;
        return s;
    }

    public void paint(Graphics g) { g.drawImage(buffer, 0, 0, Graphics.TOP | Graphics.LEFT); }

    void keyBits(int code, boolean down) {
        int a = getGameAction(code);
        if (a == 0) return;
        int bit = 1 << a;
        if (down) { held |= bit; latched |= bit; } else held &= ~bit;
    }

    /** Called by the runtime for every key, before the game's own key handlers. */
    public static void keyState(Canvas c, int code, boolean down) {
        if (c instanceof GameCanvas) ((GameCanvas) c).keyBits(code, down);
    }

    boolean suppressed() { return suppress; }
}
