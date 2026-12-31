package com.hcode91.pocketkiln.relic;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * An APK's compiled manifest read into elements that can be added, changed and removed, and written back.
 * ({@link ManifestPatcher} changes numbers in place; this is for the conversions that need more than that.)
 */
final class BinaryXml {
    static final String ANDROID = "http://schemas.android.com/apk/res/android";
    static final int STRING = 3, INT = 0x10, BOOL = 0x12;

    static final class Attr {
        String ns, name, raw; int id, type, data;
        Attr(String ns, String name, int id, int type, int data, String raw) { this.ns = ns; this.name = name; this.id = id; this.type = type; this.data = data; this.raw = raw; }
        String text() { return type == STRING ? raw : String.valueOf(data); }
    }
    static final class Node {
        String ns, name, cdata; int line; final List<Attr> attrs = new ArrayList<>(); final List<Node> children = new ArrayList<>();
        Node(String name) { this.name = name; }
        Attr attr(int id) { for (Attr a : attrs) if (a.id == id) return a; return null; }
        Attr attr(String n) { for (Attr a : attrs) if (a.name.equals(n)) return a; return null; }
        String text(String n) { Attr a = attr(n); return a == null ? null : a.text(); }
        Node set(String n, int id, int type, int data, String raw) { attrs.removeIf(a -> a.id == id); attrs.add(new Attr(ANDROID, n, id, type, data, raw)); return this; }
        Node set(String n, int id, String v) { return set(n, id, STRING, 0, v); }
        Node set(String n, int id, boolean v) { return set(n, id, BOOL, v ? -1 : 0, null); }
        List<Node> all(String n) { List<Node> out = new ArrayList<>(); for (Node c : children) if (n.equals(c.name)) out.add(c); return out; }
    }
    /** A few of Android's own attributes, by number. */
    static final int NAME = 0x01010003, AUTHORITIES = 0x01010018, EXPORTED = 0x01010010, INIT_ORDER = 0x0101001a, REQUIRED = 0x0101028e,
            ORIENTATION = 0x0101001e, ACCELERATED = 0x010102d3;

    Node root;
    private final Map<String, String> namespaces = new LinkedHashMap<>();   // uri -> prefix

    static BinaryXml read(byte[] data) {
        try { return new BinaryXml().parse(data); }
        catch (IndexOutOfBoundsException e) { throw new IllegalArgumentException("The game's manifest is damaged", e); }
    }

    private BinaryXml parse(byte[] data) {
        ByteBuffer b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        if (b.getShort(0) != 3) throw new IllegalArgumentException("Not a compiled manifest");
        List<String> s = new ArrayList<>(); int[] ids = new int[0]; List<Node> open = new ArrayList<>();
        for (int pos = b.getShort(2) & 0xffff, size; pos + 8 <= data.length; pos += size) {
            int type = b.getShort(pos) & 0xffff, head = b.getShort(pos + 2) & 0xffff; size = b.getInt(pos + 4);
            if (size < 8 || pos + size > data.length) throw new IllegalArgumentException("The game's manifest is damaged");
            if (type == 1) strings(b, pos, s);
            else if (type == 0x180) { ids = new int[(size - head) / 4]; for (int i = 0; i < ids.length; i++) ids[i] = b.getInt(pos + head + 4 * i); }
            else if (type == 0x100) namespaces.put(at(s, b.getInt(pos + head + 4)), at(s, b.getInt(pos + head)));
            else if (type == 0x102) {
                int e = pos + head; Node n = new Node(at(s, b.getInt(e + 4))); n.ns = at(s, b.getInt(e)); n.line = b.getInt(pos + 8);
                int start = b.getShort(e + 8) & 0xffff, each = b.getShort(e + 10) & 0xffff, count = b.getShort(e + 12) & 0xffff;
                for (int i = 0; i < count; i++) {
                    int a = e + start + i * each, name = b.getInt(a + 4), t = data[a + 15] & 0xff, v = b.getInt(a + 16);
                    String raw = at(s, b.getInt(a + 8));
                    if (t == STRING && raw == null) raw = at(s, v);
                    n.attrs.add(new Attr(at(s, b.getInt(a)), at(s, name), name >= 0 && name < ids.length ? ids[name] : 0, t, v, raw));
                }
                if (open.isEmpty()) { if (root != null) throw new IllegalArgumentException("The game's manifest is damaged"); root = n; } else open.get(open.size() - 1).children.add(n);
                if (open.size() > 60) throw new IllegalArgumentException("The game's manifest is damaged");
                open.add(n);
            } else if (type == 0x103) { if (open.isEmpty()) throw new IllegalArgumentException("The game's manifest is damaged"); open.remove(open.size() - 1); }
            else if (type == 0x104 && !open.isEmpty()) { Node n = new Node(null); n.cdata = at(s, b.getInt(pos + head)); open.get(open.size() - 1).children.add(n); }
        }
        if (root == null) throw new IllegalArgumentException("The game's manifest is empty");
        return this;
    }
    private static String at(List<String> s, int i) { return i < 0 ? null : s.get(i); }

    private static void strings(ByteBuffer b, int pos, List<String> out) {
        int n = b.getInt(pos + 8), base = pos + b.getInt(pos + 20), table = pos + (b.getShort(pos + 2) & 0xffff); boolean utf8 = (b.getInt(pos + 16) & 0x100) != 0; byte[] d = b.array();
        if (n < 0 || n > 1 << 20) throw new IllegalArgumentException("The game's manifest is damaged");
        for (int i = 0; i < n; i++) {
            int p = base + b.getInt(table + 4 * i), len;
            if (utf8) {
                p += (d[p] & 0x80) != 0 ? 2 : 1;
                len = d[p] & 0xff; if ((len & 0x80) != 0) { len = (len & 0x7f) << 8 | d[p + 1] & 0xff; p++; } p++;
                out.add(new String(d, p, len, StandardCharsets.UTF_8));
            } else {
                len = b.getShort(p) & 0xffff; p += 2; if ((len & 0x8000) != 0) { len = (len & 0x7fff) << 16 | b.getShort(p) & 0xffff; p += 2; }
                out.add(new String(d, p, len * 2, StandardCharsets.UTF_16LE));
            }
        }
    }

    // ------------------------------------------------------------ writing
    private final List<String> pool = new ArrayList<>(), named = new ArrayList<>(); private final List<Integer> ids = new ArrayList<>();
    private final Map<String, Integer> index = new LinkedHashMap<>();

    byte[] write() {
        pool.clear(); named.clear(); ids.clear(); index.clear();
        names(root);                                            // Android finds an attribute by its place in this list, so these go first
        pool.addAll(named);
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        for (Map.Entry<String, String> n : namespaces.entrySet()) chunk(body, 0x100, 0, -1, ref(n.getValue()), ref(n.getKey()));
        node(body, root);
        for (Map.Entry<String, String> n : namespaces.entrySet()) chunk(body, 0x101, 0, -1, ref(n.getValue()), ref(n.getKey()));
        ByteArrayOutputStream text = new ByteArrayOutputStream(); int[] offsets = new int[pool.size()];
        for (int i = 0; i < offsets.length; i++) {
            offsets[i] = text.size(); String s = pool.get(i); int l = s.length();
            if (l > 0x7fff) { s2(text, 0x8000 | l >> 16); }
            s2(text, l); byte[] u = s.getBytes(StandardCharsets.UTF_16LE); text.write(u, 0, u.length); s2(text, 0);
        }
        while (text.size() % 4 != 0) text.write(0);
        int poolSize = 28 + 4 * offsets.length + text.size(), mapSize = 8 + 4 * ids.size();
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        s2(out, 3); s2(out, 8); s4(out, 8 + poolSize + mapSize + body.size());
        s2(out, 1); s2(out, 28); s4(out, poolSize); s4(out, offsets.length); s4(out, 0); s4(out, 0); s4(out, 28 + 4 * offsets.length); s4(out, 0);
        for (int o : offsets) s4(out, o);
        byte[] t = text.toByteArray(); out.write(t, 0, t.length);
        s2(out, 0x180); s2(out, 8); s4(out, mapSize); for (int i : ids) s4(out, i);
        byte[] bb = body.toByteArray(); out.write(bb, 0, bb.length);
        return out.toByteArray();
    }
    private void names(Node n) {
        for (Attr a : n.attrs) if (a.id != 0 && !ids.contains(a.id)) { ids.add(a.id); named.add(a.name); }
        for (Node c : n.children) names(c);
    }
    private int ref(String s) {
        if (s == null) return -1;
        Integer i = index.get(s);
        if (i == null) { i = pool.size(); pool.add(s); index.put(s, i); }
        return i;
    }
    private void node(ByteArrayOutputStream out, Node n) {
        if (n.name == null) { s2(out, 0x104); s2(out, 16); s4(out, 28); s4(out, n.line); s4(out, -1); s4(out, ref(n.cdata)); s2(out, 8); out.write(0); out.write(0); s4(out, 0); return; }
        List<Attr> attrs = new ArrayList<>(n.attrs);
        attrs.sort((x, y) -> Integer.compareUnsigned(x.id == 0 ? -1 : x.id, y.id == 0 ? -1 : y.id));   // numbered ones in order, the rest after
        s2(out, 0x102); s2(out, 16); s4(out, 36 + 20 * attrs.size()); s4(out, n.line); s4(out, -1);
        s4(out, ref(n.ns)); s4(out, ref(n.name)); s2(out, 20); s2(out, 20); s2(out, attrs.size()); s2(out, 0); s2(out, 0); s2(out, 0);
        for (Attr a : attrs) {
            s4(out, ref(a.ns)); s4(out, a.id != 0 ? ids.indexOf(a.id) : ref(a.name)); int raw = ref(a.raw); s4(out, raw);
            s2(out, 8); out.write(0); out.write(a.type); s4(out, a.type == STRING ? raw : a.data);
        }
        for (Node c : n.children) node(out, c);
        chunk(out, 0x103, n.line, -1, ref(n.ns), ref(n.name));
    }
    private static void chunk(ByteArrayOutputStream out, int type, int line, int comment, int a, int b) { s2(out, type); s2(out, 16); s4(out, 24); s4(out, line); s4(out, comment); s4(out, a); s4(out, b); }
    private static void s2(ByteArrayOutputStream o, int v) { o.write(v); o.write(v >> 8); }
    private static void s4(ByteArrayOutputStream o, int v) { s2(o, v); s2(o, v >> 16); }
}
