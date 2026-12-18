package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.FormView;
import com.hcode91.pocketkiln.j2me.J2me;

/**
 * A message screen: shown as a form (FormView) with its picture, text and commands as buttons. With commands of its
 * own and a listener, the one picked goes to the listener (the game decides what comes next); otherwise it goes to
 * the screen after it, when dismissed or when its time is up.
 */
public class Alert extends Screen {
    public static final int FOREVER = -2;
    public static final Command DISMISS_COMMAND = new Command("OK", Command.OK, 0);
    private String text;
    private Image image;
    private AlertType type;
    private int timeout = getDefaultTimeout();
    Displayable next;   // where to go after it (Display.setCurrent)
    private int showing;   // counts showings, so an old timer doesn't dismiss a newer one

    public Alert(String title) { this(title, null, null, null); }
    public Alert(String title, String text, Image image, AlertType type) { setTitle(title); this.text = text; this.image = image; this.type = type; }
    public int getDefaultTimeout() { return 2000; }
    public void setTimeout(int t) { timeout = t; }
    public int getTimeout() { return timeout; }
    public void setString(String s) { text = s; refresh(); }
    public String getString() { return text; }
    public void setImage(Image i) { image = i; refresh(); }
    public Image getImage() { return image; }
    public void setType(AlertType t) { type = t; }
    public AlertType getType() { return type; }
    public void setIndicator(Gauge g) {}
    public Gauge getIndicator() { return null; }

    private boolean ownCommands() { return !commands.isEmpty() && listener != null; }
    private void refresh() { if (isShown()) shownChanged(true); }

    private void dismiss() {
        Display d = Display.current();
        if (d == null || d.getCurrent() != this) return;
        if (listener != null && commands.isEmpty()) { listener.commandAction(DISMISS_COMMAND, this); return; }
        if (next != null && next != this) d.setCurrent(next);
    }

    @Override
    void shownChanged(boolean shown) {
        if (!shown) { J2me.platform.hideForm(); return; }
        final int me = ++showing;
        FormView v = new FormView();
        v.title = getTitle();
        if (image != null) v.picture(image.px, image.w * image.s, image.h * image.s);
        if (text != null) v.text(null, text);
        final java.util.List<Command> cmds = new java.util.ArrayList<>(commands);
        if (cmds.isEmpty()) v.commands.add(DISMISS_COMMAND.getLabel());
        else for (Command c : cmds) v.commands.add(c.getLabel());
        v.done = (texts, picked) -> {
            Display d = Display.current();
            if (d == null) return;
            d.post(() -> {
                if (showing != me) return;
                if (picked >= 0 && picked < cmds.size() && listener != null) listener.commandAction(cmds.get(picked), this);
                else dismiss();
            });
        };
        J2me.platform.showForm(v);
        if (timeout != FOREVER && !ownCommands()) {
            final int wait = Math.max(0, timeout);
            Thread t = new Thread(() -> {
                try { Thread.sleep(wait); } catch (InterruptedException e) { return; }
                Display d = Display.current();
                if (d != null) d.post(() -> { if (showing == me) dismiss(); });
            }, "alert");
            t.setDaemon(true);
            t.start();
        }
    }
}
