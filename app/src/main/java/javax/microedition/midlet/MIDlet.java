package javax.microedition.midlet;

import com.hcode91.pocketkiln.j2me.J2me;

/** A J2ME game's main class (PocketKiln's J2ME runtime). */
public abstract class MIDlet {
    protected MIDlet() {}

    protected abstract void startApp() throws MIDletStateChangeException;
    protected abstract void pauseApp();
    protected abstract void destroyApp(boolean unconditional) throws MIDletStateChangeException;

    public final String getAppProperty(String key) {
        return J2me.platform == null ? null : J2me.platform.appProperty(key);
    }

    public final void notifyDestroyed() {
        if (J2me.platform != null) J2me.platform.exit();
    }

    public final void notifyPaused() {}
    public final void resumeRequest() {}
    public final boolean platformRequest(String url) { return false; }
    public final int checkPermission(String permission) { return 1; }

    // ---- for the runtime: the protected life cycle, called from outside the package ----

    public static void start(MIDlet m) throws MIDletStateChangeException { m.startApp(); }
    public static void pause(MIDlet m) { m.pauseApp(); }
    public static void destroy(MIDlet m) {
        try { m.destroyApp(true); } catch (Throwable ignored) {}
    }
}
