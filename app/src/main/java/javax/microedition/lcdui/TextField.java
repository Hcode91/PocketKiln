package javax.microedition.lcdui;

/** A text box on a Form: the platform's own text entry, its text given back when a command is picked. */
public class TextField extends Item {
    public static final int ANY = 0, EMAILADDR = 1, NUMERIC = 2, PHONENUMBER = 3, URL = 4, DECIMAL = 5,
        PASSWORD = 0x10000, UNEDITABLE = 0x20000, SENSITIVE = 0x40000, NON_PREDICTIVE = 0x80000,
        INITIAL_CAPS_WORD = 0x100000, INITIAL_CAPS_SENTENCE = 0x200000, CONSTRAINT_MASK = 0xFFFF;
    private String text;
    private int max, constraints;
    public TextField(String label, String text, int maxSize, int constraints) {
        super(label); this.max = maxSize; this.constraints = constraints; setString(text);
    }
    public String getString() { return text; }
    public void setString(String t) { text = t == null ? "" : t.length() > max ? t.substring(0, max) : t; }
    public int getChars(char[] data) { text.getChars(0, text.length(), data, 0); return text.length(); }
    public void setChars(char[] data, int off, int len) { setString(data == null ? "" : new String(data, off, len)); }
    public void insert(String s, int pos) { setString(text.substring(0, pos) + s + text.substring(pos)); }
    public void insert(char[] d, int off, int len, int pos) { insert(new String(d, off, len), pos); }
    public void delete(int off, int len) { setString(text.substring(0, off) + text.substring(off + len)); }
    public int getMaxSize() { return max; }
    public int setMaxSize(int m) { max = m; setString(text); return m; }
    public int size() { return text.length(); }
    public int getCaretPosition() { return text.length(); }
    public void setConstraints(int c) { constraints = c; }
    public int getConstraints() { return constraints; }
    public void setInitialInputMode(String m) {}
}
