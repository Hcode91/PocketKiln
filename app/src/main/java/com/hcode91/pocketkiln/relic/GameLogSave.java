package com.hcode91.pocketkiln.relic;


import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import java.io.*;
import java.text.SimpleDateFormat;
import java.util.*;

/**
 * Saves the log an OUYA game keeps for itself (the GameLog provider added at conversion), with no
 * Shizuku, and opens a pre-filled GitHub issue for reporting a problem.
 */
final class GameLogSave {
    static final String REPO = "https://github.com/Hcode91/PocketKiln";
    private GameLogSave() {}

    static Uri source(String pkg) { return Uri.parse("content://" + GameLogProviderRule.authority(pkg) + "/log"); }

    /** Asks where to save; the caller passes the chosen document to {@link #write}. */
    static void choose(Activity activity, String pkg, String label, int request) {
        String day = new SimpleDateFormat("yyyyMMdd-HHmm", Locale.ROOT).format(new Date());
        String name = (label == null ? pkg : label.replaceAll("[^A-Za-z0-9]+", "-").replaceAll("^-|-$", "")) + "-log-" + day + ".txt";
        activity.startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("text/plain").putExtra(Intent.EXTRA_TITLE, name), request);
    }

    /** Copies the game's log into the chosen document, off the UI thread, then says how it went. */
    static void write(Activity activity, String pkg, Uri target) {
        new Thread(() -> {
            String error = null; long size = 0;
            try (InputStream in = activity.getContentResolver().openInputStream(source(pkg));
                 OutputStream out = activity.getContentResolver().openOutputStream(target, "wt")) {
                if (in == null || out == null) throw new FileNotFoundException("no log");
                byte[] buffer = new byte[65536];
                for (int n; (n = in.read(buffer)) != -1; size += n) out.write(buffer, 0, n);
            } catch (SecurityException | IOException | IllegalArgumentException | IllegalStateException e) {
                error = e.getMessage();
            }
            final String failure = error; final long bytes = size;
            activity.runOnUiThread(() -> {
                if (activity.isFinishing()) return;
                if (failure == null) new AlertDialog.Builder(activity).setTitle("Game log saved")
                        .setMessage("Saved " + (bytes / 1024 + 1) + " KB. Attach this file when you report a problem.")
                        .setPositiveButton("OK", null).show();
                else {
                    try { android.provider.DocumentsContract.deleteDocument(activity.getContentResolver(), target); } catch (Exception ignored) {}
                    new AlertDialog.Builder(activity).setTitle("No game log")
                            .setMessage("This game has no log PocketKiln can read. Games added before PocketKiln 0.2.1 don't keep one: "
                                    + "remove the game and add it again from its original .apk.\n\n(" + failure + ")")
                            .setPositiveButton("OK", null).show();
                }
            });
        }, "save-game-log").start();
    }

    /** Opens the bug report form on GitHub with the game, phone and PocketRelic version filled in. */
    static void report(Activity activity, String game, String pkg) {
        String version = "?";
        try { version = activity.getPackageManager().getPackageInfo(activity.getPackageName(), 0).versionName; } catch (Exception ignored) {}
        String phone = Build.MANUFACTURER + " " + Build.MODEL + ", Android " + Build.VERSION.RELEASE;
        Uri uri = Uri.parse(REPO + "/issues/new").buildUpon()
                .appendQueryParameter("template", "problem.yml")
                .appendQueryParameter("title", "[" + (game == null ? pkg : game) + "] ")
                .appendQueryParameter("game", (game == null ? "" : game + " ") + "(" + pkg + ")")
                .appendQueryParameter("phone", phone)
                .appendQueryParameter("version", version == null ? "?" : version)
                .build();
        new AlertDialog.Builder(activity).setTitle("Report a problem")
                .setMessage("This opens a form on GitHub (you need a free GitHub account). Save the game's log first, so you can attach it.")
                .setPositiveButton("Open the form", (d, w) -> {
                    try { activity.startActivity(new Intent(Intent.ACTION_VIEW, uri)); }
                    catch (RuntimeException e) { android.widget.Toast.makeText(activity, "No browser to open " + REPO, android.widget.Toast.LENGTH_LONG).show(); }
                })
                .setNegativeButton("Cancel", null).show();
    }
}
