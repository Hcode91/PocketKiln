package com.hcode91.pocketkiln.relic;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Makes a phone copy of a Meta Quest game. The game's own code is left as it is: the OpenXR loader it came with (the
 * piece that looks for a headset) is replaced by PocketKiln's stand-in headset (vr/runtime), the on-screen side
 * (vr/overlay) is added, and the manifest is changed so a phone installs and starts it. By default Meta's account library, which
 * would close the game for want of Meta's software, gives way to one that answers "Meta isn't available, ownership not
 * confirmed" (vr/meta); what the game does about that is up to the game. No Android classes, so it's tested on a computer (relic/tests/QuestConverterTest).
 */
final class QuestConverter {
    static final String LOADER = "lib/arm64-v8a/libopenxr_loader.so", META = "lib/arm64-v8a/libovrplatformloader.so", SETTINGS = "assets/pocketkiln/vr.json", KILN = "com.hcode91.pocketkiln";

    /** Games that only follow bare hands but don't say so in their manifest. */
    private static final List<String> HANDS_ONLY = java.util.Arrays.asList("com.digitallove.ourspace");
    private static final int REQUIRED = 0x0101028e;      // android:required
    /** Unity leaves this in an APK whose data is outside it. */
    private static final String OUTSIDE = "assets/unity_obb_guid", FILES = "com.hcode91.pocketkiln.vr.VrFiles";

    static final class Game {
        String pkg = "", problem;                       // problem: why it can't be converted, or null
        boolean wasOnline;                              // asks for the internet
        String walk = "sticks";                         // how it's played: "sticks", "arms" (pushing off things with the hands) or "hands" (bare hands, no controllers)
        boolean knowsHands;                             // it can follow bare hands
        boolean files;                                  // its data comes beside the APK (an obb folder): asked for when it first starts
        boolean metaAccount;                            // has Meta's account library
    }

    /** What a Quest game is made of, or null when it isn't one. */
    static Game inspect(File apk, int androidApi) throws IOException {
        try (ZipFile zip = new ZipFile(apk)) {
            ZipEntry m = zip.getEntry("AndroidManifest.xml");
            if (m == null) return null;
            BinaryXml.Node root;
            try { root = BinaryXml.read(ApkRebuilder.readBounded(zip.getInputStream(m), 4 << 20)).root; } catch (IllegalArgumentException e) { return null; }
            TreeSet<String> libs = new TreeSet<>();
            for (ZipEntry e : Collections.list(zip.entries())) if (e.getName().startsWith("lib/")) libs.add(e.getName().substring(4));
            boolean loader = libs.contains("arm64-v8a/libopenxr_loader.so"), old = false, thirty2 = false, vr = loader;
            for (String l : libs) {
                String n = l.substring(l.indexOf('/') + 1);
                if (n.equals("libvrapi.so") || n.equals("libovrplugin.so")) old = true;
                if (n.equals("libopenxr_loader.so") && l.startsWith("armeabi")) thirty2 = true;
            }
            for (BinaryXml.Node f : root.all("uses-feature")) vr |= "android.hardware.vr.headtracking".equals(f.text("name"));
            vr |= hasCategory(root, "com.oculus.intent.category.VR");
            if (!vr) return null;
            Game g = new Game();
            g.pkg = String.valueOf(root.text("package"));
            for (BinaryXml.Node s : root.all("uses-sdk")) { BinaryXml.Attr min = s.attr(0x0101020c); if (min != null && min.type == BinaryXml.INT && min.data > androidApi) g.problem = "It needs a newer version of Android than this phone has."; }
            boolean has64 = false; for (String l : libs) has64 |= l.startsWith("arm64-v8a/");
            if (g.problem == null && !loader) {
                if (!has64) g.problem = "It's an old 32-bit Quest game, and this phone only runs 64-bit games.";
                else if (old) g.problem = "It's made for the first Quest's own VR system, from before OpenXR. PocketKiln only has a stand-in for OpenXR so far.";
                else g.problem = "PocketKiln couldn't find the part of the game that looks for a headset (OpenXR).";
            }
            if (thirty2 && !loader && g.problem == null) g.problem = "Its headset part is 32-bit only.";
            for (BinaryXml.Node p : root.all("uses-permission")) g.wasOnline |= "android.permission.INTERNET".equals(p.text("name"));
            boolean onlyHands = HANDS_ONLY.contains(g.pkg);
            for (BinaryXml.Node p : root.all("uses-permission")) g.knowsHands |= String.valueOf(p.text("name")).endsWith("permission.HAND_TRACKING");
            for (BinaryXml.Node f : root.all("uses-feature")) if ("oculus.software.handtracking".equals(f.text("name"))) { BinaryXml.Attr must = f.attr(REQUIRED); onlyHands |= must != null && must.data != 0; }
            g.knowsHands |= onlyHands;
            g.walk = onlyHands ? "hands" : armGame(zip) ? "arms" : "sticks";
            g.metaAccount = libs.contains(META.substring(4));
            g.files = zip.getEntry(OUTSIDE) != null;
            return g;
        }
    }

    private static boolean hasCategory(BinaryXml.Node n, String what) {
        if ("category".equals(n.name) && what.equals(n.text("name"))) return true;
        for (BinaryXml.Node c : n.children) if (hasCategory(c, what)) return true;
        return false;
    }

    /** Unity keeps the names of a game's code: the hand physics these games share gives itself away. */
    private static boolean armGame(ZipFile zip) throws IOException {
        ZipEntry e = zip.getEntry("assets/bin/Data/Managed/Metadata/global-metadata.dat");
        if (e == null || e.getSize() > 64L << 20) return false;
        byte[] d = ApkRebuilder.readBounded(zip.getInputStream(e), 64 << 20);
        return find(d, "GorillaLocomotion") || find(d, "asLeftHandTouching") && find(d, "asRightHandTouching") && find(d, "unStickDistance");
    }
    private static boolean find(byte[] d, String s) {
        byte[] w = s.getBytes(StandardCharsets.US_ASCII);
        outer: for (int i = 0; i + w.length <= d.length; i++) { if (d[i] != w[0]) continue; for (int k = 1; k < w.length; k++) if (d[i + k] != w[k]) continue outer; return true; }
        return false;
    }

    // ------------------------------------------------------------ the manifest
    static byte[] manifest(byte[] original) { return manifest(original, false); }
    /** files: VrFiles comes before the game, to bring its data in. */
    static byte[] manifest(byte[] original, boolean files) {
        BinaryXml xml = BinaryXml.read(original);
        BinaryXml.Node root = xml.root;
        String pkg = root.text("package");
        // offline: the player's touches would look like cheating to others, and these games report who plays them
        root.children.removeIf(n -> "uses-permission".equals(n.name) && "android.permission.INTERNET".equals(n.text("name")));
        // the room behind the game: a phone's back camera can show it, if the player says so
        boolean room = showsRoom(root), camera = false;
        for (BinaryXml.Node p : root.all("uses-permission")) camera |= "android.permission.CAMERA".equals(p.text("name"));
        if (room && !camera) root.children.add(0, new BinaryXml.Node("uses-permission").set("name", BinaryXml.NAME, "android.permission.CAMERA"));
        // things only a headset has
        root.children.removeIf(n -> "uses-feature".equals(n.name) && (name(n).startsWith("android.hardware.vr.") || name(n).startsWith("com.oculus.") || name(n).startsWith("oculus.")));
        boolean vibrate = false;
        for (BinaryXml.Node p : root.all("uses-permission")) vibrate |= "android.permission.VIBRATE".equals(p.text("name"));
        if (!vibrate) root.children.add(0, new BinaryXml.Node("uses-permission").set("name", BinaryXml.NAME, "android.permission.VIBRATE"));
        BinaryXml.Node queries = new BinaryXml.Node("queries");              // so it may ask PocketKiln for the camera's hands
        queries.children.add(new BinaryXml.Node("package").set("name", BinaryXml.NAME, KILN));
        root.children.add(queries);
        List<BinaryXml.Node> apps = root.all("application");
        if (apps.size() != 1) throw new IllegalArgumentException("The game's manifest has no application");
        BinaryXml.Node app = apps.get(0);
        app.children.removeIf(n -> ("uses-native-library".equals(n.name) || "uses-library".equals(n.name)) && (name(n).contains("openxr") || name(n).contains("oculus")));
        boolean start = false;
        if (files) for (BinaryXml.Node a : app.children) for (BinaryXml.Node f : a.all("intent-filter")) f.children.removeIf(c -> "category".equals(c.name) && "android.intent.category.LAUNCHER".equals(c.text("name")));
        for (BinaryXml.Node a : app.children) {
            if (!"activity".equals(a.name) && !"activity-alias".equals(a.name)) continue;
            boolean main = false;
            for (BinaryXml.Node f : a.all("intent-filter")) {
                boolean isMain = false, launcher = false;
                for (BinaryXml.Node c : f.children) { isMain |= "action".equals(c.name) && "android.intent.action.MAIN".equals(c.text("name")); launcher |= "category".equals(c.name) && "android.intent.category.LAUNCHER".equals(c.text("name")); }
                if (!isMain) continue;
                main = true;
                if (!files && !launcher && !start) f.children.add(new BinaryXml.Node("category").set("name", BinaryXml.NAME, "android.intent.category.LAUNCHER"));   // a headset lists it without
            }
            if (!main) continue;
            start = true;
            a.set("exported", BinaryXml.EXPORTED, true);
            if ("activity".equals(a.name)) {
                a.set("screenOrientation", BinaryXml.ORIENTATION, BinaryXml.INT, 6, null);   // sideways, either way up
                a.attrs.removeIf(x -> x.id == BinaryXml.ACCELERATED);                          // the controls are drawn by the phone's GPU
            }
        }
        if (!start) throw new IllegalArgumentException("The game has no screen to start with");
        if (files) {
            BinaryXml.Node first = new BinaryXml.Node("activity").set("theme", 0x01010000, 1, 0x01030010, null)          // Theme.Translucent.NoTitleBar: nothing to see when it only passes on
                    .set("name", BinaryXml.NAME, FILES).set("exported", BinaryXml.EXPORTED, true).set("configChanges", 0x0101001f, 0x11, 0x1fb0, null), f = new BinaryXml.Node("intent-filter");
            f.children.add(new BinaryXml.Node("action").set("name", BinaryXml.NAME, "android.intent.action.MAIN"));
            f.children.add(new BinaryXml.Node("category").set("name", BinaryXml.NAME, "android.intent.category.LAUNCHER"));
            first.children.add(f); app.children.add(first);
        }
        app.children.add(new BinaryXml.Node("provider").set("name", BinaryXml.NAME, "com.hcode91.pocketkiln.vr.VrProvider")
                .set("exported", BinaryXml.EXPORTED, false).set("authorities", BinaryXml.AUTHORITIES, pkg + ".pocketkilnvr").set("initOrder", BinaryXml.INIT_ORDER, BinaryXml.INT, 1000, null));
        // the game keeps its own log, which PocketKiln can read after a crash (GameLog in the bridge; it answers nobody else)
        app.children.add(new BinaryXml.Node("provider").set("name", BinaryXml.NAME, GameLogProviderRule.CLASS)
                .set("exported", BinaryXml.EXPORTED, true).set("authorities", BinaryXml.AUTHORITIES, GameLogProviderRule.authority(pkg)).set("initOrder", BinaryXml.INIT_ORDER, BinaryXml.INT, 1001, null));
        return xml.write();
    }
    /** The full name of the screen a game starts with. */
    private static String first(BinaryXml.Node root) {
        for (BinaryXml.Node a : root.all("application").get(0).children) for (BinaryXml.Node f : a.all("intent-filter")) for (BinaryXml.Node c : f.children)
            if ("action".equals(c.name) && "android.intent.action.MAIN".equals(c.text("name"))) { String n = name(a); return n.startsWith(".") ? root.text("package") + n : n.contains(".") ? n : root.text("package") + "." + n; }
        return "";
    }
    /** Only runs where there's Vulkan. */
    private static boolean needsVulkan(BinaryXml.Node root) {
        for (BinaryXml.Node f : root.all("uses-feature")) if (name(f).startsWith("android.hardware.vulkan")) { BinaryXml.Attr must = f.attr(REQUIRED); if (must == null || must.data != 0) return true; }
        return false;
    }
    /** Its headset plugin asks Android whether this is one of Meta's devices, and doesn't start anywhere else. */
    private static boolean asksForMetasDevice(ZipFile zip) throws IOException {
        for (int n = 1; ; n++) {
            ZipEntry e = zip.getEntry("classes" + (n == 1 ? "" : n) + ".dex");
            if (e == null) return false;
            if (e.getSize() <= 64L << 20 && find(ApkRebuilder.readBounded(zip.getInputStream(e), 64 << 20), "getIsOnOculusHardware")) return true;
        }
    }
    /** It shows the player's own room behind its world. */
    private static boolean showsRoom(BinaryXml.Node root) { for (BinaryXml.Node f : root.all("uses-feature")) if ("com.oculus.feature.PASSTHROUGH".equals(f.text("name"))) return true; return false; }
    private static String name(BinaryXml.Node n) { String s = n.text("name"); return s == null ? "" : s; }

    // ------------------------------------------------------------ the new APK
    interface Progress { void at(int percent); }

    /** Everything but the changed files is copied as it is, still packed: these games are large. Unsigned. */
    static void convert(File in, File out, byte[] headset, byte[] overlay, byte[] bridge, byte[] meta, String walk, boolean knowsHands, boolean camera, Progress progress) throws IOException {
        convert(in, out, headset, overlay, bridge, meta, walk, knowsHands, camera, false, progress);
    }

    static void convert(File in, File out, byte[] headset, byte[] overlay, byte[] bridge, byte[] meta, String walk, boolean knowsHands, boolean camera, boolean keepMeta, Progress progress) throws IOException {
        Map<String, byte[]> put = new LinkedHashMap<>();
        try (ZipFile zip = new ZipFile(in)) {
            byte[] manifest = ApkRebuilder.readBounded(zip.getInputStream(zip.getEntry("AndroidManifest.xml")), 4 << 20);
            BinaryXml.Node was = BinaryXml.read(manifest).root;
            boolean room = showsRoom(was), files = zip.getEntry(OUTSIDE) != null;
            put.put("AndroidManifest.xml", manifest(manifest, files));
            if (zip.getEntry(LOADER) == null) throw new IOException("The game has no OpenXR loader");
            put.put(LOADER, headset);
            if (keepMeta && zip.getEntry(META) == null) throw new IOException("The original Meta library is missing.");
            // Leave the original entry to the normal ZIP copy loop in diagnostic mode.
            if (!keepMeta && zip.getEntry(META) != null) put.put(META, meta);
            int n = 2; while (zip.getEntry("classes" + n + ".dex") != null) n++;
            if (zip.getEntry("classes.dex") == null) { put.put("classes.dex", overlay); put.put("classes2.dex", bridge); }
            else { put.put("classes" + n + ".dex", overlay); put.put("classes" + (n + 1) + ".dex", bridge); }
            put.put(SETTINGS, ("{\"walk\":\"" + walk + "\",\"hands\":" + knowsHands + ",\"room\":" + room + ",\"play\":\"" + (camera ? "camera" : "touch") + "\"" + (needsVulkan(was) ? ",\"vulkan\":true" : "") + (asksForMetasDevice(zip) ? ",\"device\":true" : "")
                    + (keepMeta ? ",\"originalMeta\":true" : "")
                    + (files ? ",\"start\":\"" + first(was) + "\"" : "") + "}").getBytes(StandardCharsets.UTF_8));
            put.put(ConversionRecord.ENTRY, ConversionRecord.build(false, true, false, keepMeta ? "Quest game: original Meta library, offline" : "Quest game: stand-in headset added, offline"));
        } catch (IllegalArgumentException e) { throw new IOException(e.getMessage(), e); }
        try (RandomAccessFile r = new RandomAccessFile(in, "r"); RandomAccessFile w = new RandomAccessFile(out, "rw")) {
            w.setLength(0);
            List<byte[]> directory = new ArrayList<>();
            long total = Math.max(1, r.length()); byte[] buffer = new byte[1 << 20];
            for (byte[] e : entries(r)) {
                ByteBuffer c = ByteBuffer.wrap(e).order(ByteOrder.LITTLE_ENDIAN);
                String name = new String(e, 46, c.getShort(28) & 0xffff, StandardCharsets.UTF_8);
                if (ApkRebuilder.isOldSignature(name) || name.endsWith("/") || put.containsKey(name)) continue;
                long size = c.getInt(20) & 0xffffffffL, at = c.getInt(42) & 0xffffffffL;
                if (size == 0xffffffffL || at == 0xffffffffL) throw new IOException("The game's APK is in a form (ZIP64) this can't copy");
                byte[] head = new byte[30]; r.seek(at); r.readFully(head);
                ByteBuffer h = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
                if (h.getInt(0) != 0x04034b50) throw new IOException("The game's APK is damaged");
                long data = at + 30 + (h.getShort(26) & 0xffff) + (h.getShort(28) & 0xffff);
                long local = begin(w, name, c.getShort(10) & 0xffff, c.getInt(16), size, c.getInt(24) & 0xffffffffL, c.getInt(12), directory);
                r.seek(data);
                for (long left = size; left > 0; ) { int n = r.read(buffer, 0, (int) Math.min(left, buffer.length)); if (n < 0) throw new IOException("The game's APK is cut short"); w.write(buffer, 0, n); left -= n; }
                if (progress != null) progress.at((int) (100 * at / total));
                if (local > 0xfffffff0L) throw new IOException("The game's APK is too large");
            }
            for (Map.Entry<String, byte[]> p : put.entrySet()) {
                CRC32 crc = new CRC32(); crc.update(p.getValue());
                begin(w, p.getKey(), 0, (int) crc.getValue(), p.getValue().length, p.getValue().length, 0x5a210000, directory);
                w.write(p.getValue());
            }
            long start = w.getFilePointer(); ByteArrayOutputStream all = new ByteArrayOutputStream(); for (byte[] d : directory) all.write(d, 0, d.length);
            if (directory.size() > 0xfffe || start + all.size() > 0xfffffff0L) throw new IOException("The game's APK is too large");
            w.write(all.toByteArray());
            ByteBuffer end = ByteBuffer.allocate(22).order(ByteOrder.LITTLE_ENDIAN);
            end.putInt(0x06054b50).putInt(0).putShort((short) directory.size()).putShort((short) directory.size()).putInt(all.size()).putInt((int) start).putShort((short) 0);
            w.write(end.array());
        }
    }

    private static List<byte[]> entries(RandomAccessFile r) throws IOException {
        long len = r.length(); int tail = (int) Math.min(len, 65557); byte[] t = new byte[tail]; r.seek(len - tail); r.readFully(t);
        ByteBuffer b = ByteBuffer.wrap(t).order(ByteOrder.LITTLE_ENDIAN); int e = tail - 22;
        while (e >= 0 && !(b.getInt(e) == 0x06054b50 && (b.getShort(e + 20) & 0xffff) == tail - e - 22)) e--;
        if (e < 0) throw new IOException("The game's APK is cut short");
        int count = b.getShort(e + 10) & 0xffff; long size = b.getInt(e + 12) & 0xffffffffL, at = b.getInt(e + 16) & 0xffffffffL;
        if (size > 64 << 20 || at + size > len) throw new IOException("The game's APK is damaged");
        byte[] d = new byte[(int) size]; r.seek(at); r.readFully(d); ByteBuffer c = ByteBuffer.wrap(d).order(ByteOrder.LITTLE_ENDIAN);
        List<byte[]> out = new ArrayList<>();
        for (int i = 0, p = 0; i < count; i++) {
            if (p + 46 > d.length || c.getInt(p) != 0x02014b50) throw new IOException("The game's APK is damaged");
            int l = 46 + (c.getShort(p + 28) & 0xffff) + (c.getShort(p + 30) & 0xffff) + (c.getShort(p + 32) & 0xffff);
            if (p + l > d.length) throw new IOException("The game's APK is damaged");
            out.add(java.util.Arrays.copyOfRange(d, p, p + l)); p += l;
        }
        return out;
    }

    /** Writes a file's header, padded so unpacked files sit where Android can read them straight from the APK. */
    private static long begin(RandomAccessFile w, String name, int method, int crc, long packed, long size, int time, List<byte[]> directory) throws IOException {
        byte[] n = name.getBytes(StandardCharsets.UTF_8); long at = w.getFilePointer(); int pad = 0;
        if (method == 0) { int to = name.endsWith(".so") ? 16384 : 4; long data = at + 30 + n.length; pad = (int) ((to - data % to) % to); if (pad > 0 && pad < 4) pad += to; }
        int flags = 0x800;
        ByteBuffer h = ByteBuffer.allocate(30 + n.length + pad).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(0x04034b50).putShort((short) 20).putShort((short) flags).putShort((short) method).putInt(time).putInt(crc).putInt((int) packed).putInt((int) size).putShort((short) n.length).putShort((short) pad).put(n);
        if (pad >= 4) h.putShort((short) 0xd935).putShort((short) (pad - 4));
        w.write(h.array());
        ByteBuffer c = ByteBuffer.allocate(46 + n.length).order(ByteOrder.LITTLE_ENDIAN);
        c.putInt(0x02014b50).putShort((short) 20).putShort((short) 20).putShort((short) flags).putShort((short) method).putInt(time).putInt(crc).putInt((int) packed).putInt((int) size)
                .putShort((short) n.length).putShort((short) 0).putShort((short) 0).putShort((short) 0).putShort((short) 0).putInt(0).putInt((int) at).put(n);
        directory.add(c.array());
        return at;
    }
    private QuestConverter() {}
}
