package javax.microedition.lcdui;

/** Choices on a Form (shown there as text: the selected one). */
public class ChoiceGroup extends Item implements Choice {
    private final ChoiceElements e;
    private int fit;

    public ChoiceGroup(String label, int choiceType) { this(label, choiceType, null, null); }
    public ChoiceGroup(String label, int choiceType, String[] stringElements, Image[] imageElements) {
        super(label);
        e = new ChoiceElements(choiceType, stringElements, imageElements);
    }
    @Override public int size() { return e.text.size(); }
    @Override public String getString(int n) { return e.text.get(n); }
    @Override public Image getImage(int n) { return e.images.get(n); }
    @Override public int append(String s, Image i) { return e.append(s, i); }
    @Override public void insert(int n, String s, Image i) { e.insert(n, s, i); }
    @Override public void delete(int n) { e.delete(n); }
    @Override public void deleteAll() { e.clear(); }
    @Override public void set(int n, String s, Image i) { e.text.set(n, s); e.images.set(n, i); }
    @Override public boolean isSelected(int n) { return e.selected.get(n); }
    @Override public int getSelectedIndex() { return e.selectedIndex(); }
    @Override public int getSelectedFlags(boolean[] a) { return e.flags(a); }
    @Override public void setSelectedIndex(int n, boolean on) { e.select(n, on); }
    @Override public void setSelectedFlags(boolean[] a) { e.setFlags(a); }
    @Override public void setFitPolicy(int p) { fit = p; }
    @Override public int getFitPolicy() { return fit; }
    @Override public void setFont(int n, Font f) {}
    @Override public Font getFont(int n) { return Font.getDefaultFont(); }

    String shownText() {
        StringBuilder b = new StringBuilder();
        for (int k = 0; k < e.text.size(); k++) if (e.selected.get(k)) { if (b.length() > 0) b.append(", "); b.append(e.text.get(k)); }
        return b.toString();
    }
}
