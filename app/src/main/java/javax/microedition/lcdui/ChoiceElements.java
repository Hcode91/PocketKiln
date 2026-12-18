package javax.microedition.lcdui;

import java.util.ArrayList;

/** The elements of a List or ChoiceGroup, and which are selected. */
final class ChoiceElements {
    final ArrayList<String> text = new ArrayList<>();
    final ArrayList<Image> images = new ArrayList<>();
    final ArrayList<Boolean> selected = new ArrayList<>();
    final int type;

    ChoiceElements(int type, String[] s, Image[] im) {
        this.type = type;
        if (s != null) for (int k = 0; k < s.length; k++) append(s[k], im != null && k < im.length ? im[k] : null);
    }
    int append(String s, Image i) { insert(text.size(), s, i); return text.size() - 1; }
    void insert(int n, String s, Image i) {
        text.add(n, s); images.add(n, i); selected.add(n, false);
        if (type != Choice.MULTIPLE && selectedIndex() < 0) selected.set(0, true);
    }
    void delete(int n) { text.remove(n); images.remove(n); selected.remove(n); if (type != Choice.MULTIPLE && !text.isEmpty() && selectedIndex() < 0) selected.set(0, true); }
    void clear() { text.clear(); images.clear(); selected.clear(); }
    int selectedIndex() { if (type == Choice.MULTIPLE) return -1; for (int k = 0; k < selected.size(); k++) if (selected.get(k)) return k; return -1; }
    void select(int n, boolean on) {
        if (type == Choice.MULTIPLE) { selected.set(n, on); return; }
        if (!on) return;
        for (int k = 0; k < selected.size(); k++) selected.set(k, k == n);
    }
    int flags(boolean[] out) { int c = 0; for (int k = 0; k < selected.size() && k < out.length; k++) { out[k] = selected.get(k); if (out[k]) c++; } return c; }
    void setFlags(boolean[] in) { for (int k = 0; k < selected.size() && k < in.length; k++) selected.set(k, in[k]); }
}
