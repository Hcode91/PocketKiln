package com.hcode91.pocketkiln.relic;


import java.security.MessageDigest;
import java.util.*;

/**
 * halfbrick.jetpack-offline: Jetpack Joyride 1.8.8 (com.halfbrick.jetpackjoyride, versionCode
 * 1808007) relies on Halfbrick's online services, which are gone.
 *
 * - Its version service (Provider_Default IVersionService) shows "a new version is available"
 *   prompts on the main menu and during play, with no server needed. The three prompt functions
 *   return straight away, and the OnMainMenu / OnInGameCheck handlers end before checking.
 * - S.A.M. (the daily Strong Arm Machine) only trusts Halfbrick's server clock, so without it the
 *   S.A.M. screen asks for an internet connection for ever. The "is the server time valid" check
 *   answers yes; the game then falls back to the phone's own clock, as it already does whenever
 *   it reads the time with no server answer. S.A.M.'s pictures are already in the game's data.
 *
 * Only the armeabi-v7a library of exactly that build is changed (matched by SHA-256), and every
 * word is checked before it is replaced. Nothing of Halfbrick's is added.
 */
public final class JetpackJoyrideOfflineRule {
    public static final String ID = "halfbrick.jetpack-offline";
    static final String LIBRARY = "lib/armeabi-v7a/libmortargame.so";
    static final String SHA256 = "755c3edecdf3462d159262bddb6004dd6b0f0477a616dc7ca71e014f7f24aaad";
    static final int POP = 0xe8bd8010, RET = 0xe12fff1e, MOV_R0_1 = 0xe3a00001;
    /** {file offset, original word, replacement word}. */
    static final int[][] PATCHES = {
        {0xac4bc4, 0x18bd8010, POP},          // OnMainMenu handler: popne -> pop
        {0xac4448, 0x18bd8010, POP},          // OnInGameCheck handler: popne -> pop
        {0xac3be0, 0xe92d4ff0, RET},          // optional update prompt
        {0xac400c, 0xe92d4ff0, RET},          // optional update prompt (offline)
        {0xac488c, 0xe92d4ff0, RET},          // mandatory update prompt
        {0x2036ec, 0xe92d4008, MOV_R0_1},     // server time valid: return 1
        {0x2036f0, 0xeb16806d, RET},
    };

    public static final class Result {
        public CompatibilityEvidence.Status status = CompatibilityEvidence.Status.SKIPPED;
        public String reason = "not Jetpack Joyride 1.8.8";
        public final Map<String, byte[]> replacements = new LinkedHashMap<>();
        public String line() { return status + " " + ID + ": " + reason; }
    }

    private JetpackJoyrideOfflineRule() {}

    static int word(byte[] b, int o) { return (b[o] & 0xff) | (b[o + 1] & 0xff) << 8 | (b[o + 2] & 0xff) << 16 | (b[o + 3] & 0xff) << 24; }
    static void put(byte[] b, int o, int v) { b[o] = (byte) v; b[o + 1] = (byte) (v >> 8); b[o + 2] = (byte) (v >> 16); b[o + 3] = (byte) (v >>> 24); }

    static String sha256(byte[] data) {
        try {
            StringBuilder s = new StringBuilder();
            for (byte x : MessageDigest.getInstance("SHA-256").digest(data)) s.append(String.format("%02x", x & 0xff));
            return s.toString();
        } catch (Exception e) { throw new IllegalStateException(e); }
    }

    /** {@code library} is the game's armeabi-v7a libmortargame.so, or null if it has none. */
    public static Result apply(byte[] library) {
        Result r = new Result();
        if (library == null) return r;
        if (!SHA256.equals(sha256(library))) { r.reason = "libmortargame.so is not the 1.8.8 build this repair is for"; return r; }
        return patch(library, r);
    }

    /** The patch itself, after the build check (separate so it can be tested without the game). */
    static Result patch(byte[] library, Result r) {
        byte[] out = library.clone();
        for (int[] p : PATCHES) {
            if (p[0] + 4 > out.length || word(out, p[0]) != p[1]) {
                r.status = CompatibilityEvidence.Status.UNSUPPORTED;
                r.reason = String.format("unexpected code at 0x%x; library left unchanged", p[0]);
                return r;
            }
            put(out, p[0], p[2]);
        }
        r.replacements.put(LIBRARY, out);
        r.status = CompatibilityEvidence.Status.VERIFIED;
        r.reason = "update prompts off; S.A.M. uses the phone's clock instead of Halfbrick's server";
        return r;
    }
}
