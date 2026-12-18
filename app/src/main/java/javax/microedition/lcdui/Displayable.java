package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.J2me;

/** Something a J2ME game shows full screen. Only Canvas and GameCanvas are drawn by PocketKiln's runtime. */
public abstract class Displayable {
    private String title;
    CommandListener listener;
    final java.util.List<Command> commands = new java.util.ArrayList<>();

    Displayable() {}

    public int getWidth() { return J2me.screenW; }
    public int getHeight() { return J2me.screenH; }
    public boolean isShown() { Display d = Display.current(); return d != null && d.getCurrent() == this && d.shown; }
    public String getTitle() { return title; }
    public void setTitle(String s) { title = s; }
    public Ticker getTicker() { return null; }
    public void setTicker(Ticker t) {}
    public void addCommand(Command c) { if (!commands.contains(c)) commands.add(c); }
    public void removeCommand(Command c) { commands.remove(c); }
    public void setCommandListener(CommandListener l) { listener = l; }
    protected void sizeChanged(int w, int h) {}

    /** Shown or hidden on the screen (event thread). */
    void shownChanged(boolean shown) {}
    /** A key (event thread). */
    void keyEvent(int code, boolean down) {}
    void pointerEvent(int type, int x, int y) {}
}
