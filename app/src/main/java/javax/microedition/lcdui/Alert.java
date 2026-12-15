package javax.microedition.lcdui;

/** A J2ME message screen: not drawn by PocketKiln's runtime (the game carries on with the screen after it). */
public class Alert extends Screen {
    public static final int FOREVER = -2;
    public Alert(String title) { setTitle(title); }
    public Alert(String title, String text, Image image, AlertType type) { setTitle(title); }
    public void setTimeout(int t) {}
    public int getTimeout() { return FOREVER; }
    public void setString(String s) {}
}
