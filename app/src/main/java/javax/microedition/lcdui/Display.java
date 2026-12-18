package javax.microedition.lcdui;

import javax.microedition.midlet.MIDlet;

import java.util.concurrent.LinkedBlockingQueue;

/**
 * The game's screen. Key presses, showing and hiding, and repaints of a plain Canvas all happen one at a time on the
 * runtime's event thread, as on a phone.
 */
public class Display {
    private static Display instance;
    private Displayable current;
    volatile boolean shown = true;
    private final LinkedBlockingQueue<Runnable> queue = new LinkedBlockingQueue<>();
    private final Thread events;

    private Display() {
        events = new Thread(() -> {
            while (true) {
                Runnable r;
                try { r = queue.take(); } catch (InterruptedException e) { return; }
                try { r.run(); } catch (Throwable t) { t.printStackTrace(); }
            }
        }, "j2me-events");
        events.setDaemon(true);
        events.start();
    }

    public static synchronized Display getDisplay(MIDlet m) {
        if (instance == null) instance = new Display();
        return instance;
    }

    /** The game's display, once it has asked for it. */
    public static synchronized Display current() { return instance; }

    public Displayable getCurrent() { return current; }

    public void setCurrent(Displayable next) {
        if (next == null) return;
        post(() -> {
            Displayable old = current;
            // an alert shown on its own goes back to the screen before it
            if (next instanceof Alert && ((Alert) next).next == null && old != next) ((Alert) next).next = old;
            if (old == next) return;
            current = next;
            if (old != null) old.shownChanged(false);
            if (shown) next.shownChanged(true);
        });
    }

    public void setCurrent(Alert a, Displayable next) {
        if (a == null) { setCurrent(next); return; }
        a.next = next;
        setCurrent(a);
    }

    public boolean isColor() { return true; }
    public int numColors() { return 1 << 16; }
    public int numAlphaLevels() { return 256; }
    public boolean flashBacklight(int ms) { return false; }
    public boolean vibrate(int ms) { return false; }
    public void callSerially(Runnable r) { post(r); }

    void post(Runnable r) { queue.add(r); }
    boolean onEventThread() { return Thread.currentThread() == events; }

    /** Runs [r] on the event thread and waits for it (at once when already there). */
    void runAndWait(Runnable r) {
        if (onEventThread()) { r.run(); return; }
        final Object done = new Object();
        final boolean[] ran = {false};
        post(() -> { try { r.run(); } finally { synchronized (done) { ran[0] = true; done.notifyAll(); } } });
        synchronized (done) {
            while (!ran[0]) try { done.wait(); } catch (InterruptedException e) { return; }
        }
    }

    // ---- from the runtime ----

    public void key(int code, boolean down) {
        post(() -> { Displayable d = current; if (d != null) d.keyEvent(code, down); });
    }

    public void pointer(int type, int x, int y) {
        post(() -> { Displayable d = current; if (d != null) d.pointerEvent(type, x, y); });
    }

    public void visible(boolean on) {
        post(() -> {
            if (shown == on) return;
            shown = on;
            Displayable d = current;
            if (d != null) d.shownChanged(on);
        });
    }
}
