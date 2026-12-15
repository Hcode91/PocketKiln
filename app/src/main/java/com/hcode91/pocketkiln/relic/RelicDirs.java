package com.hcode91.pocketkiln.relic;

import android.content.Context;

import java.io.File;

/** PocketRelic's private files and settings, kept apart from the rest of PocketKiln's. */
final class RelicDirs {
    private RelicDirs() {}

    /** files/relic: everything PocketRelic kept straight in its files folder (saves, logs, signing key, store downloads). */
    static File files(Context context) {
        File dir = new File(context.getFilesDir(), "relic");
        if (!dir.isDirectory()) dir.mkdirs();
        return dir;
    }
}
