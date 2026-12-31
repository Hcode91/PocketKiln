package com.hcode91.pocketkiln.relic;

import android.content.Context;

/** Lets the rest of PocketKiln tell its own converted games from other apps. */
public final class GameKeys {
    /** The certificate converted games are signed with on this phone. */
    public static byte[] certificate(Context c) throws Exception { return GameSigner.deviceCertificate(c); }
    private GameKeys() {}
}
