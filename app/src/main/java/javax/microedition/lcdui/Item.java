package javax.microedition.lcdui;

/** Something on a Form. */
public abstract class Item {
    public static final int LAYOUT_DEFAULT = 0, LAYOUT_LEFT = 1, LAYOUT_RIGHT = 2, LAYOUT_CENTER = 3, LAYOUT_TOP = 0x10,
        LAYOUT_BOTTOM = 0x20, LAYOUT_VCENTER = 0x30, LAYOUT_NEWLINE_BEFORE = 0x100, LAYOUT_NEWLINE_AFTER = 0x200,
        PLAIN = 0, HYPERLINK = 1, BUTTON = 2;
    private String label;
    Item(String label) { this.label = label; }
    public String getLabel() { return label; }
    public void setLabel(String s) { label = s; }
    public int getLayout() { return 0; }
    public void setLayout(int l) {}
}
