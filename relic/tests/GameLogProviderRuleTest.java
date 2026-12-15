package com.hcode91.pocketkiln.relic;

import java.nio.*;
import java.util.*;

/** The game-log provider goes into &lt;application&gt; with resolvable attributes; nothing else moves. */
public final class GameLogProviderRuleTest {
    /** aapt2-compiled manifest: uses-sdk, a permission, a launcher activity and a service; no exported/authorities strings. */
    static final String MANIFEST = "AwAIAMQHAAABABwA9AMAAB0AAAAAAAAAAAAAAJAAAAAAAAAAAAAAAA4AAAAaAAAAMgAAAFgAAAB2AAAAkAAAAKoAAADOAAAA3AAAAOgAAADyAAAA/gAAAA4BAAAiAQAANAEAAGwBAACwAQAA6gEAAAQCAAAYAgAARAIAAJwCAAC6AgAAzgIAAOACAADyAgAALgMAAFADAAAFAGwAYQBiAGUAbAAAAAQAbgBhAG0AZQAAAAoAZABlAGIAdQBnAGcAYQBiAGwAZQAAABEAcwBjAHIAZQBlAG4ATwByAGkAZQBuAHQAYQB0AGkAbwBuAAAADQBtAGkAbgBTAGQAawBWAGUAcgBzAGkAbwBuAAAACwB2AGUAcgBzAGkAbwBuAEMAbwBkAGUAAAALAHYAZQByAHMAaQBvAG4ATgBhAG0AZQAAABAAdABhAHIAZwBlAHQAUwBkAGsAVgBlAHIAcwBpAG8AbgAAAAUALgBNAGEAaQBuAAAABAAuAFMAdgBjAAAAAwAxAC4AMgAAAAQARwBhAG0AZQAAAAYAYQBjAHQAaQBvAG4AAAAIAGEAYwB0AGkAdgBpAHQAeQAAAAcAYQBuAGQAcgBvAGkAZAAAABoAYQBuAGQAcgBvAGkAZAAuAGkAbgB0AGUAbgB0AC4AYQBjAHQAaQBvAG4ALgBNAEEASQBOAAAAIABhAG4AZAByAG8AaQBkAC4AaQBuAHQAZQBuAHQALgBjAGEAdABlAGcAbwByAHkALgBMAEEAVQBOAEMASABFAFIAAAAbAGEAbgBkAHIAbwBpAGQALgBwAGUAcgBtAGkAcwBzAGkAbwBuAC4ASQBOAFQARQBSAE4ARQBUAAAACwBhAHAAcABsAGkAYwBhAHQAaQBvAG4AAAAIAGMAYQB0AGUAZwBvAHIAeQAAABQAYwBvAG0ALgBlAHgAYQBtAHAAbABlAC4AbwB1AHkAYQBnAGEAbQBlAAAAKgBoAHQAdABwADoALwAvAHMAYwBoAGUAbQBhAHMALgBhAG4AZAByAG8AaQBkAC4AYwBvAG0ALwBhAHAAawAvAHIAZQBzAC8AYQBuAGQAcgBvAGkAZAAAAA0AaQBuAHQAZQBuAHQALQBmAGkAbAB0AGUAcgAAAAgAbQBhAG4AaQBmAGUAcwB0AAAABwBwAGEAYwBrAGEAZwBlAAAABwBzAGUAcgB2AGkAYwBlAAAAHAB0AHYALgBvAHUAeQBhAC4AaQBuAHQAZQBuAHQALgBjAGEAdABlAGcAbwByAHkALgBHAEEATQBFAAAADwB1AHMAZQBzAC0AcABlAHIAbQBpAHMAcwBpAG8AbgAAAAgAdQBzAGUAcwAtAHMAZABrAAAAgAEIACgAAAABAAEBAwABAQ8AAQEeAAEBDAIBARsCAQEcAgEBcAIBAQABEAAYAAAAAgAAAP////8OAAAAFQAAAAIBEABgAAAAAgAAAP//////////FwAAABQAFAADAAAAAAAAABUAAAAFAAAA/////wgAABADAAAAFQAAAAYAAAAKAAAACAAAAwoAAAD/////GAAAABQAAAAIAAADFAAAAAIBEABMAAAAAwAAAP//////////HAAAABQAFAACAAAAAAAAABUAAAAEAAAA/////wgAABAQAAAAFQAAAAcAAAD/////CAAAEBAAAAADARAAGAAAAAMAAAD//////////xwAAAACARAAOAAAAAQAAAD//////////xsAAAAUABQAAQAAAAAAAAAVAAAAAQAAABEAAAAIAAADEQAAAAMBEAAYAAAABAAAAP//////////GwAAAAIBEABMAAAABQAAAP//////////EgAAABQAFAACAAAAAAAAABUAAAAAAAAACwAAAAgAAAMLAAAAFQAAAAIAAAD/////CAAAEgAAAAACARAATAAAAAYAAAD//////////w0AAAAUABQAAgAAAAAAAAAVAAAAAQAAAAgAAAAIAAADCAAAABUAAAADAAAA/////wgAABAAAAAAAgEQACQAAAAHAAAA//////////8WAAAAFAAUAAAAAAAAAAAAAgEQADgAAAAIAAAA//////////8MAAAAFAAUAAEAAAAAAAAAFQAAAAEAAAAPAAAACAAAAw8AAAADARAAGAAAAAgAAAD//////////wwAAAACARAAOAAAAAkAAAD//////////xMAAAAUABQAAQAAAAAAAAAVAAAAAQAAABAAAAAIAAADEAAAAAMBEAAYAAAACQAAAP//////////EwAAAAIBEAA4AAAACgAAAP//////////EwAAABQAFAABAAAAAAAAABUAAAABAAAAGgAAAAgAAAMaAAAAAwEQABgAAAAKAAAA//////////8TAAAAAwEQABgAAAAHAAAA//////////8WAAAAAwEQABgAAAAGAAAA//////////8NAAAAAgEQADgAAAANAAAA//////////8ZAAAAFAAUAAEAAAAAAAAAFQAAAAEAAAAJAAAACAAAAwkAAAADARAAGAAAAA0AAAD//////////xkAAAADARAAGAAAAAUAAAD//////////xIAAAADARAAGAAAAAIAAAD//////////xcAAAABARAAGAAAAAIAAAD/////DgAAABUAAAA=";

    static void check(boolean value, String what) { if (!value) throw new AssertionError("Game log provider: " + what); }

    /** Every element as "tag{id=value,...}" with string values resolved, in document order. */
    static List<String> dump(byte[] axml) {
        ByteBuffer b = ByteBuffer.wrap(axml).order(ByteOrder.LITTLE_ENDIAN);
        List<String> strings = null, out = new ArrayList<>(); int[] ids = new int[0];
        for (int at = b.getShort(2) & 0xffff; at < axml.length; at += b.getInt(at + 4)) {
            int type = b.getShort(at) & 0xffff;
            if (type == 1) strings = TvLandscapeRule.decodePool(b, at);
            else if (type == 0x180) { ids = new int[(b.getInt(at + 4) - 8) / 4]; for (int i = 0; i < ids.length; i++) ids[i] = b.getInt(at + 8 + 4 * i); }
            else if (type == 0x102) {
                StringBuilder s = new StringBuilder(strings.get(b.getInt(at + 20))).append('{');
                int attrStart = b.getShort(at + 24) & 0xffff, count = b.getShort(at + 28) & 0xffff;
                for (int i = 0; i < count; i++) {
                    int a = at + 16 + attrStart + 20 * i, name = b.getInt(a + 4), kind = axml[a + 15] & 0xff, data = b.getInt(a + 16);
                    s.append(name < ids.length ? Integer.toHexString(ids[name]) : strings.get(name)).append('=').append(kind == 3 ? strings.get(data) : String.valueOf(data)).append(',');
                }
                out.add(s.append('}').toString());
            } else if (type == 0x103) out.add("/" + strings.get(b.getInt(at + 20)));
        }
        return out;
    }

    public static void main(String[] args) {
        byte[] original = Base64.getDecoder().decode(MANIFEST);
        GameLogProviderRule.Result r = GameLogProviderRule.apply(original, "com.example.ouyagame");
        check(r.added && r.manifest != null, r.reason);
        List<String> before = dump(original), after = dump(r.manifest);
        String provider = "provider{1010003=" + GameLogProviderRule.CLASS + ",1010010=-1,1010018=com.example.ouyagame" + GameLogProviderRule.AUTHORITY_SUFFIX + ",}";
        List<String> expected = new ArrayList<>(before);
        expected.add(expected.indexOf("/application"), "/provider");
        expected.add(expected.indexOf("/provider"), provider);
        check(after.equals(expected), "tree changed:\n" + before + "\n" + after);
        check(ByteBuffer.wrap(r.manifest).order(ByteOrder.LITTLE_ENDIAN).getInt(4) == r.manifest.length, "file size");
        check(!GameLogProviderRule.apply(r.manifest, "com.example.ouyagame").added, "added twice");
        check(!GameLogProviderRule.apply(original, "bad name").added, "invalid package accepted");
        check(!GameLogProviderRule.apply(new byte[]{1, 2, 3}, "a.b").added, "garbage accepted");
        // Still a manifest ManifestPatcher can read (target raised, launcher found).
        ManifestPatcher.Result parsed = ManifestPatcher.patch(r.manifest);
        check(parsed.packageName.equals("com.example.ouyagame") && parsed.launcherActivities.contains("Lcom/example/ouyagame/Main;"), "manifest no longer parses");
        System.out.println("Game log provider rule tests pass");
    }
}
