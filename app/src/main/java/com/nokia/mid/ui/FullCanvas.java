package com.nokia.mid.ui;

/** Nokia's full-screen canvas (Series 40 / 60 games): a Canvas with no soft-key labels, its keys' codes named. */
public abstract class FullCanvas extends javax.microedition.lcdui.Canvas {
    public static final int KEY_SOFTKEY1 = -6, KEY_SOFTKEY2 = -7, KEY_SOFTKEY3 = -5, KEY_SEND = -10, KEY_END = -11,
        KEY_UP_ARROW = -1, KEY_DOWN_ARROW = -2, KEY_LEFT_ARROW = -3, KEY_RIGHT_ARROW = -4;
    protected FullCanvas() {}
    /** A FullCanvas has no commands (Nokia's throws here; the games don't rely on that). */
    @Override public void addCommand(javax.microedition.lcdui.Command c) {}
    @Override public void setCommandListener(javax.microedition.lcdui.CommandListener l) {}
}
