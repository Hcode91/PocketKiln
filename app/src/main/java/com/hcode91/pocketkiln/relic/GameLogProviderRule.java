package com.hcode91.pocketkiln.relic;


import java.io.ByteArrayOutputStream;
import java.nio.*;
import java.util.*;

/**
 * pocketrelic.game-log: adds the bridge's GameLog provider to a converted game's binary
 * AndroidManifest.xml, inside &lt;application&gt;:
 *
 * <pre>&lt;provider android:name="io.github.hcode91.pocketouya.bridge.GameLog"
 *           android:exported="true"
 *           android:authorities="&lt;package&gt;.pocketrelic.gamelog" /&gt;</pre>
 *
 * Android starts a provider with its app's process, so the game keeps its own log from its first
 * instruction, and PocketRelic can collect it later with no Shizuku (see GameLog). The provider
 * itself refuses every caller except PocketRelic.
 */
public final class GameLogProviderRule {
    public static final String ID = "pocketrelic.game-log";
    public static final String CLASS = "io.github.hcode91.pocketouya.bridge.GameLog";
    public static final String AUTHORITY_SUFFIX = ".pocketrelic.gamelog";
    static final int ATTR_NAME = 0x01010003, ATTR_EXPORTED = 0x01010010, ATTR_AUTHORITIES = 0x01010018;
    static final int TYPE_BOOLEAN = 0x12;

    public static final class Result {
        public byte[] manifest;
        public String reason = "";
        public boolean added;
    }

    private GameLogProviderRule() {}

    public static String authority(String pkg) { return pkg + AUTHORITY_SUFFIX; }

    public static Result apply(byte[] axml, String pkg) {
        Result r = new Result();
        try {
            if (pkg == null || !pkg.matches("[A-Za-z0-9_]+(\\.[A-Za-z0-9_]+)+")) throw new IllegalStateException("no usable package name");
            ByteBuffer b = ByteBuffer.wrap(axml).order(ByteOrder.LITTLE_ENDIAN);
            if (axml.length < 8 || b.getShort(0) != TvLandscapeRule.XML || b.getInt(4) != axml.length) throw new IllegalStateException("manifest header not recognised");
            int headerSize = b.getShort(2) & 0xffff;
            int poolAt = -1, mapAt = -1; List<Integer> nodes = new ArrayList<>();
            for (int at = headerSize; at < axml.length; ) {
                if (at + 8 > axml.length) throw new IllegalStateException("truncated chunk at " + at);
                int type = b.getShort(at) & 0xffff, size = b.getInt(at + 4);
                if (size < 8 || at + size > axml.length) throw new IllegalStateException("bad chunk at " + at);
                if (type == TvLandscapeRule.POOL && poolAt < 0) poolAt = at;
                else if (type == TvLandscapeRule.RES_MAP && mapAt < 0) mapAt = at;
                else if (type >= TvLandscapeRule.NS_START && type <= TvLandscapeRule.CDATA) nodes.add(at);
                else throw new IllegalStateException("unsupported manifest chunk 0x" + Integer.toHexString(type));
                at += size;
            }
            if (poolAt < 0) throw new IllegalStateException("no string pool");
            if (b.getInt(poolAt + 12) != 0) throw new IllegalStateException("styled manifest string pool");
            List<String> strings = TvLandscapeRule.decodePool(b, poolAt);
            if (strings.contains(CLASS)) { r.reason = "already present"; return r; }
            boolean utf8 = (b.getInt(poolAt + 16) & 0x100) != 0;
            int[] ids = new int[0];
            if (mapAt >= 0) { ids = new int[(b.getInt(mapAt + 4) - 8) / 4]; for (int i = 0; i < ids.length; i++) ids[i] = b.getInt(mapAt + 8 + 4 * i); }
            if (strings.size() < ids.length) throw new IllegalStateException("resource map longer than string pool");

            // Attribute names must sit in the resource-mapped prefix of the pool; missing ones are
            // inserted at its end, and every later string reference moves along by that many.
            final int insert = ids.length;
            int[] wanted = {ATTR_NAME, ATTR_EXPORTED, ATTR_AUTHORITIES};
            String[] labels = {"name", "exported", "authorities"};
            int[] attr = new int[3];
            int added = 0;
            for (int k = 0; k < 3; k++) {
                attr[k] = -1;
                for (int i = 0; i < ids.length; i++) if (ids[i] == wanted[k]) { attr[k] = i; break; }
            }
            List<Integer> newIds = new ArrayList<>();
            for (int k = 0; k < 3; k++) if (attr[k] < 0) { strings.add(insert + added, labels[k]); newIds.add(wanted[k]); attr[k] = insert + added; added++; }
            int[] allIds = Arrays.copyOf(ids, ids.length + added);
            for (int k = 0; k < added; k++) allIds[ids.length + k] = newIds.get(k);
            final int shiftBy = added;

            int ns = indexAfter(strings, TvLandscapeRule.ANDROID_NS);
            if (ns < 0) throw new IllegalStateException("no android namespace");
            int providerTag = indexOrAdd(strings, "provider", insert + added);
            int className = indexOrAdd(strings, CLASS, insert + added);
            int authority = indexOrAdd(strings, authority(pkg), insert + added);

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            out.write(axml, 0, headerSize);
            out.write(TvLandscapeRule.encodePool(strings, utf8));
            ByteBuffer map = ByteBuffer.allocate(8 + 4 * allIds.length).order(ByteOrder.LITTLE_ENDIAN);
            map.putShort((short) TvLandscapeRule.RES_MAP).putShort((short) 8).putInt(8 + 4 * allIds.length);
            for (int id : allIds) map.putInt(id);
            out.write(map.array());
            int depth = 0, appDepth = -1; boolean done = false;
            for (int at : nodes) {
                int size = b.getInt(at + 4);
                byte[] node = Arrays.copyOfRange(axml, at, at + size);
                ByteBuffer n = ByteBuffer.wrap(node).order(ByteOrder.LITTLE_ENDIAN);
                int type = n.getShort(0) & 0xffff;
                shift(n, 12, insert, shiftBy);
                if (type == TvLandscapeRule.NS_START || type == TvLandscapeRule.NS_END || type == TvLandscapeRule.START || type == TvLandscapeRule.END) { shift(n, 16, insert, shiftBy); shift(n, 20, insert, shiftBy); }
                if (type == TvLandscapeRule.CDATA) { shift(n, 16, insert, shiftBy); if ((node[23] & 0xff) == TvLandscapeRule.TYPE_STRING) shift(n, 24, insert, shiftBy); }
                if (type == TvLandscapeRule.START) {
                    int attrStart = n.getShort(24) & 0xffff, count = n.getShort(28) & 0xffff, attrSize = n.getShort(26) & 0xffff;
                    if (attrSize != 20) throw new IllegalStateException("unexpected attribute size " + attrSize);
                    for (int i = 0; i < count; i++) {
                        int a = 16 + attrStart + 20 * i;
                        shift(n, a, insert, shiftBy); shift(n, a + 4, insert, shiftBy); shift(n, a + 8, insert, shiftBy);
                        if ((node[a + 15] & 0xff) == TvLandscapeRule.TYPE_STRING) shift(n, a + 16, insert, shiftBy);
                    }
                    depth++;
                    if (appDepth < 0 && "application".equals(get(strings, n.getInt(20)))) appDepth = depth;
                }
                if (type == TvLandscapeRule.END) {
                    if (depth == appDepth && !done) {
                        int line = n.getInt(8);
                        out.write(start(line, providerTag, ns, attr, className, authority));
                        out.write(end(line, providerTag));
                        done = true;
                    }
                    depth--;
                }
                out.write(node);
            }
            if (!done) throw new IllegalStateException("no </application>");
            byte[] result = out.toByteArray();
            ByteBuffer.wrap(result).order(ByteOrder.LITTLE_ENDIAN).putInt(4, result.length);
            r.manifest = result; r.added = true;
            r.reason = "the game keeps its own log for PocketKiln (no Shizuku needed)";
        } catch (Exception e) {
            r.manifest = null; r.added = false; r.reason = e.getMessage() + "; original manifest retained, no game log";
        }
        return r;
    }

    /** Attributes in resource-ID order: name, exported, authorities. */
    private static byte[] start(int line, int tag, int ns, int[] attr, int className, int authority) {
        ByteBuffer n = ByteBuffer.allocate(36 + 3 * 20).order(ByteOrder.LITTLE_ENDIAN);
        n.putShort((short) TvLandscapeRule.START).putShort((short) 16).putInt(36 + 3 * 20).putInt(line).putInt(-1)
                .putInt(-1).putInt(tag).putShort((short) 20).putShort((short) 20).putShort((short) 3)
                .putShort((short) 0).putShort((short) 0).putShort((short) 0);
        n.putInt(ns).putInt(attr[0]).putInt(className).putShort((short) 8).put((byte) 0).put((byte) TvLandscapeRule.TYPE_STRING).putInt(className);
        n.putInt(ns).putInt(attr[1]).putInt(-1).putShort((short) 8).put((byte) 0).put((byte) TYPE_BOOLEAN).putInt(-1);
        n.putInt(ns).putInt(attr[2]).putInt(authority).putShort((short) 8).put((byte) 0).put((byte) TvLandscapeRule.TYPE_STRING).putInt(authority);
        return n.array();
    }

    private static byte[] end(int line, int tag) {
        ByteBuffer n = ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN);
        n.putShort((short) TvLandscapeRule.END).putShort((short) 16).putInt(24).putInt(line).putInt(-1).putInt(-1).putInt(tag);
        return n.array();
    }

    /** Index of an existing string, looked for after the inserted attribute names were placed. */
    private static int indexAfter(List<String> strings, String s) { return strings.indexOf(s); }

    /** Value strings need no resource ID, so new ones go at the end of the pool and nothing shifts. */
    private static int indexOrAdd(List<String> strings, String s, int mappedEnd) {
        for (int i = mappedEnd; i < strings.size(); i++) if (strings.get(i).equals(s)) return i;
        for (int i = 0; i < mappedEnd; i++) if (strings.get(i).equals(s)) return i;
        strings.add(s); return strings.size() - 1;
    }

    private static String get(List<String> s, int i) { return i >= 0 && i < s.size() ? s.get(i) : ""; }

    private static void shift(ByteBuffer b, int at, int insert, int by) {
        if (by == 0) return; int v = b.getInt(at); if (v >= insert) b.putInt(at, v + by);
    }
}
