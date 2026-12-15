package com.hcode91.pocketkiln.relic;


import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContentProviderClient;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Backs up an OUYA game's saves to a .zip and restores them, so they can be kept or moved to
 * another phone. A converted game's saves are in its own private storage, which PocketRelic cannot
 * read, so the game does the copying itself: every game PocketRelic converts carries the bridge's
 * GameLog provider, and its call() hands the work to the bridge's SaveStore inside the game's
 * process. PocketRelic passes it a file in PocketRelic's cache, then copies that to or from the
 * file the player picked. Games converted before this existed don't answer; adding the game again
 * (the same original APK) updates it and keeps its saves.
 *
 * Windows Phone games run inside PocketRelic, so their saves are handled by the Windows Phone
 * runtime's bridge instead (WinPhone.backupSaves / restoreSaves).
 */
final class SaveTransfer {
    static final String BACKUP = "pocketrelic.saves.backup", RESTORE = "pocketrelic.saves.restore";
    static final String HEADER = "pocketrelic-saves.json";

    private SaveTransfer() {}

    /** Asks where to save the backup; the caller passes the result to {@link #backup}. */
    static void chooseBackup(Activity activity, String label, int request) {
        activity.startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/zip").putExtra(Intent.EXTRA_TITLE, fileName(label)), request);
    }

    /** Asks for a backup to restore; the caller passes the result to {@link #confirmRestore}. */
    static void chooseRestore(Activity activity, int request) {
        activity.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*").putExtra(Intent.EXTRA_MIME_TYPES, new String[]{"application/zip", "application/octet-stream"}), request);
    }

    static String fileName(String label) {
        String base = (label == null ? "game" : label).replaceAll("[^A-Za-z0-9]+", "-").replaceAll("^-|-$", "");
        if (base.isEmpty()) base = "game";
        return base + "-saves-" + new SimpleDateFormat("yyyyMMdd-HHmm", Locale.ROOT).format(new Date()) + ".zip";
    }

    /** Has the game write its saves, then copies them to the chosen file. */
    static void backup(Activity activity, String pkg, Uri target) {
        new Thread(() -> {
            String error = null; int files = 0;
            File temp = new File(activity.getCacheDir(), "saves-backup.zip");
            try {
                temp.delete();
                try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(temp, ParcelFileDescriptor.MODE_CREATE | ParcelFileDescriptor.MODE_WRITE_ONLY | ParcelFileDescriptor.MODE_TRUNCATE)) {
                    files = ask(activity, pkg, BACKUP, fd);
                }
                try (InputStream in = new FileInputStream(temp); OutputStream out = activity.getContentResolver().openOutputStream(target, "wt")) {
                    if (out == null) throw new IOException("cannot write the chosen file");
                    copy(in, out);
                }
            } catch (Exception e) {
                error = e.getMessage();
            } finally {
                temp.delete();
            }
            finish(activity, error, target, "Saves backed up",
                    "Saved " + files + " file" + (files == 1 ? "" : "s") + ". To use them on another phone, add the same game there "
                            + "and choose Restore saves.");
        }, "save-backup").start();
    }

    /** Checks the chosen file is a backup of this game, asks before replacing, then restores. */
    static void confirmRestore(Activity activity, String pkg, String label, Uri source) {
        new Thread(() -> {
            File temp = new File(activity.getCacheDir(), "saves-restore.zip");
            String error = null, owner = null;
            try {
                try (InputStream in = activity.getContentResolver().openInputStream(source); OutputStream out = new FileOutputStream(temp)) {
                    if (in == null) throw new IOException("cannot read the chosen file");
                    copy(in, out);
                }
                owner = owner(temp);
                if (owner == null) error = "This isn't a PocketKiln save backup.";
                else if (!owner.equals(pkg)) error = "This backup is for a different game (" + owner + ").";
            } catch (Exception e) {
                error = e.getMessage();
            }
            final String failure = error;
            activity.runOnUiThread(() -> {
                if (activity.isFinishing()) return;
                if (failure != null) {
                    temp.delete();
                    new AlertDialog.Builder(activity).setTitle("Can't restore").setMessage(failure).setPositiveButton("OK", null).show();
                    return;
                }
                new AlertDialog.Builder(activity).setTitle("Restore saves for " + label + "?")
                        .setMessage("The game's current saves are replaced by the backup. Close the game first; if it's open, it closes.")
                        .setPositiveButton("Restore", (d, w) -> restore(activity, pkg, temp))
                        .setNegativeButton("Cancel", (d, w) -> temp.delete())
                        .show();
            });
        }, "save-check").start();
    }

    private static void restore(Activity activity, String pkg, File temp) {
        new Thread(() -> {
            String error = null; int files = 0;
            try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(temp, ParcelFileDescriptor.MODE_READ_ONLY)) {
                files = ask(activity, pkg, RESTORE, fd);
            } catch (Exception e) {
                error = e.getMessage();
            } finally {
                temp.delete();
            }
            finish(activity, error, null, "Saves restored", "Restored " + files + " file" + (files == 1 ? "" : "s") + ". Start the game to carry on.");
        }, "save-restore").start();
    }

    /** The package named in a backup's header, or null when it isn't one. */
    static String owner(File zip) throws IOException {
        try (ZipInputStream in = new ZipInputStream(new FileInputStream(zip))) {
            for (ZipEntry e; (e = in.getNextEntry()) != null; ) {
                if (!e.getName().equals(HEADER)) continue;
                ByteArrayOutputStream text = new ByteArrayOutputStream(); byte[] b = new byte[4096];
                for (int n; (n = in.read(b)) != -1 && text.size() < 65536; ) text.write(b, 0, n);
                try { return new org.json.JSONObject(new String(text.toByteArray(), StandardCharsets.UTF_8)).optString("package", null); }
                catch (org.json.JSONException bad) { return null; }
            }
        }
        return null;
    }

    /** Asks the game's provider to do the work; returns the number of files. */
    private static int ask(Activity activity, String pkg, String method, ParcelFileDescriptor fd) throws IOException {
        Uri uri = Uri.parse("content://" + GameLogProviderRule.authority(pkg));
        ContentProviderClient client = activity.getContentResolver().acquireUnstableContentProviderClient(uri);
        if (client == null) throw new IOException("This game was converted by an older PocketKiln. Add it again (MANAGE → Add game, "
                + "same original APK) to turn on save backups; its saves are kept.");
        try {
            Bundle extras = new Bundle();
            extras.putParcelable("fd", fd);
            Bundle reply;
            try { reply = client.call(method, null, extras); }
            catch (android.os.RemoteException e) { throw new IOException("The game stopped while copying its saves."); }
            if (reply == null) throw new IOException("This game was converted by an older PocketKiln. Add it again (MANAGE → Add game, "
                    + "same original APK) to turn on save backups; its saves are kept.");
            String status = reply.getString("status", "FAILED: no answer");
            if (!status.equals("OK")) throw new IOException(status.replaceFirst("^FAILED: ", ""));
            return reply.getInt("files", 0);
        } finally {
            client.close();
        }
    }

    private static void copy(InputStream in, OutputStream out) throws IOException {
        byte[] buffer = new byte[1 << 16];
        for (int n; (n = in.read(buffer)) != -1; ) out.write(buffer, 0, n);
    }

    private static void finish(Activity activity, String error, Uri created, String title, String done) {
        activity.runOnUiThread(() -> {
            if (activity.isFinishing()) return;
            if (error == null) { new AlertDialog.Builder(activity).setTitle(title).setMessage(done).setPositiveButton("OK", null).show(); return; }
            if (created != null) try { android.provider.DocumentsContract.deleteDocument(activity.getContentResolver(), created); } catch (Exception ignored) {}
            new AlertDialog.Builder(activity).setTitle(title.replace("backed up", "not backed up").replace("restored", "not restored"))
                    .setMessage(error == null || error.isEmpty() ? "Something went wrong." : error).setPositiveButton("OK", null).show();
        });
    }
}
