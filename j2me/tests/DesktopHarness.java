import com.hcode91.pocketkiln.j2me.J2me;
import com.hcode91.pocketkiln.j2me.Platform;
import com.hcode91.pocketkiln.j2me.Runner;

import java.awt.Font;
import java.awt.FontMetrics;
import java.awt.Graphics2D;
import java.awt.RenderingHints;
import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.File;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.util.List;
import java.util.jar.JarFile;
import java.util.jar.Manifest;
import javax.imageio.ImageIO;

/**
 * Runs a J2ME game on PocketKiln's J2ME runtime on a desktop, headless, for testing: follows a script of key presses
 * and saves frames as PNGs. Not part of the app.
 *
 *   java DesktopHarness game.jar outDir scale filter(0 off|1 scaleNx|2 xbrz|3 hqx|4 bilinear) script.txt
 *   (KILN_J2ME_SCREEN=176x208 for another phone screen than 132x176, KILN_J2ME_KEYS=nokia for Nokia key codes)
 *
 * Script lines: "<ms> tap <keycode>", "<ms> press <keycode>", "<ms> release <keycode>", "<ms> shot <name>", "<ms> end",
 * and for touch phones' builds (KILN_J2ME_TOUCH=1) "<ms> touch <x> <y>" (pressed and released), "<ms> down|drag|up <x> <y>"
 * in the game's pixels, and "<ms> pick <n>": the form showing (logged as "form: ...") gets its button n pressed.
 * Times are from the start.
 */
public class DesktopHarness implements Platform {
    private final Manifest manifest;
    private final File saves;
    private volatile int[] last;
    private volatile int lw, lh;
    volatile int frames;

    DesktopHarness(Manifest m, File saves) { manifest = m; this.saves = saves; }

    private static Font awt(int px, int style) {
        int s = ((style & 1) != 0 ? Font.BOLD : 0) | ((style & 2) != 0 ? Font.ITALIC : 0);
        return new Font(Font.SANS_SERIF, s, Math.max(1, px));
    }

    private static final BufferedImage scratch = new BufferedImage(1, 1, BufferedImage.TYPE_INT_ARGB);

    @Override public int[] decodeImage(byte[] data, int off, int len, int[] size) {
        try {
            BufferedImage i = ImageIO.read(new ByteArrayInputStream(data, off, len));
            if (i == null) return null;
            size[0] = i.getWidth(); size[1] = i.getHeight();
            return i.getRGB(0, 0, size[0], size[1], null, 0, size[0]);
        } catch (Exception e) { return null; }
    }

    @Override public void fontMetrics(int px, int style, int[] out) {
        Graphics2D g = scratch.createGraphics();
        FontMetrics m = g.getFontMetrics(awt(px, style));
        out[0] = m.getAscent(); out[1] = m.getDescent();
        g.dispose();
    }

    @Override public float measureText(String s, int px, int style) {
        Graphics2D g = scratch.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_FRACTIONALMETRICS, RenderingHints.VALUE_FRACTIONALMETRICS_ON);
        float w = (float) g.getFontMetrics(awt(px, style)).getStringBounds(s, g).getWidth();
        g.dispose();
        return w;
    }

    @Override public byte[] renderText(String s, int px, int style, int[] out) {
        Graphics2D g0 = scratch.createGraphics();
        FontMetrics m = g0.getFontMetrics(awt(px, style));
        int w = Math.max(1, (int) Math.ceil(m.getStringBounds(s, g0).getWidth()) + 1), h = m.getAscent() + m.getDescent();
        g0.dispose();
        BufferedImage i = new BufferedImage(w, h, BufferedImage.TYPE_BYTE_GRAY);
        Graphics2D g = i.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_TEXT_ANTIALIASING, RenderingHints.VALUE_TEXT_ANTIALIAS_ON);
        g.setFont(awt(px, style));
        g.setColor(java.awt.Color.WHITE);
        g.drawString(s, 0, m.getAscent());
        g.dispose();
        byte[] a = new byte[w * h];
        i.getRaster().getDataElements(0, 0, w, h, a);
        out[0] = w; out[1] = h; out[2] = m.getAscent();
        return a;
    }

    @Override public void present(int[] p, int w, int h) { last = p.clone(); lw = w; lh = h; frames++; }
    @Override public File saveDir() { return saves; }
    @Override public String appProperty(String k) { return manifest.getMainAttributes().getValue(k); }
    @Override public void exit() { System.out.println("game asked to exit"); System.exit(0); }

    // forms the game shows (Alerts, Lists, text entry): logged, and answered by the script's "pick <n>"
    volatile com.hcode91.pocketkiln.j2me.FormView form;
    @Override public void showForm(com.hcode91.pocketkiln.j2me.FormView f) {
        form = f;
        StringBuilder b = new StringBuilder("form: " + f.title);
        for (Object o : f.parts) if (o instanceof com.hcode91.pocketkiln.j2me.FormView.Text) b.append(" | ").append(((com.hcode91.pocketkiln.j2me.FormView.Text) o).text);
        b.append(" | buttons ").append(f.commands);
        System.out.println(b);
    }
    @Override public void hideForm() { form = null; }
    @Override public long playMedia(int id, byte[] data, String type, int loops, int volume) {
        System.out.println("media: " + type + ", " + data.length + " bytes, loops " + loops + ", volume " + volume);
        return -1;
    }
    @Override public void playSound(int id, short[] pcm, int rate, int loops) { System.out.println("sound: " + pcm.length + " samples at " + rate + " Hz"); }

    void shot(File f) throws Exception {
        int[] p = last;
        if (p == null) { System.out.println("no frame yet for " + f); return; }
        BufferedImage i = new BufferedImage(lw, lh, BufferedImage.TYPE_INT_RGB);
        i.setRGB(0, 0, lw, lh, p, 0, lw);
        ImageIO.write(i, "png", f);
        System.out.println("saved " + f + " (" + frames + " frames so far)");
    }

    public static void main(String[] a) throws Exception {
        File jar = new File(a[0]), out = new File(a[1]);
        out.mkdirs();
        Manifest mf;
        try (JarFile j = new JarFile(jar)) { mf = j.getManifest(); }
        DesktopHarness h = new DesktopHarness(mf, new File(out, "saves"));
        J2me.platform = h;
        // the phone screen: KILN_J2ME_SCREEN=176x208 (God of War: Betrayal's 132x176 by default)
        String sz = System.getenv("KILN_J2ME_SCREEN");
        J2me.screenW = 132; J2me.screenH = 176;
        if (sz != null && sz.contains("x")) { J2me.screenW = Integer.parseInt(sz.split("x")[0]); J2me.screenH = Integer.parseInt(sz.split("x")[1]); }
        // the phone's d-pad codes: KILN_J2ME_KEYS=nokia (-1..-5) or motorola; Siemens by default
        String keys = System.getenv("KILN_J2ME_KEYS");
        if ("nokia".equals(keys)) { javax.microedition.lcdui.Canvas.codeUp = -1; javax.microedition.lcdui.Canvas.codeDown = -2;
            javax.microedition.lcdui.Canvas.codeLeft = -3; javax.microedition.lcdui.Canvas.codeRight = -4; javax.microedition.lcdui.Canvas.codeFire = -5;
            javax.microedition.lcdui.Canvas.codeSoftLeft = -6; javax.microedition.lcdui.Canvas.codeSoftRight = -7; }
        if ("motorola".equals(keys)) { javax.microedition.lcdui.Canvas.codeUp = -1; javax.microedition.lcdui.Canvas.codeDown = -6;
            javax.microedition.lcdui.Canvas.codeLeft = -2; javax.microedition.lcdui.Canvas.codeRight = -5; javax.microedition.lcdui.Canvas.codeFire = -20;
            javax.microedition.lcdui.Canvas.codeSoftLeft = -21; javax.microedition.lcdui.Canvas.codeSoftRight = -22; }
        J2me.touch = "1".equals(System.getenv("KILN_J2ME_TOUCH"));
        J2me.scale = Integer.parseInt(a[2]);
        J2me.filter = Integer.parseInt(a[3]);   // Scaler.FILTER_*: 0 off, 1 Scale2x/3x, 2 xBRZ, 3 HQx, 4 bilinear
        // the game's classes patched as the app's builder patches them (ClassPatch), its files from the .jar
        URLClassLoader loader = new URLClassLoader(new URL[]{jar.toURI().toURL()}, DesktopHarness.class.getClassLoader()) {
            @Override protected Class<?> findClass(String name) throws ClassNotFoundException {
                try (java.io.InputStream in = getResourceAsStream(name.replace('.', '/') + ".class")) {
                    if (in == null) throw new ClassNotFoundException(name);
                    byte[] b = com.hcode91.pocketkiln.j2me.ClassPatch.patch(in.readAllBytes());
                    return defineClass(name, b, 0, b.length);
                } catch (java.io.IOException e) { throw new ClassNotFoundException(name, e); }
            }
        };
        String cls = Runner.midletClass(mf.getMainAttributes().getValue("MIDlet-1"));
        long t0 = System.currentTimeMillis();
        Runner.start(loader, cls, (t, e) -> { System.out.println("GAME CRASHED on " + t.getName()); e.printStackTrace(System.out); System.exit(2); });
        List<String> lines = Files.readAllLines(new File(a[4]).toPath());
        for (String line : lines) {
            line = line.trim();
            if (line.isEmpty() || line.startsWith("#")) continue;
            String[] p = line.split("\\s+");
            long at = Long.parseLong(p[0]);
            long wait = t0 + at - System.currentTimeMillis();
            if (wait > 0) Thread.sleep(wait);
            switch (p[1]) {
                case "tap": int c = Integer.parseInt(p[2]); J2me.key(c, true); Thread.sleep(120); J2me.key(c, false); break;
                case "press": J2me.key(Integer.parseInt(p[2]), true); break;
                case "release": J2me.key(Integer.parseInt(p[2]), false); break;
                case "shot": h.shot(new File(out, p[2] + ".png")); break;
                case "pick": {
                    com.hcode91.pocketkiln.j2me.FormView f = h.form;
                    if (f != null && f.done != null) { h.form = null; f.done.done(new String[0], Integer.parseInt(p[2])); System.out.println("picked " + p[2]); }
                    else System.out.println("pick: no form showing");
                    break;
                }
                case "touch": { int x = Integer.parseInt(p[2]), y = Integer.parseInt(p[3]); J2me.pointer(0, x, y); Thread.sleep(100); J2me.pointer(2, x, y); break; }
                case "down": J2me.pointer(0, Integer.parseInt(p[2]), Integer.parseInt(p[3])); break;
                case "drag": J2me.pointer(1, Integer.parseInt(p[2]), Integer.parseInt(p[3])); break;
                case "up": J2me.pointer(2, Integer.parseInt(p[2]), Integer.parseInt(p[3])); break;
                case "end": System.out.println("end, " + h.frames + " frames"); System.exit(0);
            }
        }
        System.exit(0);
    }
}
