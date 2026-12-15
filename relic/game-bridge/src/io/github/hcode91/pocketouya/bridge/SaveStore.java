package io.github.hcode91.pocketouya.bridge;

import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * Save backup and restore, run inside the game's own process (only it can read its private
 * storage). PocketRelic asks through GameLog.call with a file descriptor:
 *
 *   pocketrelic.saves.backup   write a .zip of the game's saves to the descriptor
 *   pocketrelic.saves.restore  replace the game's saves with the .zip read from the descriptor
 *
 * The .zip holds pocketrelic-saves.json (what it is), data/... (the game's private folder) and
 * external/... (its Android/data folder). Caches, PocketRelic's own game log and the app's
 * native libraries are left out. A restore unpacks into a temporary folder first, so a broken
 * file leaves the saves as they were, then ends the game's process so nothing it still holds in
 * memory is written back over the restored files.
 */
final class SaveStore {
    static final String BACKUP = "pocketrelic.saves.backup", RESTORE = "pocketrelic.saves.restore";
    static final String HEADER = "pocketrelic-saves.json";
    private static final String TEMP = "pocketrelic-restore.tmp";

    private SaveStore() {}

    static Bundle handle(Context context, String method, Bundle extras) {
        Bundle out = new Bundle();
        ParcelFileDescriptor fd = null;
        try {
            if (extras != null) {
                extras.setClassLoader(SaveStore.class.getClassLoader());
                fd = extras.getParcelable("fd");
            }
            if (fd == null) throw new IOException("no file given");
            int files;
            if (BACKUP.equals(method)) files = backup(context, fd);
            else files = restore(context, fd);
            out.putString("status", "OK");
            out.putInt("files", files);
            if (RESTORE.equals(method)) {
                // Let the reply reach PocketRelic first.
                new Handler(Looper.getMainLooper()).postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 400);
            }
        } catch (Throwable error) {
            out.putString("status", "FAILED: " + error.getMessage());
        } finally {
            if (fd != null) try { fd.close(); } catch (IOException ignored) {}
        }
        return out;
    }

    static File dataDir(Context c) { return new File(c.getApplicationInfo().dataDir); }

    static File externalDir(Context c) {
        File files = c.getExternalFilesDir(null);
        return files == null ? null : files.getParentFile();
    }

    /** Whether a path (relative, '/'-separated, under data/ or external/) is part of the saves. */
    static boolean included(String path) {
        if (path.startsWith("data/")) {
            String rest = path.substring(5);
            String top = rest.contains("/") ? rest.substring(0, rest.indexOf('/')) : rest;
            if (top.equals("cache") || top.equals("code_cache") || top.equals("lib") || top.equals(TEMP)) return false;
            if (rest.startsWith("files/pocketrelic-log")) return false;
            return true;
        }
        if (path.startsWith("external/")) {
            String rest = path.substring(9);
            return !(rest.equals("cache") || rest.startsWith("cache/"));
        }
        return false;
    }

    private static int backup(Context context, ParcelFileDescriptor fd) throws IOException {
        int[] count = {0};
        try (ZipOutputStream zip = new ZipOutputStream(new BufferedOutputStream(new FileOutputStream(fd.getFileDescriptor())))) {
            String version = "";
            try { version = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).versionName; } catch (Exception ignored) {}
            String header = "{\"format\":1,\"kind\":\"ouya\",\"package\":\"" + context.getPackageName() + "\",\"version\":\""
                    + (version == null ? "" : version.replace("\"", "")) + "\",\"created\":" + System.currentTimeMillis() + "}\n";
            zip.putNextEntry(new ZipEntry(HEADER));
            zip.write(header.getBytes(StandardCharsets.UTF_8));
            zip.closeEntry();
            add(zip, dataDir(context), "data", count);
            File ext = externalDir(context);
            if (ext != null) add(zip, ext, "external", count);
        }
        return count[0];
    }

    private static void add(ZipOutputStream zip, File dir, String prefix, int[] count) throws IOException {
        File[] list = dir.listFiles();
        if (list == null) return;
        byte[] buffer = new byte[65536];
        for (File f : list) {
            String name = prefix + "/" + f.getName();
            if (!included(name)) continue;
            if (!f.getCanonicalPath().equals(f.getAbsolutePath())) continue;   // a link: not a save
            if (f.isDirectory()) { add(zip, f, name, count); continue; }
            if (!f.isFile()) continue;
            zip.putNextEntry(new ZipEntry(name));
            try (InputStream in = new FileInputStream(f)) {
                for (int n; (n = in.read(buffer)) != -1; ) zip.write(buffer, 0, n);
            }
            zip.closeEntry();
            count[0]++;
        }
    }

    private static int restore(Context context, ParcelFileDescriptor fd) throws IOException {
        File data = dataDir(context), ext = externalDir(context);
        File temp = new File(data, TEMP);
        delete(temp);
        if (!temp.mkdirs()) throw new IOException("cannot make a temporary folder");
        int files = 0; boolean header = false;
        try {
            try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(new FileInputStream(fd.getFileDescriptor())))) {
                byte[] buffer = new byte[65536];
                for (ZipEntry e; (e = zip.getNextEntry()) != null; ) {
                    String name = e.getName().replace('\\', '/');
                    if (name.equals(HEADER)) {
                        ByteArrayOutputStream text = new ByteArrayOutputStream();
                        for (int n; (n = zip.read(buffer)) != -1 && text.size() < 65536; ) text.write(buffer, 0, n);
                        String json = new String(text.toByteArray(), StandardCharsets.UTF_8);
                        if (!json.contains("\"package\":\"" + context.getPackageName() + "\""))
                            throw new IOException("this backup is for a different game");
                        header = true;
                        continue;
                    }
                    if (e.isDirectory() || name.contains("..") || name.startsWith("/") || !included(name)) continue;
                    if (name.startsWith("external/") && ext == null) continue;
                    File target = new File(temp, name);
                    File parent = target.getParentFile();
                    if (parent != null && !parent.isDirectory() && !parent.mkdirs()) throw new IOException("cannot make " + parent);
                    try (OutputStream out = new FileOutputStream(target)) {
                        for (int n; (n = zip.read(buffer)) != -1; ) out.write(buffer, 0, n);
                    }
                    files++;
                }
            }
            if (!header) throw new IOException("not a PocketRelic save backup");
            // Unpacked whole: now swap it in.
            clear(data, "data");
            if (ext != null) clear(ext, "external");
            move(new File(temp, "data"), data);
            if (ext != null) move(new File(temp, "external"), ext);
        } finally {
            delete(temp);
        }
        return files;
    }

    /** Deletes what a backup would hold under dir, leaving everything else. */
    private static void clear(File dir, String prefix) {
        File[] list = dir.listFiles();
        if (list == null) return;
        for (File f : list) {
            String name = prefix + "/" + f.getName();
            if (!included(name)) {
                if (f.isDirectory() && name.equals("data/files")) clear(f, name);   // keeps files/pocketrelic-log
                continue;
            }
            if (f.isDirectory() && name.equals("data/files")) { clear(f, name); continue; }
            delete(f);
        }
    }

    private static void move(File from, File to) throws IOException {
        File[] list = from.listFiles();
        if (list == null) return;
        if (!to.isDirectory() && !to.mkdirs()) throw new IOException("cannot make " + to);
        for (File f : list) {
            File target = new File(to, f.getName());
            if (f.isDirectory()) { move(f, target); continue; }
            if (target.exists()) delete(target);
            if (!f.renameTo(target)) copy(f, target);
        }
    }

    private static void copy(File from, File to) throws IOException {
        byte[] buffer = new byte[65536];
        try (InputStream in = new FileInputStream(from); OutputStream out = new FileOutputStream(to)) {
            for (int n; (n = in.read(buffer)) != -1; ) out.write(buffer, 0, n);
        }
    }

    private static void delete(File f) {
        try {
            if (f.isDirectory() && f.getCanonicalPath().equals(f.getAbsolutePath())) {
                File[] list = f.listFiles();
                if (list != null) for (File c : list) delete(c);
            }
        } catch (IOException ignored) {}
        f.delete();
    }
}
