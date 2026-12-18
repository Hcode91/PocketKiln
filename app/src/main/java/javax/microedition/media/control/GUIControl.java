package javax.microedition.media.control;

/** A control with something to show. */
public interface GUIControl extends javax.microedition.media.Control {
    int USE_GUI_PRIMITIVE = 0;
    Object initDisplayMode(int mode, Object arg);
}
