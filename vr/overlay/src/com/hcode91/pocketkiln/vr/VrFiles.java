package com.hcode91.pocketkiln.vr;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.view.Gravity;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Comes before a game whose data isn't in its APK. A headset's shop puts that data in Android/obb; here the player picks
 * the folder it's in and it's copied there by the game itself, which is the one app allowed to. Once it's there this only
 * passes on to the game.
 */
public final class VrFiles extends Activity {
    private static final int PICK = 41;
    private static final class Found { Uri uri; String path; long size; }

    private TextView title, text;
    private ProgressBar bar;
    private Button choose, close;
    private volatile boolean stop, working;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (ready()) { play(); return; }
        int pad = (int) (24 * getResources().getDisplayMetrics().density);
        LinearLayout all = new LinearLayout(this);
        all.setOrientation(LinearLayout.VERTICAL); all.setGravity(Gravity.CENTER); all.setPadding(pad * 2, pad, pad * 2, pad); all.setBackgroundColor(0xff14161c);
        title = new TextView(this); title.setTextSize(20); title.setTextColor(0xffffffff); title.setGravity(Gravity.CENTER);
        text = new TextView(this); text.setTextSize(15); text.setTextColor(0xffc8ccd6); text.setGravity(Gravity.CENTER); text.setPadding(0, pad / 2, 0, pad / 2);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal); bar.setMax(1000); bar.setVisibility(ProgressBar.GONE);
        choose = new Button(this); choose.setText("Choose the folder"); choose.setOnClickListener(v -> pick());
        close = new Button(this); close.setText("Close"); close.setOnClickListener(v -> onBackPressed());
        LinearLayout row = new LinearLayout(this); row.setGravity(Gravity.CENTER); row.addView(choose); row.addView(close);
        all.addView(title); all.addView(text); all.addView(bar, new LinearLayout.LayoutParams(-1, -2)); all.addView(row);
        setContentView(all);
        ask(null);
    }
    @Override protected void onResume() { super.onResume(); if (!working && title != null && ready()) play(); }
    @Override protected void onDestroy() { stop = true; super.onDestroy(); }
    @Override public void onBackPressed() {
        if (!working) { finish(); return; }
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert).setMessage("Stop copying? What's been copied is kept, and it carries on from there next time.")
                .setPositiveButton("Stop", (d, w) -> { stop = true; finish(); }).setNegativeButton("Keep copying", null).show();
    }

    private String main() { try { return "main." + getPackageManager().getPackageInfo(getPackageName(), 0).versionCode + "." + getPackageName() + ".obb"; } catch (Exception e) { return "main.obb"; } }
    /** The main file is copied last, so when it's there everything is. */
    private boolean ready() { File dir = getObbDir(); return dir != null && new File(dir, main()).isFile(); }
    private void play() {
        startActivity(new Intent(Intent.ACTION_MAIN).setClassName(this, VrSettings.made.optString("start")).addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION));
        finish(); overridePendingTransition(0, 0);
    }
    private void ask(String problem) {
        working = false; getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        bar.setVisibility(ProgressBar.GONE); choose.setEnabled(true);
        title.setText(problem == null ? "This game's data is in a folder of its own" : "That didn't work");
        text.setText((problem == null ? "" : problem + "\n\n") + "Choose the folder called " + getPackageName() + " that came with the game (or the one it's in, usually \"obb\"). "
                + "It can be on the phone or on a drive plugged into it. It's copied once; your own files stay as they are.");
    }
    private void pick() {
        try { startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK); }
        catch (RuntimeException e) { ask("This phone has no way to choose a folder."); }
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        if (request != PICK || result != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData(); working = true; stop = false;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        choose.setEnabled(false); title.setText("Looking through the folder…"); text.setText(""); bar.setVisibility(ProgressBar.VISIBLE); bar.setProgress(0);
        new Thread(() -> {
            try { copy(tree); runOnUiThread(() -> { working = false; if (!isFinishing() && !isDestroyed()) play(); }); }
            catch (Throwable t) {
                android.util.Log.w(VrProvider.TAG, "the game's data", t);
                String m = t.getMessage() == null ? t.toString() : t.getMessage();
                runOnUiThread(() -> { if (!stop && !isFinishing()) ask(m); });
            }
        }, "game-data").start();
    }

    private List<Found> list(Uri tree, String id, String path) {
        List<Found> out = new ArrayList<>();
        try (Cursor c = getContentResolver().query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, id),
                new String[] {Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE}, null, null, null)) {
            while (c != null && c.moveToNext()) {
                Found f = new Found(); String name = c.getString(1);
                if (name == null || name.isEmpty() || name.contains("/") || name.equals("..") || name.equals(".")) continue;
                f.path = path + name; f.size = Document.MIME_TYPE_DIR.equals(c.getString(2)) ? -1 : c.isNull(3) ? 0 : c.getLong(3);
                f.uri = DocumentsContract.buildDocumentUriUsingTree(tree, c.getString(0));
                out.add(f);
            }
        }
        return out;
    }
    /** The folder with the game's main file in it: the one picked, or one a few down. */
    private String folder(Uri tree, String id, int deep) {
        List<Found> in = list(tree, id, "");
        for (Found f : in) if (f.size >= 0 && f.path.equals(main())) return id;
        if (deep > 0) for (Found f : in) if (f.size < 0) { String r = folder(tree, DocumentsContract.getDocumentId(f.uri), deep - 1); if (r != null) return r; }
        return null;
    }
    private void everything(Uri tree, String id, String path, List<Found> out) {
        for (Found f : list(tree, id, path)) if (f.size < 0) everything(tree, DocumentsContract.getDocumentId(f.uri), f.path + "/", out); else out.add(f);
    }

    private void copy(Uri tree) throws IOException {
        String from = folder(tree, DocumentsContract.getTreeDocumentId(tree), 3);
        if (from == null) throw new IOException("There's no " + main() + " in that folder. It has to be from the same version of the game as the APK.");
        List<Found> files = new ArrayList<>(); everything(tree, from, "", files);
        File to = getObbDir(); if (to == null) throw new IOException("This phone's storage can't be used right now.");
        files.sort((a, b) -> Boolean.compare(a.path.equals(main()), b.path.equals(main())));
        long all = 0, need = 0;
        for (Found f : files) { all += f.size; if (new File(to, f.path).length() != f.size) need += f.size; }
        if (to.getUsableSpace() < need + (300L << 20)) throw new IOException("There isn't enough free space on the phone: it needs " + gb(need + (300L << 20)) + ", and has " + gb(to.getUsableSpace()) + ".");
        long done = 0, shown = 0, total = Math.max(1, all); byte[] buffer = new byte[4 << 20];
        for (Found f : files) {
            File out = new File(to, f.path), part = new File(out.getPath() + ".part"), dir = out.getParentFile();
            if (out.isFile() && out.length() == f.size) { done += f.size; continue; }          // from last time
            if (dir != null && !dir.isDirectory() && !dir.mkdirs()) throw new IOException("The folder for the game's data couldn't be made.");
            try (InputStream in = getContentResolver().openInputStream(f.uri); FileOutputStream w = new FileOutputStream(part)) {
                if (in == null) throw new IOException(f.path + " couldn't be read.");
                long had = 0;
                for (int n; (n = in.read(buffer)) > 0; ) {
                    if (stop) throw new IOException("Stopped.");
                    w.write(buffer, 0, n); done += n; had += n;
                    if (done - shown > 16 << 20) { shown = done; progress(done, total); }
                }
                if (f.size > 0 && had != f.size) throw new IOException(f.path + " is cut short. Was the drive unplugged?");
            }
            if (!part.renameTo(out)) throw new IOException(f.path + " couldn't be put in its place.");
        }
    }
    private void progress(long done, long total) {
        runOnUiThread(() -> { title.setText("Copying the game's data…"); text.setText(gb(done) + " of " + gb(total) + ". Keep this open; it only has to be done once."); bar.setProgress((int) (1000 * done / total)); });
    }
    private static String gb(long n) { return n < 1_000_000_000 ? n / 1_000_000 + " MB" : String.format(Locale.US, "%.1f GB", n / 1e9); }
}
