package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.FormView;
import com.hcode91.pocketkiln.j2me.J2me;

/**
 * A full-screen list to pick from. Shown as a form (FormView) whose buttons are its elements and then its commands:
 * picking an element selects it and, for an IMPLICIT list, sends SELECT_COMMAND (or the one set) to its listener.
 */
public class List extends Screen implements Choice {
    public static final Command SELECT_COMMAND = new Command("", Command.SCREEN, 0);
    private final ChoiceElements e;
    private Command select = SELECT_COMMAND;
    private int fit;

    public List(String title, int listType) { this(title, listType, null, null); }
    public List(String title, int listType, String[] stringElements, Image[] imageElements) {
        setTitle(title);
        e = new ChoiceElements(listType, stringElements, imageElements);
    }

    public void setSelectCommand(Command c) { select = c == null ? SELECT_COMMAND : c; }
    @Override public int size() { return e.text.size(); }
    @Override public String getString(int n) { return e.text.get(n); }
    @Override public Image getImage(int n) { return e.images.get(n); }
    @Override public int append(String s, Image i) { int n = e.append(s, i); refresh(); return n; }
    @Override public void insert(int n, String s, Image i) { e.insert(n, s, i); refresh(); }
    @Override public void delete(int n) { e.delete(n); refresh(); }
    @Override public void deleteAll() { e.clear(); refresh(); }
    @Override public void set(int n, String s, Image i) { e.text.set(n, s); e.images.set(n, i); refresh(); }
    @Override public boolean isSelected(int n) { return e.selected.get(n); }
    @Override public int getSelectedIndex() { return e.selectedIndex(); }
    @Override public int getSelectedFlags(boolean[] a) { return e.flags(a); }
    @Override public void setSelectedIndex(int n, boolean on) { e.select(n, on); }
    @Override public void setSelectedFlags(boolean[] a) { e.setFlags(a); }
    @Override public void setFitPolicy(int p) { fit = p; }
    @Override public int getFitPolicy() { return fit; }
    @Override public void setFont(int n, Font f) {}
    @Override public Font getFont(int n) { return Font.getDefaultFont(); }

    private void refresh() { if (isShown()) shownChanged(true); }

    @Override
    void shownChanged(boolean shown) {
        if (!shown) { J2me.platform.hideForm(); return; }
        FormView v = new FormView();
        v.title = getTitle();
        final int n = e.text.size();
        for (String s : e.text) v.commands.add(s);
        final java.util.List<Command> cmds = new java.util.ArrayList<>(commands);
        for (Command c : cmds) v.commands.add(c.getLabel());
        v.done = (texts, picked) -> {
            Display d = Display.current();
            if (d == null) return;
            d.post(() -> {
                if (picked >= 0 && picked < n) {
                    e.select(picked, e.type != MULTIPLE || !e.selected.get(picked));
                    if (e.type == IMPLICIT && listener != null) listener.commandAction(select, this);
                    else if (e.type != IMPLICIT) refresh();
                } else if (picked >= n && picked - n < cmds.size() && listener != null) listener.commandAction(cmds.get(picked - n), this);
            });
        };
        J2me.platform.showForm(v);
    }
}
