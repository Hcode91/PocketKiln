package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.FormView;
import com.hcode91.pocketkiln.j2me.J2me;

import java.util.ArrayList;
import java.util.List;

/**
 * A J2ME form: shown by the platform over the game (a dialog with its pictures, text and text boxes, and a button for
 * each command); picking a command fills in the text fields and tells the game, on the event thread, as a phone does.
 */
public class Form extends Screen {
    private final List<Item> items = new ArrayList<>();

    public Form(String title) { setTitle(title); }
    public Form(String title, Item[] items) { this(title); if (items != null) for (Item i : items) append(i); }

    public int append(Item item) { items.add(item); return items.size() - 1; }
    public int append(String s) { return append(new StringItem(null, s)); }
    public int append(Image img) { return append(new ImageItem(null, img, 0, null)); }
    public void insert(int n, Item item) { items.add(n, item); }
    public void delete(int n) { items.remove(n); }
    public void deleteAll() { items.clear(); }
    public void set(int n, Item item) { items.set(n, item); }
    public Item get(int n) { return items.get(n); }
    public int size() { return items.size(); }
    public void setItemStateListener(ItemStateListener l) {}

    @Override
    void shownChanged(boolean shown) {
        if (!shown) { J2me.platform.hideForm(); return; }
        FormView v = new FormView();
        v.title = getTitle();
        final List<TextField> fields = new ArrayList<>();
        for (Item i : items) {
            if (i instanceof ImageItem) {
                Image im = ((ImageItem) i).getImage();
                if (im != null) v.picture(im.px, im.w * im.s, im.h * im.s);
            } else if (i instanceof StringItem) v.text(i.getLabel(), ((StringItem) i).getText());
            else if (i instanceof ChoiceGroup) v.text(i.getLabel(), ((ChoiceGroup) i).shownText());
            else if (i instanceof Gauge) v.text(i.getLabel(), ((Gauge) i).shownText());
            else if (i instanceof DateField) v.text(i.getLabel(), ((DateField) i).shownText());
            else if (i instanceof TextField) {
                TextField t = (TextField) i;
                fields.add(t);
                v.field(t.getLabel(), t.getString(), t.getMaxSize(), t.getConstraints());
            }
        }
        final List<Command> cmds = new ArrayList<>(commands);
        for (Command c : cmds) v.commands.add(c.getLabel());
        v.done = (texts, command) -> {
            Display d = Display.current();
            if (d == null) return;
            d.post(() -> {
                for (int k = 0; k < fields.size() && k < texts.length; k++) fields.get(k).setString(texts[k]);
                if (command >= 0 && command < cmds.size() && listener != null) listener.commandAction(cmds.get(command), this);
            });
        };
        J2me.platform.showForm(v);
    }
}
