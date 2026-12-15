package io.github.hcode91.pocketouya.bridge;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.*;

/**
 * The game's own log, kept without Shizuku. PocketRelic adds this provider to every game it
 * converts (GameLogProviderRule). Android starts it with the game's process, before any of the
 * game's code runs, and it writes the game's log to the game's private storage with logcat, which
 * an app may always run for its own log lines.
 *
 * PocketRelic opens content://&lt;package&gt;.pocketrelic.gamelog/log to collect it. The file holds
 * the last three runs, Android's record of how the game's recent processes ended (with the crash
 * trace, for a native crash or a freeze) and what is still in Android's log buffer. Only
 * PocketRelic may read it; every other caller is refused. PocketRelic also backs up and
 * restores the game's saves through call() (SaveStore).
 *
 * Nothing here may stop the game starting: every failure is swallowed.
 */
public final class GameLog extends ContentProvider {
    /** Every name PocketRelic has had, so a renamed install can still read its games' logs. */
    private static final String[] READERS = {"com.hcode91.pocketkiln", "com.hcode91.pocketrelic", "com.hcode91.pocketmicro", "com.hcode91.pocketouya"};
    private static final long KEEP_PER_FILE = 2L * 1024 * 1024, MAX_TRACE = 1024 * 1024;
    private static final int RUNS = 3;
    private File dir;

    @Override public boolean onCreate() {
        try {
            // The game's Android/obb/<package> folder. Old games' expansion downloaders (Google's
            // downloader library, as in Jetpack Joyride 1.8) write their .obb there without making
            // the folder first; since Android 11 an app cannot make it itself, so the download
            // fails with ENOENT. getObbDir() asks the system to make it.
            getContext().getObbDir();
        } catch (Throwable ignored) {
            // Not having the folder only matters to games that download an .obb.
        }
        try {
            dir = new File(getContext().getFilesDir(), "pocketrelic-log");
            if (!dir.isDirectory() && !dir.mkdirs()) return true;
            // run-1 is this run, run-2 the one before, and so on.
            new File(dir, "run-" + RUNS + ".log").delete();
            new File(dir, "run-" + RUNS + ".log.1").delete();
            for (int n = RUNS - 1; n >= 1; n--) {
                new File(dir, "run-" + n + ".log").renameTo(new File(dir, "run-" + (n + 1) + ".log"));
                new File(dir, "run-" + n + ".log.1").renameTo(new File(dir, "run-" + (n + 1) + ".log.1"));
            }
            try (Writer w = new OutputStreamWriter(new FileOutputStream(new File(dir, "run-1.started")), StandardCharsets.UTF_8)) {
                w.write(stamp(System.currentTimeMillis()));
            }
            // Starting logcat also copies what is still in the buffer, which includes the end of the
            // previous run: often the crash that ended it, which that run could not save itself.
            new ProcessBuilder("logcat", "-v", "threadtime", "-b", "main", "-b", "system", "-b", "crash",
                    "-f", new File(dir, "run-1.log").getPath(), "-r", String.valueOf(KEEP_PER_FILE / 1024), "-n", "1")
                    .redirectErrorStream(true).start();
        } catch (Throwable ignored) {
            // No log is better than no game.
        }
        return true;
    }

    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!allowed()) throw new SecurityException("Only PocketRelic can read this game's log");
        if (mode != null && !mode.equals("r")) throw new FileNotFoundException("The game log is read-only");
        try {
            File report = new File(getContext().getCacheDir(), "pocketrelic-game-log.txt");
            try (Writer out = new BufferedWriter(new OutputStreamWriter(new FileOutputStream(report), StandardCharsets.UTF_8))) {
                write(out);
            }
            return ParcelFileDescriptor.open(report, ParcelFileDescriptor.MODE_READ_ONLY);
        } catch (IOException | RuntimeException error) {
            throw new FileNotFoundException("Cannot prepare the game log: " + error);
        }
    }

    /**
     * Save backup and restore for PocketRelic (see SaveStore). Same rule as the log: only
     * PocketRelic may ask. A game converted before this existed answers null instead.
     */
    @Override public android.os.Bundle call(String method, String arg, android.os.Bundle extras) {
        if (!SaveStore.BACKUP.equals(method) && !SaveStore.RESTORE.equals(method)) return null;
        if (!allowed()) throw new SecurityException("Only PocketRelic can move this game's saves");
        return SaveStore.handle(getContext(), method, extras);
    }

    /** Only PocketRelic (and its known readers) may read the log. */
    private boolean allowed() {
        try {
            String[] callers = getContext().getPackageManager().getPackagesForUid(Binder.getCallingUid());
            if (callers != null) for (String caller : callers) for (String reader : READERS) if (reader.equals(caller)) return true;
        } catch (RuntimeException ignored) {
        }
        return false;
    }

    /**
     * Writes the log: the game's version, recent exits and their reasons, then the end of the log
     * file.
     */
    private void write(Writer out) throws IOException {
        String pkg = getContext().getPackageName(), version = "?";
        try {
            version = getContext().getPackageManager().getPackageInfo(pkg, 0).versionName + " (" + getContext().getPackageManager().getPackageInfo(pkg, 0).versionCode + ")";
        } catch (PackageManager.NameNotFoundException | RuntimeException ignored) {
        }
        out.write("PocketRelic game log (saved by the game itself, no Shizuku needed)\n");
        out.write("Game: " + pkg + " " + version + "\n");
        out.write("Phone: " + Build.MANUFACTURER + " " + Build.MODEL + ", Android " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + "), " + Arrays.toString(Build.SUPPORTED_ABIS) + "\n");
        out.write("Saved: " + stamp(System.currentTimeMillis()) + "\n\n");
        exits(out);
        for (int n = RUNS; n >= 1; n--) {
            File older = new File(dir, "run-" + n + ".log.1"), log = new File(dir, "run-" + n + ".log");
            if (!older.isFile() && !log.isFile()) continue;
            out.write("===== Run " + (n == 1 ? "1 (the newest)" : String.valueOf(n)) + " =====\n");
            tail(older, out); tail(log, out);
            out.write("\n");
        }
        out.write("===== Still in Android's log buffer =====\n");
        buffer(out);
    }

    /** Android's own record of how this game's recent processes ended (Android 11+). */
    private void exits(Writer out) throws IOException {
        if (Build.VERSION.SDK_INT < 30) { out.write("How the game ended: Android 11 or later is needed for this record.\n\n"); return; }
        try {
            ActivityManager manager = getContext().getSystemService(ActivityManager.class);
            List<ApplicationExitInfo> list = manager.getHistoricalProcessExitReasons(null, 0, 8);
            out.write("How the game's last processes ended (newest first):\n");
            if (list.isEmpty()) out.write("  none recorded\n");
            ApplicationExitInfo traced = null;
            for (ApplicationExitInfo exit : list) {
                out.write("  " + stamp(exit.getTimestamp()) + " " + reason(exit.getReason()) + " status=" + exit.getStatus() + " " + exit.getProcessName() + (exit.getDescription() == null ? "" : " - " + exit.getDescription()) + "\n");
                int r = exit.getReason();
                if (traced == null && (r == ApplicationExitInfo.REASON_CRASH_NATIVE || r == ApplicationExitInfo.REASON_ANR)) traced = exit;
            }
            out.write("\n");
            if (traced != null) {
                try (InputStream trace = traced.getTraceInputStream()) {
                    if (trace != null) {
                        out.write("===== Trace of the " + reason(traced.getReason()) + " at " + stamp(traced.getTimestamp()) + " =====\n");
                        byte[] buffer = new byte[65536]; long left = MAX_TRACE;
                        for (int n; left > 0 && (n = trace.read(buffer, 0, (int) Math.min(buffer.length, left))) != -1; left -= n)
                            out.write(new String(buffer, 0, n, StandardCharsets.ISO_8859_1));
                        out.write("\n\n");
                    }
                }
            }
        } catch (Throwable error) {
            out.write("How the game ended: unavailable (" + error + ")\n\n");
        }
    }

    /** Android's exit reason codes as words. */
    private static String reason(int r) {
        switch (r) {
            case 4: return "Java crash";
            case 5: return "native crash";
            case 6: return "not responding (ANR)";
            case 3: return "low memory";
            case 1: return "exited itself";
            case 2: return "signal";
            case 10: return "closed by the user";
            case 11: return "user stopped";
            case 13: return "other";
            case 12: return "dependency died";
            case 7: return "initialisation failure";
            case 8: return "permission change";
            case 9: return "excessive resource use";
            case 14: return "frozen";
            case 15: return "package state change";
            case 16: return "package updated";
            default: return "reason " + r;
        }
    }

    /** Copies the end of a file. */
    private static void tail(File file, Writer out) throws IOException {
        if (!file.isFile()) return;
        try (RandomAccessFile in = new RandomAccessFile(file, "r")) {
            long start = Math.max(0, in.length() - KEEP_PER_FILE);
            in.seek(start);
            if (start > 0) out.write("[earlier lines cut]\n");
            byte[] buffer = new byte[65536];
            for (int n; (n = in.read(buffer)) != -1; ) out.write(new String(buffer, 0, n, StandardCharsets.UTF_8));
        }
    }

    /** What Android still holds for this app; logcat -d prints it and exits. */
    private static void buffer(Writer out) throws IOException {
        try {
            Process logcat = new ProcessBuilder("logcat", "-d", "-v", "threadtime", "-b", "main", "-b", "system", "-b", "crash").redirectErrorStream(true).start();
            final InputStream in = logcat.getInputStream();
            final ByteArrayOutputStream text = new ByteArrayOutputStream();
            Thread reader = new Thread(() -> {
                byte[] buffer = new byte[65536];
                try { for (int n; (n = in.read(buffer)) != -1; ) synchronized (text) { if (text.size() < 4 * 1024 * 1024) text.write(buffer, 0, n); } } catch (IOException ignored) {}
            });
            reader.start(); reader.join(5000); logcat.destroy(); reader.join(1000);
            synchronized (text) { out.write(new String(text.toByteArray(), StandardCharsets.UTF_8)); }
        } catch (Throwable error) {
            out.write("unavailable (" + error + ")\n");
        }
    }

    private static String stamp(long time) {
        return new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT).format(new Date(time));
    }

    @Override public String getType(Uri uri) { return "text/plain"; }
    @Override public Cursor query(Uri uri, String[] p, String s, String[] a, String o) { return null; }
    @Override public Uri insert(Uri uri, ContentValues v) { return null; }
    @Override public int delete(Uri uri, String s, String[] a) { return 0; }
    @Override public int update(Uri uri, ContentValues v, String s, String[] a) { return 0; }
}
