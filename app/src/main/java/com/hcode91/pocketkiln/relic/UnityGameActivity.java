package com.hcode91.pocketkiln.relic;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.hardware.input.InputManager;
import android.media.MediaPlayer;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.text.InputType;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import com.hcode91.pocketkiln.Achievements;
import com.hcode91.pocketkiln.EngineAchievements;
import com.hcode91.pocketkiln.UnityControls;

import java.io.File;
import java.io.FileInputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Plays an old 32-bit Unity, ShiVa3D or Corona game (made for Android before 64-bit phones) inside PocketKiln, without installing
 * it: the game's own engine runs through the 32-bit translator, and this screen gives it a window, touches, controllers,
 * its videos and a keyboard. Lives in its own process so each launch starts from a clean engine.
 */
public class UnityGameActivity extends Activity implements SurfaceHolder.Callback, UnityEngine.Host, InputManager.InputDeviceListener {
    static final String EXTRA_APK = "apk", EXTRA_PKG = "pkg", EXTRA_NAME = "name", EXTRA_VERSION = "version", EXTRA_ORIENTATION = "orientation", EXTRA_ENGINE = "engine", EXTRA_VERSION_NAME = "versionName";

    private final Handler ui = new Handler(Looper.getMainLooper());
    private FrameLayout root;
    private TextView starting;
    private String name;
    private boolean ended, resumed;
    private SurfaceView view;
    private UnityControls controls;
    private int taps;
    private boolean gameStick;
    private String pkg;
    private File saves;
    private Achievements.Popup popup;
    private final EngineSounds sounds = new EngineSounds();
    private InputManager inputs;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        Intent in = getIntent();
        name = in.getStringExtra(EXTRA_NAME);
        if (name == null) name = "Game";
        String pkg = in.getStringExtra(EXTRA_PKG);
        setRequestedOrientation(in.getIntExtra(EXTRA_ORIENTATION, android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE));
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(lp);
        LaunchLogging.append(this, name, "Unity engine", "Game screen created; starting the game's own 32-bit engine.");

        root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        view = new SurfaceView(this) {
            @Override protected void onMeasure(int w, int h) {  // some games draw a TV's shape only
                int hh = MeasureSpec.getSize(h);
                int ww = controls == null ? MeasureSpec.getSize(w) : controls.pictureWidth(MeasureSpec.getSize(w), hh);
                setMeasuredDimension(ww, hh);
            }
        };
        root.addView(view, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
        String engine = in.getStringExtra(EXTRA_ENGINE);
        gameStick = !"shiva".equals(engine) && (pkg.endsWith(".gamestick") || madeForGameStick(in.getStringExtra(EXTRA_APK)));
        controls = new UnityControls(this, root, view, pkg, name, gameStick, "corona".equals(engine), new UnityControls.Engine() {
            @Override public void touch(int action, int index, int[] ids, float[] v, long time) {
                if (video != null || ended) return;
                if (action == MotionEvent.ACTION_DOWN && taps++ < 40)  // for the log: where taps land
                    note("tap " + (int) v[index * 3] + "," + (int) v[index * 3 + 1] + " of " + view.getWidth() + "x" + view.getHeight());
                UnityEngine.touch(action, index, ids, v, time);
            }
            @Override public void key(int action, int code, int unicode, long time) { if (video == null && !ended) UnityEngine.key(0, action, code, unicode, 0, time); }
            @Override public void padKey(int action, int code, long time) { if (video == null && !ended) UnityEngine.key(UnityControls.PAD_ID, action, code, 0, 0, time); }
            @Override public void padAxes(float[] v, long time) { if (!ended) UnityEngine.joystick(UnityControls.PAD_ID, UnityControls.PAD_AXES, v, time); }
            @Override public void pause(boolean paused) { if (!paused) ui.postDelayed(() -> goOn(), 200); else if (!ended) UnityEngine.pause(true); }
            @Override public void fullScreen() { UnityGameActivity.this.fullScreen(); }
        });
        view.getHolder().addCallback(this);
        starting = new TextView(this);
        starting.setText("Starting " + name + "…");
        starting.setTextColor(0xffcccccc);
        starting.setTextSize(16);
        root.addView(starting, new FrameLayout.LayoutParams(-2, -2, Gravity.CENTER));
        setContentView(root);
        fullScreen();

        File dir = new File(RelicDirs.files(this), "unity/" + pkg);
        dir.mkdirs();
        UnityEngine.host = this;
        Locale l = Locale.getDefault();
        String iso3;
        try { iso3 = l.getISO3Language(); } catch (java.util.MissingResourceException e) { iso3 = "eng"; }
        saves = dir;
        this.pkg = pkg;
        popup = EngineAchievements.popup(root, pkg);
        String version = in.getStringExtra(EXTRA_VERSION_NAME);
        UnityEngine.start(engine == null ? "unity" : engine, in.getStringExtra(EXTRA_APK), dir.getAbsolutePath(), pkg, in.getIntExtra(EXTRA_VERSION, 1),
                version == null ? "1.0" : version, EngineAchievements.done(pkg, dir),
                getResources().getDisplayMetrics().densityDpi, gameStick ? "GameStick" : android.os.Build.MODEL, gameStick ? "PlayJam" : android.os.Build.MANUFACTURER, l.getLanguage(), iso3, l.getCountry());
        inputs = (InputManager) getSystemService(INPUT_SERVICE);
        inputs.registerInputDeviceListener(this, ui);
        sendPads();
    }

    /** Whether the game was built for the GameStick (PlayJam's TV box): its Java code then has the box's own services in it. */
    private static boolean madeForGameStick(String apk) {
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk)) {
            java.util.zip.ZipEntry e = zip.getEntry("classes.dex");
            if (e == null) return false;
            byte[] find = "com/playjam/".getBytes(java.nio.charset.StandardCharsets.US_ASCII), buffer = new byte[1 << 16];
            int at = 0;
            try (java.io.InputStream in = zip.getInputStream(e)) {
                for (int n; (n = in.read(buffer)) != -1; )
                    for (int i = 0; i < n; i++) {
                        at = buffer[i] == find[at] ? at + 1 : buffer[i] == find[0] ? 1 : 0;
                        if (at == find.length) return true;
                    }
            }
        } catch (java.io.IOException | RuntimeException ignored) {}
        return false;
    }

    private void fullScreen() {
        WindowInsetsController c = getWindow().getInsetsController();
        if (c == null) return;
        c.hide(WindowInsets.Type.systemBars());
        c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
    }

    // ---------------------------------------------------------------- the window and the activity's life

    @Override public void surfaceCreated(SurfaceHolder h) {}
    @Override public void surfaceChanged(SurfaceHolder h, int format, int w, int hh) { UnityEngine.surface(h.getSurface(), w, hh, view.getWidth(), view.getHeight()); }
    @Override public void surfaceDestroyed(SurfaceHolder h) { UnityEngine.surface(null, 0, 0, 0, 0); }

    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        fullScreen();
        if (video != null) video.resume();
        if (!controls.getEditing()) UnityEngine.pause(false);
    }
    @Override protected void onPause() {
        resumed = false;
        controls.releaseAll();
        if (video != null) video.pause();
        UnityEngine.pause(true);
        super.onPause();
    }
    @Override protected void onDestroy() {
        UnityEngine.host = null;
        sounds.close();
        inputs.unregisterInputDeviceListener(this);
        super.onDestroy();
        if (isFinishing()) {
            UnityEngine.quit();
            android.os.Process.killProcess(android.os.Process.myPid());  // the engine can't be started twice in one process
        }
    }
    @Override public void onWindowFocusChanged(boolean focus) { super.onWindowFocusChanged(focus); if (focus) { fullScreen(); goOn(); } }

    /** The game goes on, unless something is open over it (a menu, a dialog, the control editor). */
    private void goOn() { if (resumed && !ended && !controls.getEditing() && hasWindowFocus()) UnityEngine.pause(false); }

    // ---------------------------------------------------------------- input

    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        boolean pad = isPad(e.getDevice());
        if (code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN || code == KeyEvent.KEYCODE_VOLUME_MUTE
                || (code == KeyEvent.KEYCODE_BACK && !pad) || ended) return super.dispatchKeyEvent(e);
        if (video != null) {
            if (e.getAction() == KeyEvent.ACTION_DOWN) video.input();
            return true;
        }
        if (controls.key(e)) return true;
        if (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP)
            UnityEngine.key(pad ? e.getDeviceId() : 0, e.getAction(), code, e.getUnicodeChar(), e.getRepeatCount(), e.getEventTime());
        return true;
    }

    private static boolean isPad(InputDevice d) {
        // some phones list their fingerprint sensor or side buttons as a "gamepad": a real one has an A button or a stick
        if (d == null || d.isVirtual() || !(d.hasKeys(KeyEvent.KEYCODE_BUTTON_A)[0] || d.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_JOYSTICK) != null)) return false;
        int s = d.getSources();
        return (s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if ((e.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK || e.getAction() != MotionEvent.ACTION_MOVE || video != null || ended)
            return super.dispatchGenericMotionEvent(e);
        InputDevice d = e.getDevice();
        if (d == null || controls.axes(e)) return true;
        List<InputDevice.MotionRange> r = joystickRanges(d);
        int[] axes = new int[r.size()];
        float[] v = new float[r.size()];
        for (int i = 0; i < axes.length; i++) {
            axes[i] = r.get(i).getAxis();
            v[i] = e.getAxisValue(axes[i]);
        }
        UnityEngine.joystick(e.getDeviceId(), axes, v, e.getEventTime());
        return true;
    }

    private static List<InputDevice.MotionRange> joystickRanges(InputDevice d) {
        List<InputDevice.MotionRange> out = new ArrayList<>();
        for (InputDevice.MotionRange r : d.getMotionRanges()) if ((r.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) != 0) out.add(r);
        return out;
    }

    private static final String GAMESTICK_PAD = "GameStick Controller ";

    /** Tells the game which controllers are connected. */
    private void sendPads() {
        List<InputDevice> pads = new ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) { InputDevice d = InputDevice.getDevice(id); if (isPad(d)) pads.add(d); }
        controls.realPad(!pads.isEmpty());
        if (pads.isEmpty() && controls.getWantsPad()) {  // the fingers' own
            float[] axes = new float[UnityControls.PAD_AXES.length * 5];
            for (int k = 0; k < UnityControls.PAD_AXES.length; k++) {
                axes[k * 5] = UnityControls.PAD_AXES[k];
                axes[k * 5 + 1] = -1;
                axes[k * 5 + 2] = 1;
            }
            note("controllers: on the screen");
            UnityEngine.pads(new int[]{UnityControls.PAD_ID}, new String[]{GAMESTICK_PAD + 1}, new String[]{"touch"},
                    new int[]{InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK}, new float[][]{axes});
            return;
        }
        int n = pads.size();
        int[] ids = new int[n], sources = new int[n];
        String[] names = new String[n], descriptors = new String[n];
        float[][] axes = new float[n][];
        for (int i = 0; i < n; i++) {
            InputDevice d = pads.get(i);
            ids[i] = d.getId();
            sources[i] = d.getSources();
            names[i] = gameStick ? GAMESTICK_PAD + (i + 1) : d.getName();  // some of its games know no other
            descriptors[i] = d.getDescriptor();
            List<InputDevice.MotionRange> r = joystickRanges(d);
            axes[i] = new float[r.size() * 5];
            for (int k = 0; k < r.size(); k++) {
                InputDevice.MotionRange m = r.get(k);
                float[] v = {m.getAxis(), m.getMin(), m.getMax(), m.getFlat(), m.getFuzz()};
                System.arraycopy(v, 0, axes[i], k * 5, 5);
            }
        }
        note("controllers: " + java.util.Arrays.toString(names));
        UnityEngine.pads(ids, names, descriptors, sources, axes);
    }
    @Override public void onInputDeviceAdded(int id) { sendPads(); }
    @Override public void onInputDeviceRemoved(int id) { sendPads(); }
    @Override public void onInputDeviceChanged(int id) { sendPads(); }

    /** Back: PocketKiln's own menu. The game's Back (often its pause or previous menu) is the first choice in it. */
    @Override public void onBackPressed() {
        if (video != null) { video.input(); return; }
        if (ended) { finish(); return; }
        if (controls.backPressed()) return;
        controls.releaseAll();
        UnityEngine.pause(true);
        List<String> items = new ArrayList<>(List.of("Keep playing", "Back, in the game", "Controls"));
        if (EngineAchievements.forGame(pkg) != null) items.add("Achievements");
        items.add("Show log");
        items.add("Quit");
        new AlertDialog.Builder(this).setTitle(name)
                .setItems(items.toArray(new String[0]), (d, which) -> {
                    switch (items.get(which)) {
                        case "Back, in the game": ui.postDelayed(controls::back, 300); break;
                        case "Controls": controls.show(); break;
                        case "Achievements": showAchievements(); break;
                        case "Show log": showLog("Log", false); break;
                        case "Quit": finishGame(); break;
                    }
                })
                .setOnDismissListener(d -> fullScreen()).show();  // the game goes on when this screen has the focus again
    }

    /** Things this screen saw, for the game's log. */
    private final StringBuilder notes = new StringBuilder();
    private void note(String s) { notes.append(s).append('\n'); }
    private String log() { return UnityEngine.log() + "\nscreen:\n" + notes; }

    private void finishGame() {
        ended = true;
        LaunchLogging.append(this, name, "Engine closed", log());
        finish();
    }

    private void showLog(String title, boolean thenClose) {
        String text = log();
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextIsSelectable(true);
        tv.setTextSize(11);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setPadding(32, 24, 32, 24);
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this).setTitle(title).setView(sv).setCancelable(!thenClose)
                .setPositiveButton("Copy", (d, w) -> {
                    ((ClipboardManager) getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("engine log", text));
                    Toast.makeText(this, "Log copied", Toast.LENGTH_SHORT).show();
                    if (thenClose) finish();
                })
                .setNegativeButton("Close", (d, w) -> { if (thenClose) finish(); }).show();
    }

    // ---------------------------------------------------------------- what the engine asks for

    @Override public void firstFrame() { ui.post(() -> root.removeView(starting)); }

    @Override public void ended(String error) {
        ui.post(() -> {
            if (ended) return;
            ended = true;
            LaunchLogging.append(this, name, error == null ? "Engine closed" : "Engine stopped", log());
            if (error == null) finish();
            else showLog("The game stopped: " + error, true);
        });
    }

    @Override public void scene(int n) { ui.post(() -> { if (!ended) controls.scene(n); }); }
    @Override public void screenSize(int w, int h) {
        ui.post(() -> { if (w > 0 && h > 0) view.getHolder().setFixedSize(w, h); else view.getHolder().setSizeFromLayout(); });
    }

    @Override public void achievement(String id, float percent, boolean absolute) {
        ui.post(() -> {
            int got = EngineAchievements.report(pkg, saves, id, percent, absolute);
            note("achievement " + id + (absolute ? " at " : " +") + percent + "%" + (got >= 0 ? ", unlocked" : ""));
            if (got >= 0 && popup != null) popup.show(got);
        });
    }
    @Override public void showAchievements() {
        ui.post(() -> {
            if (EngineAchievements.forGame(pkg) == null || ended) return;
            UnityEngine.pause(true);
            EngineAchievements.show(this, pkg, saves, () -> { fullScreen(); goOn(); });
        });
    }
    @Override public void alert(String title, String text, String[] buttons) {
        ui.post(() -> {
            if (isFinishing()) return;
            controls.releaseAll();
            boolean[] answered = {false};
            java.util.function.IntConsumer done = k -> { if (!answered[0]) { answered[0] = true; UnityEngine.alertResult(k); } };
            AlertDialog.Builder b = new AlertDialog.Builder(this).setTitle(text.isEmpty() ? title : title + "\n\n" + text)  // a list has no room for a message
                    .setOnDismissListener(d -> { done.accept(-1); fullScreen(); });
            if (buttons.length > 3) b.setItems(buttons, (d, k) -> done.accept(k));
            else {
                b.setTitle(title).setMessage(text);
                if (buttons.length > 0) b.setPositiveButton(buttons[0], (d, k) -> done.accept(0));
                if (buttons.length > 1) b.setNeutralButton(buttons[1], (d, k) -> done.accept(1));
                if (buttons.length > 2) b.setNegativeButton(buttons[2], (d, k) -> done.accept(2));
            }
            b.show();
        });
    }
    @Override public void stopVideo() { ui.post(() -> { if (video != null) video.end(); }); }
    @Override public int media(String op, int id, String path, float volume, boolean loop, float pitch) { return sounds.run(op, id, path, volume, loop, pitch); }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        controls.activityResult(request, result == RESULT_OK, data);
    }

    @Override public void vibrate(int ms) {
        Vibrator v = (Vibrator) getSystemService(VIBRATOR_SERVICE);
        if (v != null && ms > 0) try { v.vibrate(VibrationEffect.createOneShot(Math.min(ms, 5000), VibrationEffect.DEFAULT_AMPLITUDE)); } catch (RuntimeException ignored) {}
    }

    @Override public void openUrl(String url) {
        ui.post(() -> new AlertDialog.Builder(this).setTitle("Open this link?").setMessage(url)
                .setPositiveButton("Open", (d, w) -> {
                    try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url))); }
                    catch (RuntimeException e) { Toast.makeText(this, "Nothing on this phone opens that link", Toast.LENGTH_SHORT).show(); }
                }).setNegativeButton("Cancel", null).show());
    }

    private AlertDialog keyboard;
    @Override public void showKeyboard(String text, String hint, boolean multiline, boolean secure) {
        ui.post(() -> {
            EditText edit = new EditText(this);
            edit.setText(text);
            edit.setSelection(edit.length());
            edit.setHint(hint);
            edit.setInputType(InputType.TYPE_CLASS_TEXT | (multiline ? InputType.TYPE_TEXT_FLAG_MULTI_LINE : 0) | (secure ? InputType.TYPE_TEXT_VARIATION_PASSWORD : 0));
            keyboard = new AlertDialog.Builder(this).setView(edit)
                    .setPositiveButton("OK", (d, w) -> UnityEngine.text(edit.getText().toString(), true, false))
                    .setNegativeButton("Cancel", (d, w) -> UnityEngine.text(text, true, true))
                    .setOnCancelListener(d -> UnityEngine.text(text, true, true)).create();
            if (keyboard.getWindow() != null) keyboard.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
            keyboard.show();
            edit.requestFocus();
        });
    }
    @Override public void hideKeyboard() { ui.post(() -> { if (keyboard != null) { keyboard.dismiss(); keyboard = null; } }); }

    // ---------------------------------------------------------------- the game's videos

    private Video video;

    @Override public void playVideo(String path, long offset, long length, int background, int control, int scaling) {
        ui.post(() -> {
            if (video != null) video.end();
            video = new Video(path, offset, length, background, control, scaling);
        });
    }

    /** A full-screen video over the game, which waits underneath. */
    private final class Video extends SurfaceView implements SurfaceHolder.Callback {
        final String path;
        final long offset, length;
        final int control, scaling;
        final FrameLayout box = new FrameLayout(UnityGameActivity.this);
        MediaPlayer player;
        boolean done, prepared;
        int at;

        Video(String path, long offset, long length, int background, int control, int scaling) {
            super(UnityGameActivity.this);
            this.path = path;
            this.offset = offset;
            this.length = length;
            this.control = control;
            this.scaling = scaling;
            setZOrderMediaOverlay(true);
            getHolder().addCallback(this);
            box.setBackgroundColor(background | 0xff000000);
            box.addView(this, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
            box.setOnClickListener(v -> input());
            root.addView(box, new FrameLayout.LayoutParams(-1, -1));
        }

        /** A tap or a button: ends the video, unless the game doesn't want that. Control 3: hidden, can't be skipped. */
        void input() { if (control != 3) end(); }

        @Override public void surfaceCreated(SurfaceHolder h) {
            if (done) return;
            if (player != null) { player.setDisplay(h); return; }
            try {
                player = new MediaPlayer();
                if (path.contains("://")) player.setDataSource(UnityGameActivity.this, Uri.parse(path));
                else try (FileInputStream in = new FileInputStream(path)) {
                    if (length > 0) player.setDataSource(in.getFD(), offset, length);
                    else player.setDataSource(in.getFD());
                }
                player.setDisplay(h);
                player.setOnVideoSizeChangedListener((p, w, hh) -> fit(w, hh));
                player.setOnCompletionListener(p -> end());
                player.setOnErrorListener((p, what, extra) -> { android.util.Log.w("PocketKiln", "video error " + what + "/" + extra); end(); return true; });
                player.setOnPreparedListener(p -> { prepared = true; if (resumed) p.start(); });
                player.prepareAsync();
            } catch (java.io.IOException | RuntimeException e) {
                android.util.Log.w("PocketKiln", "video " + path + ": " + e);
                end();
            }
        }
        @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int hh) {}
        @Override public void surfaceDestroyed(SurfaceHolder h) { if (player != null && !done) player.setDisplay(null); }

        /** scaling: 0 own size, 1 fit, 2 fill and crop, 3 stretch. */
        private void fit(int w, int h) {
            int bw = box.getWidth(), bh = box.getHeight();
            if (w <= 0 || h <= 0 || bw <= 0 || bh <= 0 || scaling == 3) return;
            float s = scaling == 0 ? 1 : scaling == 2 ? Math.max((float) bw / w, (float) bh / h) : Math.min((float) bw / w, (float) bh / h);
            setLayoutParams(new FrameLayout.LayoutParams(Math.round(w * s), Math.round(h * s), Gravity.CENTER));
        }

        void pause() { if (player != null && prepared && player.isPlaying()) player.pause(); }
        void resume() { if (player != null && prepared && !done) player.start(); }

        void end() {
            if (done) return;
            done = true;
            if (player != null) { player.release(); player = null; }
            root.removeView(box);
            if (video == this) video = null;
            UnityEngine.videoFinished();
            fullScreen();
        }
    }
}
