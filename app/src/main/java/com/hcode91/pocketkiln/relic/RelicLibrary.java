package com.hcode91.pocketkiln.relic;

import com.hcode91.pocketkiln.R;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * OUYA and other old 32-bit Android games, as PocketKiln's library shows them (from PocketRelic, whose own screen
 * this replaces): the games on this phone, adding one (assessing the APK, the conversion options, converting, signing
 * and installing the converted copy), starting one, and each game's options. The library screen drives it through
 * {@link Host}; pickers come back through {@link #onActivityResult}.
 */
public final class RelicLibrary extends ContextWrapper {
    /** Sent after a converted game is installed or removed. */
    public static final String ACTION_REFRESH = "com.hcode91.pocketkiln.relic.REFRESH";
    /** A game the store downloaded, to add (extra "apk": its path in the store's own folder). */
    public static final String ACTION_IMPORT_STORE = "com.hcode91.pocketkiln.relic.IMPORT_STORE_APK";
    private static final String OUYA_GAME = "tv.ouya.intent.category.GAME";
    /** Request codes for the pickers: well away from the library screen's own. */
    public static final int PICK_APK = 7101, PICK_OBB = 7102, SAVE_LOG = 7103, BACKUP_SAVES = 7105, RESTORE_SAVES = 7106;
    public static boolean ownsRequest(int code) { return code >= 7100 && code < 7200; }

    /** What the library screen shows and does for this. */
    public interface Host {
        /** The games changed: show them again. */
        void refresh();
        /** Short work in progress (assessing an APK, copying an OBB): a busy line. Null message: done. */
        void busy(String message);
        /** Converting a game: the build screen with its progress. */
        void converting(String step, int percent);
        /** The conversion ended: handed to Android's installer for this package (error null), or failed. */
        void conversionEnded(String packageName, String error);
    }

    /** One game on this phone. */
    public static final class Game {
        public String pkg;
        public CharSequence label;
        public Drawable icon;
        /** The game's own OUYA tile (drawable "ouya_icon"), else its Android TV banner, else null. */
        public Drawable tile;
        /** A game kept inside PocketKiln (not installed) and run by its 32-bit engine: its APK and engine. Otherwise null. */
        public File apk;
        public String engine;
        int version, orientation;
        String versionName;
    }

    private final Activity activity;
    private final Host host;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private String obbFor, logFor, savesFor, savesLabel;

    public RelicLibrary(Activity activity, Host host) {
        super(activity);
        this.activity = activity;
        this.host = host;
        ConversionRecord.converterVersion = LaunchLogging.appVersion(activity);
    }

    private int dp(float v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private SharedPreferences prefs() {
        return getSharedPreferences("relic_library", MODE_PRIVATE);
    }

    private void showProgress(String msg) { ui.post(() -> host.busy(msg)); }
    private void converting(String step, int percent) { ui.post(() -> host.converting(step, percent)); }
    private void hideProgress() { ui.post(() -> host.busy(null)); }

    /** When back in the library: the game that was running has ended its launch session. */
    public void resumed() { LaunchLogging.finish(this); }

    // ------------------------------------------------------------ library

    /**
     * Every game to show: installed apps with the OUYA game category and the games converted here (the 'imported'
     * set), sorted by name.
     */
    public List<Game> games() {
        PackageManager pm = getPackageManager();
        Map<String, Game> found = new LinkedHashMap<>();
        for (Game g : insideGames()) found.put(g.pkg, g);
        for (ResolveInfo ri : pm.queryIntentActivities(new Intent(Intent.ACTION_MAIN).addCategory(OUYA_GAME), 0))
            addGame(found, pm, ri.activityInfo.packageName);
        for (String pkg : new HashSet<>(prefs().getStringSet("imported", new HashSet<>()))) addGame(found, pm, pkg);
        List<Game> games = new ArrayList<>(found.values());
        games.sort((a, b) -> a.label.toString().compareToIgnoreCase(b.label.toString()));
        return games;
    }

    /** One installed Android game, preferring its ouya_icon tile art, then its TV banner. */
    private void addGame(Map<String, Game> found, PackageManager pm, String pkg) {
        if (found.containsKey(pkg) || pkg.equals(getPackageName())) return;
        try {
            ApplicationInfo ai = pm.getApplicationInfo(pkg, 0);
            Game g = new Game();
            g.pkg = pkg;
            g.label = pm.getApplicationLabel(ai);
            g.icon = pm.getApplicationIcon(ai);
            try {
                android.content.res.Resources res = pm.getResourcesForApplication(ai);
                int id = res.getIdentifier("ouya_icon", "drawable", pkg);
                if (id != 0) g.tile = res.getDrawable(id, null);
            } catch (Exception | OutOfMemoryError ignored) {}
            if (g.tile == null) g.tile = pm.getApplicationBanner(ai);
            found.put(pkg, g);
        } catch (PackageManager.NameNotFoundException ignored) {
            // uninstalled
        }
    }

    /** The game with this package name or name, or null. */
    public Game find(String wanted) {
        if (wanted == null) return null;
        wanted = wanted.trim();
        List<Game> games = games();
        for (Game g : games) if (g.pkg.equals(wanted)) return g;
        for (Game g : games) if (g.label.toString().equalsIgnoreCase(wanted)) return g;
        return null;
    }

    /** Whether this package is installed and was last installed or updated after this time (ms). */
    public boolean installedSince(String pkg, long since) {
        try { return getPackageManager().getPackageInfo(pkg, 0).lastUpdateTime >= since; }
        catch (PackageManager.NameNotFoundException e) { return false; }
    }

    /** Starts a game through its launch intent (or its OUYA launcher activity), with the launch recorded in the global log. */
    public void launch(Game g) {
        if (g.apk != null) { launchInside(g); return; }
        LaunchLogging.begin(this,g.label.toString(),g.pkg,g.pkg,"Installed Android game");
        Intent i = getPackageManager().getLaunchIntentForPackage(g.pkg);
        if (i == null) {
            Intent ouya = new Intent(Intent.ACTION_MAIN).addCategory(OUYA_GAME).setPackage(g.pkg);
            List<ResolveInfo> r = getPackageManager().queryIntentActivities(ouya, 0);
            if (!r.isEmpty())
                i = ouya.setClassName(g.pkg, r.get(0).activityInfo.name);
        }
        if (i == null) {
            LaunchLogging.append(this,g.label.toString(),"Launch failed","No launch activity found.");LaunchLogging.finish(this);
            Toast.makeText(this, "Can't find how to start this game.", Toast.LENGTH_LONG).show();
            return;
        }
        try{activity.startActivity(i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));LaunchLogging.append(this,g.label.toString(),"Launch dispatched","Android accepted the launch request; gameplay success is not established.");}
        catch(RuntimeException error){LaunchLogging.append(this,g.label.toString(),"Launch failed",error.toString());LaunchLogging.finish(this);Toast.makeText(this,"Could not launch game: "+error.getMessage(),Toast.LENGTH_LONG).show();}
    }

    // ------------------------------------------------------------ games kept inside PocketKiln

    private static final Map<String, Game> insideCache = new java.util.concurrent.ConcurrentHashMap<>();
    private File insideDir() { return new File(RelicDirs.files(this), "inside"); }

    /** The games Android can't install here, which PocketKiln keeps and runs itself: files/relic/inside/<package>/<engine>.apk. */
    private List<Game> insideGames() {
        List<Game> out = new ArrayList<>();
        File[] dirs = insideDir().listFiles();
        if (dirs != null) for (File dir : dirs) for (String engine : new String[]{"unity", "shiva", "corona", "gamemaker"}) {
            File apk = new File(dir, engine + ".apk");
            if (!apk.isFile()) continue;
            String key = apk.getPath() + "|" + apk.lastModified() + "|" + apk.length();
            Game g = insideCache.get(key);
            if (g == null) {
                g = readInside(apk, dir.getName(), engine);
                insideCache.put(key, g);
            }
            out.add(g);
        }
        return out;
    }

    /** Name, icon and screen direction from the APK itself. */
    private Game readInside(File apk, String pkg, String engine) {
        PackageManager pm = getPackageManager();
        Game g = new Game();
        g.pkg = pkg;
        g.apk = apk;
        g.engine = engine;
        g.label = pkg;
        g.icon = pm.getDefaultActivityIcon();
        g.version = 1;
        g.orientation = android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE;
        android.content.pm.PackageInfo info = pm.getPackageArchiveInfo(apk.getPath(), PackageManager.GET_ACTIVITIES);
        if (info == null || info.applicationInfo == null) return g;
        info.applicationInfo.sourceDir = info.applicationInfo.publicSourceDir = apk.getPath();
        g.version = (int) info.getLongVersionCode();
        g.versionName = info.versionName;
        g.label = pm.getApplicationLabel(info.applicationInfo);
        g.icon = pm.getApplicationIcon(info.applicationInfo);
        try {
            android.content.res.Resources res = pm.getResourcesForApplication(info.applicationInfo);
            int id = res.getIdentifier("ouya_icon", "drawable", pkg);
            if (id != 0) g.tile = res.getDrawable(id, null);
        } catch (Exception | OutOfMemoryError ignored) {}
        if (info.activities != null) for (android.content.pm.ActivityInfo a : info.activities)
            if (a.screenOrientation == android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
                    || a.screenOrientation == android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT) {
                if (a.name.toLowerCase(java.util.Locale.ROOT).contains("unity") || a.name.endsWith(".CoronaActivity") || a.name.startsWith(pkg)) g.orientation = a.screenOrientation;
            }
        return g;
    }

    private static String engineName(String engine) { return "unity".equals(engine) ? "Unity" : "shiva".equals(engine) ? "ShiVa3D" : "corona".equals(engine) ? "the Corona SDK" : "GameMaker"; }

    /** Whether a game kept here has a list of achievements PocketKiln knows, and showing it. */
    public boolean hasAchievements(Game g) { return g.apk != null && com.hcode91.pocketkiln.EngineAchievements.forGame(g.pkg) != null; }
    public void showAchievements(Game g) { com.hcode91.pocketkiln.EngineAchievements.show(activity, g.pkg, new File(RelicDirs.files(this), "unity/" + g.pkg), null); }

    private void launchInside(Game g) {
        boolean unity = !"gamemaker".equals(g.engine);
        LaunchLogging.begin(this, g.label.toString(), g.pkg, getPackageName(), unity ? "32-bit " + engineName(g.engine) + " engine" : "Translated GameMaker engine");
        Intent i = unity ? new Intent(this, UnityGameActivity.class) : new Intent(this, GameActivity.class);
        activity.startActivity(i.putExtra(GameActivity.EXTRA_APK, g.apk.getPath()).putExtra(GameActivity.EXTRA_PKG, g.pkg)
                .putExtra(GameActivity.EXTRA_NAME, g.label.toString()).putExtra(UnityGameActivity.EXTRA_VERSION, g.version)
                .putExtra(UnityGameActivity.EXTRA_ORIENTATION, g.orientation)
                .putExtra(UnityGameActivity.EXTRA_ENGINE, g.engine).putExtra(UnityGameActivity.EXTRA_VERSION_NAME, g.versionName));
    }

    /** Offers to keep a game that can't be installed on this phone and run it here. */
    private void offerInside(Uri uri, ApkRepairAssessment.Result a) {
        new AlertDialog.Builder(activity).setTitle("Play it inside PocketKiln?")
                .setMessage("This game is 32-bit only, so Android can't install it on this phone. It's made with " + engineName(a.runsInside)
                        + ", and PocketKiln has its own way to run those.\n\nPocketKiln keeps a copy of the game and plays it from this library. Nothing is installed.\n\n"
                        + "This is new: some games won't start or will have problems yet.")
                .setPositiveButton("Add game", (d, w) -> addInside(uri, a)).setNegativeButton("Cancel", null).show();
    }

    private void addInside(Uri uri, ApkRepairAssessment.Result a) {
        if (!a.packageName.matches("[A-Za-z0-9_.]+")) return;
        showProgress("Adding the game…");
        new Thread(() -> {
            File dir = new File(insideDir(), a.packageName), part = new File(dir, a.runsInside + ".part"), apk = new File(dir, a.runsInside + ".apk");
            String error = null;
            try {
                if (!dir.isDirectory() && !dir.mkdirs()) throw new java.io.IOException("can't make the game's folder");
                try (java.io.InputStream in = getContentResolver().openInputStream(uri); java.io.OutputStream out = new java.io.FileOutputStream(part)) {
                    if (in == null) throw new java.io.IOException("can't open the file");
                    byte[] buffer = new byte[1 << 16];
                    for (int n; (n = in.read(buffer)) != -1; ) out.write(buffer, 0, n);
                }
                if (!part.renameTo(apk)) throw new java.io.IOException("can't save the game");
            } catch (java.io.IOException | RuntimeException e) {
                part.delete();
                error = e.getMessage();
            }
            String failed = error;
            hideProgress();
            ui.post(() -> {
                if (activity.isFinishing() || activity.isDestroyed()) return;
                host.refresh();
                if (failed != null) new AlertDialog.Builder(activity).setTitle("The game wasn't added").setMessage(failed).setPositiveButton("OK", null).show();
                else Toast.makeText(this, "Added. It's in your library.", Toast.LENGTH_LONG).show();
            });
        }, "relic-add-inside").start();
    }

    private void removeInside(Game g) {
        new AlertDialog.Builder(activity).setTitle("Remove " + g.label + "?")
                .setMessage("This removes PocketKiln's copy of the game. Its saves stay, so they're there if you add it again.")
                .setPositiveButton("Remove", (d, w) -> {
                    g.apk.delete();
                    File dir = g.apk.getParentFile();
                    if (dir != null) dir.delete();
                    host.refresh();
                }).setNegativeButton("Cancel", null).show();
    }

    // ------------------------------------------------------------ a game's options

    public void appInfo(Game g) { activity.startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:" + g.pkg))); }
    public void uninstall(Game g) { if (g.apk != null) removeInside(g); else activity.startActivity(new Intent(Intent.ACTION_DELETE, Uri.parse("package:" + g.pkg))); }
    public void captureLog(Game g) { activity.startActivity(new Intent(this, CrashCaptureActivity.class).putExtra("package", g.pkg).putExtra("capture", true)); }
    public void saveLog(Game g) { logFor = g.pkg; GameLogSave.choose(activity, g.pkg, g.label.toString(), SAVE_LOG); }
    public void report(Game g) { GameLogSave.report(activity, g.label.toString(), g.pkg); }
    public void backupSaves(Game g) { savesFor = g.pkg; savesLabel = g.label.toString(); SaveTransfer.chooseBackup(activity, savesLabel, BACKUP_SAVES); }
    public void restoreSaves(Game g) { savesFor = g.pkg; savesLabel = g.label.toString(); SaveTransfer.chooseRestore(activity, RESTORE_SAVES); }

    // ------------------------------------------------------------ tools (the library's menu)

    public void openStore() { activity.startActivity(new Intent(this, StoreActivity.class)); }
    public void openVirtualPadTest() { activity.startActivity(new Intent(this, VirtualPadTestActivity.class)); }
    public void openGlobalLog() { activity.startActivity(new Intent(this, GlobalLogActivity.class)); }

    /** This part's licence and the open-source software it includes (assets/relic/THIRD_PARTY_NOTICES.txt). */
    public void showLicences() {
        String text;
        try (java.io.InputStream in = getAssets().open("relic/THIRD_PARTY_NOTICES.txt")) {
            java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
            byte[] buffer = new byte[16384];
            for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
            text = out.toString("UTF-8");
        } catch (java.io.IOException missing) {
            text = "The OUYA / Android part of PocketKiln (from PocketRelic) is free software under the GNU General Public License, version 3.\n"
                    + "Source and licence notices: https://github.com/Hcode91/PocketKiln";
        }
        TextView body = new TextView(activity);
        body.setText(text);
        body.setTextSize(11);
        body.setTypeface(Typeface.MONOSPACE);
        body.setTextIsSelectable(true);
        body.setPadding(dp(16), dp(8), dp(16), dp(8));
        android.widget.ScrollView scroll = new android.widget.ScrollView(activity);
        scroll.addView(body);
        new AlertDialog.Builder(activity).setTitle("OUYA / Android licences").setView(scroll).setPositiveButton("Close", null).show();
    }

    // ------------------------------------------------------------ adding a game

    /** A game the store downloaded: only files inside the store's own folder are accepted. */
    public void importFromStore(String path) {
        if (path == null) return;
        try {
            File file = new File(path).getCanonicalFile(), dir = StoreGameActivity.downloads(this).getCanonicalFile();
            if (!file.getPath().startsWith(dir.getPath() + File.separator) || !file.isFile()) return;
            ui.post(() -> assessImport(Uri.fromFile(file)));
        } catch (java.io.IOException ignored) {}
    }

    /** Picks an APK to add (after asking for permission to install apps, if needed). */
    public void pickApk() {
        if (!getPackageManager().canRequestPackageInstalls()) {
            new AlertDialog.Builder(activity)
                    .setTitle("Allow installing games")
                    .setMessage("PocketKiln installs a converted copy of each OUYA / Android game, so it needs permission to install apps. "
                            + "Turn on \"Allow from this source\" on the next screen, then come back.")
                    .setPositiveButton("Open settings", (d, w) -> activity.startActivity(new Intent(
                            Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:" + getPackageName()))))
                    .setNegativeButton("Cancel", null)
                    .show();
            return;
        }
        Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {
                        "application/vnd.android.package-archive", "application/octet-stream" });
        activity.startActivityForResult(pick, PICK_APK);
    }

    /** The pickers' results: an APK to convert, an OBB to copy, where to save a game log, a saves backup to write or restore. */
    public void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (resultCode != Activity.RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (requestCode == PICK_APK) assessImport(uri);
        else if (requestCode == PICK_OBB && obbFor != null) copyObb(obbFor, uri);
        else if (requestCode == SAVE_LOG && logFor != null) GameLogSave.write(activity, logFor, uri);
        else if (requestCode == BACKUP_SAVES && savesFor != null) SaveTransfer.backup(activity, savesFor, uri);
        else if (requestCode == RESTORE_SAVES && savesFor != null) SaveTransfer.confirmRestore(activity, savesFor, savesLabel, uri);
    }

    /** Runs the game's 32-bit engine through PocketRelic's translator (game screen). */
    public void playWithEngine(Game g) {
        LaunchLogging.begin(this,g.label.toString(),g.pkg,getPackageName(),"Translated GameMaker engine");
        try {
            String apk = getPackageManager().getApplicationInfo(g.pkg, 0).sourceDir;
            activity.startActivity(new Intent(this, GameActivity.class)
                    .putExtra(GameActivity.EXTRA_APK, apk)
                    .putExtra(GameActivity.EXTRA_PKG, g.pkg)
                    .putExtra(GameActivity.EXTRA_NAME, g.label.toString()));
        } catch (RuntimeException|PackageManager.NameNotFoundException error) {
            LaunchLogging.append(this,g.label.toString(),"Engine launch failed",error.toString());LaunchLogging.finish(this);
        }
    }

    /** Runs the 32-bit engine boot test on this phone and shows the log. */
    public void engineTest(Game g) {
        String apk;
        try {
            apk = getPackageManager().getApplicationInfo(g.pkg, 0).sourceDir;
        } catch (PackageManager.NameNotFoundException e) {
            return;
        }
        File save = new File(RelicDirs.files(this), "saves/" + g.pkg);
        save.mkdirs();
        LaunchLogging.begin(this,g.label.toString(),g.pkg,getPackageName(),"Engine inspection / boot test");
        showProgress("Running the engine test…\n(this can take up to a minute)");
        new Thread(() -> {
            String report;
            long t0 = System.currentTimeMillis();
            try {
                ApkCompatibility compatibility = ApkCompatibility.inspect(new File(apk));
                report = compatibility.report;
                if (compatibility.canRunEngine) report += "\nGuest engine trace:\n" + Engine.bootTest(apk, save.getAbsolutePath());
            } catch (Throwable t) {
                report = "Engine failed to start: " + t;
            }
            final String text = "Took " + (System.currentTimeMillis() - t0) / 1000.0 + " s\n\n" + report;
            LaunchLogging.append(this,g.label.toString(),"Engine test result",text);
            ui.post(()->LaunchLogging.finish(this));
            hideProgress();
            ui.post(() -> {
                TextView tv = new TextView(activity);
                tv.setText(text);
                tv.setTextIsSelectable(true);
                tv.setTextSize(11);
                tv.setTypeface(Typeface.MONOSPACE);
                tv.setPadding(dp(16), dp(12), dp(16), dp(12));
                android.widget.ScrollView sv = new android.widget.ScrollView(activity);
                sv.addView(tv);
                new AlertDialog.Builder(activity).setTitle("Engine test: " + g.label).setView(sv)
                        .setPositiveButton("Copy", (d, w) -> {
                            android.content.ClipboardManager cm = (android.content.ClipboardManager)
                                    getSystemService(CLIPBOARD_SERVICE);
                            cm.setPrimaryClip(android.content.ClipData.newPlainText("engine log", text));
                            Toast.makeText(this, "Log copied", Toast.LENGTH_SHORT).show();
                        })
                        .setNegativeButton("Close", null).show();
            });
        }, "engine-test").start();
    }


    public void pickObb(Game g) {
        obbFor = g.pkg;
        activity.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), PICK_OBB);
    }

    /**
     * Copies a game's .obb expansion file into Android/obb/<package>/, where the game looks for it
     * (the file must be named as Google Play names them).
     */
    private void copyObb(String pkg, Uri uri) {
        String name = null;
        try (android.database.Cursor c = getContentResolver().query(uri, new String[] { android.provider.OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst()) name = c.getString(0);
        } catch (RuntimeException ignored) {}
        if (!ObbImport.validName(name)) {
            new AlertDialog.Builder(activity).setTitle("Not an OBB file").setMessage("Choose the game's .obb file" + (name == null ? "." : " (you picked " + name + ").")).setPositiveButton("OK", null).show();
            return;
        }
        final String file = name;
        Runnable copy = () -> {
            showProgress("Copying " + file + " through Shizuku…");
            ShizukuInstaller.copyObb(this, uri, pkg, file, (ok, message) -> {
                hideProgress();
                ui.post(() -> new AlertDialog.Builder(activity).setTitle(ok ? "OBB added" : "OBB copy failed")
                        .setMessage(ok ? "Copied to " + ObbImport.folder(pkg) + ". Start the game; its first launch may spend a few minutes unpacking." : message)
                        .setPositiveButton("OK", null).show());
            });
        };
        if (ObbImport.namesGame(pkg, file)) copy.run();
        else new AlertDialog.Builder(activity).setTitle("Check the file name")
                .setMessage(file + " doesn't look like this game's OBB (main.<number>." + pkg + ".obb). Games usually only find their OBB under its original name. Copy it anyway?")
                .setPositiveButton("Copy anyway", (d, w) -> copy.run()).setNegativeButton("Cancel", null).show();
    }


    private boolean assessingApk;
    /**
     * First step of adding an OUYA game: copies the picked APK to the cache and inspects it
     * (ApkRepairAssessment) on a background thread, then shows what fixes it needs.
     */
    private void assessImport(Uri uri) {
        if(assessingApk)return;
        assessingApk=true;showProgress("Assessing APK and supported fixes…");
        new Thread(()->{
            File cached=new File(getCacheDir(),"assessment-"+java.util.UUID.randomUUID()+".apk");
            try {
                try(java.io.InputStream in=getContentResolver().openInputStream(uri);java.io.OutputStream out=new java.io.FileOutputStream(cached)){
                    byte[] buffer=new byte[65536];long total=0;int count;
                    if(in==null)throw new java.io.IOException("Cannot open selected APK");
                    while((count=in.read(buffer))!=-1){total+=count;if(total>2L*1024*1024*1024)throw new java.io.IOException("APK exceeds 2 GiB assessment limit");out.write(buffer,0,count);}
                }
                QuestConverter.Game quest=QuestConverter.inspect(cached,android.os.Build.VERSION.SDK_INT);
                if(quest!=null){ui.post(()->{if(!activity.isFinishing()&&!activity.isDestroyed())offerQuest(uri,quest);});return;}
                ApkRepairAssessment.Result assessment=ApkRepairAssessment.inspect(cached,android.os.Build.VERSION.SDK_INT,android.os.Build.SUPPORTED_ABIS);
                ui.post(()->{if(!activity.isFinishing()&&!activity.isDestroyed())showApkAssessment(uri,assessment);});
            }catch(Exception error){ui.post(()->{if(!activity.isFinishing()&&!activity.isDestroyed())new AlertDialog.Builder(activity).setTitle("APK assessment unavailable").setMessage(error.toString()+"\n\nNo compatibility recommendation or installation was performed. Choose the original complete APK.").setPositiveButton("OK",null).show();});}
            finally {cached.delete();hideProgress();ui.post(()->assessingApk=false);}
        },"apk-repair-assessment").start();
    }
    /**
     * Shows the assessment report, with buttons to convert the game normally, with the runtime
     * repairs it was found to need, or (for the few builds it applies to) the experimental Unity
     * repair.
     */
    private void showApkAssessment(Uri uri,ApkRepairAssessment.Result assessment) {
        if(assessment.runsInside!=null){offerInside(uri,assessment);return;}
        if(assessment.wrongCpu!=null){   // no conversion changes this: Android would refuse the install at the very end
            android.util.Log.i("PocketKiln","adding "+assessment.packageName+": made for "+assessment.wrongCpu+", this phone runs "+java.util.Arrays.toString(android.os.Build.SUPPORTED_ABIS));
            new AlertDialog.Builder(activity).setTitle("This phone can't run this game").setMessage(InstallReceiver.wrongCpu(assessment.wrongCpu)).setPositiveButton("OK",null).show();
            return;
        }
        TextView text=new TextView(activity);text.setPadding(dp(20),dp(12),dp(20),dp(12));text.setText(assessment.report);text.setTextIsSelectable(true);
        android.widget.ScrollView scroll=new android.widget.ScrollView(activity);scroll.addView(text);
        AlertDialog.Builder dialog=new AlertDialog.Builder(activity).setTitle("APK assessment and suggested fixes").setView(scroll).setNegativeButton("Cancel",null);
        if(assessment.suggested==ApkRepairAssessment.Route.NONE)dialog.setPositiveButton("All conversion options",(d,w)->chooseImportMode(uri));
        else {
            String label=assessment.suggested==ApkRepairAssessment.Route.EXPERIMENTAL?"Review experiment":assessment.suggested==ApkRepairAssessment.Route.STARTUP?"Review suggested fixes":"Review standard conversion";
            dialog.setPositiveButton(label,(d,w)->{
                if(assessment.suggested==ApkRepairAssessment.Route.EXPERIMENTAL)confirmExperimentalImport(uri);
                else confirmImport(uri,assessment.suggested==ApkRepairAssessment.Route.STARTUP);
            }).setNeutralButton("All conversion options",(d,w)->chooseImportMode(uri));
        }
        dialog.show();
    }

    // ------------------------------------------------------------ Quest games (QuestConverter, vr/)

    /** Asks how a Quest game should be played, and says what will be different about it. */
    private void offerQuest(Uri uri,QuestConverter.Game game) {
        android.util.Log.i("PocketKiln","Quest game "+game.pkg+": "+(game.problem==null?"can be converted, moves by "+game.walk:game.problem));
        if(game.problem!=null){new AlertDialog.Builder(activity).setTitle("This Quest game can't be added").setMessage(game.problem).setPositiveButton("OK",null).show();return;}
        LinearLayout content=new LinearLayout(activity);content.setOrientation(LinearLayout.VERTICAL);content.setPadding(dp(22),dp(10),dp(22),dp(8));
        TextView info=new TextView(activity);
        info.setText("PocketKiln gives the game a stand-in headset, so it can be played on this phone's screen. This is experimental: some games won't start.\n\nHow do you want to play?");
        content.addView(info);
        android.widget.RadioGroup how=new android.widget.RadioGroup(activity);
        android.widget.RadioButton touch=new android.widget.RadioButton(activity),camera=new android.widget.RadioButton(activity);
        touch.setId(1);camera.setId(2);touch.setText("Touch\nEverything on the screen, no camera");camera.setText("Camera VR (experimental)\nThe front camera follows your real hands");
        touch.setPadding(dp(6),dp(8),0,dp(8));camera.setPadding(dp(6),dp(8),0,dp(8));
        how.addView(touch);how.addView(camera);how.check(1);content.addView(how);
        TextView notes=new TextView(activity);
        StringBuilder n=new StringBuilder("You can change this later with the ⚙ button in the game.");
        if("hands".equals(game.walk))n.append("\n\nThis game is played with bare hands, no controllers. By touch, your fingers are the hands.");
        if(game.wasOnline)n.append("\n\nIt will run offline. Moving by touch around other players could look like cheating and get your account banned, so online play is left out.");
        android.widget.CheckBox keepMeta=new android.widget.CheckBox(activity);
        if(game.metaAccount){
            keepMeta.setText("Keep original Meta library (test)");
            content.addView(keepMeta);
            n.append("\n\nBy default PocketKiln reports Meta as unavailable. Check this to let the game try its own Meta library offline. It may close if Quest services are missing. To undo this, add the original APK again with the box unchecked.");
        }
        if(game.files)n.append("\n\nIts data isn't in the APK. When you first start it, it asks for the folder the data is in ("+game.pkg+", usually inside \"obb\") and copies it, so the phone needs room for all of it.");
        n.append("\n\nThe copy is signed by this phone. If the original is installed, uninstall it first.");
        notes.setText(n);notes.setAlpha(.8f);content.addView(notes);
        android.widget.ScrollView scroll=new android.widget.ScrollView(activity);scroll.addView(content);
        new AlertDialog.Builder(activity).setTitle("Quest VR game").setView(scroll).setPositiveButton("Add game",(d,w)->{
            boolean cam=how.getCheckedRadioButtonId()==2;
            if(cam&&checkSelfPermission(android.Manifest.permission.CAMERA)!=android.content.pm.PackageManager.PERMISSION_GRANTED)activity.requestPermissions(new String[]{android.Manifest.permission.CAMERA},7317);
            importQuest(uri,game,cam,game.metaAccount && keepMeta.isChecked());
        }).setNegativeButton("Cancel",null).show();
    }

    private void importQuest(Uri uri,QuestConverter.Game game,boolean camera,boolean keepMeta) {
        converting("Copying the game…",5);
        new Thread(()->{
            File dir=new File(getCacheDir(),"import-"+java.util.UUID.randomUUID()),original=new File(dir,"original.apk"),patched=new File(dir,"patched.apk"),signed=new File(dir,"signed.apk");
            boolean installing=false;
            try {
                if(!dir.mkdirs())throw new java.io.IOException("can't make a folder to work in");
                ApkRebuilder.copy(getContentResolver().openInputStream(uri),original);
                if(dir.getUsableSpace()<original.length()*2+(200L<<20))throw new java.io.IOException("there isn't enough free space on the phone ("+((original.length()*3>>20)+200)+" MB is needed while converting)");
                byte[] headset,overlay,bridge,meta;
                try(java.io.InputStream in=getResources().openRawResource(R.raw.vr_headset)){headset=ApkRebuilder.readAll(in);}
                try(java.io.InputStream in=getResources().openRawResource(R.raw.vr_overlay)){overlay=ApkRebuilder.readAll(in);}
                try(java.io.InputStream in=getResources().openRawResource(R.raw.game_bridge)){bridge=ApkRebuilder.readAll(in);}
                try(java.io.InputStream in=getResources().openRawResource(R.raw.vr_meta)){meta=ApkRebuilder.readAll(in);}
                converting("Adding the stand-in headset…",30);
                QuestConverter.convert(original,patched,headset,overlay,bridge,meta,game.walk,game.knowsHands,camera,keepMeta,p->converting("Adding the stand-in headset…",30+p*4/10));
                original.delete();
                converting("Signing it with this phone's key…",75);
                GameSigner.sign(this,patched,signed);
                patched.delete();
                installing=true;
                installConverted(signed,game.pkg);
            }catch(Throwable t){
                String msg=t.getMessage()!=null?t.getMessage():t.toString();
                android.util.Log.w("PocketKiln","Quest game",t);
                ui.post(()->host.conversionEnded(null,"Couldn't add this game: "+msg));
            }finally {
                original.delete();patched.delete();
                if(!installing){signed.delete();dir.delete();}
            }
        },"import-quest").start();
    }

    private void chooseImportMode(Uri uri) {
        new AlertDialog.Builder(activity).setTitle("Game conversion")
            .setItems(new String[]{"Android install compatibility + touch", "Startup repairs + touch — native engines / legacy SDKs", "Experimental Unity embedded-runtime repair + touch"},(dialog,which)-> {
                if(which==2)confirmExperimentalImport(uri);
                else confirmImport(uri,which==1);})
            .setNegativeButton("Cancel",null).show();
    }

    /**
     * The confirmation for the experimental embedded-runtime Unity repair, with what it does and
     * its risks.
     */
    private void confirmExperimentalImport(Uri uri) {
        LinearLayout content=new LinearLayout(activity);content.setOrientation(LinearLayout.VERTICAL);content.setPadding(dp(20),dp(8),dp(20),dp(8));
        TextView info=new TextView(activity);info.setText("Use the complete original APK. This attempts the ARM-only embedded-runtime repair tested locally with Monocle Man: replace a structurally matched proxy pair with its real runtimes and repair Unity's ARM finalizer. Other APKs with the same supported structure can match.\n\nLocal checks do not prove whole-program safety or phone startup. Unsupported layouts and Thumb-dependent repairs remain unchanged. The report explains the result before installation. Assets are preserved. A matching Unity CPU-description getter receives a null-string fallback.\n\nEvery conversion attempts to add the existing OUYA pad to matching game activities. Input compatibility is reported separately; some games may ignore fallback events. Offline purchase hooks are off for this experiment. Existing saves may matter when replacing an installed game.\n\nOrdinary startup repairs and the APK doctor do not select this experiment.");content.addView(info);
        android.widget.ScrollView scroll=new android.widget.ScrollView(activity);scroll.addView(content);
        new AlertDialog.Builder(activity).setTitle("Experimental Unity runtime repair").setView(scroll)
            .setPositiveButton("Inspect and prepare test",(dialog,which)->importApk(uri,false,true,false,false,false,false))
            .setNegativeButton("Cancel",null).show();
    }

    /**
     * The options before converting a game: keeping its original Android version (Shizuku install),
     * full screen on wide phones, the low-address helper, cheats; with an explanation of what the
     * conversion will do.
     */
    private void confirmImport(Uri uri,boolean runtimeRepair) {
        LinearLayout content=new LinearLayout(activity);content.setOrientation(LinearLayout.VERTICAL);content.setPadding(dp(20),dp(8),dp(20),dp(8));
        TextView explanation=new TextView(activity);
        String common="";
        String details;
        if(runtimeRepair)details="Unity 4.3.4f1 / NativeActivity (AD2442 inspected build): repairs text-relocation loading in libmain, Mono and the player. The report should show three matching libraries repaired. Phone startup is not yet verified.\n\nUnity 4.1.1f4 / Abbigale: repairs the inspected real Mono/player runtimes. When found under assets/libs, promotes them to normal Android loading to bypass the legacy embedded loader implicated by the recursive string-error crash. Requires the original complete APK. Launch with these exact runtimes is confirmed by the owner; purchases remain a separate compatibility attempt.\n\nUnity / Mono 4.1.5f1: attempts to fix text-relocation library-loading crashes (matching builds inspected in Muffin Knight).\n\nKnown Unity loader proxies (including Abbigale): fixes text-relocation loading in the small Mono/player loaders. Their embedded runtimes may still need a separate repair; the report identifies loader-only results.\n\nMarmalade / Vector 1.0.7: fixes text-relocation loading and the null JNI surface-buffer release. Launch and touch input are confirmed with the inspected Vector 1.0.7 build.\n\nFrima / Space Shooter 1.1.3: repairs its relocated initializer.\n\nAdobe AIR: repairs code-literal relocations in the inspected Core/native-extension builds. Old private Android media dependencies may still block startup. Zombie Toaster must match these library fingerprints to receive this repair.\n\nNative engine rewrites still require exact supported library builds. Shared rules also attempt stale TEXTREL declaration cleanup when all supported loader writes are proven writable, and a null-context shutdown guard for matching OUYA content SDK methods. Actual code relocations and unavailable services remain unresolved by those rules. The report names each matched fix. This is not a universal engine repair. Final Fantasy III startup is not covered. Unity loader proxies require their real runtimes under assets/libs in the original APK. Use the original complete APK.\n\n"+"Every conversion attempts to embed the OUYA pad into matching game activities; native repair and touch compatibility are reported separately. "+"A successful launch or input response is not guaranteed. Offline purchases are controlled by the checkbox above and reported separately.";
        else details="Every conversion attempts to add the on-screen OUYA pad using native Unity/Marmalade input when available, otherwise Android gamepad/keyboard events. Games requiring a physical controller may ignore the fallback.\n\n"+"No native startup repair selected. The conversion report identifies supported input routes.";
        if(runtimeRepair)details+="\n\nAdobe AIR diagnostics: matching loaders also log their original hidden library-loading error. This adds information, not native compatibility. After a failed launch, export the full global game log; the crash-only report may contain just the later nativeSurfaceCreated error.";
        if(runtimeRepair)details+="\n\nShared startup repairs also cover old implicit service requests (e.g. MOGA, Google Analytics), null-cursor OUYA game-data cleanup and public NDK library build paths. The conversion report identifies matches and remaining unsupported problems.";
        android.widget.CheckBox keep=new android.widget.CheckBox(activity);
        keep.setText("Keep the game's original Android version (installs through Shizuku)");
        keep.setChecked(false);content.addView(keep);
        TextView keepInfo=new TextView(activity);
        keepInfo.setText("Needed for Adobe AIR and other old engines whose libraries rewrite their own code when loading: Android only allows that for apps built for old versions, but Android 14 installs those only through a shell install. Requires Shizuku running during the install; you can turn Developer options off afterwards.\nChecking this game's libraries…\n");
        content.addView(keepInfo);
        android.widget.CheckBox wide=new android.widget.CheckBox(activity);
        wide.setText("Full screen on wide phones");
        wide.setChecked(false);content.addView(wide);
        TextView wideInfo=new TextView(activity);
        wideInfo.setText("Android shows old games no wider than 1.86:1, with black bars at the sides of a modern phone. Tick to let this game fill the screen. "
                + "This also fixes taps landing off-target in games such as N.O.V.A. 3. Leave it off if the game looks stretched or its menus sit in the wrong place.\n");
        content.addView(wideInfo);
        android.widget.CheckBox hidden=new android.widget.CheckBox(activity);
        hidden.setText("Start with the touch controls hidden");
        hidden.setChecked(false);content.addView(hidden);
        TextView hiddenInfo=new TextView(activity);
        hiddenInfo.setText("For playing with a real controller: nothing of PocketKiln's is drawn over the game. Press your phone's Back button in the game for PocketKiln's menu, where you can show the controls again.\n");
        content.addView(hiddenInfo);
        android.widget.CheckBox cheat=new android.widget.CheckBox(activity);
        cheat.setText("Cheat menu (single-player games)");
        cheat.setChecked(false);content.addView(cheat);
        TextView cheatInfo=new TextView(activity);
        cheatInfo.setText("Adds a Cheats button to the touch controls: search the game's memory for a value such as coins or lives, then change or freeze it, like Cheat Engine. "
                + "Cheats are saved for the next time you play. Works only on this game's own memory, with no root. For offline, single-player play; don't use it on purchases or anything paid.\n");
        content.addView(cheatInfo);
        android.widget.CheckBox low=new android.widget.CheckBox(activity);
        low.setText("Experiment: keep the game's memory below 2 GB");
        low.setChecked(false);content.addView(low);
        TextView lowInfo=new TextView(activity);
        lowInfo.setText("For 32-bit games that crash inside their own engine on modern phones (being tested with Soul Fjord). The OUYA kept a game's memory below 3 GB; on a 64-bit phone it can reach 4 GB, which some old engines mishandle. When ticked, a small PocketKiln helper starts first and blocks the unused memory range above 2 GB (3 GB if room is short). The game's own code and libraries are not changed. Its result appears in the global game log under PocketRelicLowAddr. Leave unticked unless testing.\n");
        content.addView(lowInfo);
        new Thread(()->{
            String needs=textRelocationLibrary(uri);
            ui.post(()->{
                String base="Needed for Adobe AIR and other old engines whose libraries rewrite their own code when loading: Android only allows that for apps built for old versions, but Android 14 installs those only through a shell install. Requires Shizuku running during the install; you can turn Developer options off afterwards.\n";
                if(needs!=null){keep.setChecked(true);keepInfo.setText(base+"Ticked automatically: "+needs+" rewrites its own code when loading.\n");}
                else keepInfo.setText(base+"Not needed for this game: no such libraries found.\n");
            });
        },"scan-text-relocations").start();
        explanation.setText(common+details);content.addView(explanation);
        android.widget.ScrollView scroll=new android.widget.ScrollView(activity);scroll.addView(content);
        new AlertDialog.Builder(activity).setTitle(runtimeRepair?"Startup repairs":"Conversion options").setView(scroll)
            .setPositiveButton("Inspect and convert",(dialog,which)->importApk(uri,runtimeRepair,false,keep.isChecked(),low.isChecked(),wide.isChecked(),cheat.isChecked(),hidden.isChecked()))
            .setNegativeButton("Cancel",null).show();
    }
    /** First ARM native library in the APK that declares text relocations, or null. */
    private String textRelocationLibrary(Uri uri){
        try(java.util.zip.ZipInputStream zip=new java.util.zip.ZipInputStream(new java.io.BufferedInputStream(getContentResolver().openInputStream(uri)))){
            for(java.util.zip.ZipEntry e;(e=zip.getNextEntry())!=null;){
                String n=e.getName();if(!n.matches("lib/armeabi(-v7a)?/[^/]+\\.so"))continue;
                java.io.ByteArrayOutputStream out=new java.io.ByteArrayOutputStream();byte[] buffer=new byte[1<<16];long total=0;
                for(int r;(r=zip.read(buffer))>0;){total+=r;if(total>32L*1024*1024)break;out.write(buffer,0,r);}
                if(total<=32L*1024*1024&&NativeStartupChecks.hasTextRelocations(out.toByteArray()))return n.substring(n.lastIndexOf('/')+1);
            }
        }catch(Exception ignored){}
        return null;
    }
    /**
     * Installs a converted game. Keeping its original Android version needs Shizuku (Android
     * refuses such installs otherwise); the game is remembered as imported either way.
     */
    private void installConverted(File signed,String pkg,boolean keepTarget){
        if(keepTarget){
            Set<String> imported=new HashSet<>(prefs().getStringSet("imported",new HashSet<>()));
            imported.add(pkg);prefs().edit().putStringSet("imported",imported).apply();
            converting("Installing through Shizuku…",95);
            ShizukuInstaller.install(this,signed,(ok,message)->{
                signed.delete();signed.getParentFile().delete();
                ui.post(()->{
                    if(ok){host.conversionEnded(pkg,null);sendBroadcast(new Intent(ACTION_REFRESH).setPackage(getPackageName()));}
                    else host.conversionEnded(null,"Shizuku install failed: "+message+"\n\nIf the game was installed before with a different signature, uninstall it first.");
                });
            });
            return;
        }
        installConverted(signed,pkg);
    }
    /**
     * Installs a converted game with Android's own installer (on a background thread), and
     * remembers it as imported.
     */
    private void installConverted(File signed,String pkg){
        new Thread(()->{
            try {
                Set<String> imported=new HashSet<>(prefs().getStringSet("imported",new HashSet<>()));
                imported.add(pkg);prefs().edit().putStringSet("imported",imported).apply();
                converting("Installing…",95);GameInstaller.install(this,signed);ui.post(()->host.conversionEnded(pkg,null));
            }catch(Exception error){ui.post(()->host.conversionEnded(null,"Installation failed: "+error));}
            finally {signed.delete();signed.getParentFile().delete();}
        },"install-conversion").start();
    }

    /**
     * Converts an OUYA game: copies the APK, rewrites it for this Android version
     * (ApkRebuilder.prepareForInstall: manifest, compatibility rules, the game bridge and any
     * native helpers chosen), signs it with this phone's key, shows the compatibility report if
     * there is one, and installs it.
     */
    private void importApk(Uri uri, boolean runtimeRepair, boolean experimental, boolean keepTarget, boolean lowAddress, boolean fullScreen, boolean cheats) {
        importApk(uri,runtimeRepair,experimental,keepTarget,lowAddress,fullScreen,cheats,false);
    }
    private void importApk(Uri uri, boolean runtimeRepair, boolean experimental, boolean keepTarget, boolean lowAddress, boolean fullScreen, boolean cheats, boolean controlsHidden) {
        converting("Copying the game…",5);
        new Thread(() -> {
            File dir = new File(getCacheDir(), "import-"+java.util.UUID.randomUUID());
            File original = new File(dir, "original.apk");
            File patched = new File(dir, "patched.apk");
            File signed = new File(dir, "signed.apk");
            try {
                dir.mkdirs();
                ApkRebuilder.copy(getContentResolver().openInputStream(uri), original);

                converting("Updating it for this version of Android…",30);
                byte[] bridge=null;
                try(java.io.InputStream input=getResources().openRawResource(R.raw.game_bridge)) {
                    bridge=ApkRebuilder.readAll(input);
                }
                byte[] lowAddressLibrary=null;
                if(lowAddress)try(java.io.InputStream input=getResources().openRawResource(R.raw.pocketouya_lowaddr)) {
                    lowAddressLibrary=ApkRebuilder.readAll(input);
                }
                byte[] glesShim=null;
                if(runtimeRepair)try(java.io.InputStream input=getResources().openRawResource(R.raw.pocketouya_gles)) {
                    glesShim=ApkRebuilder.readAll(input);
                }
                byte[] cheat32=null,cheat64=null;
                if(cheats){
                    try(java.io.InputStream input=getResources().openRawResource(R.raw.pocketouya_cheatmem_v7a)){cheat32=ApkRebuilder.readAll(input);}
                    try(java.io.InputStream input=getResources().openRawResource(R.raw.pocketouya_cheatmem_arm64)){cheat64=ApkRebuilder.readAll(input);}
                }
                ManifestPatcher.Result r = ApkRebuilder.prepareForInstall(original,patched,bridge,runtimeRepair,experimental,keepTarget?ManifestPatcher.KEEP_TARGET:ModernApkDoctor.minimumTarget(android.os.Build.VERSION.SDK_INT),lowAddressLibrary,glesShim,fullScreen,cheat32,cheat64,controlsHidden);
                original.delete();

                converting("Signing it with this phone's key…",80);
                GameSigner.sign(this, patched, signed);
                patched.delete();

                converting("Converted",90);
                if(!r.compatibilityReport.isEmpty())ui.post(()->new AlertDialog.Builder(activity)
                    .setTitle("Conversion compatibility report").setMessage(r.compatibilityReport)
                    .setPositiveButton("Install",(dialog,which)->installConverted(signed,r.packageName,keepTarget))
                    .setNegativeButton("Cancel",(dialog,which)->{signed.delete();dir.delete();host.conversionEnded(null,"Cancelled: the game wasn't installed.");})
                    .setOnCancelListener(dialog->{signed.delete();dir.delete();host.conversionEnded(null,"Cancelled: the game wasn't installed.");}).show());
                else installConverted(signed,r.packageName,keepTarget);
            } catch (Throwable t) {
                signed.delete();
                String msg = t.getMessage() != null ? t.getMessage() : t.toString();
                ui.post(() -> host.conversionEnded(null, "Couldn't add this game: " + msg));
            } finally {
                original.delete();
                patched.delete();
                if(!signed.exists())dir.delete();
            }
        }, "import").start();
    }
}
