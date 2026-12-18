package com.hcode91.pocketkiln.j2me;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;

/**
 * Changes a game class before it's converted: calls to Class.getResourceAsStream go to J2me.classResource instead.
 * J2ME games often read their files with "".getClass().getResourceAsStream("/file"): on a phone any class finds the
 * game's files, but here String's class is the system's own and finds nothing. The call keeps its arguments (the
 * Class, the name); only the instruction (invokevirtual to invokestatic, the same length) and its target change.
 */
public final class ClassPatch {
    private ClassPatch() {}

    private static final String TARGET_CLASS = "java/lang/Class", TARGET_NAME = "getResourceAsStream",
        TARGET_DESC = "(Ljava/lang/String;)Ljava/io/InputStream;";
    private static final String NEW_CLASS = "com/hcode91/pocketkiln/j2me/J2me", NEW_NAME = "classResource",
        NEW_DESC = "(Ljava/lang/Class;Ljava/lang/String;)Ljava/io/InputStream;";

    /** The class with its getResourceAsStream calls redirected; the same array when it has none. Its local variable
     *  tables (debug information only) are dropped too: obfuscators left broken ones in some games, which the class
     *  loader and the converter refuse, though the code is fine. */
    public static byte[] patch(byte[] c) {
        try { c = patchOrThrow(c); } catch (RuntimeException e) { /* as it was */ }
        try { return stripLocals(c); } catch (RuntimeException e) { return c; }
    }

    /** The class without LocalVariableTable / LocalVariableTypeTable in its methods' code (the same array if it has none). */
    static byte[] stripLocals(byte[] c) {
        if (u4(c, 0) != 0xCAFEBABE) return c;
        int count = u2(c, 8), p = 10;
        int[] start = new int[count];
        for (int i = 1; i < count; i++) {
            start[i] = p;
            switch (c[p] & 0xff) {
                case 1: p += 3 + u2(c, p + 1); break;
                case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18: p += 5; break;
                case 5: case 6: p += 9; i++; break;
                case 7: case 8: case 16: case 19: case 20: p += 3; break;
                case 15: p += 4; break;
                default: return c;
            }
        }
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream(c.length);
        out.write(c, 0, p);                             // header and constant pool
        out.write(c, p, 6); p += 6;                     // access, this, super
        int ifs = u2(c, p); out.write(c, p, 2 + 2 * ifs); p += 2 + 2 * ifs;
        int fe = skipMembers(c, p); out.write(c, p, fe - p); p = fe;   // fields, as they are
        int methods = u2(c, p); out.write(c, p, 2); p += 2;
        boolean changed = false;
        for (int m = 0; m < methods; m++) {
            out.write(c, p, 6); p += 6;
            int attrs = u2(c, p); out.write(c, p, 2); p += 2;
            for (int a = 0; a < attrs; a++) {
                String name = utf(c, start, u2(c, p));
                int len = u4(c, p + 2);
                if (!"Code".equals(name)) { out.write(c, p, 6 + len); p += 6 + len; continue; }
                int q = p + 6, end = q + len;
                java.io.ByteArrayOutputStream body = new java.io.ByteArrayOutputStream(len);
                int codeLen = u4(c, q + 4);
                body.write(c, q, 8 + codeLen); q += 8 + codeLen;               // max stack, max locals, code
                int ex = u2(c, q); body.write(c, q, 2 + 8 * ex); q += 2 + 8 * ex;   // exception table
                int sub = u2(c, q); q += 2;
                java.io.ByteArrayOutputStream kept = new java.io.ByteArrayOutputStream();
                int keptN = 0;
                for (int k = 0; k < sub; k++) {
                    String sn = utf(c, start, u2(c, q));
                    int sl = u4(c, q + 2);
                    if ("LocalVariableTable".equals(sn) || "LocalVariableTypeTable".equals(sn)) changed = true;
                    else { kept.write(c, q, 6 + sl); keptN++; }
                    q += 6 + sl;
                }
                if (q != end) return c;   // not laid out as expected: leave the class alone
                body.write(keptN >> 8); body.write(keptN);
                byte[] kb = kept.toByteArray(); body.write(kb, 0, kb.length);
                byte[] b = body.toByteArray();
                out.write(c, p, 2);
                out.write(b.length >>> 24); out.write(b.length >>> 16); out.write(b.length >>> 8); out.write(b.length);
                out.write(b, 0, b.length);
                p = end;
            }
        }
        out.write(c, p, c.length - p);                  // the class's own attributes
        return changed ? out.toByteArray() : c;
    }

    private static int u2(byte[] b, int p) { return (b[p] & 0xff) << 8 | (b[p + 1] & 0xff); }
    private static int u4(byte[] b, int p) { return u2(b, p) << 16 | u2(b, p + 2); }

    private static byte[] patchOrThrow(byte[] c) {
        if (u4(c, 0) != 0xCAFEBABE) return c;
        int count = u2(c, 8), p = 10;
        int[] start = new int[count];
        int[] tag = new int[count];
        for (int i = 1; i < count; i++) {
            start[i] = p; tag[i] = c[p] & 0xff;
            switch (tag[i]) {
                case 1: p += 3 + u2(c, p + 1); break;
                case 3: case 4: case 9: case 10: case 11: case 12: case 18: p += 5; break;
                case 5: case 6: p += 9; i++; break;
                case 7: case 8: case 16: p += 3; break;
                case 15: p += 4; break;
                default: return c;
            }
        }
        int cpEnd = p;
        int target = 0;
        for (int i = 1; i < count && target == 0; i++) {
            if (tag[i] != 10) continue;
            int cls = u2(c, start[i] + 1), nat = u2(c, start[i] + 3);
            String cn = utf(c, start, u2(c, start[cls] + 1)), n = utf(c, start, u2(c, start[nat] + 1)), d = utf(c, start, u2(c, start[nat] + 3));
            if (TARGET_CLASS.equals(cn) && TARGET_NAME.equals(n) && TARGET_DESC.equals(d)) target = i;
        }
        if (target == 0) return c;

        // the new entries go at the end of the constant pool: #count .. #count+5, the method ref last
        int newRef = count + 5;
        ByteArrayOutputStream extra = new ByteArrayOutputStream();
        try {
            DataOutputStream o = new DataOutputStream(extra);
            o.writeByte(1); o.writeUTF(NEW_CLASS);                       // count:     Utf8 class name
            o.writeByte(7); o.writeShort(count);                         // count + 1: Class
            o.writeByte(1); o.writeUTF(NEW_NAME);                        // count + 2: Utf8 name
            o.writeByte(1); o.writeUTF(NEW_DESC);                        // count + 3: Utf8 descriptor
            o.writeByte(12); o.writeShort(count + 2); o.writeShort(count + 3);   // count + 4: NameAndType
            o.writeByte(10); o.writeShort(count + 1); o.writeShort(count + 4);   // count + 5: Methodref
        } catch (IOException e) { throw new IllegalStateException(e); }
        byte[] ex = extra.toByteArray();

        byte[] out = new byte[c.length + ex.length];
        System.arraycopy(c, 0, out, 0, cpEnd);
        System.arraycopy(ex, 0, out, cpEnd, ex.length);
        System.arraycopy(c, cpEnd, out, cpEnd + ex.length, c.length - cpEnd);
        out[8] = (byte) ((count + 6) >> 8); out[9] = (byte) (count + 6);

        // the methods' code: every invokevirtual of the target becomes invokestatic of the new ref
        p = cpEnd + ex.length + 6;
        p += 2 + 2 * u2(out, p);                       // interfaces
        p = skipMembers(out, p);                       // fields
        int methods = u2(out, p); p += 2;
        for (int m = 0; m < methods; m++) {
            p += 6;
            int attrs = u2(out, p); p += 2;
            for (int a = 0; a < attrs; a++) {
                String name = utfAt(out, cpEnd, ex.length, start, count, u2(out, p));
                int len = u4(out, p + 2);
                if ("Code".equals(name)) {
                    int codeLen = u4(out, p + 10), code = p + 14;
                    patchCode(out, code, codeLen, target, newRef);
                }
                p += 6 + len;
            }
        }
        return out;
    }

    private static int skipMembers(byte[] b, int p) {
        int n = u2(b, p); p += 2;
        for (int i = 0; i < n; i++) {
            p += 6;
            int attrs = u2(b, p); p += 2;
            for (int a = 0; a < attrs; a++) p += 6 + u4(b, p + 2);
        }
        return p;
    }

    private static String utf(byte[] c, int[] start, int idx) {
        int s = start[idx];
        if ((c[s] & 0xff) != 1) return null;
        return new String(c, s + 3, u2(c, s + 1), java.nio.charset.StandardCharsets.ISO_8859_1);
    }
    /** A Utf8 constant of the patched class (the old entries are where they were). */
    private static String utfAt(byte[] out, int cpEnd, int extra, int[] start, int count, int idx) {
        if (idx <= 0 || idx >= count) return null;
        return utf(out, start, idx);
    }

    private static void patchCode(byte[] b, int code, int len, int target, int newRef) {
        int pc = 0;
        while (pc < len) {
            int op = b[code + pc] & 0xff;
            if (op == 0xb6 && u2(b, code + pc + 1) == target) {
                b[code + pc] = (byte) 0xb8;
                b[code + pc + 1] = (byte) (newRef >> 8); b[code + pc + 2] = (byte) newRef;
            }
            pc += insnLength(b, code, pc, op);
        }
    }

    private static int insnLength(byte[] b, int code, int pc, int op) {
        switch (op) {
            case 0x10: case 0x12: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x36: case 0x37: case 0x38:
            case 0x39: case 0x3a: case 0xa9: case 0xbc: return 2;
            case 0x11: case 0x13: case 0x14: case 0x84: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e:
            case 0x9f: case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xa8:
            case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7: case 0xb8: case 0xbb: case 0xbd: case 0xc0:
            case 0xc1: case 0xc6: case 0xc7: return 3;
            case 0xc5: return 4;
            case 0xb9: case 0xba: case 0xc8: case 0xc9: return 5;
            case 0xc4: return (b[code + pc + 1] & 0xff) == 0x84 ? 6 : 4;   // wide
            case 0xaa: {   // tableswitch
                int q = (pc + 4) & ~3;
                int lo = u4(b, code + q + 4), hi = u4(b, code + q + 8);
                return q + 12 + 4 * (hi - lo + 1) - pc;
            }
            case 0xab: {   // lookupswitch
                int q = (pc + 4) & ~3;
                int n = u4(b, code + q + 4);
                return q + 8 + 8 * n - pc;
            }
            default: return 1;
        }
    }
}
